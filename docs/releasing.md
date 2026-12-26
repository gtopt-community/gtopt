# Releasing GTOpt

This page is for maintainers.  A release is a `vX.Y.Z` tag on `master`
of [gtopt-community/gtopt](https://github.com/gtopt-community/gtopt).
Pushing the tag runs [`.github/workflows/release.yml`](../.github/workflows/release.yml),
which builds the binaries and creates a **draft** GitHub Release.  A
maintainer reviews the draft and publishes it.

Versions follow [Semantic Versioning](https://semver.org/): bump the
patch number for fixes only, the minor number for new features that keep
existing inputs working, and the major number when inputs or outputs
change incompatibly.

## Versions between releases

`master` carries the **next** version with a development marker as soon
as a release is out.  After `vX.Y.Z` it is:

| File | Value |
|---|---|
| `CMakeLists.txt` | `project(gtopt VERSION X.(Y+1).0 ...)` and `set(GTOPT_VERSION_SUFFIX "-dev")` |
| `scripts/pyproject.toml` | `version = "X.(Y+1).0.dev0"` (PEP 440) |

CMake's `project(VERSION)` accepts only numbers, so the marker lives in
the separate `GTOPT_VERSION_SUFFIX` variable; `GTOPT_VERSION` (and
`gtopt --version`) is the number followed by the suffix.  The release
workflow opens the PR that makes this change (see step 7).

Every build also embeds the `git describe --always --dirty` of its
source tree.  `gtopt --version`, the `--help` header and the
`starting gtopt` log line print both, for example
`1.2.0-dev (v1.1.0-23-g0123456789ab)`.  Only a clean build of exactly
the release tag prints the bare version, `1.1.0`.  A build from a
source tree without git (e.g. a tarball) prints the version alone.  The
same version and revision go into each run's `solution.csv` and
`solver_status.json` as `gtopt_version` / `gtopt_revision`.

## What a release contains

| Asset | Contents |
|---|---|
| `gtopt-X.Y.Z-linux-x86_64.tar.zst`, `.tar.gz` | `bin/gtopt`, the HiGHS and COIN-OR CBC/CLP plugins in `lib/gtopt/plugins/`, all non-system shared libraries in `lib/` (Arrow/Parquet, HiGHS with HiPO's `libhighs_extras.so` (OpenBLAS linked in), COIN-OR, spdlog, jemalloc, the GCC C++ runtime `libstdc++.so.6` / `libgcc_s.so.1`, ...), `share/gtopt/` data and the `c0` example, licence files and `README-binary.txt` |
| `gtopt-X.Y.Z-linux-x86_64-debug.tar.zst` | Split debug info (line tables) for `bin/gtopt` and the plugins |
| `gtopt_scripts-X.Y.Z-py3-none-any.whl`, `gtopt_scripts-X.Y.Z.tar.gz` | The Python tools from `scripts/` |
| `gtopt.cdx.json` | CycloneDX SBOM of the binary and its pinned dependencies (`tools/generate_sbom.py`) |
| `SHA256SUMS` | Checksums of all of the above |
| `<asset>.minisig` | minisign signatures of every asset (only when the repository secret `GTOPT_RELEASE_MINISIGN_KEY` is set; see [security.md](security.md#release-signing)) |

The binary is built on Ubuntu 24.04 with GCC 15 (the
`ubuntu-toolchain-r/test` PPA: the compiler the project is pinned to) at
`-O2`.  GCC 15's C++ runtime is newer than the one Ubuntu 24.04 and
Debian 13 ship, so `package_linux.sh --bundle-gcc-runtime` copies
`libstdc++.so.6` and `libgcc_s.so.1` into `lib/`.  The binary then needs
only glibc 2.39 or newer and OpenSSL 3 (not bundled, so it keeps
receiving security updates): Ubuntu 24.04+ and Debian 13+.  It is not
built on Ubuntu 26.04, whose glibc would drop both.  HiGHS is built with
HiPO, its parallel interior point (`-DHIPO=ON -DBUILD_OPENBLAS=ON`);
`package_linux.sh --require-hipo` fails unless `libhighs_extras.so` and
OpenBLAS are shipped next to `libhighs.so.1`.  HiPO is the
barrier of the monolithic method; SDDP and cascade use IPX.  The tree is
relocatable: every RUNPATH is `$ORIGIN`-relative.  Commercial solver
plugins (CPLEX, Gurobi, MindOpt) and cuOpt/SCIP are never packaged.  The
packaging script removes any plugin that is not on its allowlist.

## Steps

### 1. Bump the version

On a branch off `master`, set the new version in:

- `CMakeLists.txt`: `project(gtopt VERSION X.Y.Z ...)`, and clear the
  development marker: `set(GTOPT_VERSION_SUFFIX "")`.  Together they set
  `GTOPT_VERSION`, which `gtopt --version` prints.
- `scripts/pyproject.toml`: `version = "X.Y.Z"` (drop the `.devN`).  The
  Python tools print this version with `--version`.
- `guiservice/pyproject.toml` and `webservice/package.json` (plus the
  two top-level `version` fields in `webservice/package-lock.json`),
  which track the product version.
- `CITATION.cff`: `version` and `date-released`.

The release workflow fails if the tag, `CMakeLists.txt` and
`scripts/pyproject.toml` do not agree, or if `GTOPT_VERSION_SUFFIX` is
not empty.

### 2. Update the changelog

In `CHANGELOG.md`, rename `## [Unreleased]` to `## [X.Y.Z] - YYYY-MM-DD`.
Add a new empty `## [Unreleased]` above it.  At the bottom, update the
compare links:

```markdown
[Unreleased]: https://github.com/gtopt-community/gtopt/compare/vX.Y.Z...HEAD
[X.Y.Z]: https://github.com/gtopt-community/gtopt/compare/vPREVIOUS...vX.Y.Z
```

The first release, 1.1.0, links to its tag instead of a compare range.
The body of the `## [X.Y.Z]` section becomes the release notes.

### 3. Dry run of the exact release candidate (required)

The tag must point at a commit whose release build is already known to
work: **the commit you tag is the commit that passed the dry run.**  A
release job that fails after tagging leaves two bad options: fix it on
a side branch and build the binaries from there (they then report
`X.Y.Z (vX.Y.Z-N-g<hash>)`, not `X.Y.Z`, as 1.4.0 did from
`release/1.4`), or delete and move a public tag.  Do neither: dry-run
first.

Push the release candidate (step 1 + 2 done, nothing else to change) to
a branch named `release/vX.Y.Z` (with the `v` and the full version:
`release/1.4` does not match the trigger).  The push itself starts a dry
run labelled `vX.Y.Z`.  Any other branch can be dry-run by hand once the
workflow is on the default branch:

```bash
gh workflow run release.yml --repo gtopt-community/gtopt \
  --ref release/vX.Y.Z -f tag=vX.Y.Z
gh run watch --repo gtopt-community/gtopt
```

The dry run runs every job of a tag build except publishing: the
version checks, the g++-15 build, packaging, the smoke tests on the
runner and in clean `ubuntu:24.04` / `debian:13` containers (HiGHS solve
and HiPO barrier solve of `c0`), the wheel and the signing.  It uploads
everything as a workflow artifact (`release-dry-run-vX.Y.Z`); nothing is
published.  Only `gtopt --version` printing exactly `X.Y.Z` is checked
on the tag build alone (a branch has no tag to describe).

The dry run must be green on the **same commit** you then tag.  If
anything changes after it (a fix, a rebase, a merge commit), dry-run
the new commit again.

To reproduce the packaging locally, build `standalone/` with the
configure flags from the workflow's `configure` step (against a HiGHS
with HiPO, e.g. `tools/build_highs_hipo.sh`), then run:

```bash
tools/release/package_linux.sh --build-dir <build> --version X.Y.Z --out-dir dist \
  --bundle-gcc-runtime --require-hipo --openblas-license <OpenBLAS LICENSE>
tools/release/smoke_test.sh dist/gtopt-X.Y.Z-linux-x86_64.tar.zst X.Y.Z
```

The packaging script needs `patchelf`.  `GTOPT_SMOKE_HIPO=0` skips the
HiPO solve of the smoke test (a package from a HiGHS without HiPO).

#### HiGHS fork checklist

Releases ship the gtopt HiGHS fork pinned in `tools/highs_pin.sh`
(gtopt-community/HiGHS-dse, built with HiPO; #1118, #1120).
Check these seven points in the dry run, with the tag and commit of the
current pin (below: `gtopt-1.16.1-dse.9`, `524937470e12`):

1. The "build HiGHS" step clones the fork tag at the pinned commit (a
   cache miss after a pin change), and "check HiGHS" prints
   `DSE fork with HiPO ... (githash 524937470)`.
2. `configure.log` has both `HiGHS enabled (1.16.1) with HiPO` and
   `Solver plugin: HiGHS DSE fork`.
3. Both smoke tests pass, on the build runner and in the `smoke-clean`
   `ubuntu:24.04` / `debian:13` containers, including the "bundled HiGHS
   is the pinned gtopt fork" step and the HiPO step (`Running HiPO`,
   objective 23163.42...).
4. The tarball's `lib/` holds the fork's `libhighs.so.1`,
   `libhighs_extras.so` (OpenBLAS linked in, no `libopenblas.so.0`), and
   `share/doc/gtopt/third_party/` has the HiGHS LICENSE (from the fork
   clone) and the OpenBLAS licence.
5. `dist/gtopt.cdx.json` has a `HiGHS-dse` component, version
   `gtopt-1.16.1-dse.9`, `gtopt:git_commit` the full pinned commit, MIT,
   with the ERGO-Code v1.16.1 ancestor as pedigree, and no top-level
   upstream `HiGHS` component.
6. The sealed variant is relinked against the same fork HiGHS.
7. The `ubuntu.yml` goldens pass with `GTOPT_SOLVER=highs` on the fork.

Points 2, 3 (build runner), 4, 5 and 7 can be reproduced locally with
the commands above; 1 and the clean containers need a workflow run.

### 4. Merge and tag

Fast-forward `master` to the dry-run commit (`git merge --ff-only
release/vX.Y.Z`), so the commit you tag is the one that passed the dry
run; a merge commit is a new commit and needs its own dry run (step 3,
`--ref master`).  Then create an annotated tag on that commit and push
it:

```bash
git switch master && git pull
git tag -a vX.Y.Z -m "GTOpt X.Y.Z"
git push origin vX.Y.Z
```

### 5. CI builds the draft

The tag push runs `release.yml`:

1. `prepare` checks that the tag, `CMakeLists.txt`,
   `scripts/pyproject.toml` and the `CHANGELOG.md` section agree, and that
   `GTOPT_VERSION_SUFFIX` is empty.
2. `linux-x86_64` builds HiGHS with HiPO (pinned commit, cached) and
   gtopt (GCC 15, Release, `-O2 -g1`, `GTOPT_HIGHS_REQUIRE_HIPO=ON`),
   then runs `tools/release/package_linux.sh --bundle-gcc-runtime
   --require-hipo`.  That script installs gtopt, bundles the shared
   libraries (the GCC runtime and HiPO's `libhighs_extras.so` +
   OpenBLAS included), splits the debug info, strips the binaries,
   rewrites the RUNPATHs and builds the archives.  Next,
   `tools/release/smoke_test.sh` unpacks each archive into a clean
   directory and runs `gtopt --version` (which must print exactly
   `X.Y.Z` on a tag build: the job checks out the full history so the
   embedded `git describe` sees the tag) and `gtopt --solvers`.  It also
   solves `c0` with HiGHS, and with `barrier_solver: hipo` (gtopt's
   "HiGHS barrier: HiPO" line and HiGHS's "Running HiPO"), and checks
   the objective.
   `smoke-clean` repeats the smoke test in clean `ubuntu:24.04` and
   `debian:13` containers (glibc, OpenSSL 3, python3 and zstd only, the
   distributions' own older libstdc++): the bundled runtime must be
   enough.
3. `python` builds the sdist and wheel from `scripts/` and checks that
   the wheel installs.
4. `release` signs and publishes the assets: `tools/sign_release.sh`
   writes `SHA256SUMS` and, when the repository secret
   `GTOPT_RELEASE_MINISIGN_KEY` is set, a `<asset>.minisig` signature
   per asset (verified in the job against the committed
   `.github/release-signing/minisign.pub`); the linux-x86_64 job has
   already written the SBOM `gtopt.cdx.json`.  It then extracts the
   release notes from `CHANGELOG.md` and runs `gh release create --draft`
   with all the assets.
5. `bump-dev` opens the next development cycle (step 7).  It and
   `release` are the only jobs with write permissions.

### 6. Review and publish

On the GitHub Releases page, open the draft and check:

- the notes, which you can edit in place;
- the asset list;
- one archive, by downloading it and running `README-binary.txt`'s
  quick start on a clean Ubuntu 24.04 machine or container.

Then click **Publish release**.  To withdraw a broken draft, delete it
and the tag (`git push origin :refs/tags/vX.Y.Z`), fix the problem on
`master`, and tag again.  Never move a tag after its release has been
published.  Release a new patch version instead.

### 7. Merge the development-version PR

Once the draft exists, the `bump-dev` job opens a pull request
`chore/dev-X.(Y+1).0` against `master`.  It sets `CMakeLists.txt` to
`VERSION X.(Y+1).0` with `GTOPT_VERSION_SUFFIX "-dev"` and
`scripts/pyproject.toml` to `X.(Y+1).0.dev0`.  Pull requests opened with
the workflow's `GITHUB_TOKEN` do not start CI, so close and reopen it to
run the checks, then merge it.  Builds from `master` then report e.g.
`X.(Y+1).0-dev (vX.Y.Z-3-g0123456789ab)`.

The job skips the PR when `master` no longer carries `X.Y.Z` (it was
bumped by hand, or this is a patch release from an older line).  It needs
the repository setting *Settings → Actions → General → Allow GitHub
Actions to create and approve pull requests*; without it, make the same
change by hand.  The next release starts again at step 1 and sets the
final version.
