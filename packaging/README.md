# Packaging and distribution

Maintainer guide for building and publishing CDM packages. For released binaries and setup, see the [installation guide](../README.md#install).

| Target | Distribution |
| --- | --- |
| Debian and Ubuntu | [Signed APT repository on GitHub Pages](#debian-and-ubuntu). Release DEB staging lives in [`deb/`](deb/). |
| Fedora | [Fedora COPR](fedora/README.md) builds RPMs from `packaging/fedora/cdm.spec`. |
| Arch Linux | [Local build from the tagged source](#arch-linux). |
| Other Linux distributions | [GitHub Releases](https://github.com/ast4alys/cdm/releases) carries the [AppImage](appimage/) and [portable tarball](tarball/). [Build from source](../CONTRIBUTING.md#clone-build-and-test-on-linux) for other architectures or library requirements. |
| Windows | [Windows packaging and qualification](windows/README.md). |

See the [release checklist](../docs/RELEASE_CHECKLIST.md) for publishing and
the [Linux package procedures](#build-linux-packages) for local builds.

## Debian and Ubuntu

Publish and rebuild the signed repository using the [APT maintainer guide](apt/README.md).

## Arch Linux

Install `base-devel` and `git`, then run the build as a regular user.

```sh
git clone https://github.com/ast4alys/cdm.git
cd cdm/packaging/arch
makepkg -si
```

Automated `cdm-bin` publishing is paused until AUR registration reopens.

## Build Linux packages

Configure with `-DCMAKE_INSTALL_PREFIX=/usr` before making distro packages. `CMakeLists.txt` defines the DEB and RPM generators; the Arch PKGBUILD uses `makepkg`. Add `-DDOWNLOADMGR_BUILD_RUST_GUI=ON` (and install a current Rust toolchain) so the DEB/RPM/Arch packages include the desktop client. Package output names follow `.release.toml`. Build DEB/RPM packages on the target distro so their automatic library dependencies match that distro; see the [release checklist](../docs/RELEASE_CHECKLIST.md).

```sh
cmake -S . -B build -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_TESTING=OFF -DDOWNLOADMGR_BUILD_RUST_GUI=ON
cmake --build build
cpack --config build/CPackConfig.cmake -G DEB
cpack --config build/CPackConfig.cmake -G RPM
```

Build the Arch package from the local checkout with `./scripts/cdm-release arch` on an Arch system with the tools in `packaging/deps/arch.sh`. The public source PKGBUILD fetches a tagged source archive and requires that tag to exist; `packaging/aur/cdm-bin` repackages the published AppImage. Do not publish a source PKGBUILD with `sha256sums=('SKIP')` without generating and reviewing a checksum. `./scripts/cdm-release bundle` and `./scripts/cdm-release appimage` build the portable tarball and AppImage into `dist/`; the AppImage needs `linuxdeploy` on `PATH` or `CDM_APPIMAGE_DOWNLOAD_TOOLS=1`.
