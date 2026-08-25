#pragma once

// Starts a single, lowest-priority background task that exposes the existing
// OpenThread CLI (otCliInputLine) over a TCP socket so it can be reached
// remotely (e.g. `telnet <node-ip> 4901` from a hub terminal), without
// disturbing the normal UART-based CLI or any other subsystem.
//
// No-op if CONFIG_OPENTHREAD_CLI is not enabled.
void ot_remote_shell_start(void);

// Registers a direct "otcli <command...>" console command on UART that
// calls otCliInputLine() straight (same path the TCP bridge uses), bypassing
// esp_matter_console's own "matter esp ot_cli" wrapper - which is known to
// sometimes swallow multi-line OT output and only print "Done"/"Error".
// Call this once, synchronously, before esp_matter::console::init().
// No-op if CONFIG_OPENTHREAD_CLI is not enabled.
void ot_remote_shell_register_uart_passthrough(void);