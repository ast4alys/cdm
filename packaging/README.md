# Packaging and distribution

| Target | Distribution |
| --- | --- |
| Debian and Ubuntu | [Signed APT repository on GitHub Pages](#debian-and-ubuntu). Release DEB staging lives in [`deb/`](deb/). |
| Fedora | [Fedora COPR](fedora/README.md) builds RPMs from `packaging/fedora/cdm.spec`. |
| Arch Linux | [Local build from the tagged source](#arch-linux). |
| Other Linux distributions | [GitHub Releases](https://github.com/ast4alys/cdm/releases) carries the [AppImage](appimage/) and [portable tarball](tarball/). [Build from source](../README.md#install-from-source) for other architectures or library requirements. |
| Windows | [Windows packaging and qualification](windows/README.md). |

See the [release checklist](../docs/RELEASE_CHECKLIST.md) for publishing and
[CONTRIBUTING.md](../CONTRIBUTING.md#build-linux-packages) for local package builds.

## Debian and Ubuntu

```sh
curl -fsSL https://ast4alys.github.io/cdm/apt/cdm-archive-keyring.gpg \
  | sudo tee /usr/share/keyrings/cdm-archive-keyring.gpg >/dev/null
echo 'deb [signed-by=/usr/share/keyrings/cdm-archive-keyring.gpg] https://ast4alys.github.io/cdm/apt stable main' \
  | sudo tee /etc/apt/sources.list.d/cdm.list
sudo apt update && sudo apt install cdm
```

Use `rc` in place of `stable` for release candidates.
[APT maintainer guide](apt/README.md)

## Arch Linux

Install `base-devel` and `git`, then run the build as a regular user.

```sh
git clone https://github.com/ast4alys/cdm.git
cd cdm/packaging/arch
makepkg -si
```

Automated `cdm-bin` publishing is paused until AUR registration reopens.
