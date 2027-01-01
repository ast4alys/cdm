# CDM landing page

The site is served from GitHub Pages at <https://ast4alys.github.io/cdm/>. It uses static HTML, CSS, and JavaScript. The staging script copies the desktop app's logo and fonts into the output directory so GitHub Pages serves them locally.

## Preview locally

Run from the repository root.

```sh
output=$(mktemp -d)
sh site/stage.sh "$output"
python3 -m http.server 8000 --bind 127.0.0.1 --directory "$output"
```

Open <http://127.0.0.1:8000/>. The browser reads public release metadata directly from GitHub. Direct-download links go to GitHub release assets. The Downloads section also links to APT setup, Fedora COPR setup, and the local Arch build instructions. CDM recommends AppImage on generic x86-64 Linux because browsers rarely expose the distribution. Visitors can choose any published format in the Downloads section. If the live lookup fails, the deployed site uses a release snapshot saved by the workflow. The GitHub Releases links also work without JavaScript or a snapshot.

Both hero buttons resolve to direct downloads when available: Linux visitors
get their detected package format and Windows 11 x64 visitors get the unsigned
`.exe` setup, with the detected platform promoted to the primary button. The
Windows row sits below the Linux packages and mirrors their direct download
behavior. Windows and Linux links can resolve to different releases while one
platform's build is pending. The Windows note explains the SmartScreen prompt
and points to the release checksums.

## Publish on GitHub Pages

Maintainer-only deployment procedure.

Select **GitHub Actions** under **Settings → Pages → Build and deployment → Source**. The workflow deploys site changes pushed to `main` and refreshes the release snapshot after successful Release workflows. It can also run manually from **Actions → Deploy CDM landing page**. [GitHub Pages publishing documentation](https://docs.github.com/en/pages/getting-started-with-github-pages/configuring-a-publishing-source-for-your-github-pages)

Every Pages deployment copies the published `apt/` tree from the `gh-pages` branch alongside the current site files. The release workflows update that tree.

## Update the documentation

The pages under `site/docs/` use the same fonts and theme as the landing page.
They are served as static HTML, with JavaScript for search, the mobile menu,
and clipboard buttons.

Edit technical details in the repository Markdown. Page titles, short guides,
and sidebar order live in `site/build-docs.py`. With Python-Markdown 3 installed,
run the following command from the repository root and include the regenerated
HTML and search index in your change.

```sh
python3 site/build-docs.py
```

The staging script copies the generated files. It has no Markdown dependency.
