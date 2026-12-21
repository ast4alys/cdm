#!/usr/bin/env bash
# Sign the uploaded Linux artifacts and the final release checksum list.
set -euo pipefail

mode="${1:?expected packages or checksums}"
cd dist
export GNUPGHOME="$(mktemp -d "${RUNNER_TEMP:-/tmp}/cdm-gpg.XXXXXXXX")"
trap 'rm -rf -- "$GNUPGHOME"' EXIT
printf '%s\n' "$RELEASE_GPG_PRIVATE_KEY" | gpg --batch --import
gpg_args=(--batch --yes)
if [[ -n "${RELEASE_GPG_PASSPHRASE:-}" ]]; then
    pass_file="$GNUPGHOME/passphrase"
    (umask 077 && printf '%s' "$RELEASE_GPG_PASSPHRASE" > "$pass_file")
    gpg_args+=(--pinentry-mode loopback --passphrase-file "$pass_file")
fi
if [[ -n "${RELEASE_GPG_PUBLIC_KEY:-}" ]]; then
    printf '%s\n' "$RELEASE_GPG_PUBLIC_KEY" | gpg --batch --import
fi
fingerprint="$(gpg --list-secret-keys --with-colons | awk -F: '$1 == "fpr" && !seen++ { print $10 }')"
test -n "$fingerprint"
gpg_args+=(--local-user "$fingerprint")

case "$mode" in
    packages)
        gpg --batch --armor --export "$fingerprint" > cdm-release-signing-key.asc
        test -s cdm-release-signing-key.asc
        shopt -s nullglob
        for suffix in deb tar.gz AppImage; do
            assets=(cdm-*."$suffix")
            if [[ "${#assets[@]}" -ne 1 ]]; then
                echo "Expected one Linux release asset ending in .$suffix." >&2
                exit 1
            fi
            asset="${assets[0]}"
            gpg "${gpg_args[@]}" --detach-sign --no-armor --output "$asset.sig" "$asset"
            gpg --batch --verify "$asset.sig" "$asset"
        done
        ;;
    checksums)
        gpg "${gpg_args[@]}" --armor --detach-sign --output SHA256SUMS.txt.asc SHA256SUMS.txt
        gpg --batch --verify SHA256SUMS.txt.asc SHA256SUMS.txt
        ;;
    *)
        echo "Unknown signing mode: $mode" >&2
        exit 2
        ;;
esac
