# Security policy

## Supported versions

The current minor line receives security and feature fixes. The previous minor
line in the same major receives security and critical correctness fixes.
A new major starts a fresh support window.

| Version line | Security fixes | Feature fixes |
| --- | --- | --- |
| `0.6.x` (current) | Yes | Yes |
| `0.5.x` (previous) | Yes | No |
| `0.4.x` and older | No | No |

The release tooling maintains this table. Run
`python3 scripts/version.py get min_supported` to see the update feed's lower
bound for the checkout. Clients below the published bound receive manual
installation instructions. See the [deprecation policy](docs/deprecation-policy.md).

## Report a vulnerability

Email the maintainer privately at [sheikhopuhossain@proton.me](mailto:sheikhopuhossain@proton.me)
or use **Report a vulnerability** on the [GitHub Security page](https://github.com/ast4alys/cdm/security)
when the form is available. Include the following details.

- The affected version or commit, operating system, and installation method.
- Steps to reproduce the issue and its impact.
- How you would like to be credited.

Keep report details private until coordinated disclosure.

## Response process

Maintainers aim to acknowledge reports within **3 business days** and complete
an initial assessment within **10 business days**. Record the report,
reproduction details, affected builds, and requested credit in a private GitHub
Security Advisory draft. Redirect reports outside security scope to the issue
tracker without copying private details.

### Triage and severity

Use CVSS 3.1 and the impact on cdm users to assess severity.

| Severity | Examples | Fix target |
| --- | --- | --- |
| Critical | Remote code execution in the daemon or native host, or update signature bypass | 7 days |
| High | Privilege boundary escape, writes outside the download root, or credential disclosure | 30 days |
| Medium | Daemon denial of service, weakened transport policy, or sensitive log output | Next patch release |
| Low | A hardening gap with a realistic precondition | Next minor release |

Develop the fix privately, add a regression test, and run the C, Rust, and
Python suites. For updater or packaging fixes, also run the relevant loopback
update tests. Use the feed's `kill_switch` to limit exposure when the updater
itself is affected and keep existing assets available. Advance `min_supported`
when older updaters must stop using the affected path.

For dependency issues, coordinate with upstream and review the relevant
Dependabot update or a focused Cargo bump. Check the upstream changelog and
advisory, run the locked Rust tests and lint checks, and run the C suite if
the change affects the daemon or shared tooling. Review vendored C updates
manually and update the license notices with the sources.

### Disclosure

Coordinate public disclosure with the reporter, normally within **90 days**
of acknowledgement. Active exploitation may shorten the embargo. Agree with
the reporter before extending it.

Publish the fixed version before or alongside the GitHub Security Advisory, and
list the affected and fixed versions, upgrade instructions, release tag,
and requested credit. Request a CVE when downstream packagers are affected.
Announce the fix in the release notes and relevant package channels.
Use the [release checklist](docs/RELEASE_CHECKLIST.md) to verify publication.

Record the incident timeline, root cause, detection gaps, and follow-up work in
the advisory or a private post-mortem. For a signing-key incident, follow the
[key rotation runbook](docs/key-rotation.md) before the next release.

## Scope

Reports may cover the Linux releases and Windows 11 x64 release candidates,
including the daemon, CLI, Rust desktop client, browser extensions and native
host, updater, packaging, and release workflow. Reports requiring a compromised
maintainer account, malicious local administrator, or physical access to an
unlocked machine are generally outside scope.
