#!/usr/bin/env bash
# Package the runtime staged by linuxdeploy for the release AppImage.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
appdir="${1:?AppDir is required}"
out_dir="${2:?output directory is required}"
version="$(python3 -B "$root/scripts/version.py" get product)"
package_version="$(python3 -B "$root/scripts/version.py" get package)"
architecture="$(dpkg --print-architecture)"
stage="$(mktemp -d)"
trap 'rm -rf -- "$stage"' EXIT
chmod 0755 "$stage"

mkdir -p "$stage"/{DEBIAN,usr/bin,usr/lib/cdm} "$out_dir"
cp -a "$appdir"/usr/{bin,lib} "$stage/usr/lib/cdm/"
cp -a "$appdir/usr/share" "$stage/usr/"
cp -a "$appdir/etc" "$stage/"
ln -s ../../share "$stage/usr/lib/cdm/share"
for binary in cdm cdm-gui cdm_native_host; do
    test -x "$stage/usr/lib/cdm/bin/$binary"
    ln -s "../lib/cdm/bin/$binary" "$stage/usr/bin/$binary"
done
printf 'deb\n' > "$stage/usr/share/cdm/install-source"
cp "$root/packaging/deb/conffiles" "$stage/DEBIAN/"

cat > "$stage/DEBIAN/control" <<CONTROL
Package: cdm
Version: $package_version
Architecture: $architecture
Maintainer: Core Download Manager maintainers
Section: net
Priority: optional
Depends: libc6 (>= 2.39), libgcc-s1, libstdc++6, zlib1g, libbz2-1.0, libexpat1, libfontconfig1, libfreetype6, libpng16-16t64, libgpg-error0, libcom-err2, libxcb1, libxau6, libxdmcp6, ca-certificates
Recommends: libegl1, libgl1-mesa-dri, libvulkan1, libglib2.0-bin
Homepage: https://github.com/ast4alys/cdm
Description: Core Download Manager with optional browser integration
 Segmented download manager with a desktop client, CLI and resident daemon.
CONTROL

deb="$out_dir/cdm-$version-linux-$architecture.deb"
dpkg-deb --root-owner-group --build "$stage" "$deb" >&2
printf '%s\n' "$deb"
