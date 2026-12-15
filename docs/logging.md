# Diagnostic logging

Run `cdm log path` to locate logs, `cdm log tail -n 100` to read the daemon
log without a running daemon, or `cdm log tail -f` to follow new entries.
`cdm doctor` reports the installed version, resolved paths, daemon status,
configuration health, and recent daemon log lines.

On Linux, the daemon, native host, and desktop client write `daemon.log`,
`native-host.log`, and `gui.log` under the state directory. The default is
`${XDG_STATE_HOME:-$HOME/.local/state}/cdm`. `CDM_STATE_HOME` overrides the
directory. A portable install uses its portable state directory. The CLI
uses stderr, and extension diagnostics appear in the browser console.

For a one-off run, `CDM_LOG_LEVEL=debug cdm daemon` enables verbose logging.
`CDM_LOG_FILE` overrides the file path, `CDM_LOG_FORMAT=json` selects JSON
records, and `CDM_LOG_STDERR=1` adds a stderr copy. `CDM_LOG_NATIVE=1` enables
the C logger's native sink, which uses syslog on Linux. For persistent levels,
category filters, format, and rotation limits, see the `log.*` entries in
the [configuration reference](config.md).

When adding diagnostics, redact URL credentials, queries, and fragments
before logging. Keep captured request headers, browser offer payloads, proxy
passwords, and scanner arguments out of the log. The C logging API and
redaction helpers live in [`src/utils/log.h`](../src/utils/log.h) and
[`src/utils/redact.h`](../src/utils/redact.h). The Rust client uses
[`cdm-gui/src/logging.rs`](../cdm-gui/src/logging.rs).
