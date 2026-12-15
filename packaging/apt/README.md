# Signed APT repository

`publish-apt-repo.sh` turns one or more published `.deb` assets into a static,
signed APT repository. It needs `dpkg-deb`, `apt-ftparchive` (apt-utils), `gpg`,
and `gzip`. The release workflow publishes the result on the `gh-pages` branch
when the `APT_GPG_PRIVATE_KEY` secret is configured. The Pages workflow stages
that signed repository alongside the landing page. Users can install and
upgrade with `apt`:

```sh
curl -fsSL https://opu-hossain.github.io/cdm/apt/cdm-archive-keyring.gpg \
  | sudo tee /usr/share/keyrings/cdm-archive-keyring.gpg >/dev/null
echo 'deb [signed-by=/usr/share/keyrings/cdm-archive-keyring.gpg] https://opu-hossain.github.io/cdm/apt stable main' \
  | sudo tee /etc/apt/sources.list.d/cdm.list
sudo apt update
sudo apt install cdm
```

## Maintainer key

Generate the signing key once and keep it offline:

```sh
gpg --quick-generate-key "cdm archive <releases@example.invalid>" \
  ed25519 sign 5y
gpg --export <fingerprint> > packaging/apt/cdm-archive-keyring.gpg
```

Add the armored private key to the repository secrets as
`APT_GPG_PRIVATE_KEY` and the passphrase as `APT_GPG_PASSPHRASE` (the latter may
be empty for an unprotected key). The public key must be committed or published
at `<repo>/apt/cdm-archive-keyring.gpg`.

## Local rebuild

```sh
packaging/apt/publish-apt-repo.sh \
  --repo-dir public/apt \
  --suite stable \
  --key <fingerprint> \
  dist/cdm-0.3.1-linux-amd64.deb
```

The script rewrites `dists/<suite>/Release`, `Release.gpg`, and `InRelease`, so
the repository can be served directly from GitHub Pages or any static host.
