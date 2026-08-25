/*
 * ot_remote_shell.cpp
 *
 * Deliberately "worst case / lowest priority" background helper.
 * Purpose: let you remotely attach to this node's OpenThread CLI over TCP
 * (e.g. from a Home Assistant Terminal addon: `telnet <node-ip> 4901`)
 * without creating a heavy new subsystem and without risking any impact
 * on Matter/Thread/attribute handling.
 *
 * Safety properties:
 *   - Single task, lowest priority above idle -> never starves real work.
 *   - Tiny stack, no heap churn beyond one small line buffer.
 *   - Output is mirrored to BOTH the local UART/console and the connected
 *     TCP client (if any) - "matter esp ot_cli ..." on UART keeps working
 *     exactly as before, and a remote hub can cross-check the same output.
 *   - One TCP connection at a time, best-effort only. Not authenticated -
 *     intended for local test networks only.
 */

#include "ot_remote_shell.h"

#include "sdkconfig.h"

#if CONFIG_OPENTHREAD_CLI

#include <string.h>
#include <stdio.h>
#include <stdarg.h>

#include "esp_log.h"
#include "esp_console.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "openthread/cli.h"
#include "openthread/instance.h"
#include "esp_openthread.h"
#include "platform/ESP32/OpenthreadLauncher.h"

static const char *TAG = "ot_remote_shell";

#define OT_REMOTE_SHELL_PORT 4901
#define OT_REMOTE_SHELL_BUF  256
#define OT_REMOTE_SHELL_STACK 3072
#define OT_REMOTE_SHELL_PRIORITY (tskIDLE_PRIORITY + 1) // lowest possible above idle

static volatile int s_client_fd = -1;

// Mirrors otCli output to BOTH the local UART/console (so "matter esp ot_cli
// <cmd>" keeps working exactly as before) AND the connected TCP client, if
// any (so a remote hub can cross-check the same output). Either source of
// input - typed locally via "matter esp ot_cli ..." or typed directly into
// the TCP session - routes through this same callback, so both sides always
// stay in sync.
// NOTE: this OpenThread version's otCliOutputCallback is printf-style
// (aFormat + va_list), not a raw pre-formatted buffer+length.
static int ot_remote_cli_output_cb(void *ctx, const char *format, va_list args)
{
    (void)ctx;
    char buf[OT_REMOTE_SHELL_BUF];
    int len = vsnprintf(buf, sizeof(buf), format, args);
    if (len > 0) {
        if (len >= (int)sizeof(buf)) {
            len = sizeof(buf) - 1; // truncate rather than overrun
        }

        // Always mirror to local console/UART - keeps "og serial monitor"
        // behavior identical to stock esp_matter_console output.
        fwrite(buf, 1, len, stdout);
        fflush(stdout);

        // Also mirror to the remote TCP client if one is connected.
        if (s_client_fd >= 0) {
            int sent = send(s_client_fd, buf, len, 0);
            if (sent < 0) {
                close(s_client_fd);
                s_client_fd = -1;
            }
        }
    }
    return len;
}

static void ot_remote_shell_task(void *arg)
{
    (void)arg;

    // Reuses the already-initialized OpenThread instance; does not create
    // a second instance or reinitialize anything Matter/Thread already set up.
    otInstance *instance = esp_openthread_get_instance();
    if (instance == NULL) {
        ESP_LOGW(TAG, "OpenThread instance not ready, remote shell disabled");
        vTaskDelete(NULL);
        return;
    }

    otCliInit(instance, ot_remote_cli_output_cb, NULL);

    int listen_fd = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    if (listen_fd < 0) {
        ESP_LOGW(TAG, "socket() failed, remote shell disabled");
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in6 addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin6_family = AF_INET6;
    addr.sin6_port = htons(OT_REMOTE_SHELL_PORT);
    addr.sin6_addr = in6addr_any;

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(listen_fd, 1) != 0) {
        ESP_LOGW(TAG, "bind/listen failed, remote shell disabled");
        close(listen_fd);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Remote OT CLI listening on port %d (low-priority, best-effort)", OT_REMOTE_SHELL_PORT);

    char rx_buf[OT_REMOTE_SHELL_BUF];

    while (1) {
        struct sockaddr_in6 client_addr;
        socklen_t client_len = sizeof(client_addr);
        int fd = accept(listen_fd, (struct sockaddr *)&client_addr, &client_len);
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        if (s_client_fd >= 0) {
            // Already have a session; reject extra connections instead of
            // interleaving output.
            close(fd);
            continue;
        }
        s_client_fd = fd;

        int len;
        while ((len = recv(fd, rx_buf, sizeof(rx_buf) - 1, 0)) > 0) {
            rx_buf[len] = '\0';
            while (len > 0 && (rx_buf[len - 1] == '\r' || rx_buf[len - 1] == '\n')) {
                rx_buf[--len] = '\0';
            }
            if (len > 0) {
                otCliInputLine(rx_buf);
            }
        }

        close(fd);
        s_client_fd = -1;
    }
}

void ot_remote_shell_start(void)
{
    xTaskCreate(ot_remote_shell_task, "ot_remote_shell",
                OT_REMOTE_SHELL_STACK, NULL,
                OT_REMOTE_SHELL_PRIORITY, NULL);
}

// Joins argv[1..argc) with spaces and feeds it straight into
// otCliInputLine() - identical to what the TCP bridge does. Output goes
// through the same mirrored callback (UART + TCP), so this is guaranteed to
// show full data, unlike esp_matter_console's "matter esp ot_cli" wrapper.
static int cmd_otcli_direct(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: otcli <command...>  (e.g. otcli dataset active)\n");
        return 1;
    }

    char line[OT_REMOTE_SHELL_BUF];
    line[0] = '\0';
    for (int i = 1; i < argc; i++) {
        strlcat(line, argv[i], sizeof(line));
        if (i < argc - 1) {
            strlcat(line, " ", sizeof(line));
        }
    }

    otInstance *instance = esp_openthread_get_instance();
    if (instance == NULL) {
        printf("OpenThread instance not ready\n");
        return 1;
    }

    otCliInputLine(line);
    return 0;
}

void ot_remote_shell_register_uart_passthrough(void)
{
    const esp_console_cmd_t cmd = {
        .command = "otcli",
        .help = "Direct OpenThread CLI passthrough, bypasses the "
                "'matter esp ot_cli' wrapper. Usage: otcli <command...> "
                "(e.g. otcli dataset active, otcli state)",
        .hint = NULL,
        .func = &cmd_otcli_direct,
    };
    esp_err_t err = esp_console_cmd_register(&cmd);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to register 'otcli' UART passthrough command: %d", err);
    }
}

#else // !CONFIG_OPENTHREAD_CLI

void ot_remote_shell_start(void)
{
    // OpenThread CLI not enabled in this build; nothing to do.
}

void ot_remote_shell_register_uart_passthrough(void)
{
    // OpenThread CLI not enabled in this build; nothing to do.
}

#endif