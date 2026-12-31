# Core Download Manager (cdm)

[Project website](https://ast4alys.github.io/cdm/) · [GitHub Releases](https://github.com/ast4alys/cdm/releases) · [Documentation](docs/README.md)

CDM manages downloads from the desktop or command line. Linux packages are available, the Windows 11 x64 port is in release qualification, and macOS is planned. Chromium and Firefox integration is optional.

The current release is [`v0.6.2-rc2`](https://github.com/ast4alys/cdm/releases/tag/v0.6.2-rc2). See the [changelog](CHANGELOG.md) for release history.

## Features

The current source tree supports the following features.

- **HTTP(S) downloads** with segmented transfers and work-stealing, validator-checked resume, retries, checksum verification, and per-download speed limits.
- **Media downloads** for supported HLS and DASH streams and YouTube adaptive downloads via SABR. Choose available formats from the browser toolbar. [Media support](docs/media.md)
- **Named queues and custom categories** with priority, concurrency, weekday and overnight schedules, transfer quotas, completion actions, and category-based destination folders.
- **Batch Add** with pasted URLs, text-file import, and numeric or alphabetic wildcards such as `[01-20]` and `[a-e]`. Use **Download all links with CDM** on a browser page to filter and review its links. Moodle and similar LMS pages can provide file-type hints for indirect links.
- **Refresh Download Address** from the desktop list or a failed browser Offer. Verify a replacement URL or capture one in the browser before resuming.
- **Protected downloads** with Basic or negotiated origin authentication, HTTP/SOCKS5 proxies, and permission-controlled browser-session sharing for individual offers.

## Install

- **Linux:** Download a DEB, AppImage, or portable tarball from [GitHub Releases](https://github.com/ast4alys/cdm/releases).
  - Make the AppImage executable and run it.
  - For the portable tarball, download `install.sh` from the same release and run `sh install.sh --prefix "$HOME/.local"`.
  - For Debian 13 and Ubuntu 24.04 or later, see APT setup below.
- **Fedora:** Run `sudo dnf copr enable ast4alys/cdm`, then `sudo dnf install cdm`.
- **Arch Linux:** See the [Arch package guide](packaging/README.md#arch-linux).
- **Windows 11 x64:** Run the setup EXE from GitHub Releases, then launch CDM from Start. The current unsigned installer may trigger SmartScreen. Select **Add cdm to my PATH** during setup to enable terminal commands.
- **Browser extensions:** Follow the [browser integration guide](docs/browser-integration.md) to load an extension and register the native host.

### APT setup

Use `rc` in place of `stable` for release candidates. The stable suite becomes available with the first stable DEB.

```sh
curl -fsSL https://ast4alys.github.io/cdm/apt/cdm-archive-keyring.gpg \
  | sudo tee /usr/share/keyrings/cdm-archive-keyring.gpg >/dev/null
echo 'deb [signed-by=/usr/share/keyrings/cdm-archive-keyring.gpg] https://ast4alys.github.io/cdm/apt stable main' \
  | sudo tee /etc/apt/sources.list.d/cdm.list
sudo apt update && sudo apt install cdm
```

For source builds, see [Contributing](CONTRIBUTING.md).

## Quick start

Run `cdm gui` and choose **New download** to paste a link, or open **Batch Add** to preview several URLs. Use **Manage queues** in the sidebar and **Categories** in Settings to organize downloads.

```sh
cdm cli add https://example.invalid/file.zip ~/Downloads
cdm cli add --file urls.txt ~/Downloads
cdm cli list --limit 20
cdm cli set-speed-limit 1 1048576
cdm refresh 1 https://example.invalid/replacement.zip
```

Replace the example URLs and job ID with your own. The optional destination for `cdm cli add` is a directory. Use `--limit BYTES_PER_SECOND` at add time, or set a job limit later with `set-speed-limit` (0 clears it). Other add options include `--queue ID`, `--checksum HEX`, `--cookie`, `--referrer`, and repeatable `--header 'Name: value'`.

Under **New download → Advanced**, enter credentials for protected URLs and enable **Use Digest, NTLM, or Kerberos** to negotiate with the server. The CLI accepts `--user USER --password PASS --auth basic` or `--auth negotiated`. The desktop password field keeps the value out of shell history and process arguments.

Use `cdm queue add` to create a named queue and `cdm cli add --queue ID` to use
it. This example runs up to two downloads at a time on weeknights.

```sh
cdm queue add Night --limit 2 --start 22:00 --stop 06:00 --weekdays Mon,Tue,Wed,Thu,Fri
cdm queue list
```

The overnight window belongs to the day it starts. Run `cdm queue` for options
such as `--daily-quota`, `--keep-awake`, and `--action`.

Run `cdm cli` for command help and `cdm doctor` for paths, daemon status, and recent logs. See [configuration and troubleshooting](docs/README.md#users--configuration).

For updates, follow the desktop banner or run `cdm update check`. Use your
package manager for managed installations.

## License

CDM is licensed under the [MIT License](LICENSE).
