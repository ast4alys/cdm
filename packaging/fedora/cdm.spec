Name:           cdm
Version:        0.6.2
Release:        0.1.rc1%{?dist}
Summary:        Core Download Manager with optional browser integration

License:        MIT
URL:            https://github.com/ast4alys/cdm
# COPR's rpkg preprocessor creates Source0 from the checked-out commit.
# {{{ git_repo_archive dir_name=cdm-0.6.2-rc1 source_name=cdm-0.6.2-rc1.tar.gz }}}
Source0:        %{url}/archive/refs/tags/v0.6.2-rc1.tar.gz#/cdm-0.6.2-rc1.tar.gz

BuildRequires:  cmake
BuildRequires:  gcc
BuildRequires:  gcc-c++
BuildRequires:  make
BuildRequires:  pkgconf-pkg-config
BuildRequires:  python3
BuildRequires:  rust
BuildRequires:  cargo
BuildRequires:  libnotify-devel
BuildRequires:  glib2-devel
BuildRequires:  libcurl-devel
BuildRequires:  sqlite-devel
BuildRequires:  openssl-devel
BuildRequires:  libxml2-devel
BuildRequires:  libavformat-free-devel
BuildRequires:  libavcodec-free-devel
BuildRequires:  libavutil-free-devel
BuildRequires:  libxkbcommon-devel
BuildRequires:  libxkbcommon-x11-devel
BuildRequires:  libxcb-devel
BuildRequires:  libXau-devel
BuildRequires:  libXdmcp-devel
BuildRequires:  wayland-devel
BuildRequires:  fontconfig-devel
BuildRequires:  freetype-devel

Requires:       libnotify
Requires:       glib2
Requires:       libcurl
Requires:       sqlite-libs
Requires:       openssl-libs
Requires:       libxml2
Requires:       libxkbcommon
Requires:       libxkbcommon-x11
Requires:       libxcb
Requires:       libXau
Requires:       libXdmcp
Requires:       libwayland-client
Requires:       fontconfig
Requires:       freetype

%description
Core Download Manager (cdm) is a segmented download manager with a Rust/GPUI
desktop client, a CLI, a resident daemon, and optional Chromium/Firefox browser
integration.

%prep
%autosetup -n cdm-0.6.2-rc1

%build
%cmake \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DDOWNLOADMGR_REPRODUCIBLE_BUILD=ON \
  -DDOWNLOADMGR_BUILD_RUST_GUI=ON
%cmake_build

%install
%cmake_install

%post
mkdir -p %{_datadir}/cdm
printf 'rpm\n' > %{_datadir}/cdm/install-source
chmod 0644 %{_datadir}/cdm/install-source

%files
%{_bindir}/cdm
%{_bindir}/cdm-gui
%{_bindir}/cdm_native_host
%{_datadir}/cdm
%{_datadir}/applications/cdm.desktop
%{_datadir}/icons/hicolor/scalable/apps/cdm.svg
%{_datadir}/doc/cdm
%config(noreplace) %{_sysconfdir}/xdg/autostart/cdm-daemon.desktop

%changelog
* Fri Dec 04 2026 Opu Hossain <sheikhopuhossain@proton.me> - 0.3.1-0.1.rc1
- Initial COPR packaging for the 0.3.1-rc1 release.
