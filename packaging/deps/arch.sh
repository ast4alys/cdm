#!/usr/bin/env bash
# Install Arch build dependencies.
set -euo pipefail

pacman_args=(--needed)
if [[ "${PACMAN_NOCONFIRM:-0}" == "1" ]]; then
    pacman_args+=(--noconfirm)
fi

sudo pacman -S "${pacman_args[@]}" base-devel pacman-contrib rsync file \
    cmake pkgconf git python rust \
    libnotify mesa curl sqlite openssl libxml2 ffmpeg glib2 \
    libxkbcommon libxkbcommon-x11 libxcb libxau libxdmcp wayland \
    fontconfig freetype2
