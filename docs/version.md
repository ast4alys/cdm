# Versioning and updates

[`.release.toml`](../.release.toml) defines the product version.
[`scripts/version.py`](../scripts/version.py) reads it and produces the
encodings for C, Rust, browser manifests, and distribution packages. Run
`./scripts/cdm-release bump patch` to start a patch release candidate and
`python3 scripts/version.py check` to check the synchronized references.
The bump snapshots the curated entries in [CHANGELOG.md](../CHANGELOG.md).
GitHub release notes are generated from the commits since the previous tag.

## Update ownership

| Installation | Upgrade path |
| --- | --- |
| Distribution package | Use the package manager. |
| Self-managed portable bundle or AppImage | Run `cdm update check`, `cdm update download`, then `cdm update apply`. Use `cdm update rollback` to restore the retained version. |
| Source checkout | Update the checkout and rebuild. |

`cdm update status` reports the detected installation source and feed status.
The daemon owns periodic checks and publishes results over [IPC](ipc.md#update-messages-v19).
The desktop client displays the daemon's results. See the `update.*` entries
in the [configuration reference](config.md) for channels and check intervals.

## Release feed

[`scripts/gen-update-manifest.py`](../scripts/gen-update-manifest.py) produces
the feeds using the [manifest schema](../packaging/update-manifest.schema.json).
The core in [`src/update/`](../src/update/) checks compatibility, pinning,
staged rollout, and the release-wide kill switch. Self-managed downloads
verify the asset's size and SHA-256 and verify its Ed25519 signature when
present. Portable bundles activate by swapping the `current` symlink.
AppImage updates retain the previous image for rollback.

See the [release checklist](RELEASE_CHECKLIST.md) for publishing gates and
[key rotation](key-rotation.md) for signing procedures. Linux is the supported
runtime. The [platform port plan](platform-port.md) records the remaining
Windows and macOS gates.
