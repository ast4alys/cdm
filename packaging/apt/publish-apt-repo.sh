#!/usr/bin/env bash
# Build or update a signed static APT repository from cdm .deb files.
#
# The repository is plain files, so it can be published on GitHub Pages or any
# static host:
#
#   dists/<suite>/main/binary-<arch>/Packages{,.gz}
#   dists/<suite>/Release, Release.gpg, InRelease
#   pool/main/c/cdm/cdm-<version>-linux-<arch>.deb
#
# Usage:
#   APT_GPG_KEY=... packaging/apt/publish-apt-repo.sh \
#       --deb dist/cdm-0.3.1-rc1-linux-amd64.deb \
#       --repo-dir public/apt --suite stable
set -euo pipefail

SUITE="${APT_SUITE:-stable}"
COMPONENT="${APT_COMPONENT:-main}"
ORIGIN="${APT_ORIGIN:-cdm}"
LABEL="${APT_LABEL:-cdm}"
DESCRIPTION="${APT_DESCRIPTION:-Core Download Manager packages}"
KEY="${APT_GPG_KEY:-}"
PASSPHRASE="${APT_GPG_PASSPHRASE:-}"
DEBS=()
REPO_DIR=""

usage() {
    cat <<EOF
Usage: publish-apt-repo.sh --repo-dir DIR [--suite SUITE] DEB [DEB...]

Options:
  --repo-dir DIR    Repository root to create/update (required)
  --suite NAME      Distribution suite (default: ${SUITE})
  --component NAME  Component name (default: ${COMPONENT})
  --key KEYID       GPG key id/fingerprint (default: \$APT_GPG_KEY)
  --passphrase P    GPG passphrase (default: \$APT_GPG_PASSPHRASE)
  -h, --help        Show this help

A key is required: the repository publishes InRelease and Release.gpg.
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --repo-dir) REPO_DIR="${2:?--repo-dir needs a value}"; shift 2 ;;
        --suite) SUITE="${2:?--suite needs a value}"; shift 2 ;;
        --component) COMPONENT="${2:?--component needs a value}"; shift 2 ;;
        --key) KEY="${2:?--key needs a value}"; shift 2 ;;
        --passphrase) PASSPHRASE="${2:?--passphrase needs a value}"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        -*)
            echo "publish-apt-repo.sh: unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
        *) DEBS+=("$1"); shift ;;
    esac
done

if [[ -z "$REPO_DIR" || "${#DEBS[@]}" -eq 0 ]]; then
    usage >&2
    exit 2
fi
for tool in dpkg-deb apt-ftparchive gpg gzip; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "publish-apt-repo.sh: missing required tool: $tool" >&2
        exit 1
    }
done
if [[ -z "$KEY" ]]; then
    echo "publish-apt-repo.sh: APT_GPG_KEY or --key is required" >&2
    exit 1
fi

mkdir -p "$REPO_DIR/pool/$COMPONENT/c/cdm"
architectures=()

for deb in "${DEBS[@]}"; do
    [[ -f "$deb" ]] || {
        echo "publish-apt-repo.sh: not a file: $deb" >&2
        exit 1
    }
    arch="$(dpkg-deb -f "$deb" Architecture)"
    package="$(dpkg-deb -f "$deb" Package)"
    if [[ "$package" != "cdm" ]]; then
        echo "publish-apt-repo.sh: unexpected package: $package" >&2
        exit 1
    fi
    cp -f "$deb" "$REPO_DIR/pool/$COMPONENT/c/cdm/"
    architectures+=("$arch")
done

mapfile -t architectures < <(
    {
        printf '%s\n' "${architectures[@]}"
        find "$REPO_DIR/dists/$SUITE/$COMPONENT" -maxdepth 1 -type d \
            -name 'binary-*' -printf '%f\n' 2>/dev/null | sed 's/^binary-//'
    } | sort -u
)

for arch in "${architectures[@]}"; do
    binary_dir="$REPO_DIR/dists/$SUITE/$COMPONENT/binary-$arch"
    mkdir -p "$binary_dir"
    (cd "$REPO_DIR" && apt-ftparchive packages "pool/$COMPONENT") \
        | awk -v want="$arch" '
            BEGIN { RS = ""; ORS = "\n\n" }
            {
                count = split($0, lines, "\n")
                for (i = 1; i <= count; i++) {
                    if (lines[i] == "Architecture: " want) {
                        print
                        break
                    }
                }
            }
        ' > "$binary_dir/Packages"
    gzip -9c "$binary_dir/Packages" > "$binary_dir/Packages.gz"
done

gpg_args=(--batch --yes --local-user "$KEY")
if [[ -n "$PASSPHRASE" ]]; then
    gpg_args+=(--pinentry-mode loopback --passphrase "$PASSPHRASE")
fi

release_dir="$REPO_DIR/dists/$SUITE"
release_tmp="$REPO_DIR/dists/.Release.$SUITE.$$"
rm -f "$release_dir/Release" "$release_dir/Release.gpg" "$release_dir/InRelease"
apt-ftparchive \
    -o "APT::FTPArchive::Release::Origin=$ORIGIN" \
    -o "APT::FTPArchive::Release::Label=$LABEL" \
    -o "APT::FTPArchive::Release::Suite=$SUITE" \
    -o "APT::FTPArchive::Release::Codename=$SUITE" \
    -o "APT::FTPArchive::Release::Components=$COMPONENT" \
    -o "APT::FTPArchive::Release::Architectures=${architectures[*]}" \
    -o "APT::FTPArchive::Release::Description=$DESCRIPTION" \
    release "$release_dir" > "$release_tmp"
mv "$release_tmp" "$release_dir/Release"

gpg "${gpg_args[@]}" --armor --detach-sign \
    -o "$release_dir/Release.gpg" "$release_dir/Release"
gpg "${gpg_args[@]}" --clearsign \
    -o "$release_dir/InRelease" "$release_dir/Release"
gpg --verify "$release_dir/InRelease" >/dev/null

echo "APT repository updated: $release_dir"
printf 'Add this line to /etc/apt/sources.list.d/cdm.list:\n'
printf '  deb [signed-by=/usr/share/keyrings/cdm-archive-keyring.gpg] <base-url> %s %s\n' \
    "$SUITE" "$COMPONENT"
