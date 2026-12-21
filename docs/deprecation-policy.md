# Deprecation and compatibility policy

## Product support window

cdm supports the current minor line and the one immediately before it. For a
`0.x` product the minor number is the compatibility boundary, so the same
two-minor-line rule applies to `0.MINOR` releases. In practice the project
supports two minor lines at any time.

| Running version | Supported line | Update feed reports |
| --- | --- | --- |
| `0.4.x` | `0.4` and `0.3` | `min_supported = 0.3.0` |
| `0.3.x` | `0.3` and `0.2` | `min_supported = 0.2.0` |
| `0.1.x` | `0.1` and `0.0` | `min_supported = 0.0.0` |
| `1.4.x` | `1.4` and `1.3` | `min_supported = 1.3.0` |
| `2.0.x` | `2.0` | `min_supported = 2.0.0` |

A new major starts a fresh support window, so the `.0` line has no earlier
minor in the same major and `min_supported` stays at `MAJOR.0.0`.

`scripts/version.py get min_supported` computes the value from `.release.toml`;
`scripts/gen-update-manifest.py` writes it into every feed by default. The
release workflow must not override it with the release's own version, or every
older client would become unsupported the moment a release ships.

The current line receives features and security fixes. The previous line
receives security and critical correctness fixes only. Older lines receive no
fixes; their manifests keep working, but the client is told that the build is
too old and should be installed manually or through its package manager.

## Deprecating a feature

1. Mark the feature as deprecated in `CHANGELOG.md` and the relevant manual
   page, and emit a runtime warning where the user can act on it.
2. Keep the old behavior for at least one minor release after the warning.
3. Remove it only in a minor release, with a migration note. A patch release
   never removes a documented flag, config key, IPC message, or file layout.

## Interface compatibility

| Interface | Compatibility rule | Change procedure |
| --- | --- | --- |
| IPC | A daemon accepts older clients for at least the two supported minor lines. New fields use a new message type or a versioned JSON payload; existing wire structs are never appended to. | Bump `IPC_PROTOCOL_VERSION`, update `docs/ipc.md`, and add old/new client tests. |
| Database | Migrations move forward only. A new binary may upgrade an old DB; an old binary must fail clearly rather than corrupt a newer DB. | Bump `PRAGMA user_version`, add a migration, and test an N-1 database fixture. |
| Config | New keys are additive and default to safe values. A missing key uses the default; unknown keys are preserved where the format allows. | Bump `config_version` only when the on-disk shape changes, and regenerate schema/docs/fixtures. |
| Update manifest | `schema: 1` fields are additive only. A future schema is rejected by old clients rather than guessed at. | Add optional fields with documented defaults; bump the schema for a semantic break. |
| CLI | Flags may be added at any time. Removal follows the feature-deprecation rule. | Document the replacement and keep the old spelling for one minor line. |

## Update feed behavior

- `min_supported` is published in every manifest and is the oldest client the
  feed will offer an update to. A client below it reports the unsupported
  decision and prints the manual/package-manager path.
- `rollout` (0–100) stages a release deterministically per installation salt.
  `kill_switch` pauses the whole release immediately without deleting assets.
- `pinned_version` in config remains an explicit user override. A pinned user
  still sees that a newer release exists but is not offered it automatically.
- Removing a release from the feed is not a rollback mechanism. Publish a new
  patch, set the kill switch or `min_supported`, and keep old assets available.

## End of life

When a line leaves support, announce it in the changelog and release notes at
least one release ahead. The update manifest keeps serving the last build of
that line; `min_supported` moves forward only when the old updater path is
actually unsafe or incompatible.
