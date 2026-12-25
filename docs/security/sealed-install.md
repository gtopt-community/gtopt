# Sealed install: verified gtopt and tamper-evident Python tools

This page describes the **sealed deployment** of gtopt. It is meant for a
production host inside an operational-technology (OT) network, such as an
EMS/SCADA planning server or a host covered by a nuclear or critical
infrastructure cyber-security programme. It has two parts:

- **(A)** A **sealed gtopt binary** (`-DGTOPT_SEALED=ON`). It loads a
  solver, NLP or sparse-LU plugin only after verifying the file against
  its signed install manifest, and loads it from the verified file
  descriptor. It checks itself against the same manifest before a run.
  Sealing is a link-time switch: the compiled objects are those of the
  normal build. An optional site variant (`-DGTOPT_STATIC_BUILD=ON`) also
  links the dependencies statically and builds the open-source solvers in.
- **(B)** A **sealed install of the Python tools** (`gtopt-sealed-install`).
  It is a root-owned, hash-locked, signed tree. Every launcher re-verifies
  the tree before it runs, and a modified file refuses the run.

Both parts are **off by default**. A normal install is nevertheless
**closed by default** ([security.md](../security.md#closed-by-default)): its launchers run the venv Python with `-I`, the tools
run the install's own `gtopt` (never one on `PATH`), an installed gtopt
loads plugins only from `<prefix>/lib/gtopt/plugins` and warns about
`LD_PRELOAD` / `LD_AUDIT` / `LD_LIBRARY_PATH`.  The sealed mode adds
what a closed install does not have: **signatures and verification** of
every file (signed manifest, `-I -S` launchers that re-verify the tree,
plugins loaded from the verified descriptor), refusal instead of
warnings, and a root-owned tree.  The development install (`uv pip
install -e "./scripts[dev]"`) is unchanged. Both reuse
the existing integrity features ([security.md](../security.md)): the
install manifest (in-toto/SLSA, minisign), `--verify-binary`, the release
trust dir `/etc/gtopt/release_keys.d`, the CycloneDX SBOM
(`tools/generate_sbom.py`), the hardening flags (`GTOPT_HARDENING`) and
the pinned dependency audit (`tools/dep_audit.lock`).

Contents:

1. [Threat model](#1-threat-model)
2. [Design and rationale](#2-design-and-rationale)
3. [Sealed gtopt (part A)](#3-sealed-gtopt-part-a)
4. [Sealed Python tools (part B)](#4-sealed-python-tools-part-b)
5. [Building at the site](#5-building-at-the-site)
6. [Install and verify runbook](#6-install-and-verify-runbook)
7. [Running it: systemd](#7-running-it-systemd)
8. [Mapping to standards](#8-mapping-to-standards)
9. [What remains the operator's job](#9-what-remains-the-operators-job)
10. [Licences](#10-licences)
11. [Why no frozen (PyInstaller / Nuitka) build](#11-why-no-frozen-pyinstaller--nuitka-build)
12. [References](#12-references)

## 1. Threat model

**Assets.** These are the binary that computes dispatch and expansion
results, the Python converters that build its input, and the results
themselves. A silently altered solver or converter produces wrong
operating or planning decisions that look normal.

**Adversaries and paths considered:**

| # | Path | Example | Countermeasure |
|---|------|---------|----------------|
| T1 | Modified file of the installed tree | Edited `.py`, replaced `.pyc`, patched binary | Signed manifest re-verified at start ([§3.4](#34-signed-manifest-sbom-and---verify-binary), [§4.3](#43-start-up-verification)); read-only tree ([§9](#9-what-remains-the-operators-job)) |
| T2 | Code added beside the tree | `.pth` file, `sitecustomize.py`, extra module | Manifest lists every file and refuses unlisted ones; `-I -S` launchers never run `site` |
| T3 | Code loaded at run time | Rogue or swapped solver plugin, `LD_PRELOAD`, `LD_AUDIT`, `PYTHONPATH` | Plugins loaded only after verification against the signed manifest, from the verified descriptor ([§3.2](#32-verified-plugin-loading)); `LD_*` and `GTOPT_PLUGIN_DIR` cleared by the unit; launchers refuse loader variables; `-I` ignores `PYTHON*` |
| T4 | Substituted dependency at install time | Different wheel on the index, typosquat | `--require-hashes --no-deps --only-binary :all:` from a hash lock derived from the audited CI lock |
| T5 | Substituted interpreter or gtopt binary | Another `python3` in `PATH`, `GTOPT_BIN` redirected | Launcher records the interpreter's real path and SHA-256; `GTOPT_BIN` pinned |
| T6 | Forged manifest | Attacker re-hashes the tree after editing it | Manifest signed with the release/site key (minisign Ed25519); trust dir only from the system |
| T7 | Build-time tampering | Compromised build host | Reproducible build settings ([§3.3](#33-reproducible-build)); SLSA provenance; rebuild-and-compare is the operator's check |

**Out of scope for the software alone:** an attacker with root on the
running host. Root can rewrite the verifier and the trust dir. The
in-process check is *tamper evidence*, not *tamper resistance*, against
root. Enforcement against root needs the platform controls of
[§9](#9-what-remains-the-operators-job) (read-only or dm-verity media,
IMA appraisal, Secure Boot). This boundary is stated plainly in IEC
62443-4-2 CR 3.4 and NIST SP 800-82r3 §5.2.5.1 [1, 3]. Both treat
software integrity verification as one layer of a defence in depth.

## 2. Design and rationale

| Decision | Chosen | Rejected and why |
|----------|--------|------------------|
| gtopt linkage | **Dynamic, verified plugins** (`GTOPT_SEALED=ON`): every plugin file is hashed against the signed manifest and loaded from the verified descriptor | **Plugins refused outright**: a proprietary solver could then only be linked in, which its licence forbids for a redistributed AGPL binary. **Static only**: no way to add a licensed site solver; kept as an optional site variant (`GTOPT_STATIC_BUILD`) |
| libc | Dynamic glibc for every published binary (the distribution's security updates apply) | **`-static-pie`** (`GTOPT_STATIC_LIBC=ON`) removes the dynamic loader but also every plugin; site-only. **musl**: 128 KiB default thread stack, `dlclose` no-op, cannot use the glibc-built Arrow/COIN-OR archives [10] |
| Solver set | Published sealed asset: every plugin the release build produced (HiGHS: the runner installs no other solver); the publication gate refuses proprietary plugins and SCIP. COIN-OR CLP/CBC and any other solver come with site builds (`--site`, or the static variant) | Proprietary solvers are never linked in: the site installs the vendor library and the plugin, both hashed into the site-signed manifest ([§5](#5-building-at-the-site)). No SCIP in published 1.3.0 binaries |
| Python packaging | Wheels from a hash lock, installed with `uv pip install --target` into a fresh prefix, checked-hash `.pyc` (PEP 552), isolated launchers | **Frozen executables** ([§11](#11-why-no-frozen-pyinstaller--nuitka-build)) |
| Integrity record | in-toto Statement v1 + SLSA provenance v1 predicate + `*-SHA256SUMS`, minisign-signed. This is the **same format** as the existing C++ install manifest | A new format would split the verification tooling |
| Verification | At every start (launchers, sealed gtopt) and on demand (`gtopt-verify-install`, `gtopt --verify-binary`, `sha256sum -c`) | Install-time only: misses later edits (NERC CIP-010 R2 asks for monitoring [5]) |

## 3. Sealed gtopt (part A)

### 3.1 Options

| CMake option | Default | Meaning |
|--------------|---------|---------|
| `GTOPT_SEALED` | `OFF` | Sealed gtopt: verified plugin loading, self-check before a run. Link-time only (`-Wl,--defsym=gtopt_sealed_marker=main`); no define, no recompile |
| `GTOPT_SEALED_EXTRA_LIBS` | empty | Shared libraries a plugin needs (a bundled `libhighs.so.1`; at a site, the vendor library), installed to `lib/gtopt/plugins/` under the given name (the soname) and hashed into the install manifest |
| `GTOPT_STATIC_BUILD` | `OFF` | Optional site variant: implies `GTOPT_SEALED`, static dependencies, open-source backends of `GTOPT_SEALED_SOLVERS` built in |
| `GTOPT_STATIC_LIBC` | `OFF` | Static variant only: `-static-pie` (no `PT_INTERP`, no `LD_*` [11], and no plugins at all). Site-only, never published |
| `GTOPT_SEALED_SOLVERS` | `highs;osi` | Backends compiled into a static variant (`osi` = COIN-OR CLP + CBC); proprietary ones are always refused |
| `GTOPT_SEALED_PUBLISH` | `OFF` | Marks an artefact meant for publication: refuses `scip` (and any proprietary backend) at configure time and checks the linked binary for proprietary solver symbols |
| `GTOPT_REPRODUCIBLE` | = `GTOPT_STATIC_BUILD` | Reproducible-build flags ([§3.3](#33-reproducible-build)) |

The default sealed variant is the normal build relinked:

```bash
cmake -S all -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DGTOPT_SEALED=ON -DGTOPT_SEALED_EXTRA_LIBS=/path/to/highs/lib/libhighs.so.1
cmake --build build
cmake --install build --prefix /opt/gtopt
```

Turning `GTOPT_SEALED` on in an existing, fully built directory relinks
`gtopt` only: `tools/relink_sealed.sh -B build --prefix /opt/gtopt
--extra-lib .../libhighs.so.1 [--sign-key KEY]` does it, refuses (exit 3)
if Ninja would compile anything, installs, and checks that the installed
binary reports sealed mode.

The static site variant needs static PIC archives. The distribution's
`libarrow.a` pulls in curl, OpenSSL, OpenTelemetry, Abseil and protobuf,
which a planning solver does not need. Instead,
**`tools/build_sealed_deps.sh`** builds a minimal Arrow/Parquet (version
from `tools/dep_audit.lock`, tarball SHA-512 pinned; no S3/GCS/OTel/curl)
and HiGHS into a prefix.  The HiGHS is the gtopt fork every release
ships, [gtopt-community/HiGHS-dse](https://github.com/gtopt-community/HiGHS-dse)
tag `gtopt-1.16.1-dse.8` (MIT; upstream ERGO-Code HiGHS 1.16.1 plus DSE
weight carry-over and the MIP user interrupt forwarded to the inner LP
solves), cloned at the tag and checked against the commit pinned in
`tools/highs_pin.sh`, built with HiPO:

```bash
tools/build_sealed_deps.sh --prefix "$HOME/opt/gtopt-sealed-deps" -j 8
cmake -S all -B build-sealed -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DGTOPT_STATIC_BUILD=ON -DCMAKE_PREFIX_PATH="$HOME/opt/gtopt-sealed-deps"
cmake --build build-sealed
ctest --test-dir build-sealed -R 'gtopt_sealed|licence_gate'
```

COIN-OR comes from the distribution's static archives (`coinor-libcbc-dev`
ships `libCbc.a` etc.). Its LAPACK needs `libgfortran.a`
(`libgfortran-<gcc>-dev`). glibc, libstdc++ and libgcc_s stay dynamic in
the static variant unless `GTOPT_STATIC_LIBC=ON`, so a verified site
plugin shares the executable's C++ runtime.

### 3.2 Verified plugin loading

A sealed gtopt searches one plugin directory: `lib/gtopt/plugins/` next
to its binary. `GTOPT_PLUGIN_DIR` is ignored (with a warning) unless it
lies inside the install described by the manifest. Every solver, NLP
(Ipopt) and sparse-LU plugin then goes through
`sealed::dlopen_verified` (`include/gtopt/sealed_loader.hpp`):

1. **Path.** The file and every directory above it are checked with
   `lstat`: no symbolic link, a regular file, owned by root or by the
   user gtopt runs as, not writable by group or others. A root-owned
   sticky directory such as `/tmp` is accepted as an ancestor, because
   the sticky bit lets only an entry's owner or root rename it.
2. **Listed.** The absolute path must be a subject of the install
   manifest (`share/gtopt/install-manifest.json`). An unlisted file is
   refused. A broken signature refuses everything, and since 1.5.0 so
   does an unsigned or untrusted manifest (#1214 H11): a sealed install
   requires a signature verified by a release key; the refusal names
   what is missing (the `.minisig`, or the signer's key in the trust
   directory). `GTOPT_SEALED_REQUIRE_SIGNATURE=0` is the explicit
   opt-out (an unsigned or untrusted manifest is then accepted with a
   warning, e.g. a local test install); `=1` keeps the requirement.
   The keys come from
   `/etc/gtopt/release_keys.d`; `$GTOPT_RELEASE_TRUST_DIR` is honoured
   by a sealed gtopt only when it names a root-owned directory that
   neither group nor others may write (the sealed Python runtime's rule),
   otherwise it is ignored with a warning (1.5.0, #1214).
3. **Hashed from the descriptor.** The file is opened
   `O_RDONLY | O_NOFOLLOW | O_CLOEXEC`, `fstat`ed (same inode as step 1,
   same ownership rules) and its SHA-256 is computed **from that
   descriptor**. It must equal the manifest digest.
4. **Dependencies.** The plugin's `DT_NEEDED` libraries that the
   manifest lists (a bundled `libhighs.so.1`, a site's vendor library)
   are verified and loaded first, in the same way. A needed library
   inside the install that the manifest does not list is refused, and so
   is a run-time companion (HiPO's `libhighs_extras.so`) installed next
   to its library but not listed (1.5.0, #1214).  An installed
   sealed gtopt treats `LD_PRELOAD` / `LD_AUDIT` / `LD_LIBRARY_PATH` as
   `--strict-loader` does: it refuses to run (exit 2) instead of warning.
5. **Loaded from the same descriptor.** `dlopen("/proc/self/fd/<n>")`.
   Replacing the file after step 3 (rename, unlink and re-create) cannot
   change what is loaded: there is no time-of-check / time-of-use gap.

Refusals carry the marker `[sealed build]` and are listed by
`gtopt --solvers`, which also prints the manifest in use and its
signature state. NVML GPU monitoring stays off in a sealed gtopt (the
driver library is not part of the install).

**Residual risk.** What the dynamic loader resolves by itself is not
hashed by gtopt: glibc, libstdc++, the plugin's other system
dependencies (COIN-OR from the distribution) and a vendor library's own
unlisted dependencies. They come from root-owned system directories,
with `LD_*` cleared by the unit and `NoExecPaths=`/IMA restricting what
can be mapped ([§9](#9-what-remains-the-operators-job)). A plugin's
`$ORIGIN` RUNPATH does not apply to a descriptor load, so a library next
to the plugin is found only when the manifest lists it. A file can still
be modified **in place** by its owner between the hash and the `mmap`;
the install is therefore root-owned and read-only, and the service user
is not its owner.

Other effects of a sealed gtopt:

- **Default verification.** An installed sealed binary verifies itself
  against its install manifest at every run, as if `--verify-binary` were
  given. In the build tree there is no manifest, so nothing is checked
  and no plugin loads.
- **Built-in solvers (static variant).** Each solver plugin's sources are
  compiled unchanged into an object library. Its `extern "C"` entry
  points are renamed (`gtopt_builtin_<id>_*`). A generated registration
  unit installs the table, and `SolverRegistry` registers them before any
  plugin. `gtopt --solvers` lists them with the path `<built-in>`.
- The existing hardening flags stay on: PIE, full RELRO, stack protector,
  CET, `_FORTIFY_SOURCE=3`.

### 3.3 Reproducible build

With `GTOPT_REPRODUCIBLE=ON`:

- `-ffile-prefix-map=<src>=.` and `-ffile-prefix-map=<build>=build` keep
  build paths out of the binary;
- the archiver runs in deterministic mode (`ar D`, `ranlib -D`);
- `--build-id=sha1` is used;
- `-Wdate-time` makes `__DATE__`/`__TIME__` an error;
- `SOURCE_DATE_EPOCH` is set from the environment, else from the commit
  time [7].

Two builds of the same commit with the same toolchain image should give
the same bytes. Rebuild on a second host and compare. That comparison is
the operator's independent check of the build host (SLSA build L3
intent [8]).

### 3.4 Signed manifest, SBOM and `--verify-binary`

`cmake --install` writes the existing install manifest
(`share/gtopt/install-manifest.json` + `install-SHA256SUMS`;
[security.md](../security.md#install-manifest---verify-binary)). It lists
the binary, every plugin and the `GTOPT_SEALED_EXTRA_LIBS`; that list is
what a sealed gtopt may load. For a static build it also writes the
CycloneDX SBOM `share/gtopt/gtopt.cdx.json`, which is listed in the
manifest as a subject. The timestamp is `SOURCE_DATE_EPOCH`. Sign the manifest with the
release or site key (`minisign -S`) and place the public key in
`/etc/gtopt/release_keys.d/`. Then
`gtopt --verify-binary` (or `GTOPT_VERIFY_BINARY=1`) re-hashes the
binary and the manifest's files and checks the signature.

### 3.5 Licence gate

Proprietary solvers are **never** linked into gtopt. The configure step of
a static variant classifies every backend in `GTOPT_SEALED_SOLVERS`
(`cmake_local/SealedLicenceGate.cmake`):

| Class | Backends | Built in (static variant) | `GTOPT_SEALED_PUBLISH=ON` |
|-------|----------|---------------------------|---------------------------|
| open | `highs` (MIT), `osi` (CLP/CBC, EPL-2.0) | yes | yes |
| open, not published | `scip` (Apache-2.0, but its PaPILO/GMP parts are LGPL/GPL: relinking duties for a static binary) | yes, at a site | **refused** (not in 1.3.0 published binaries) |
| proprietary | `cplex`, `gurobi`, `mindopt` | **refused**: use a verified dynamic plugin ([§5](#5-building-at-the-site)) | **refused** |
| unsupported | `cuopt` | **refused**: it needs the GPU driver loaded at run time | refused |

With `GTOPT_SEALED_PUBLISH=ON`, the `gtopt_sealed_binary` ctest also scans
the linked binary for CPLEX/Gurobi/MindOpt entry symbols and fails if one
is present. The ctests `gtopt_sealed_licence_gate_*` cover every row.

### 3.6 Published variants

Published 1.3.0 binaries use dynamic glibc and carry open-source solvers
only. A release (`.github/workflows/release.yml`, version tags and manual
dispatch only, never on PRs or pushes) publishes two assets:

| Asset | Content |
|-------|---------|
| `gtopt-<tag>-linux-x86_64.tar.gz` | The plain build as an install tree (`bin/`, `lib/gtopt/plugins/` with the HiGHS plugin and HiGHS + HiPO libraries, `share/gtopt/`), `tools/package_release_tarball.sh` |
| `gtopt-<tag>-linux-x86_64-sealed.tar.zst` | The sealed install tree: `bin/gtopt` linked with `GTOPT_SEALED=ON`, `lib/gtopt/plugins/` with every plugin the release build produced (today the HiGHS plugin and `libhighs.so.1`: the runner installs no other solver), `lib/libspdlog.so.*`, `share/gtopt/` with the defaults file, the SBOM `gtopt.cdx.json`, `install-manifest.json` and (when the release key is configured) `install-manifest.json.minisig` |

The sealed asset is made by `tools/package_sealed_release.sh` from the
release build directory, after the plain tarball is packed. The package
holds **every plugin the build produced** (solver, NLP and sparse-LU
plugins in `<build>/plugins/`), nothing is selected by hand. HiGHS is the
baseline; whatever else the build host had installed and gtopt therefore
built is included and verified the same way. The public runner installs
no other solver, so the public asset carries HiGHS today.

**Minimum contents** (every sealed package, public and `--site`): at
least **one LP solver** and the **built-in sparse LU**.

- LP solver: HiGHS is the guaranteed one. Only when the build produced
  no solver plugin at all, the script builds the pinned HiGHS (the
  fork `gtopt-1.16.1-dse.8` of `tools/highs_pin.sh`, commit-verified, `tools/build_sealed_deps.sh --highs-only`, shared) and
  its plugin: the only extra build it ever does (`--no-fetch-highs`
  turns it off; then no solver = failure; `--highs-src` for an offline
  checkout). The installed `gtopt --solvers` must list at least one
  usable solver. The public runner already builds HiGHS.
- Sparse LU: `builtin` (the gtopt-lu library, linked statically) is
  compiled in and is the `auto` default; `eigen` is compiled in when the
  build opts in (`-DGTOPT_SPARSE_LU_EIGEN=ON`). The installed
  `gtopt --list-linear-solvers` must report `builtin` (and `eigen` when
  built) available. The KLU / SuperLU plugins are opt-in
  (`-DGTOPT_SPARSE_LU_KLU=ON` / `_SUPERLU=ON`), packaged (and then
  required to load) only when the build produced them.
- AC-OPF: the default `ac_opf_solver = slp` runs on the LP plugin, so
  HiGHS covers it. The Ipopt NLP plugin is optional and packaged when
  built.

0. minimum LP solver: build the pinned HiGHS and its plugin when the
   build produced no solver plugin (see above);
1. discover the plugins and the libraries they load (`ldd`; glibc and the
   C++ runtime stay with the system); the libraries go in as
   `GTOPT_SEALED_EXTRA_LIBS`, named by soname;
2. reconfigure with `GTOPT_SEALED=ON` and `GTOPT_SEALED_PUBLISH=ON`;
3. **relink only**: the job fails (exit 3) if Ninja would compile
   anything for `gtoptStandalone` or those plugins;
4. install the gtopt project and the executable into a staging prefix;
   the install writes the SBOM and the install manifest (plugins that
   were configured but not built are skipped);
5. **publication gate**: a proprietary plugin (CPLEX, Gurobi, MindOpt,
   cuOpt), a proprietary vendor library, or SCIP fails the job; and
   **nothing unlisted**: every file under `bin/` and `lib/` must be a
   subject of the install manifest (`tools/sealed_package.py`); and
   **the pinned HiGHS fork**: a packaged HiGHS must report the githash
   of the fork commit in `tools/highs_pin.sh` (`Highs_githash()`, the
   check `release.yml` runs on its HiGHS prefix; upstream or another
   fork fails) and ship HiPO (`libhighs_extras.so`; a missing one fails
   unless `--allow-no-hipo`, which only warns) (`sealed_package.py
   highs-check`);
6. sign `install-manifest.json` with the release minisign key
   (`tools/sign_release.sh`, secret `GTOPT_RELEASE_MINISIGN_KEY`; without
   it the manifest stays unsigned and the asset is still attested);
7. from the installed tree: `gtopt --solvers` (sealed mode, every solver
   plugin loaded, no refusal, at least one solver), the sparse-LU check
   of `gtopt --list-linear-solvers`, then
   `gtopt --verify-binary --solver S` on `cases/ieee_9b` for **every**
   available solver `S`;
8. a reproducible `tar.zst` (fixed owner, order, mtime).

The asset then gets the same treatment as the plain one: `SHA256SUMS`,
`<asset>.minisig` (when the key is set), a GitHub build-provenance
attestation and an SBOM attestation (Sigstore keyless). No other secret
is used. Users install it with
`tar --zstd -xf gtopt-<tag>-linux-x86_64-sealed.tar.zst -C /opt` as root,
put the release public key in `/etc/gtopt/release_keys.d/`, and check
`gtopt --solvers` (step 3 of [§6](#6-install-and-verify-runbook)).

Locally, `tools/relink_sealed.sh` does the relink + full install for any
fully built directory. The static variant and anything with a
proprietary solver are site builds ([§5](#5-building-at-the-site)).

**Follow-up (not in 1.3.0):** a release asset with the sealed Python
tools. It needs the hash-locked wheelhouse of every converter dependency
(several hundred MB of wheels downloaded per release) plus the
`gtopt-scripts` wheel; until then the operator builds it with
`tools/sealed_python_install.sh` ([§4.2](#42-install)).

## 4. Sealed Python tools (part B)

### 4.1 Lock

`scripts/requirements-sealed-lock.txt` holds the **runtime** dependencies
only. Every pin is version-exact and sha256-hashed. It is generated by
`tools/update_python_locks.sh` from `scripts/pyproject.toml`, constrained
to the versions of the CI lock `requirements-lock.txt`, so the sealed
install never runs a version CI has not tested. The installer refuses a
sealed lock that is not a subset of the main lock (`--main-lock`), and a
unit test checks the committed pair.

### 4.2 Install

```bash
sudo tools/sealed_python_install.sh --prefix /opt/gtopt-python \
  --python /usr/bin/python3.12 --gtopt-bin /opt/gtopt/bin/gtopt \
  --sign-key /secure/site.key --require-signature
# or: cmake -DGTOPT_SEALED_PYTHON_PREFIX=/opt/gtopt-python ...;
#     cmake --build build --target sealed-python-install
```

Steps (`scripts/gtopt_sealed/_install.py`):

1. Build the `gtopt-scripts` wheel (`uv build`, `SOURCE_DATE_EPOCH`), or
   take a given, already verified wheel (`--wheel`).
2. Install the lock with `uv pip install --target <prefix>/lib
   --require-hashes --no-deps --only-binary :all:`. Then
   install the gtopt wheel the same way, by its sha256. `--no-deps` is
   explicit, because `--require-hashes` alone does not imply it [16]. On
   an air-gapped host, `--wheelhouse DIR` adds `--no-index --find-links`.
3. Remove the installer-generated console scripts (`lib/bin`). They would
   start Python without isolation.
4. Compile every module to **checked-hash `.pyc`** (PEP 552 [14]). The
   interpreter validates each `.pyc` against the hash of its `.py`, so
   the code that runs is the code of the listed source file.
5. Write one launcher per tool, `#!<python> -IBS`:
   - `-I`: isolated (ignores `PYTHON*` variables; no user site; no script
     dir or cwd on `sys.path`, because `-I` implies `-P` from 3.11 [15]);
   - `-B`: no bytecode writes;
   - `-S`: no `site`, so **no `.pth` file of any package is ever
     executed** [13].
6. Write `share/gtopt-python/sealed.json`. It records the interpreter's
   real path and SHA-256, the pinned `GTOPT_BIN`, `require_signature`,
   and the wheel and lock hashes.
7. Normalise ownership and modes: root-owned when run as root;
   directories and launchers 0755, files 0644.
8. Write `sealed-manifest.json` (in-toto Statement, one subject per file)
   and `SEALED-SHA256SUMS`, then sign both with `minisign` when a key is
   given.
9. Verify the result as a launcher would.

The prefix must be new or empty. To upgrade, install side by side and
switch a symlink or mount, so a half-written tree is never live.

### 4.3 Start-up verification

Before it imports the tool, every launcher (`gtopt_sealed._runtime.run`)
checks, in order:

1. **No dynamic-loader injection.** `LD_PRELOAD`, `LD_AUDIT` and
   `LD_LIBRARY_PATH` must be unset.
2. **Launcher mode.** The interpreter must run isolated and without
   `site`.
3. **Tree.** The whole tree is re-hashed against the manifest. A modified,
   missing or added file, a symlink, a special file, or a group- or
   other-writable entry is refused.
4. **Signature.** The manifest signature is checked with the keys of the
   **system** trust dir (`/etc/gtopt/release_keys.d`). The environment
   override is honoured only when it names a root-owned directory nobody
   else may write; a path inside the tree is never used.
   - Without trusted keys, the state is `unverified`. This is accepted
     unless `--require-signature` was given at install time.
   - A bad signature is always refused.
5. **Interpreter and gtopt binary.** The running interpreter must match
   the recorded SHA-256. `GTOPT_BIN` is set to the recorded gtopt, and a
   different `GTOPT_BIN` is refused.

A refusal prints `REFUSING TO RUN <tool>` with the reasons and exits with
status **3**. Until the signature step, everything runs on the standard
library; PyNaCl is imported only after the tree that contains it has
been verified.

`gtopt-verify-install [--prefix P] [--require-signature] [--json]` prints
the full report (exit 0 / 1 / 2). The sums file also checks with plain
`sha256sum -c share/gtopt-python/SEALED-SHA256SUMS`, which is the
independent verifier for when the Python verifier itself is suspect (T1
against `gtopt_sealed`).

Cost: a full install holds about 25 000 files (about 750 MB, mostly
numpy/pandas/pyarrow/scipy). They are re-hashed by up to 8 forked
processes, which takes under a second of wall time on a warm cache on a
CPU without SHA extensions. A single process takes several seconds. This
is negligible beside a solve, and it is paid at every launcher start.

## 5. Building at the site

A gtopt with a **proprietary** solver (CPLEX, Gurobi, MindOpt, cuOpt)
is **never published**, and public CI never builds one. The vendor's library
is never linked into gtopt and never shipped by the project: passing it on
is redistribution, which needs the vendor's runtime or redistribution
licence [19]. The site installs the **vendor library** with the vendor's
installer and **builds the gtopt plugin** for it, and both files are
hashed into the **site-signed** install manifest. The sealed gtopt then
verifies and loads them like any other plugin ([§3.2](#32-verified-plugin-loading)).

**On-demand site package.** The simplest path is the release packaging
script on the site's own normal build, with `--site`
(`GTOPT_SEALED_PUBLISH=OFF`): every plugin that build produced, the
proprietary ones included, is packaged with the libraries it loads,
listed in the manifest, signed with the site key, loaded from the
installed tree and smoke-solved on IEEE 9-bus with each solver. Nothing
is compiled again (exit 3 otherwise). The result is for that site only
and is **never redistributed**:

```bash
cmake -S all -B build-site -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCPLEX_ROOT_DIR=/site/vendor/cplex          # what the site has
cmake --build build-site
tools/package_sealed_release.sh --site --build-dir build-site \
  --name gtopt-site-sealed --out dist --sign-key /site/keys/gtopt-site.key \
  --runtime-lib "$(find build-site -name 'libspdlog.so.1.*' | head -n1)"
tar --zstd -xf dist/gtopt-site-sealed.tar.zst -C /opt   # as root
```

The same can be done by hand:

```bash
# Site-provided paths come in as CMake variables; nothing is hard-coded.
cmake -S all -B build-site -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DGTOPT_SEALED=ON \
  -DCPLEX_ROOT_DIR=/site/vendor/cplex \
  -DGTOPT_SEALED_EXTRA_LIBS="/site/vendor/cplex/bin/x86-64_linux/libcplex<ver>.so"
cmake --build build-site && cmake --install build-site --prefix /opt/gtopt
# install-manifest.json now lists bin/gtopt, every libgtopt_*.so plugin
# (libgtopt_solver_cplex.so included) and lib/gtopt/plugins/libcplex<ver>.so
minisign -S -s /site/keys/gtopt-site.key \
  -m /opt/gtopt/share/gtopt/install-manifest.json
install -m 0644 /site/keys/gtopt-site.pub /etc/gtopt/release_keys.d/
/opt/gtopt/bin/gtopt --solvers   # cplex listed; "Sealed gtopt: ... verified"
```

`GTOPT_SEALED_EXTRA_LIBS` names each library by the file name the plugin
asks for (its `DT_NEEDED` soname); the resolved file is installed under
that name. A vendor library that `dlopen`s further libraries of its own
loads them outside gtopt's verification (residual risk of
[§3.2](#32-verified-plugin-loading)); keep the vendor installation
root-owned and read-only.

Rules:

- **Licence files and credentials are never committed, never bundled,
  and never listed in the manifest.** This covers licence files,
  `access.ilm`, `gurobi.lic`, tokens and licence-server addresses. The
  manifest lists only the files the install tree holds. A licence the
  solver needs at run time comes from the environment of the service
  (for example `EnvironmentFile=` in the unit), kept outside the sealed
  tree.
- The install is signed with the **site's** key, not a gtopt release key.
  The site's public key goes into the site's trust dir.
- The licence gate refuses a proprietary backend in
  `GTOPT_SEALED_SOLVERS` (static variant) in every configuration, and
  `GTOPT_SEALED_PUBLISH=ON` makes a publication pipeline fail at
  configure time and again at test time through the symbol scan.
- A site may build the static variant (`GTOPT_STATIC_BUILD=ON`, optionally
  `GTOPT_STATIC_LIBC=ON` with built-in solvers only) for its own use.

Public releases carry what the release build produced (HiGHS today).
**CLP/CBC at a site**: install `coinor-libcbc-dev` and build; the `osi`
plugin is built when COIN-OR is found, and `--site` (or the manual path)
packages it with the COIN-OR libraries it loads, all hashed into the
site-signed manifest and verified like any plugin. The static variant builds them in
(`GTOPT_SEALED_SOLVERS=highs;osi`, licence note in [§10](#10-licences)).

## 6. Install and verify runbook

1. **Receive.** Get the sealed release asset
   `gtopt-<tag>-linux-x86_64-sealed.tar.zst`, its `.minisig`, `SHA256SUMS`
   and the gtopt-scripts wheel plus the wheelhouse. Check the signatures
   on an offline machine with the published release key
   (`minisign -Vm`).
2. **Keys.** Install the release key, or the site key for a site build,
   with `install -d -m 0755 -o root /etc/gtopt/release_keys.d` and
   `install -m 0644 -o root key.pub /etc/gtopt/release_keys.d/`.
3. **gtopt.** Unpack to `/opt/gtopt` as root, then run
   `/opt/gtopt/bin/gtopt --solvers` and expect the solvers listed, no
   `[sealed build]` refusal and the line
   `Sealed gtopt: plugins load only after verification against the
   install manifest ... (signature: verified ...)`.
4. **Python.** Run
   `tools/sealed_python_install.sh --prefix /opt/gtopt-python --wheel
   gtopt_scripts-*.whl --wheelhouse ./wheels --gtopt-bin /opt/gtopt/bin/gtopt
   --require-signature --sign-key <key>`. Alternatively, install
   unsigned on a staging host and sign the manifest there.
5. **Freeze.** Make both trees read-only ([§9](#9-what-remains-the-operators-job)).
6. **Verify.** Run `gtopt-verify-install --require-signature` and expect
   `OK` with `signature: verified`. Also run
   `cd /opt/gtopt-python && sha256sum -c share/gtopt-python/SEALED-SHA256SUMS`.
7. **Record the baseline.** Keep the manifest hashes in the configuration
   management system (NERC CIP-010 R1 baseline [5]). Re-run step 6
   periodically and after every change window (R2.1: at least every 35
   days).
8. **Upgrade.** Install the new version side by side, verify it, then
   switch over. Never edit a sealed tree in place.

## 7. Running it: systemd

[`examples/gtopt-sealed-run.service`](examples/gtopt-sealed-run.service)
is a template unit:

- it runs `gtopt-verify-install --require-signature` before each run;
- it runs `run_gtopt --verify-binary`;
- `ProtectSystem=strict` leaves one writable run directory;
- `NoExecPaths=/` plus `ExecPaths=` restricts execution to the sealed
  trees and the interpreter;
- `MemoryDenyWriteExecute=yes` blocks writable-and-executable memory,
  with `InaccessiblePaths=/dev/shm` and `SystemCallFilter=~memfd_create`
  closing the usual ways around it;
- it has no capabilities, `NoNewPrivileges` and no network;
- `UnsetEnvironment=` drops the `LD_*`, `GTOPT_PLUGIN_DIR` and
  `PYTHON*` variables; `GTOPT_SEALED_REQUIRE_SIGNATURE=1` (the default
  since 1.5.0, set explicitly) refuses every plugin unless a trusted key
  verifies the install manifest.

Check the unit with `systemd-analyze security` [12].

## 8. Mapping to standards

| Standard | Requirement | Where it is met |
|----------|-------------|-----------------|
| IEC 62443-3-3 [1] | SR 3.4 Software and information integrity; SR 3.2 Malicious code protection | §3.4, §4.3 (detect unauthorised changes); §3.2 (only verified code loaded) |
| IEC 62443-4-2 [1] | CR 3.4 RE(1) authenticity of software, RE(2) automated notification; EDR/HDR 3.12–3.14 (provisioning roots of trust, integrity of the boot/software) | Signed manifests, trust dir; exit 3 + journal; §9 (Secure Boot, dm-verity) |
| IEC 62443-4-1 [2] | SM-6 file integrity; SUM-4 security update delivery (integrity-verifiable) | Signed releases, SBOM, side-by-side upgrade |
| NIST SP 800-82r3 [3] | §5.2.5.1 application allowlisting; SI-7(1), (2), (5), (15) in the OT overlay; config management via SP 800-128 | `ExecPaths=`, IMA; start-up and periodic integrity checks; refusal on violation; signed code |
| NIST SP 800-218 SSDF [6] | PS.1 protect code, PS.2.1 integrity verification for acquirers, PS.3.2 provenance (SBOM), PW.6 compiler/build settings | Signed manifests + SUMS; CycloneDX SBOM; hardening + reproducible flags |
| NERC CIP-010-4 [5] | R1.1/R1.2 baseline and change authorisation; R1.6.1/R1.6.2 verify source identity and software integrity before install; R2.1 monitor every 35 days | Runbook §6 steps 1, 6, 7 |
| 10 CFR 73.54 / NRC RG 5.71 Rev. 1 [4] | Protection of digital assets; integrity verification; configuration management | Same controls; the licensee's cyber-security plan decides the level |
| IAEA NSS 17-T Rev. 1 [4] | Para 6.35(d) software signing and hash verification; paras 7.44–7.45 configuration management | Signed manifests; baseline + side-by-side upgrades |
| SLSA v1.0 [8] | Provenance (build L1/L2); hardened builder (L3) | in-toto/SLSA provenance in both manifests; reproducible flags; L3 is a property of the builder |

The mapping to IEC 62443 security levels (SL-C) depends on the whole
system and is not claimed here.

## 9. What remains the operator's job

The software detects tampering. **Preventing it is the platform's job:**

- **Read-only trees.** Root-owned, mounted read-only (a separate
  partition, or `mount --bind -o ro`), or `chattr +i` [17]. `chattr +i`
  needs `CAP_LINUX_IMMUTABLE` to undo, so it slows root down but does not
  stop root.
- **Kernel-enforced integrity.** dm-verity for an image of the install
  partition, or fs-verity/composefs for files. With IMA appraisal
  (`ima_appraise=enforce`, files signed with `evmctl ima_sign`), the
  kernel refuses to execute or read a modified file even for root, which
  closes the T1 gap of §1 [17].
- **Secure Boot / measured boot**, so that the kernel enforcing the above
  is itself trusted.
- **Key management.** Keep the release and site signing keys offline (or
  in an HSM) and rotate them; use `revoked.list` in the trust dir for
  compromised keys.
- **Monitoring.** Run `gtopt-verify-install` and `gtopt --verify-binary`
  on a schedule, send exit statuses and the journal to the SIEM, and
  alert on status 3.
- **Patching.** Published binaries use the distribution's glibc and get
  its updates. In a static site variant, Arrow, zstd and the built-in
  solvers (and glibc, with `GTOPT_STATIC_LIBC=ON`) are fixed only by a
  rebuild: watch their advisories (the SBOM lists the versions). A
  solver library update in a sealed install changes its hash, so it is a
  re-install with a new signed manifest, never an in-place update.
- **Licence obligations** of [§10](#10-licences).

## 10. Licences

| Component | Licence | Static-link note |
|-----------|---------|------------------|
| gtopt | AGPL-3.0-or-later (or commercial) | Source offer as for any AGPL binary |
| HiGHS | MIT | Keep notice |
| COIN-OR CLP/CBC/Osi/CoinUtils/Cgl | EPL-2.0 | Not in the public assets (the release runner installs no COIN-OR; publishing it needs the review below). Site builds load it as a plugin (dynamic libraries packaged with it), so the core binary does not combine with it. Building it **into** a static binary needs **legal review** against gtopt's Solver Plugin Exception (`LICENSE-EXCEPTION`) and EPL-2.0 §3 (source availability of the EPL parts) before such a binary is distributed [18] |
| Apache Arrow/Parquet, Thrift | Apache-2.0 | Keep NOTICE |
| zstd, lz4, snappy, brotli, zlib, bzip2 | BSD / zlib-style | Keep notices |
| glibc | LGPL-2.1-or-later | Dynamic in every published binary. Static (`GTOPT_STATIC_LIBC=ON`, site-only): §6, let users relink [18] |
| libstdc++, libgcc, libgfortran | GPL-3.0 + GCC Runtime Library Exception 3.1 | libstdc++/libgcc dynamic; libgfortran static only in the static variant (COIN-OR's LAPACK). The exception covers it [18] |
| LAPACK / reference BLAS | BSD-3-Clause | Keep notice |
| CPLEX, Gurobi, MindOpt | Proprietary | **Never linked in, never redistributed**; installed by the site as verified plugins ([§5](#5-building-at-the-site)) |

The SBOM `share/gtopt/gtopt.cdx.json` of a static build lists the linked
components and their licences.

## 11. Why no frozen (PyInstaller / Nuitka) build

Freezing was evaluated and **rejected as the integrity mechanism**:

- PyInstaller and Nuitka *onefile* executables unpack themselves into a
  temporary directory (`_MEI…`, or a cache dir) at every start and run
  from there [20, 21]. That directory is writable and is not covered by
  any manifest, which is the T1/T2 problem moved to `/tmp`. shiv unpacks
  to `~/.shiv` in the same way.
- PyInstaller removed its bytecode encryption in 6.0 [20]. Freezing is
  obfuscation, not tamper resistance. A frozen file still needs an
  external signature check, which the manifest already provides for the
  plain tree.
- PyOxidizer (in-memory imports) is unmaintained [22].
- *onedir* builds are a plain tree again. The sealed install gives the
  same property with standard wheels, the CI-tested dependency versions
  and a verifiable `.py` per `.pyc`.

A Nuitka *standalone* (onedir) build installed into a sealed,
manifest-covered tree would be compatible with this design. It brings no
integrity gain, and it adds a compiler toolchain and a C build of every
converter to the trusted computing base. It stays an owner decision if
start-up time or source confidentiality ever matter.

## 12. References

1. IEC 62443-3-3:2013 *System security requirements and security levels*;
   IEC 62443-4-2:2019 *Technical security requirements for IACS
   components* (CR 3.4, EDR/HDR 3.12–3.14).
2. IEC 62443-4-1:2018 *Secure product development lifecycle requirements*
   (SM-6, SUM-4).
3. NIST SP 800-82 Rev. 3, *Guide to Operational Technology (OT)
   Security*, 2023, §5.2.5.1 and Appendix F (OT overlay, SI-7).
   <https://doi.org/10.6028/NIST.SP.800-82r3>
4. US NRC Regulatory Guide 5.71 Rev. 1, *Cyber Security Programs for
   Nuclear Power Reactors*, Feb. 2023 (ML22258A204), implementing
   10 CFR 73.54; IAEA Nuclear Security Series No. 17-T (Rev. 1),
   *Computer Security Techniques for Nuclear Facilities*, 2021.
5. NERC CIP-010-4, *Configuration Change Management and Vulnerability
   Assessments* (R1.1, R1.2, R1.6, R2.1).
6. NIST SP 800-218, *Secure Software Development Framework v1.1*, 2022.
   <https://doi.org/10.6028/NIST.SP.800-218>
7. Reproducible Builds, `SOURCE_DATE_EPOCH` specification and
   `-ffile-prefix-map`. <https://reproducible-builds.org/specs/source-date-epoch/>
8. SLSA v1.0, *Build levels* and *Provenance*. <https://slsa.dev/spec/v1.0/>
9. glibc manual / FAQ on static linking (NSS, iconv and `dlopen` in
   static programs); `-static-pie` since glibc 2.27.
10. musl libc, *Functional differences from glibc* (thread stack size,
    `dlclose`). <https://wiki.musl-libc.org/functional-differences-from-glibc.html>
11. `ld.so(8)`: the dynamic loader and its `LD_*` variables do not
    apply to statically linked programs.
12. `systemd.exec(5)`, `systemd.resource-control(5)`,
    `systemd-analyze(1)` (`security`).
13. Python documentation, `site` module: lines of `.pth` files that
    start with `import` are executed (deprecated in 3.15).
14. PEP 552, *Deterministic pycs* (checked/unchecked hash-based `.pyc`).
15. Python documentation, command line: `-I` implies `-E -P -s`
    (`-P` from 3.11); `-S`; `-B`.
16. pip documentation, *Secure installs* (`--require-hashes`,
    `--no-deps`, `--only-binary`).
17. `chattr(1)`; Linux kernel docs: dm-verity, fs-verity, IMA/EVM
    (`evmctl`), composefs.
18. GNU LGPL-2.1 §6; Eclipse Public License 2.0 §3.1; GCC Runtime
    Library Exception 3.1; gtopt `LICENSE-EXCEPTION` (Solver Plugin
    Exception).
19. IBM ILOG CPLEX licence terms: redistribution requires a separate
    runtime licence.
20. PyInstaller documentation, *Operating mode* (onefile `_MEI` temp
    dir) and 6.0 changelog (removal of bytecode encryption).
21. Nuitka user manual, *onefile* mode (extraction to a temporary
    directory).
22. PyOxidizer project status (author's note on maintenance, 2024).
