# Diagnostic logging

## Find logs

- Find the log directory with `cdm log path`.
- Read the last 100 daemon log lines with `cdm log tail -n 100`, even if the daemon has stopped.
- Follow new entries with `cdm log tail -f`.

`cdm doctor` reports the installed version, resolved paths, daemon status,
configuration health, and recent daemon log lines.

The daemon, native host, and desktop client write `daemon.log`,
`native-host.log`, and `gui.log` under the state directory. On Linux the default is
`${XDG_STATE_HOME:-$HOME/.local/state}/cdm`. `CDM_STATE_HOME` overrides the
directory. A portable install uses its portable state directory. The CLI
uses stderr, and extension diagnostics appear in the browser console.

On Linux, the config file defaults to `~/.config/cdm/config.toml`, and the
database defaults to `~/.local/share/cdm/downloads.db`. On Windows, logs and
configuration default to `%APPDATA%\cdm` and the database defaults to
`%LOCALAPPDATA%\cdm\downloads.db`.

A `cdm.portable` marker
beside the executable puts the config, data, cache, and state directories under
`cdm-portable/`. Use `CDM_CONFIG_HOME`, `CDM_DATA_HOME`, `CDM_CACHE_HOME`, and
`CDM_STATE_HOME` to override those directories individually.

## Configure logging

For a one-off run, `CDM_LOG_LEVEL=debug cdm daemon` enables verbose logging.
`CDM_LOG_FILE` overrides the file path, `CDM_LOG_FORMAT=json` selects JSON
records, and `CDM_LOG_STDERR=1` adds a stderr copy. `CDM_LOG_NATIVE=1` enables
the C logger's native sink, which uses syslog on Linux. For persistent levels,
category filters, format, and rotation limits, see the `log.*` entries in
the [configuration reference](config.md).

## Redact sensitive information

When adding diagnostics, redact URL credentials, queries, and fragments
before logging. Keep captured request headers, browser offer payloads, proxy
passwords, and scanner arguments out of the log. The C logging API and
redaction helpers live in [`src/utils/log.h`](../src/utils/log.h) and
[`src/utils/redact.h`](../src/utils/redact.h). The Rust client uses
[`cdm-gui/src/logging.rs`](../cdm-gui/src/logging.rs).
