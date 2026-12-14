# cdm-gui cross-platform guardrails

Linux supports X11 and Wayland. The native Windows 11 x64 desktop is undergoing
[release qualification](../windows-testing.md). macOS remains a port target.
Platform differences belong behind the UI and model seams below.

## Seams

| Concern | Owner | Rule |
|---|---|---|
| Desktop opener, download path preflight, daemon launch, and storage | `cdm-gui/src/platform.rs` and `cdm-gui/src/platform/` | Linux uses `xdg-open`, macOS uses `open`, and Windows uses the wide shell APIs. |
| Local daemon transport and endpoint | `cdm-gui/src/ipc/transport.rs` and `cdm-gui/src/ipc/transport/` | `IpcClient` uses a `Read + Write + Send` byte stream over a Unix socket or a verified same-user Windows named pipe. |
| Daemon lifecycle and IPC retries | `cdm-gui/src/daemon.rs` | Uses `IpcClient` for IPC and delegates executable resolution and process creation to the platform adapter. |
| Native menus and shortcuts | `cdm-gui/src/ui/actions.rs` | `secondary-` bindings resolve to Command on macOS and Ctrl elsewhere via GPUI. Native menus are installed before the first window and rebuilt if the keymap changes. |
| Appearance and theme | `cdm-gui/src/theme.rs`, `ui/theme_bridge.rs` | OS appearance is observed through GPUI; the product palette is the source of truth. |
| Fonts and icons | `cdm-gui/src/ui/mod.rs` | Inter and JetBrains Mono are embedded; GPUI Kit assets are installed through `.with_assets(...)`. No font discovery or icon path is platform-specific. |

`src/ui/` and `src/model/` must not contain `cfg(target_os = ...)`,
`cfg(unix)`, `cfg(windows)`, `$HOME`, `XDG_*`, `UnixStream`, or process
spawning. CI enforces the first four with a grep gate; tests cover the rest.

## Keyboard and menus

- Shortcuts use GPUI's `secondary-` modifier mapping, not paired `cmd-`/`ctrl-`
  bindings. `Secondary+N` is Command+N on macOS and Ctrl+N on Linux/Windows.
- The native menu bar is built from the same action types as the toolbar and
  keybindings (`ui/actions.rs`), so a label or shortcut cannot drift.
- The keymap is fixed at startup in this English-only release. If locale or
  keymap switching is added, call `actions::install_menus` again after the
  keymap update so menu shortcut hints stay accurate.

## Platform behavior

| Area | macOS | Windows |
|---|---|---|
| Window decorations | GPUI native decorations and traffic lights; minimum size set in `ui/mod.rs` | GPUI native title bar; minimum size set in `ui/mod.rs` |
| Activation | GPUI `ActivationPolicy::Regular` plus `cx.activate(true)` | default foreground activation |
| IPC | Unix socket with a 104-byte `sun_path` and a per-user `/tmp` fallback | Same-user named pipe with owner verification before HELLO |
| Local IPC endpoint | `$XDG_RUNTIME_DIR/cdm.sock`, `$HOME/.local/share/cdm/ipc.sock`, `/tmp/cdm_<uid>.sock` | `\\.\pipe\cdm-<TokenUser SID>-00000000` |
| Desktop opener | `open` | `ShellExecuteW` opens paths and HTTP(S) links. Explorer selects completed files and opens their parent when the file is missing. |
| Storage usage | Pending | Mounted local volumes with 64-bit capacity and free-space totals |
| Packaging | app bundle/signing is release work (`packaging/macos`) | per-user Burn setup with embedded MSI (`packaging/windows`) |

The single-instance invariant belongs to the daemon, not the GUI: multiple
client processes may connect to the same local endpoint, which keeps macOS
activation (`ActivationPolicy::Regular` + `cx.activate(true)`) and Windows
foreground behavior simple. Windows DPI scaling is GPUI-owned; do not add
manual scale factors in the UI.

On Windows, the GUI starts a detached daemon if the local endpoint is missing.
It tries an absolute `CDM_BINARY` override and then the `cdm.exe` beside the GUI.
Once launched, the daemon has five seconds to become reachable. Endpoint
ownership and protocol failures are reported directly.

A valid `DOWNLOADMGR_ROOT` supplies the default download directory. Otherwise
the default is `USERPROFILE\Downloads`. The daemon enforces the physical
boundary using `DOWNLOADMGR_ROOT` when set or `USERPROFILE` when the override is
absent. Settings and offer paths use ordinary absolute drive paths and fit the
1,024-byte NUL-terminated IPC field. The daemon checks reparse points at admission
and rejects redirected locations outside its boundary. A rejected settings save
preserves the previously stored values.

A compile-only `cargo check` on macOS or Windows is not a port claim. The
native verification matrix remains in `docs/platform-port.md`.

## Verification

Run from `cdm-gui/`:

```sh
cargo fmt --check
cargo clippy --all-targets
cargo test
```

Then run one smoke session per Linux backend and confirm the window opens,
sidebar/tabs/search respond, and dialogs dismiss with Escape:

```sh
# Wayland
env -u DISPLAY WAYLAND_DISPLAY=wayland-1 target/debug/cdm-gui

# X11 (XWayland counts)
env -u WAYLAND_DISPLAY DISPLAY=:0 target/debug/cdm-gui
```

Check that no UI module regressed the platform boundary:

```sh
grep -RInE 'cfg\((target_os|unix|windows)' src/ui src/model.rs
```
