#!/usr/bin/env python3
"""Render the documentation HTML and search index from repository Markdown."""

import json
import posixpath
import re
import xml.etree.ElementTree as ET
from dataclasses import dataclass
from html import escape
from pathlib import Path
from urllib.parse import urlsplit

import markdown

SITE = Path(__file__).resolve().parent
ROOT = SITE.parent
REPO = "https://github.com/ast4alys/cdm"
README = "README.md"
BROWSER = "docs/browser-integration.md"
WINDOWS = "packaging/windows/README.md"
CONTRIBUTING = "CONTRIBUTING.md"


def read(source):
    return (ROOT / source).read_text(encoding="utf-8")


def document(source):
    return read(source).split("\n", 1)[1].strip()


def section(source, title):
    lines = read(source).splitlines()
    for index, line in enumerate(lines):
        if line.lstrip("# ") == title and line.startswith("#"):
            level = len(line) - len(line.lstrip("#"))
            end = next((i for i in range(index + 1, len(lines))
                        if re.match(rf"^#{{1,{level}}} ", lines[i])), len(lines))
            return "\n".join(lines[index + 1:end]).strip()
    raise ValueError(f"Missing heading {title!r} in {source}")


RELEASE_VERSION = re.search(r"The current release is \[`v([^`]+)`\]", read(README))[1]


@dataclass(frozen=True)
class Page:
    slug: str
    title: str
    description: str
    source: str
    parts: tuple

    @property
    def url(self):
        return "./" if self.slug == "index" else self.slug + ".html"


def page(slug, title, description, source, *parts):
    return Page(slug, title, description, source, parts)


GROUPS = (
    ("Getting started", (
        page("index", "Overview", "Download files from the desktop, terminal, or browser.", README,
             (README, """
cdm is a download manager for Linux and Windows 11 x64. It can split HTTP(S)
downloads into segments, retry failed transfers, and resume with ETag and
Last-Modified checks.

## Get started

- [Install cdm](install.html) for your operating system.
- Follow the [quick start](quick-start.html) to add a download.
- [Verify a release download](verification.html) against its published SHA-256 checksum.

## Choose how to download

- [Desktop app](desktop.html) for transfers, queues, and download history.
- [CLI reference](cli.html) to add and manage downloads from a terminal.
- [Browser extensions](browser.html) to send downloads to cdm or pick up
  [detected media](media.html) from the extension popup.

## Manage cdm

Use [queues and speed limits](queues.html) to schedule work and cap bandwidth.
See [config.toml](configuration.html) for defaults and settings.
If a transfer stalls or a browser offer fails, start with [troubleshooting](troubleshooting.html).
""")),
        page("install", "Install", "Choose a Linux package or the Windows 11 x64 installer.", README,
             (README, "Get the files for your version from [GitHub Releases](" + REPO + "/releases). "
              "See [SHA-256 verification](verification.html) before running a downloaded installer."),
             (README, """
## Windows 11 x64

Download `cdm-<version>-windows-x86_64-setup.exe` from the release.
The installer is unsigned, so SmartScreen may show a warning.
[Check its SHA-256](verification.html#windows-powershell), run setup from
your Windows account, then open cdm from Start. A newer setup upgrades an
existing installation.

During setup, select **Add cdm to my PATH** if you plan to use the CLI.
After installation, choose **Browser setup** to load the bundled
extensions in [Chrome, Edge, or Firefox](browser.html#register-on-windows).
"""),
             (README, "## Debian and Ubuntu (APT)\n\n" + section(README, "APT setup")),
             (README, f"""
## Downloaded DEB

GitHub Releases also carries a signed amd64 DEB. From the download directory,
install the package with APT. Use the filename you downloaded.

```sh
sudo apt install ./cdm-{RELEASE_VERSION}-linux-amd64.deb
```

See [Build from source](build.html#build-local-packages) to build a DEB locally.
"""),
             (README, """
## Fedora (COPR)

```sh
sudo dnf copr enable ast4alys/cdm
sudo dnf install cdm
```
"""),
             ("packaging/README.md", "## Arch Linux (PKGBUILD)\n\n"
              + section("packaging/README.md", "Arch Linux")
              .replace("`cdm-bin`", "[`cdm-bin`](aur/cdm-bin/)")),
             (README, """
## Portable tarball and AppImage

For the portable tarball, download `install.sh` from the release and run it
from the download directory.

```sh
sh install.sh --prefix "$HOME/.local"
```

For a standalone AppImage, download it from the release, make it executable,
and run it.

## Update cdm

Follow the desktop banner or check for an update from a terminal.

```sh
cdm update check
```

Use your package manager for managed installations.
""")),
        page("quick-start", "Quick start", "Open cdm and add your first download.", README,
             (README, """
## From the desktop

Open cdm from your application launcher or run:

```sh
cdm gui
```

Add a file URL in the desktop app. The download list shows its speed and
estimated time remaining.

## From a terminal

Replace the example URL with a file URL. The optional last argument to
`cdm cli add` is the destination directory.

```sh
cdm cli add https://example.invalid/file.zip ~/Downloads
cdm cli list --limit 20
```

## Check the daemon

The CLI and desktop app can start the daemon on demand. Check its status with:

```sh
cdm daemon status
```

See the [CLI reference](cli.html) for settings and diagnostic commands.
""")),
        page("verification", "SHA-256 verification", "Compare your download with the checksum for the same release.", "docs/RELEASE_CHECKLIST.md",
             ("docs/RELEASE_CHECKLIST.md", """
Download `SHA256SUMS.txt` from the same [GitHub release](https://github.com/ast4alys/cdm/releases)
as your installer or package.

## Linux

In the download directory, check the files listed in the checksum manifest.

```sh
sha256sum -c SHA256SUMS.txt
```

If you downloaded one asset, check its result. The command also reports missing
files for the other entries. The portable `install.sh` checks the tarball before
extracting it.
"""),
             (WINDOWS, """
## Windows PowerShell

Open PowerShell in the download directory. Keep only the setup file you want
to check in that directory so the pattern matches one installer.

```powershell
$setup = (Resolve-Path .\\cdm-*-windows-x86_64-setup.exe).Path
Get-FileHash -LiteralPath $setup -Algorithm SHA256
```

Compare the hash to the line for that filename in `SHA256SUMS.txt`. The release
notes also list the setup checksum. A matching checksum does not add an
Authenticode signature to the installer. If the hash differs, download the
file again from the release.
"""))),
    ),
    ("Using cdm", (
        page("desktop", "Desktop app", "Add transfers, organize queues, and find past downloads.", README,
             (README, """
## Open cdm

```sh
cdm gui
```

On Windows, you can also launch cdm from Start. The command looks for a matching
`cdm-gui` through `CDM_GUI_BINARY`, beside the `cdm` executable, or on `PATH`.

## Work with downloads

Add one URL or several at once. The download list shows speed and estimated
time remaining. Search history for completed transfers, use categories to route
files into folders, or put transfers in [named queues](queues.html).

## Desktop settings

Choose the Light, Dark, or System theme. Notifications, tray integration,
clipboard review, and an external scanner are available. See
[config.toml](configuration.html) for the settings reference.

## Browser offers

With the [browser extension](browser.html) installed and registered, cdm opens
a desktop confirmation for supported downloads and selected media.
""")),
        page("cli", "CLI reference", "Find the commands for downloads, settings, updates, and diagnostics.", README,
             (README, """
Run `cdm cli` without a subcommand to see all download commands and flags
for your installed version.

## Downloads

Use the CLI to add, list, pause, resume, or cancel transfers. The optional
argument after an add URL is a directory.

```sh
cdm cli add https://example.invalid/file.zip ~/Downloads
cdm cli add --file urls.txt ~/Downloads
cdm cli list --limit 20
```

Use `--queue ID` to choose a queue, or `--limit BYTES_PER_SECOND` to cap one
download. See [Queues and speed limits](queues.html) for examples.

## Settings and history

```sh
cdm config get downloads.max_concurrent
cdm config set downloads.max_concurrent 6
cdm config check
cdm config export cdm-settings.json
```

Use `cdm config import FILE` to restore settings. Use
`cdm export --include-history` for the combined settings and history bundle.
See [config.toml](configuration.html) for keys and value ranges.

## Daemon and diagnostics

```sh
cdm daemon status
cdm doctor
cdm log path
cdm log tail -n 50
```

See [Daemon startup](daemon.html) for login controls and
[Troubleshooting](troubleshooting.html) for log locations.

## Updates

```sh
cdm update check
```

See [Update cdm](install.html#update-cdm) for supported package types.
""")),
        page("browser", "Browser extensions", "Install the extension, register its native host, and check the connection.", BROWSER,
             (BROWSER, document(BROWSER))),
        page("media", "Media and streams", "Download detected audio, video, HLS, DASH, and available YouTube formats.", "docs/media.md",
             ("docs/media.md", document("docs/media.md"))),
        page("queues", "Queues and speed limits", "Schedule downloads and cap bandwidth.", "docs/config.md",
             (README, """
## Queues and categories

Use named queues to group downloads and set priority, concurrency, schedules,
quotas, or completion actions. Categories route files into folders.

This queue runs up to two downloads at a time on weeknights. The overnight
window belongs to the day it starts.

```sh
cdm queue add Night --limit 2 --start 22:00 --stop 06:00 --weekdays Mon,Tue,Wed,Thu,Fri
cdm queue list
```

Use `cdm cli add --queue ID` to assign a download to a queue. Run `cdm queue`
to see other queue options.

## Concurrent downloads

`downloads.max_concurrent` sets the simultaneous download limit. It defaults
to 3 and accepts 1 through 64. Connections per download are set separately
with `downloads.max_connections_per_download`.

```sh
cdm config get downloads.max_concurrent
cdm config set downloads.max_concurrent 6
```
"""),
             ("docs/config.md", """
## Bandwidth limit

Set a limit for a single download with `cdm cli set-speed-limit`. Replace
the example ID with your download ID. A rate of 0 clears the limit.

```sh
cdm cli set-speed-limit 1 1048576
```

Set the limit in `config.toml` with a rate and unit.

```toml
[throttle]
max_speed = "5 MB/s"
```

Use `"unlimited"` or `"0"` to remove the limit. The CLI and JSON settings use
`throttle.max_speed_bytes_per_sec` in integer bytes per second.
See the [configuration reference](configuration.html#file-format) for units
and ranges.

## Completion actions

The `post_actions.allow_shutdown`, `post_actions.allow_sleep`, and
`post_actions.allow_command` settings default to false. Review these
permissions in [config.toml](configuration.html#settings).
""")),
        page("refresh", "Refresh Download Address", "Check whether a stopped download’s saved address redirects to a usable URL.", BROWSER,
             (BROWSER, "## Replace a download URL\n\n"
              + section(BROWSER, "Refresh a download URL")),
             (README, """
## From a terminal

Replace the example ID and URL with the ones for your download.

```sh
cdm refresh 1 https://example.invalid/replacement.zip
```
""")),
    )),
    ("Configuration and internals", (
        page("configuration", "config.toml", "Look up settings, defaults, and when changes take effect.", "docs/config.md",
             ("docs/logging.md", "On Linux the default config path is `~/.config/cdm/config.toml`. "
              "Use `cdm doctor` to find the path your installation uses."),
             ("docs/config.md", document("docs/config.md").replace("\n| Key |", "\n## Settings\n\n| Key |", 1))),
        page("architecture", "Architecture", "How the C daemon, Rust desktop app, and browser native host fit together.", CONTRIBUTING,
             (CONTRIBUTING, """
## C daemon

The daemon manages transfers and the queue. It keeps download history in
SQLite. The CLI and desktop app talk to the daemon through local IPC.
See the [IPC protocol](ipc.html) for framing and message types.

## Rust and GPUI client

`cdm-gui` provides the desktop and browser offer windows. Its IPC version
must match the installed `cdm`. Build the client with
`DOWNLOADMGR_BUILD_RUST_GUI=ON` or use a package that includes it.

## Browser native host

The extension uses browser native messaging to reach `cdm_native_host`.
The native host hands offers to the daemon and starts the desktop
confirmation window. See [Browser extensions](browser.html) for setup.

## Platform boundaries

Linux uses a per-user Unix socket. Windows uses a same-user named pipe.
See the [desktop platform boundaries](CONTRIBUTING.md#desktop-platform-boundaries)
for where platform-specific code lives.
""")),
        page("daemon", "Daemon startup", "Control login startup on Linux and Windows.", "docs/daemon-autostart.md",
             ("docs/daemon-autostart.md", document("docs/daemon-autostart.md"))),
        page("ipc", "IPC protocol", "Local socket framing, protocol negotiation, and message types.", "docs/ipc.md",
             ("docs/ipc.md", document("docs/ipc.md"))),
    )),
    ("Support and project", (
        page("troubleshooting", "Troubleshooting", "Check the daemon, find logs, and diagnose browser handoff.", "docs/logging.md",
             ("docs/logging.md", """
## Check the installation

```sh
cdm doctor
cdm daemon status
cdm log path
cdm log tail -n 100
```

If the desktop or browser offer window cannot open, check that a matching
`cdm-gui` is installed and run it in a graphical session as the same user.
"""),
             ("docs/logging.md", document("docs/logging.md").split("## Redact sensitive information")[0]),
             (BROWSER, "## Browser handoff\n\n" + section(BROWSER, "Troubleshooting").split("\n\nRequired permissions")[0]
              + "\n\nSee the full [browser setup guide](browser.html)."),
             ("docs/logging.md", """
## Report a problem

Check [existing issues](https://github.com/ast4alys/cdm/issues) before opening
one. Include the version, steps to reproduce the problem, and relevant log
lines. Remove credentials, query strings, and captured request headers.
Use the [private reporting process](security.html) for vulnerabilities.
""")),
        page("build", "Build from source", "Install the toolchain, build and test cdm, or produce a local package.", CONTRIBUTING,
             (CONTRIBUTING, "## Linux dependencies\n\n" + section(CONTRIBUTING, "Linux development dependencies")),
             (CONTRIBUTING, "## Build and test on Linux\n\n" + section(CONTRIBUTING, "Clone, build, and test on Linux")),
             ("packaging/README.md", "## Build local packages\n\n"
              + section("packaging/README.md", "Build Linux packages")),
             (CONTRIBUTING, "## Windows development\n\n" + section(CONTRIBUTING, "Windows development"))),
        page("changelog", "Changelog", "Read the curated release history and find the notes for each GitHub release.", "CHANGELOG.md",
             ("CHANGELOG.md",
              f"See [GitHub Releases]({REPO}/releases) for release assets and the notes for each tag.\n\n## "
              + document("CHANGELOG.md").split("## ", 1)[1])),
        page("contributing", "Contributing", "Prepare a change, run the checks, and open a pull request.", CONTRIBUTING,
             (CONTRIBUTING, "See [Build from source](build.html) for toolchains and build commands. "
              "Include the behavior you changed and the commands you used to verify it."),
             (CONTRIBUTING, "## Submit a change\n\n" + section(CONTRIBUTING, "Submit a change")),
             (CONTRIBUTING, "## Desktop client checks\n\n" + section(CONTRIBUTING, "Desktop client checks")),
             ("docs/README.md", """
## Maintainer references

- [Repository documentation index](README.md)
- [Packaging overview](../packaging/README.md)
- [Release checklist](RELEASE_CHECKLIST.md)
- [Reproducible builds and provenance](reproducible-builds.md)
- [Signing key rotation](key-rotation.md)
- [Deprecation and compatibility policy](deprecation-policy.md)
""")),
        page("security", "Security", "Check supported releases and report vulnerabilities in private.", "SECURITY.md",
             ("SECURITY.md", document("SECURITY.md"))),
    )),
)

PAGES = [(group, entry) for group, entries in GROUPS for entry in entries]
PAGE_URLS = {entry.url for _, entry in PAGES}
SOURCE_URLS = {
    "CHANGELOG.md": "changelog.html",
    "SECURITY.md": "security.html",
    BROWSER: "browser.html",
    "docs/config.md": "configuration.html",
    "docs/daemon-autostart.md": "daemon.html",
    "docs/ipc.md": "ipc.html",
    "docs/logging.md": "troubleshooting.html",
    "docs/media.md": "media.html",
}


def rewrite_link(href, source):
    link = urlsplit(href)
    if link.scheme or link.netloc or not link.path or link.path in PAGE_URLS:
        return href
    target = posixpath.normpath(posixpath.join(posixpath.dirname(source), link.path))
    fragment = f"#{link.fragment}" if link.fragment else ""
    if target in SOURCE_URLS:
        return SOURCE_URLS[target] + fragment
    if target == README and link.fragment == "install-from-source":
        return "build.html#build-and-test-on-linux"
    if target == CONTRIBUTING and link.fragment == "clone-build-and-test-on-linux":
        return "build.html#build-and-test-on-linux"
    kind = "tree" if (ROOT / target).is_dir() else "blob"
    return f"{REPO}/{kind}/main/{target}{fragment}"


class FormatDocs(markdown.treeprocessors.Treeprocessor):
    def __init__(self, md, source, headings, used):
        super().__init__(md)
        self.source = source
        self.headings = headings
        self.used = used

    def run(self, root):
        for node in list(root.iter()):
            if node.tag == "a" and "href" in node.attrib:
                node.set("href", rewrite_link(node.get("href"), self.source))
            if node.tag not in ("h2", "h3", "h4", "h5", "h6"):
                continue
            title = "".join(node.itertext())
            base = node.get("id")
            anchor = base
            suffix = 2
            while anchor in self.used:
                anchor = f"{base}-{suffix}"
                suffix += 1
            self.used.add(anchor)
            self.headings.append((node.tag, title, anchor))
            node.set("id", anchor)
            ET.SubElement(node, "a", {
                "class": "heading-anchor", "href": "#" + anchor,
                "aria-label": "Link to " + title,
            }).text = "#"
        for parent in list(root.iter()):
            for position, child in enumerate(list(parent)):
                if child.tag == "table":
                    wrapper = ET.Element("div", {
                        "class": "doc-table", "tabindex": "0", "role": "region",
                        "aria-label": "Table",
                    })
                    parent.remove(child)
                    parent.insert(position, wrapper)
                    wrapper.append(child)


class NestedFences(markdown.preprocessors.Preprocessor):
    """Render fenced examples inside lists, where Markdown's extra cannot."""

    def run(self, lines):
        pattern = re.compile(r"^( +)```([\w-]*)\n(.*?)^\1``` *$", re.MULTILINE | re.DOTALL)

        def replace(match):
            indent, language, body = match.groups()
            code = "\n".join(line.removeprefix(indent) for line in body.split("\n"))
            markup = f'<pre><code class="language-{language}">{escape(code)}</code></pre>'
            return "    " + self.md.htmlStash.store(markup)

        return pattern.sub(replace, "\n".join(lines)).split("\n")


def render_body(entry):
    headings, used, html = [], set(), []
    for source, content in entry.parts:
        md = markdown.Markdown(extensions=["extra", "toc"])
        md.preprocessors.register(NestedFences(md), "nested_fences", 24)
        md.treeprocessors.register(FormatDocs(md, source, headings, used), "format_docs", 4)
        html.append(md.convert(content.strip()))
    return "\n".join(html), headings


def nav_item(entry, current):
    selected = ' aria-current="page"' if entry == current else ""
    return f'<li><a href="{entry.url}"{selected}>{escape(entry.title)}</a></li>'


def pagination(position):
    links = []
    for offset, label in ((-1, "Previous"), (1, "Next")):
        index = position + offset
        if 0 <= index < len(PAGES):
            entry = PAGES[index][1]
            links.append(f'<a href="{entry.url}" rel="{label[:4].lower()}">'
                         f'<span>{label}</span>{escape(entry.title)}</a>')
    return "\n".join(links)


def render_page(group, entry, position, body, headings):
    sidebar = "\n".join(
        f'<section><h2>{escape(label)}</h2><ul>'
        + "".join(nav_item(item, entry) for item in items) + "</ul></section>"
        for label, items in GROUPS
    )
    toc = "\n".join(f'<li class="{level}"><a href="#{anchor}">{escape(title)}</a></li>'
                    for level, title, anchor in headings if level in ("h2", "h3"))
    return f"""<!doctype html>
<!-- Generated by site/build-docs.py. -->
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <meta name="description" content="{escape(entry.description)}">
  <title>{escape(entry.title)} | cdm Docs</title>
  <link rel="icon" href="../assets/cdm.svg" type="image/svg+xml">
  <script>try {{ const t = localStorage.getItem('cdm-theme'); if (t === 'light' || t === 'dark') document.documentElement.dataset.theme = t; }} catch {{}}</script>
  <link rel="stylesheet" href="../styles.css">
  <link rel="stylesheet" href="docs.css">
  <script src="docs.js" defer></script>
</head>
<body class="docs">
  <a class="skip" href="#main">Skip to content</a>
  <header class="site-header docs-header">
    <div class="wrap topbar">
      <a class="brand" href="../" aria-label="Core Download Manager home"><img src="../assets/cdm.svg" alt="" width="32" height="32"><strong>cdm</strong></a>
      <nav aria-label="Main navigation">
        <a href="../#downloads">Install</a>
        <a href="./" class="docs-current">Docs</a>
        <a href="{REPO}" class="docs-github">GitHub</a>
        <button type="button" id="theme" hidden aria-label="Dark theme" aria-pressed="false">Dark</button>
      </nav>
    </div>
  </header>
  <div class="wrap docs-layout">
    <aside class="docs-sidebar">
      <div class="docs-tools" hidden>
        <button type="button" class="button docs-menu" aria-expanded="false" aria-controls="docs-nav">Menu</button>
        <button type="button" class="button docs-search"><span>Search docs</span><kbd aria-hidden="true">/</kbd></button>
      </div>
      <nav id="docs-nav" aria-label="Documentation">
        {sidebar}
      </nav>
    </aside>
    <main id="main" tabindex="-1">
      <div class="doc-heading">
        <p class="doc-group">{escape(group)}</p>
        <h1>{escape(entry.title)}</h1>
        <p class="doc-description">{escape(entry.description)}</p>
      </div>
      <details class="doc-inline-toc"><summary>On this page</summary><ul>{toc}</ul></details>
      <article class="doc-prose">
{body}
      </article>
      <div class="doc-edit"><a href="{REPO}/edit/main/{entry.source}">Edit on GitHub</a></div>
      <nav class="doc-pagination" aria-label="Previous and next pages">
        {pagination(position)}
      </nav>
    </main>
    <aside class="doc-toc">
      <nav aria-label="On this page"><h2>On this page</h2><ul>{toc}</ul></nav>
    </aside>
  </div>
  <footer><div class="wrap footer-inner">
    <span>Core Download Manager</span>
    <nav aria-label="Footer"><a href="{REPO}/issues">Issues</a><a href="{REPO}/blob/main/LICENSE">MIT License</a></nav>
  </div></footer>
  <dialog class="search-dialog" aria-labelledby="search-label">
    <form method="dialog"><button class="button" aria-label="Close search">Close</button></form>
    <label id="search-label" for="search-query">Search docs</label>
    <input id="search-query" type="search" autocomplete="off" autofocus>
    <p class="search-status" role="status"></p>
    <ul class="search-results"></ul>
  </dialog>
</body>
</html>
"""


def main():
    index = []
    for position, (group, entry) in enumerate(PAGES):
        body, headings = render_body(entry)
        html = render_page(group, entry, position, body, headings)
        (SITE / "docs" / (entry.slug + ".html")).write_text(html, encoding="utf-8")
        index.append({"url": entry.url, "title": entry.title, "detail": entry.description})
        index.extend({"url": f"{entry.url}#{anchor}", "title": title, "detail": entry.title}
                     for _, title, anchor in headings)
    (SITE / "docs" / "search-index.json").write_text(
        json.dumps(index, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
