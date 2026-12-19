#!/usr/bin/env bash
# Install Fedora and RHEL build dependencies. The caller must provide root access.
set -euo pipefail
dnf install -y \
    cmake gcc gcc-c++ make git pkgconf-pkg-config \
    libnotify-devel glib2-devel \
    libcurl-devel sqlite-devel openssl-devel libxml2-devel \
    libavformat-free-devel libavcodec-free-devel libavutil-free-devel \
    libxkbcommon-devel libxkbcommon-x11-devel libxcb-devel libXau-devel \
    libXdmcp-devel wayland-devel fontconfig-devel freetype-devel \
    cargo rust \
    rpm-build python3 which sed findutils file
