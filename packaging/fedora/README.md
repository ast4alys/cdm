# Fedora / COPR

`cdm.spec` builds cdm, `cdm-gui`, and the browser native host from the tagged
source tarball. `build-srpm.sh` produces the source RPM that COPR consumes.

## One-time COPR setup

```sh
sudo dnf install copr-cli rpm-build
copr-cli create cdm --chroot fedora-45-x86_64 --chroot fedora-45-aarch64
```

Add an API token to `~/.config/copr` (see `man copr-cli`).
For an existing project, enable the Fedora 45 chroots in COPR project settings.

## Build a release

```sh
srpm="$(./packaging/fedora/build-srpm.sh)"
copr-cli build cdm "$srpm"
```

COPR can also build directly from the repository:

```sh
copr-cli buildscm cdm \
  --clone-url https://github.com/ast4alys/cdm.git \
  --commit v0.3.1-rc1 \
  --spec packaging/fedora/cdm.spec
```

The release workflow can submit the build automatically when the
`COPR_API_TOKEN` and `COPR_LOGIN` secrets and the `CDM_COPR_PROJECT` repository
variable are set.

The spec installs `/usr/share/cdm/install-source` with the value `rpm`, so the
daemon reports package-manager ownership and refuses in-app replacement.
