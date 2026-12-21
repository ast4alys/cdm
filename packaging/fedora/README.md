# Fedora COPR

Enable the project's COPR repository and install on Fedora:

```sh
sudo dnf copr enable ast4alys/cdm && sudo dnf install cdm
```

COPR Auto-rebuild uses the GitHub webhook to build the tagged source from
`packaging/fedora/cdm.spec`. GitHub Actions validates the spec. Configure the
webhook for release tags using the [release checklist](../../docs/RELEASE_CHECKLIST.md#distribution-channels).

You can also submit the release spec URL in the COPR web UI or submit a local
source RPM produced by `packaging/fedora/build-srpm.sh`. Check the build and
enabled chroots in COPR before verifying installation and upgrades on Fedora.
