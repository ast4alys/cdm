# Fedora COPR

Maintainer-only guide for building and publishing Fedora packages. For
installation, see the [project README](../../README.md#install).

COPR Auto-rebuild uses the GitHub webhook to build the tagged source from
`packaging/fedora/cdm.spec`. For the SCM package, set the subdirectory to
`packaging/fedora`, the spec file to `cdm.spec`, and the SRPM build method to
`rpkg`. The rpkg preprocessor generates the source archive from the commit
selected by the webhook. GitHub Actions validates the spec. Configure the webhook
for release tags using the
[release checklist](../../docs/RELEASE_CHECKLIST.md#distribution-channels).

You can also submit the release spec URL in the COPR web UI or submit a local
source RPM produced by `packaging/fedora/build-srpm.sh`. Check the build and
enabled chroots in COPR before verifying installation and upgrades on Fedora.
