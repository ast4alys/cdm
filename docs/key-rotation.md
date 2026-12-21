# Release signing keys and rotation runbook

cdm uses separate keys for separate jobs. Rotate one at a time and keep the
old public material available until every published client and package channel
has moved.

| Purpose | Key type | Stored in | Public copy |
| --- | --- | --- | --- |
| Git release tags | GPG or SSH signing key | Maintainer workstation | Repository docs / allowed-signers file |
| Update manifest digests | Ed25519 PEM | `UPDATE_SIGNING_KEY` secret | `DOWNLOADMGR_UPDATE_PUBLIC_KEY_HEX` build option |
| Linux package signatures | GPG key | `RELEASE_GPG_PRIVATE_KEY` / `RELEASE_GPG_PASSPHRASE` | `RELEASE_GPG_PUBLIC_KEY`; `.sig` files beside release packages |
| `SHA256SUMS.txt` (optional) | cosign key | `COSIGN_PRIVATE_KEY` / `COSIGN_PASSWORD` | GitHub release signature |
| APT repository | GPG key | `APT_GPG_PRIVATE_KEY` | `gh-pages/apt/cdm-archive-keyring.gpg` |

## Git tag signing

The release workflow verifies the tag before building. A stable release must
have a tag whose signature verifies with `git verify-tag`; an RC may be
annotated and unsigned while keys are being set up. `scripts/cdm-release tag`
uses a signing key when one is configured, refuses to create a stable tag
without one, and prints the manual command otherwise.

### Initial setup

GPG:

```sh
gpg --full-generate-key
git config --global user.signingkey <FINGERPRINT>
git config --global tag.gpgSign true
```

SSH signing (Git 2.34+):

```sh
ssh-keygen -t ed25519 -C "releases@example" -f ~/.ssh/cdm-release
git config --global gpg.format ssh
git config --global user.signingkey ~/.ssh/cdm-release.pub
git config --global tag.gpgSign true
printf '%s %s\n' "$(git config user.email)" \
  "$(cat ~/.ssh/cdm-release.pub)" > ~/.ssh/allowed_signers
git config --global gpg.ssh.allowedSignersFile ~/.ssh/allowed_signers
```

The allowed-signers file is what lets `git verify-tag` (and therefore
`scripts/verify-release-tag.py`) check a local SSH signature.

Commit the public key or fingerprint in this document when it becomes the
project key. For CI verification, store the public key as the
`RELEASE_GPG_PUBLIC_KEY` secret (ASCII-armored) or the allowed-signers line as
`RELEASE_ALLOWED_SIGNERS`.

### Rotating a tag key

1. Generate the replacement key on the maintainer workstation and sign a test
   tag in a scratch repository. Verify it with the same command CI uses:
   `python3 scripts/verify-release-tag.py <tag> --require-signed`.
2. Add the new public key to this repository and to CI secrets. Keep the old
   public key available for verifying historical tags.
3. Update `user.signingkey` and `gpg.format` on every maintainer machine.
4. Publish a normal signed release with the new key. Do not rewrite or force-push
   an already published tag; if a tag must be replaced, publish a new version.
5. After at least one release, remove the old private key from maintainer
   machines. Revoke it publicly if it was exposed.

### Compromised tag key

Revoke the key, publish an advisory, and treat every tag signed after the
compromise as untrusted until re-verified. Never reuse the compromised key.
Create a new tag only for a new version; existing tags stay immutable.

## Linux package signing (GPG)

The release `publish` job imports `RELEASE_GPG_PRIVATE_KEY` and writes a
detached binary OpenPGP signature (`<package>.sig`) beside every Linux package:
DEB, RPM, Arch `.pkg.tar.zst`, portable tarball, and AppImage. `pacman -U`
consumes the Arch signature directly after importing the release public key;
other packages can be checked with `gpg --verify <package>.sig <package>`.

Store the ASCII-armored secret key as `RELEASE_GPG_PRIVATE_KEY` and, if it is
encrypted, its passphrase as `RELEASE_GPG_PASSPHRASE`:

```sh
gpg --armor --export-secret-keys <FINGERPRINT> \
  | gh secret set RELEASE_GPG_PRIVATE_KEY -R opu-hossain/cdm
gh secret set RELEASE_GPG_PASSPHRASE -R opu-hossain/cdm --body '<passphrase>'
```

The public key in `RELEASE_GPG_PUBLIC_KEY` can be the same key used for tag
verification. Rotate it like the APT key: publish the new public key, sign one
release with the new private key, and archive the old key until that release is
superseded.

## Update manifest signing (Ed25519)

`scripts/sign-update-manifest.py` signs the SHA-256 of each asset with a PEM
Ed25519 key. It also writes a detached `.json.sig` signature for the feed.
The Windows update check verifies that signature over the SHA-256 of
`cdm-update-manifest-v1\n` followed by the exact JSON bytes. Asset and feed
verification use the public key compiled in through
`-DDOWNLOADMGR_UPDATE_PUBLIC_KEY_HEX` (64 hex characters).

### Initial setup

```sh
openssl genpkey -algorithm ED25519 -out update-signing-key.pem
openssl pkey -in update-signing-key.pem -pubout -outform DER \
  | tail -c 32 | xxd -p -c 64
```

Store the PEM in the `UPDATE_SIGNING_KEY` secret and, if encrypted, its
passphrase in `UPDATE_SIGNING_KEY_PASSPHRASE`. The release workflow derives the
public key from that PEM and embeds it in its binaries. It signs the manifests
for the new release. Any manifest carried forward from the other channel keeps
its versioned asset URLs and its detached signature, when present.

Clients shipped before the verification key was embedded need a manual upgrade
to accept the first signed update.

### Rotating the manifest key

1. Generate the new key pair and record the new hex public key.
2. Release one version that still verifies with the old key and also publishes
   the new public key in the changelog/release notes. Clients only trust the key
   compiled into them, so plan for at least one release where the old key is
   still accepted.
3. Set `UPDATE_SIGNING_KEY` to the new key only after clients that trust it are
   common enough. A safer path is to ship a release built with both keys if the
   verifier supports a key list; otherwise treat this as a breaking change and
   document the manual upgrade.
4. Archive the old private key offline until the overlap ends, then destroy it.

An unsigned asset is accepted only when the manifest omits `signature`; a
manifest with a signature that fails verification is rejected. Do not disable
signature checking for a stable release to work around a lost key.

## cosign (optional checksums)

If `COSIGN_PRIVATE_KEY` and `COSIGN_PASSWORD` are configured, the release job
signs `SHA256SUMS.txt`. Rotate by adding the new public key to the release docs,
publishing one release with the new key, and then removing the old secret.

## APT repository key

The `publish-apt` job imports `APT_GPG_PRIVATE_KEY`. To rotate:

1. Generate the new key and export the public key.
2. Re-sign the repository metadata with the new key.
3. Publish the new keyring at `gh-pages/apt/cdm-archive-keyring.gpg` and keep
   the old keyring available for one suite.
4. Update the documented install command and announce the change.

## Emergency checklist

- [ ] Revoke the compromised key and publish an advisory.
- [ ] Rotate the affected CI secret; audit workflow runs and release assets.
- [ ] Rebuild or re-sign any release that used the compromised key.
- [ ] Publish a replacement version; do not mutate existing release tags.
- [ ] Record the incident in the private advisory or post-mortem. See the [security policy](../SECURITY.md#disclosure).
