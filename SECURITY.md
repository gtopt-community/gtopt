# Security policy

## Supported versions

Security fixes go into the `master` branch and the next release.  Only
the latest release line gets fixes; older lines are not patched -- upgrade
to the latest release.

| Version | Supported |
|---------|-----------|
| `master` | yes |
| latest release (currently 1.2.x) | yes |
| older releases | no |

Customers with a commercial or support contract (Black Bear Engineering
SpA) receive fixes for their LTS branch.

## Reporting a vulnerability

**Do not open a public issue, pull request or discussion for a security
problem.**

Report it privately through GitHub's private vulnerability reporting:

1. Open <https://github.com/gtopt-community/gtopt/security/advisories/new>
   (repository **Security** tab -> **Report a vulnerability**).
2. Describe the problem, the affected version or commit, and how to
   reproduce it (a minimal case JSON, command line or request is ideal).
   Say whether you want to be credited in the advisory.

The report is visible only to you and the maintainers.

## What to expect

- Acknowledgement within **5 working days**.
- A first assessment (accepted or not, severity, planned fix) within
  **15 working days**.
- Fixes are developed in a private security advisory and released as soon
  as they are ready; the advisory is published with the fix, crediting the
  reporter unless asked otherwise.
- Coordinated disclosure: please give us **90 days** (or until a fix is
  released, if sooner) before disclosing publicly.  We will tell you if we
  need longer and why.

gtopt is maintained by a small team; these are targets, not contractual
guarantees.

## Scope

In scope:

- the `gtopt` binary and library (`source/`, `include/`), including input
  parsing (planning JSON, PAMPL, CSV / Parquet, solver parameter files),
  the opt-in hardening features (`--sandbox-root`, `--plugin-trust`,
  `--plugin-allowlist`, `--policy`, resource limits) and the solver plugin
  loader;
- the Python tools in `scripts/` and the web services in `webservice/` and
  `guiservice/`;
- the build, CI and release pipeline of this repository (pinned
  dependencies, SBOM, release signing).

Out of scope:

- vulnerabilities in third-party solvers (CPLEX, Gurobi, HiGHS, ...) or
  other dependencies -- report them upstream (tell us too if gtopt needs a
  change);
- a case, configuration or plugin directory the operator chose to trust:
  by default gtopt runs a modeller's own cases with that user's rights
  (see [docs/security.md](docs/security.md) for the controls meant for
  running other people's cases);
- denial of service by a deliberately huge but valid model when no
  resource limits are configured;
- results that are numerically wrong but not caused by a security flaw --
  use the normal issue tracker.

## Verifying releases

Release assets come with `SHA256SUMS`, GitHub build-provenance and SBOM
attestations and, when configured, minisign signatures.  Verify them with
`tools/verify_release.sh` -- see [Release
signing](docs/security.md#release-signing).

## Hardened deployment

For production hosts in OT / critical-infrastructure networks, a sealed
static gtopt build (no runtime code loading) and a sealed, signed,
self-verifying install of the Python tools are described in
[docs/security/sealed-install.md](docs/security/sealed-install.md).
