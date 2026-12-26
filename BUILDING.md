# Building GTOpt from Source

This guide provides detailed instructions for building GTOpt from source,
including dependency installation, build configuration, and verification steps.

## Table of Contents

- [One-line installer](#one-line-installer)
- [Dependencies](#dependencies)
- [Installing Dependencies](#installing-dependencies)
  - [Ubuntu/Debian](#ubuntudebian)
  - [macOS](#macos)
  - [Windows (MinGW-w64, MSYS2 UCRT64)](#windows-mingw-w64-msys2-ucrt64)
  - [Other Linux Distributions](#other-linux-distributions)
- [Building Everything (Unified)](#building-everything-unified)
- [Building the Standalone Binary](#building-the-standalone-binary)
  - [Sealed build](#sealed-build)
- [Installing](#installing)
  - [Release assets](#release-assets)
- [Building and Running Tests](#building-and-running-tests)
- [Formatting and Linting](#formatting-and-linting)
- [Troubleshooting](#troubleshooting)

## One-line installer

`install.sh` (repository root) installs gtopt on Ubuntu 24.04+ and
Debian 13+ (x86_64, arm64) into **one self-contained directory**,
`GTOPT_HOME`: `~/opt/gtopt` for a user, `/opt/gtopt` as root or with
`--system` (`--prefix DIR` or an exported `$GTOPT_HOME` choose another).
gtopt, the HiGHS / cuOpt it builds, the solver-tool links, the Python
tools venv and launchers all go there, nothing into `~/.local` or
`/usr/local`; then it adds one marked block to your shell's rc file that
sources `$GTOPT_HOME/env` (`env.csh`, `env.fish`).  Layout, env scripts,
shell setup, `--uninstall` and the migration from the old `~/.local`
layout: [docs/install-layout.md](docs/install-layout.md).  It installs the
fast way when it can:

- **Prebuilt release** (about a minute): on Ubuntu LTS (24.04 or newer)
  x86_64, native or WSL, when only HiGHS and CBC/CLP are selected (the
  release bundles exactly those), it downloads the latest release
  tarball, checks it against `SHA256SUMS`, verifies the minisign
  signature of `SHA256SUMS` with the release key when `minisign` is
  installed (a missing or wrong signature is refused; without `minisign`
  it says that nothing was verified; `GTOPT_RELEASE_PUBKEY` sets the key
  of a fork used through `GTOPT_RELEASE_REPO`), unpacks it into
  `PREFIX/opt/gtopt-<version>-linux-x86_64` and links `PREFIX/bin/gtopt`.
- **Source build** otherwise, or with `--from-source`, `--ref`, `--repo`
  or `--with-tests`: apt dependencies, Apache Arrow, the solvers, a
  Release build of the standalone binary and `cmake --install`.  It
  compiles with every CPU, capped at one job per 2 GiB of available
  memory (`--jobs N` overrides), and links with lld (installed when
  missing; HiGHS's own source build uses it too).

The test suite is **not** run by default.  `--with-tests` also builds and
runs the C++ unit tests after a source build (about an hour on 4 cores).

```bash
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash
curl -fsSL .../install.sh | bash -s -- --python          # + Python tools
curl -fsSL .../install.sh | bash -s -- --system          # /opt/gtopt (sudo)
curl -fsSL .../install.sh | bash -s -- --no-shell-setup  # rc left alone
curl -fsSL .../install.sh | bash -s -- --prefix ~/opt/gtopt-1.5.1  # side install: rc left alone
curl -fsSL .../install.sh | bash -s -- --prefix ~/opt/gtopt-1.5.1 --shell-setup rc  # ... and make it the default
curl -fsSL .../install.sh | bash -s -- --all       # every repository, from source
curl -fsSL .../install.sh | bash -s -- --help      # all options
curl -fsSL .../install.sh | bash -s -- --dry-run   # show the plan only
```

**Every repository from source.**  `--all` downloads, builds and installs
the repositories of the project in dependency order:

| # | Repository | Version | Installed |
|---|------------|---------|-----------|
| 1 | `gtopt-lu` | tag and commit pinned in `CMakeLists.txt` | compiled into 2 and 3 |
| 2 | `HiGHS-dse` | tag and commit pinned in `tools/highs_pin.sh` | `lib/libhighs*` |
| 3 | `gtopt` | `--ref` (default `master`) | `bin`, plugins, Python tools |
| 4 | `gtopt-dynamics` | `--dynamics-ref` (default `main`) | `bin/gtopt_dyn`, `bin/gtopt_oracle`, `share/gtopt-dynamics` |
| 5 | `gtopt-cases` | commit pinned in `tools/cases.lock` | `share/gtopt-cases` |

`gtopt-dynamics` names the gtopt commit it was tested with
(`gtopt.lock`).  When that is another commit than the gtopt just built, it
compiles its own copy of the locked one, and its plugin for gtopt is not
installed.  `--with-dynamics` and `--with-cases` add only that part.  A
second run updates each checkout and rebuilds what changed.

With `--python` the Python tools go into their own venv
(`$GTOPT_HOME/share/gtopt/venv`) and get **isolated launchers** in
`$GTOPT_HOME/bin`: each runs `<venv>/bin/python3 -I`, so `PYTHONPATH`, the
user site-packages and the current directory can never shadow gtopt's
packages, and the tools run this install's `gtopt`, never one found on
`PATH`.  `GTOPT_ALLOW_EXTERNAL_PYTHON=1` opens one run and
`--open-launchers` writes the old, open launchers; both warn.
`install.sh --check` reports stray gtopt distributions in the user or
system site-packages (a stale `pip --user` copy shadowed the tools once)
and open launchers left by an older install (closed by default,
[docs/security.md](docs/security.md#closed-by-default)).

Re-running a source build updates the checkout (`~/.cache/gtopt/src`) and
rebuilds incrementally.  When a commercial solver is found or an NVIDIA GPU
is present, the default selection includes it, so the installer builds
from source; `--solvers highs,cbc` keeps the prebuilt path.

### Solver selection

| Invocation | Solver plugins built |
|------------|----------------------|
| (default) | HiGHS + CBC/CLP (installed if missing), every commercial solver found, cuOpt if an NVIDIA GPU is present |
| `--solvers highs,cbc,cplex` | exactly the listed ones; all others disabled (and their old plugins removed from the prefix) |
| `--solvers all` | HiGHS, CBC/CLP, SCIP, cuOpt (GPU only) + every commercial solver found |
| `--without scip,cuopt` | default or `all` minus the listed ones |

Names: `highs`, `cbc` (also `clp`/`osi`: one plugin serves CBC and CLP),
`scip`, `cuopt`, `cplex`, `gurobi`, `mindopt`.  `--solver` is accepted as
an alias of `--solvers`; `--no-highs` (deprecated) = `--without highs`;
`--no-cuopt` = `--without cuopt`.  Listing a solver in `--solvers` and
excluding it with `--without`/`--no-*` is an error.

How each solver is obtained:

- **HiGHS**: apt `libhighs-dev` where packaged (Debian 13, Ubuntu 25.04+),
  otherwise HiGHS is built from source into the prefix.
- **CBC/CLP**: apt `coinor-libcbc-dev`.
- **SCIP**: the official SCIP Opt Suite `.deb` for the release
  (github.com/scipopt/scip releases), unless `SCIP_ROOT_DIR` is set or
  SCIP is already installed.
- **cuOpt** (NVIDIA GPU detected via `nvidia-smi` or
  `/proc/driver/nvidia`): the PyPI wheel `libcuopt-cu13` (driver CUDA
  13+) or `libcuopt-cu12`, in a dedicated venv `PREFIX/lib/gtopt/cuopt`;
  (~3.5 GB with its CUDA libraries; pinned to `==26.10.1`; the headers
  and C API come from the `libcuopt_mathopt` wheel that `libcuopt`
  pulls in, and `FindCuOpt.cmake` searches both layouts).  An existing
  install (`CUOPT_HOME`, or `libcuopt_mathopt`/`libcuopt` importable)
  is reused.
  Without a GPU cuOpt is skipped with one info line.
- **CPLEX / Gurobi / MindOpt** are never installed; they are detected
  (newest version wins) and passed to the build:

  | Solver | Searched in | Override |
  |--------|-------------|----------|
  | CPLEX | `$CPLEX_STUDIO_DIR*`, `/opt/ibm/ILOG/CPLEX_Studio*/cplex`, `~/opt/ibm/ILOG/...`, `~/ibm/ILOG/...`, `cplex` on `PATH` | `CPLEX_ROOT_DIR` |
  | Gurobi | `/opt/gurobi*/linux64`, `~/opt/gurobi*/linux64`, `~/gurobi*/linux64`, `gurobi_cl` on `PATH` | `GUROBI_HOME` |
  | MindOpt | `/opt/mindopt/*/linux64-*`, `~/opt/mindopt/*/linux64-*`, `~/mindopt/*/linux64-*` | `MINDOPT_HOME` |

  `--no-detect` skips the search and only honours the variables.  Pass
  them to `bash`, not to `curl`:
  `curl -fsSL .../install.sh |
  CPLEX_ROOT_DIR=/opt/ibm/ILOG/CPLEX_Studio2211/cplex bash`.

### Optional NLP plugin: Ipopt (AC-OPF)

`model_options.ac_opf_solver = ipopt` (docs/methods/ac-opf.md) uses the
NLP plugin `libgtopt_nlp_ipopt.so`, built when CMake finds Ipopt >= 3.14
through pkg-config (`coinor-libipopt-dev` on Debian/Ubuntu, or a source
build pointed to by `-DIPOPT_ROOT_DIR=<prefix>`); `-DGTOPT_DISABLE_IPOPT=ON`
skips it.  Ipopt is EPL-2.0: it is linked only into the plugin and loaded
at run time like the LP plugins (same search path, listed by `--solvers`
under "NLP solvers").  Without it, `ac_opf_solver = ipopt` warns and runs
the SLP route.

The distribution package builds Ipopt with MUMPS.  Ipopt serialises the
MUMPS calls of a process behind one mutex, so concurrent AC-OPF solves
are correct but their factorisations run one at a time.  For many
concurrent solves build Ipopt with SPRAL (thread-safe; METIS 4 or 5)
from the COIN-OR ThirdParty-Metis / ThirdParty-Mumps and SPRAL sources:

```bash
# ThirdParty-Metis, ThirdParty-Mumps, SPRAL (meson -Dlibmetis_version=4),
# then Ipopt --with-spral --prefix=$HOME/.local/opt/ipopt-3.14.19
cmake -S all -B build -DIPOPT_ROOT_DIR=$HOME/.local/opt/ipopt-3.14.19 ...
```

The installer's selection logic is covered by `tools/test_install_sh.sh`
(fake directory trees and a fake `nvidia-smi`); `.github/workflows/install.yml`
runs it and the full installer in clean containers.

## Dependencies

| Dependency | Minimum Version | Purpose | Ubuntu Package |
|-----------|----------------|---------|----------------|
| GCC | 14+ | C++26 compiler (CI fallback) | `gcc-14 g++-14` |
| Clang | 21+ | C++26 compiler (CI primary) | see install script below |
| CMake | 3.31+ | Build system | `cmake` (or [cmake.org](https://cmake.org/download/)) |
| Ninja | 1.10+ | Fast build system (recommended) | `ninja-build` |
| Boost | 1.70+ | Container library | `libboost-container-dev` |
| Apache Arrow / Parquet | **26.x, pinned** (audited 26.0.1, `tools/dep_audit.lock`) | Parquet I/O | `libarrow-dev=26.0.1-*` `libparquet-dev=26.0.1-*` or conda `libarrow=26.*` |
| COIN-OR CBC/CLP | 2.10+ | LP/MIP solver | `coinor-libcbc-dev` |
| HiGHS | 1.5+ | LP/MIP solver (optional) | build from source (see below) |
| spdlog | **1.17.0, CPM-pinned** (built from source as `libspdlog.so.1.17`, `SPDLOG_USE_STD_FORMAT`) | Logging | fetched by CPM at configure time (`libspdlog-dev` is not used for the build) |
| jemalloc | 5.0+ | Multi-thread malloc (eliminates glibc arena fragmentation; ~60% peak-RSS reduction on SDDP runs) | `libjemalloc-dev` |
| lld | 14+ | Fast linker (auto-detected) | `lld` |
| tectonic | 0.15+ | White paper PDF (optional) | `curl -fsSL https://drop-sh.fullyjustified.net \| sh` |
| zstd / lz4 / snappy | libzstd **≥ 1.6.0, or a distro build carrying the CVE-2026-124851 patch** (e.g. Ubuntu 26.04 `1.5.7+dfsg-3ubuntu0.1`) | Compression (LP snapshots, Parquet) + `zstd`/`lz4` CLIs used by scripts | `libzstd-dev zstd liblz4-dev lz4 libsnappy-dev` |
| libsodium | 1.0.18+ | Ed25519 verification of signed run policies (`--policy`, docs/security.md) | `libsodium-dev` |
| lcov | — | C++ coverage reports | `lcov` |
| Graphviz | 2.40+ | `gtopt_diagram` rendering (`dot`, `neato`); its tests skip without it | `graphviz` (+ `libgvplugin-neato-layout8` on Ubuntu 26.04+) |
| cairo | — | SVG→PNG via `cairosvg` (scripts) | `libcairo2-dev` |
| mdbtools | — | `cen2gtopt` / `plexos2gtopt` read MS Access `.accdb` | `mdbtools` |
| clang-tidy | 23 | Pre-commit tidy; CI `clang-tidy.yml` runs 23 (`tools/run_tidy.sh` picks the newest installed) | apt.llvm.org `clang-23 clang-tidy-23` |
| ctcache | pinned | clang-tidy result cache for `tools/run_tidy.sh` | `bash tools/install_ctcache.sh` |
| Python tools | see `scripts/pyproject.toml` | ruff, ty (exact pin), actionlint, shellcheck, pre-commit | `uv tool install <name>` (fallback `pip install --user`) |
| Python test/lint env | see `scripts/pyproject.toml` | pylint, mypy, pytest(-cov,-xdist) + scripts deps (pandas, pyarrow, numpy, pynacl: also needed by the integration-test validators) | `uv pip install -e "./scripts[dev]"` |
| pandas, pyarrow, numpy, pynacl | see `scripts/pyproject.toml` | **required by the integration tests** (`-DGTOPT_BUILD_INTEGRATION_TESTS=ON`) | `bash tools/setup_sandbox.sh` (user site when the system Python is read-only), or the `scripts[dev]` environment above |
| Doxygen + TeX Live | — | API docs; white paper via `latexmk` (optional, alt. to tectonic) | `bash tools/setup_sandbox.sh --with-docs` |
| Julia | 1.10+ | `tools/*.jl` golden generators (optional) | `bash tools/setup_sandbox.sh --with-julia` |
| KLU / SuperLU / Eigen | SuiteSparse 7, SuperLU 5+, Eigen 3.3+ | Optional sparse LU backends of the AC power flow (`ac_check_linear_solver`); the builtin LU is always there and is the `auto` choice | `bash tools/setup_sandbox.sh --with-sparse-lu` (`libsuitesparse-dev libsuperlu-dev libeigen3-dev`) |

**libzstd and CVE-2026-124851.**  The streaming decoder of libzstd
< 1.6.0 can expose uninitialised memory on malformed input.  gtopt's own
code only calls the one-shot `ZSTD_compress` / `ZSTD_decompress` on its
checksummed snapshots, but Arrow/Parquet links the system `libzstd.so.1`
for user Parquet input, and the release tarballs use the host's library.
Use a distro libzstd that carries the CVE patch (Ubuntu 26.04
`1.5.7+dfsg-3ubuntu0.1` does; Ubuntu 25.10 `1.5.7+dfsg-1build2` does
not) or zstd ≥ 1.6.0; check with `dpkg -s libzstd1 | grep Version` or
`pkg-config --modversion libzstd`.

`bash tools/setup_sandbox.sh --check` lists what is missing on the current
host (and the exact install commands) without installing anything.

**LP Solver Backends**: gtopt loads LP solver backends as dynamic plugins at
runtime. The default is auto-detected by priority: CPLEX > HiGHS > MindOpt >
CBC > CLP (Gurobi, SCIP and cuOpt are opt-in via `--solver`).
Installing `coinor-libcbc-dev` provides CLP/CBC. HiGHS must be built from
source on Ubuntu 24.04 (it is available via apt starting with Ubuntu 25.04).
Use `--solvers` to list available backends, or
`--solver highs` to select a specific one. `GTOPT_PLUGIN_DIR` adds a
plugin directory inside the install prefix or the build tree; one outside
it is ignored with a warning unless `--allow-external-plugins` (or
`GTOPT_ALLOW_EXTERNAL_PLUGINS=1`) is given (closed by default,
[docs/security.md](docs/security.md#closed-by-default)).

**Sparse LU backends** (AC power flow): the sparse LU is the library
[gtopt-lu](https://github.com/gtopt-community/gtopt-lu) (namespace
`gtlu`, MIT OR Apache-2.0), fetched by CPM at the commit pinned in
`CMakeLists.txt` (commit `fb7e9ba1a6b6`, gtopt-lu 0.4.0;
`-DGTOPT_LU_SOURCE_DIR=<checkout>`
builds a local checkout instead); `include/gtopt/sparse_lu.hpp` is its
gtopt adapter: a backend-independent layer (analyze → shareable
`Symbolic`, per-thread `Numeric` factor / refactor / solve).  The builtin LU is compiled in and is
what `ac_check_linear_solver = auto` picks; it matched or beat the external
backends in the bake-off (docs/planning-options.md), so those are
**opt-in** and none is built by default.  Ask for them at configure time:

| CMake option (default `OFF`) | Backend | Package |
|------------------------------|---------|---------|
| `-DGTOPT_SPARSE_LU_KLU=ON` | plugin `libgtopt_sparse_lu_klu.so` (SuiteSparse KLU, LGPL-2.1+, dynamically linked) | `libsuitesparse-dev` |
| `-DGTOPT_SPARSE_LU_SUPERLU=ON` | plugin `libgtopt_sparse_lu_superlu.so` (SuperLU, BSD) | `libsuperlu-dev` |
| `-DGTOPT_SPARSE_LU_EIGEN=ON` | Eigen SparseLU compiled into gtopt-lu (its `GTLU_EIGEN`; MPL-2.0, header-only; a plugin would only wrap headers) | `libeigen3-dev` |

`tools/setup_sandbox.sh --with-sparse-lu` installs the three packages and,
with `--configure` / `--build`, passes the three options.  An option set
`ON` whose library is not found stops the configure with the package to
install.  A build dir configured before the default became `OFF` keeps
`ON` in its cache: pass `=OFF` (or use a fresh dir) to drop a backend.
The plugins are found on the LP solver plugins' path (`<exe>/../lib/gtopt/plugins`, the build tree, `$GTOPT_PLUGIN_DIR` inside the own tree; [solvers.md](docs/solvers.md#plugin-search-path));
`gtopt --list-linear-solvers` shows what a binary can use.

**gtopt-lu's own tests** (`-DGTOPT_TEST_GTLU`, default `ON` when gtopt's
tests are built, i.e. `GTOPT_BUILD_TESTS`; `OFF` for `install.sh` and
library-only builds): builds the doctest suite of the pinned gtopt-lu
(its `GTLU_BUILD_TESTS`, with `GTLU_WARNINGS_AS_ERRORS` kept `OFF`) and
labels its ctest entries `gtlu` and `slow` (`gtlu_tests`,
`gtlu_band_alloc_test`, `gtlu_alloc_tests`, `gtlu_test_*`), so a plain
`ctest` (CI included) runs exactly the tests of the pinned commit and a
repin that breaks them fails gtopt.  `ctest -L gtlu` runs only them;
`-DGTOPT_TEST_GTLU=OFF` skips building them.  Their test fetches
doctest (same pin as gtopt) and nlohmann_json through CPM.

**xxHash dispatch**: `-DGTOPT_XXHASH_DISPATCH=ON` (default; x86-64 only,
ignored elsewhere) compiles xxHash's `xxh_x86dispatch.c` so the XXH3
memory checksum picks AVX512 / AVX2 / SSE2 by CPUID at run time; the
binary still runs on baseline x86-64.  `OFF` = compile-time SSE2 path.

## Installing Dependencies

### Ubuntu/Debian

#### GCC 14

GCC 14 is required for C++26 support and is the verified CI fallback compiler.
`lld` is the fast linker auto-detected by the build (see the dependency table):

```bash
sudo apt-get update
sudo apt-get install -y gcc-14 g++-14 lld
```

Verify:

```bash
gcc-14 --version   # Ubuntu 14.2.0-4ubuntu2~24.04 or newer
g++-14 --version
```

#### Clang 21 (preferred CI compiler)

Clang 21 is the primary compiler used in CI. Install via the official LLVM
script:

```bash
wget -qO /tmp/llvm.sh https://apt.llvm.org/llvm.sh
chmod +x /tmp/llvm.sh
sudo /tmp/llvm.sh 21 all

# Register unversioned alternatives (clang, clang++, clang-format, clang-tidy…)
for versioned in /usr/bin/clang*-21 /usr/bin/llvm*-21; do
  [ -e "$versioned" ] || continue
  base=$(basename "$versioned" "-21")
  sudo update-alternatives --remove-all "$base" 2>/dev/null || true
  sudo update-alternatives --install /usr/bin/"$base" "$base" "$versioned" 100
done
```

Verify:

```bash
clang++ --version   # clang version 21.x.x
```

#### CMake 3.31+

Ubuntu 22.04 and earlier ship with older CMake versions. If `cmake --version`
shows < 3.31, install from the official site:

```bash
# Download and install the latest CMake
wget https://github.com/Kitware/CMake/releases/download/v3.31.2/cmake-3.31.2-linux-x86_64.sh
chmod +x cmake-3.31.2-linux-x86_64.sh
sudo ./cmake-3.31.2-linux-x86_64.sh --prefix=/usr/local --skip-license
```

Or use the CMake PPA for Ubuntu:

```bash
sudo apt-get install -y software-properties-common
sudo add-apt-repository -y ppa:ubuntu-toolchain-r/test
sudo apt-get update
# Note: Official CMake builds may still be needed for 3.31+
```

#### Boost

```bash
sudo apt-get install -y libboost-container-dev
```

Verify:

```bash
dpkg -l | grep libboost-container
```

#### Compression libraries and pkg-config

GTOpt links zlib, zstd, LZ4 and Snappy directly (the Arrow build it links
against must also have been built with Snappy support):

```bash
sudo apt-get install -y pkg-config zlib1g-dev libzstd-dev liblz4-dev libsnappy-dev
```

#### Apache Arrow / Parquet

Apache Arrow provides high-performance Parquet I/O.  gtopt reads external
Parquet/CSV files through it, so the version is **pinned to the audited
release**: the `pkg-config:arrow` / `pkg-config:parquet` rows of
`tools/dep_audit.lock` (currently **26.0.1**) are the single source of
truth.  `cmake_local/ArrowPin.cmake` reads them, asks
`find_package(Arrow 26)` / `find_package(Parquet 26)` (other majors on
the search path are skipped) and runs `tools/check_dep_audit.py` on the
version it found, so **the configure fails on any other Arrow/Parquet**:

```text
CMake Error at cmake_local/ArrowPin.cmake:...:
  gtopt pins Arrow 26.x (audited 26.0.1, tools/dep_audit.lock), but no
  Arrow 26 was found.  Found:
    Arrow 23.0.1 at /usr/local/lib/cmake/Arrow/ArrowConfig.cmake
```

`-DGTOPT_ALLOW_UNPINNED_ARROW=ON` builds against it anyway with a loud
warning (unsupported: the binary links an unaudited parser).  Moving the
pin means running the `input-parser-auditor` on the new release and
updating the lock rows and the internal audit notes in the
same change.  pyarrow is pinned to the same major (`pyarrow>=26,<27` in
`scripts/pyproject.toml`).  `tools/setup_sandbox.sh --check` lists every
Arrow it finds and flags the ones on another version.

**Two installation routes are available** — use whichever fits your
environment.

##### Route A: APT (official Apache Arrow repo — recommended when network allows)

```bash
sudo apt-get install -y ca-certificates lsb-release wget
wget "https://packages.apache.org/artifactory/arrow/$(lsb_release --id --short \
  | tr 'A-Z' 'a-z')/apache-arrow-apt-source-latest-$(lsb_release \
  --codename --short).deb"
sudo apt-get install -y -V "./apache-arrow-apt-source-latest-$(lsb_release \
  --codename --short).deb"
sudo apt-get update
# Exactly the pinned release (the repo also carries newer majors):
pin=$(awk '$1 == "pkg-config:arrow" {print $2}' tools/dep_audit.lock)
sudo apt-get install -y -V --allow-downgrades \
  "libarrow-dev=${pin}-*" "libparquet-dev=${pin}-*"
# Keep `apt upgrade` from moving it to the next major:
sudo apt-mark hold libarrow-dev libparquet-dev
```

Verify:

```bash
pkg-config --modversion arrow     # 26.0.1
pkg-config --modversion parquet   # 26.0.1
```

##### Route B: Conda (verified fallback — no extra APT repo needed)

If the APT route fails (e.g., network-restricted CI runners or non-Ubuntu
distros), install via conda (this is what `tools/setup_sandbox.sh`
does):

```bash
# Install into the active/base conda environment
conda install -y -c conda-forge "libarrow=26.*" "libparquet=26.*"

# Find the conda prefix (works even outside an activated environment)
CONDA_BASE=$(conda info --base)   # e.g. /usr/share/miniconda
echo "Arrow cmake: $(find ${CONDA_BASE}/lib/cmake/Arrow -name ArrowConfig.cmake)"
```

When building, pass the conda prefix to CMake so it can locate
`ArrowConfig.cmake`:

```bash
cmake -S test -B build \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_COMPILER=gcc-14 \
  -DCMAKE_CXX_COMPILER=g++-14 \
  -DCMAKE_PREFIX_PATH="$(conda info --base)"
```

> **Important**: Use `conda info --base` (not `$CONDA_PREFIX`) because
> `$CONDA_PREFIX` is only set inside an activated conda environment.

##### Route C: from source into a user prefix

Build the `apache-arrow-26.0.1` tag with `-DARROW_PARQUET=ON
-DARROW_WITH_SNAPPY=ON -DARROW_WITH_ZSTD=ON -DARROW_WITH_LZ4=ON
-DARROW_WITH_ZLIB=ON` and install it under one prefix (e.g.
`~/.local`); pass that prefix in `CMAKE_PREFIX_PATH`.  Do not leave a
second, other-version copy in `/usr/local`: the configure skips it, but
anything else linking `libarrow.so` may pick it up.

##### Route D: the APT .debs unpacked into a user prefix (no root)

When the system Arrow must stay untouched (a shared build host still on
the previous pin), unpack the pinned packages into a prefix and pass it
in `CMAKE_PREFIX_PATH`.  Arrow 26's CMake config also needs the
uriparser and opentelemetry-cpp development files (APT pulls them in on
a normal install; here they are unpacked too):

```bash
pin=$(awk '$1 == "pkg-config:arrow" {print $2}' tools/dep_audit.lock)
so=$(( ${pin%%.*} * 100 ))                       # 26.0.1 -> 2600
d=$(mktemp -d) && cd "$d"
apt-get download "libarrow${so}=${pin}-1" "libarrow-compute${so}=${pin}-1" \
  "libarrow-dev=${pin}-1" "libparquet${so}=${pin}-1" "libparquet-dev=${pin}-1" \
  liburiparser1 liburiparser-dev opentelemetry-cpp opentelemetry-cpp-dev
for f in *.deb; do dpkg-deb -x "$f" "$HOME/opt/arrow-${pin}"; done
# configure: -DCMAKE_PREFIX_PATH=$HOME/opt/arrow-${pin}/usr
# run:       LD_LIBRARY_PATH=$HOME/opt/arrow-${pin}/usr/lib/x86_64-linux-gnu
```

#### Binaries are not portable between hosts

A locally built `gtopt` (and its plugins, and `gtoptTests`) links the
shared libraries of the host it was built on by their versioned sonames
(`libarrow.so.2600`, `libparquet.so.2600`, Boost, spdlog, the solver
libraries).  **Do not copy a build tree's binary to another host** that
has different shared libraries: at best it fails to start
(`libparquet.so.2300: cannot open shared object file`), at worst it
resolves a different, unaudited library.  Build on each host.  The only
binaries meant to move between machines are the **release artifacts**
(`gtopt-<tag>-linux-x86_64.tar.gz`, `.github/workflows/release.yml`):
they are an install tree (`bin/gtopt`, spdlog in `lib/` via
`$ORIGIN/../lib`, the pinned HiGHS with HiPO next to its plugin in
`lib/gtopt/plugins/`, `share/gtopt/`) and need on the target only the distro
libraries plus Arrow/Parquet at the pinned major from the Apache APT
repository (Route A).

#### CBC Solver

CBC (COIN-OR Branch-and-Cut) is a free, open-source MILP solver:

```bash
sudo apt-get install -y coinor-libcbc-dev
```

Verify:

```bash
pkg-config --modversion cbc
```

#### HiGHS Solver (with HiPO, required since 1.4.0)

HiGHS is a high-performance open-source LP/MIP solver, and the default
open solver of gtopt.  **gtopt 1.4.0 requires HiGHS built with HiPO**
(below), so every build and every shipped package can run HiPO.  The
default barrier is still IPX in every method; HiPO is the opt-in
`barrier_solver: hipo` (it stalled the eflow SDDP
forward pass).  Distribution packages (`libhighs-dev`,
Ubuntu 25.04+ / Debian 13) are built without HiPO and are upstream
HiGHS, so they are not used; build the pinned fork from source.

**The HiGHS gtopt ships: the gtopt fork, `gtopt-1.16.1-dse.9`.**  Since
1.5.0 every release tarball, sealed package, `install.sh` build and CI
job uses [`gtopt-community/HiGHS-dse`](https://github.com/gtopt-community/HiGHS-dse)
(MIT, like upstream [ERGO-Code/HiGHS](https://github.com/ERGO-Code/HiGHS)),
tag `gtopt-1.16.1-dse.9`, commit
`524937470e126d407b8931796990d31327837864`: HiGHS 1.16.1 plus DSE weight
carry-over (default off), the MIP user interrupt forwarded to the
inner LP solves and the adaptive HiPO engine (docs/usage.md "HiGHS DSE fork").  The pin lives in ONE
file, `tools/highs_pin.sh`, read by `tools/build_highs_hipo.sh`,
`tools/build_sealed_deps.sh`, `tools/setup_sandbox.sh`,
`.github/actions/install-highs` and the release workflow; `install.sh`
(which runs before any checkout) carries a copy that
`tools/test_highs_pin.py` keeps equal.  Every clone is checked against
the pinned commit (a moved tag fails the build).

Easiest: `bash tools/build_highs_hipo.sh --fork pinned` (into
`~/opt/highs-1.16.1-dse.9-b2`, the prefix of the pinned build recipe
`HIGHS_RECIPE`: commit-verified clone, HiPO + OpenBLAS linked in,
g++-15 when installed; `tools/setup_sandbox.sh` and `install.sh` do the
same).  By hand:

```bash
git clone --depth 1 --branch gtopt-1.16.1-dse.9 \
  https://github.com/gtopt-community/HiGHS-dse.git ~/tmp/HiGHS
git -C ~/tmp/HiGHS rev-parse HEAD   # 524937470e126d407b8931796990d31327837864
cmake -S ~/tmp/HiGHS -B ~/tmp/HiGHS/build \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIBS=ON -DFAST_BUILD=ON -DBUILD_TESTING=OFF \
  -DHIPO=ON -DHIGHS_WITH_GTLU=ON -DBUILD_OPENBLAS=ON -DBUILD_STATIC_LIBS=ON \
  "-DCMAKE_SHARED_LINKER_FLAGS=-Wl,--exclude-libs,libopenblas.a" \
  -DCMAKE_INSTALL_LIBDIR=lib \
  -DCMAKE_INSTALL_PREFIX=$HOME/opt/highs-1.16.1-dse.9-b2
cmake --build ~/tmp/HiGHS/build -j$(nproc)
cmake --install ~/tmp/HiGHS/build
# drop OpenBLAS's own install files: nothing links them (see below)
grep -E '/(libopenblas|openblas|OpenBLAS)[^/]*$|/(cblas|f77blas|lapack[^/]*)\.h$' \
  ~/tmp/HiGHS/build/install_manifest.txt | xargs -r rm -f --
rm -rf ~/tmp/HiGHS
```

Verify:

```bash
# rc 0 = the pinned fork with HiPO; prints "DSE fork with HiPO" + githash
bash tools/build_highs_hipo.sh --check ~/opt/highs-1.16.1-dse.9-b2 --fork pinned
grep -E '#define (HIPO|HIGHS_GITHASH)' ~/opt/highs-1.16.1-dse.9-b2/include/highs/HConfig.h
# no output: OpenBLAS is linked in, no shared libopenblas.so.0
ldd ~/opt/highs-1.16.1-dse.9-b2/lib/libhighs_extras.so | grep openblas
```

**HiPO (parallel interior point).**  `-DHIPO=ON` builds HiGHS's
factorisation-based interior-point solver, the one gtopt runs for
`algorithm: barrier` with `barrier_solver: hipo` (the default `auto` runs
the older, serial IPX).  HiPO needs BLAS:
`-DBUILD_OPENBLAS=ON` fetches OpenBLAS 0.3.30 from GitHub and builds it
(DYNAMIC_ARCH, so the result runs on any x86-64; it adds a few minutes to
the build).  HiPO's code goes into `libhighs_extras.so`, which
`libhighs.so` loads at run time from its own directory (RUNPATH
`$ORIGIN`), so **keep the two libraries together** -- the release
tarball and the sealed package ship them side by side.
`tools/build_highs_hipo.sh` (and `install.sh`) link OpenBLAS **into**
`libhighs_extras.so` with hidden symbols (`-DBUILD_STATIC_LIBS=ON
-DCMAKE_SHARED_LINKER_FLAGS=-Wl,--exclude-libs,libopenblas.a`) and
install no `libopenblas.so.0`: that soname is shared with the distro
OpenBLAS, and once HiPO had loaded its CBLAS-only copy the system
`liblapack.so.3` of the CLP/CBC plugin failed to load (`undefined
symbol: sgetrs_N_parallel`, on hosts whose LAPACK alternative is
OpenBLAS's).  `--check` refuses a prefix with the old shared layout:
rebuild it into a new prefix.  A HiGHS built without HiPO still
ships a stub `libhighs_extras.so` and `#undef HIPO`.

**Fork tags and upstream.**  The fork tags are `gtopt-1.16.1-dse.1`..`.3`
(`--fork dse.N` builds an older one for A/B runs).  Upstream HiGHS
1.16.1 stays buildable for comparisons (`tools/build_highs_hipo.sh
--prefix ~/opt/highs-1.16.1`, `tools/setup_sandbox.sh --highs-upstream`)
but is never shipped.  `FindHiGHS.cmake` prefers the newest
`~/opt/highs-1.16.1-dse.<N>` with HiPO when no `HIGHS_ROOT_DIR` is given
(`-DGTOPT_HIGHS_DSE=OFF` disables it); configure then prints `Solver
plugin: HiGHS DSE fork`, which CI and the release workflow require.
The fork is not ABI-compatible with upstream headers: gtopt must be
configured and built against it.

How gtopt enforces it:

- configure prints `Solver plugin: HiGHS enabled (1.16.1) with HiPO`; a
  HiGHS without HiPO is a CMake warning, and a FATAL_ERROR when
  `GTOPT_HIGHS_REQUIRE_HIPO=ON` (the default for
  `CMAKE_BUILD_TYPE=Release`, i.e. the release workflow and
  `install.sh`);
- at run time, when HiPO is requested, the plugin logs once `HiGHS
  barrier: HiPO (parallel interior point)`, or a warning that the serial
  IPX stands in;
- `tools/check_hipo_smoke.sh <gtopt> cases/ieee_9b` solves the IEEE 9-bus
  case with `barrier` and `barrier_solver=hipo` and requires HiGHS's own `Running HiPO` banner
  (release workflow, sealed package).

Licensing: HiGHS itself is MIT.  HiPO adds METIS and QDLDL (Apache-2.0),
AMD (BSD-3-Clause; HiGHS's own copy, not SuiteSparse's LGPL KLU), RCM
(MIT) and OpenBLAS (BSD-3-Clause), all compatible with gtopt's licences;
they are listed in `THIRD_PARTY_NOTICES.md` and the SBOM.

**Sealed static build.**  `tools/build_sealed_deps.sh` builds the pinned
HiGHS fork static with HiPO (`-DBUILD_SHARED_EXTRAS_LIB=OFF`, OpenBLAS cloned and
commit-verified, `--openblas-src DIR` for offline builds);
`cmake_local/FindHiGHS.cmake` then links `libhighs_extras.a` and
`libopenblas.a` after `libhighs.a`.

**TSan.**  `tools/build_tsan_highs.sh` builds the pinned fork, gtopt-lu
included, into the release prefix plus `-tsan` (`--upstream`: plain
HiGHS).  It keeps `-DHIPO=OFF`: the
instrumented HiGHS exists to see races of HiGHS's own MIP workers; an
OpenBLAS thread pool built without TSan instrumentation would only add
false reports.  TSan barrier runs therefore use IPX.

**Reference version: HiGHS 1.16.1 (the fork `gtopt-1.16.1-dse.9`).**
CI (`ubuntu.yml`, via `.github/actions/install-highs`; its cache key
names the fork tag and commit) builds exactly this tag with HiPO, and
`install.sh` builds it unless the install prefix already holds it (a
distribution `libhighs-dev` is never used: Ubuntu 26.04 / Debian 13 ship
upstream 1.12.0, without HiPO).  Tests that compare HiGHS primal
values (goldens) are only guaranteed against 1.16.1: other releases may
return a different vertex of the same optimal face or different duals.
The `cases/*/output_highs/` goldens are checked against 1.16.1, and CI
re-runs the e2e cases with
`GTOPT_SOLVER=highs` against them.  Bump `tools/highs_pin.sh` (and its
copy in `install.sh`, `GTOPT_HIGHS_PIN_VERSION` for a new base release)
and regenerate the `output_highs/` goldens with the new version.

**Which HiGHS `install.sh` builds against.**  An explicit
`HIGHS_ROOT_DIR` (or `HiGHS_ROOT`) environment variable wins; it must hold
a HiGHS with HiPO (`include/highs/HConfig.h` with `#define HIPO`, and
`lib/libhighs_extras.so`), else `install.sh` stops, and nothing is built.
An explicit root that is not the pinned fork (another HConfig.h
`HIGHS_GITHASH`) is used as asked, with a warning.  Otherwise the pinned
fork (with HiPO) in the install prefix is used, built there from source
when missing; a distribution `libhighs-dev` is never used.  `install.sh` passes it to every configure (the
main build and `--with-tests`) as `-DHIGHS_ROOT_DIR`, `-DHiGHS_ROOT` (the
CMake package root, searched first) and `-Dhighs_DIR`, puts it ahead of
the prefix in `CMAKE_PREFIX_PATH`, and drops HiGHS paths cached by an
earlier configure.  Before 1.4.0 a stray older HiGHS in
the prefix (e.g. 1.13.1 in `~/.local/include/highs` and
`~/.local/lib/cmake/highs`) silently beat `HIGHS_ROOT_DIR`, because CMake
searches `CMAKE_PREFIX_PATH` before a `find_path` hint.  When the prefix
holds a HiGHS of another version, `install.sh` warns and names both paths
and versions; it never deletes anything there.  Remove such a leftover by
hand when nothing else uses it.  An installed solver plugin searches
`$ORIGIN`, then the directories of the solver library it was linked
against, and `<prefix>/lib` last (`cmake_local/InstallRpath.cmake`), so
a stray `libhighs.so.1` in the prefix is not loaded; plugins built before
that fix searched `<prefix>/lib` first and loaded it (ctest
`gtopt.plugin_runpath` checks the order).  The final report prints the
`libhighs` the installed plugin resolves to (path and version) and warns
when it is not the one the build used.

### macOS

Install dependencies using Homebrew:

```bash
# Install Homebrew if not already installed
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"

# Install GCC 14
brew install gcc@14

# Install CMake
brew install cmake

# Install Boost
brew install boost

# Install Apache Arrow
brew install apache-arrow

# Install CBC solver
brew install coin-or-tools/coinor/cbc
```

When building, you may need to specify the compiler explicitly:

```bash
export CC=/opt/homebrew/bin/gcc-14
export CXX=/opt/homebrew/bin/g++-14
```

### Windows (MinGW-w64, MSYS2 UCRT64)

The native Windows build uses MinGW-w64 GCC from MSYS2's UCRT64
environment (the plan, the toolchain decision and the Wine validation
are in [docs/design/windows-port.md](docs/design/windows-port.md)).
`.github/workflows/windows.yml` is the reference recipe; it builds the
zip `gtopt-windows-x64-<sha>`.

HiGHS must be the gtopt fork with HiPO, as on Linux: MSYS2's own
`mingw-w64-ucrt-x86_64-highs` is upstream HiGHS without HiPO, so do not
install it.  Build the fork pinned in `tools/highs_pin.sh` from an
MSYS2 UCRT64 shell (MSYS2's OpenBLAS through CMake's FindBLAS; its
`OpenBLASConfig.cmake` would require gfortran):

```bash
pacman -S --needed git mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,openblas}
. tools/highs_pin.sh
git clone --depth 1 --branch "$HIGHS_FORK_TAG" "$HIGHS_FORK_URL" HiGHS-dse
test "$(git -C HiGHS-dse rev-parse HEAD)" = "$HIGHS_FORK_COMMIT"
git -C HiGHS-dse tag -d "$HIGHS_FORK_TAG"   # githash = the commit
git -C HiGHS-dse config core.abbrev 9       # 524937470, as on Linux
cmake -S HiGHS-dse -B HiGHS-dse/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIBS=ON -DFAST_BUILD=ON -DBUILD_TESTING=OFF \
  -DHIPO=ON -DBUILD_OPENBLAS=OFF -DUSE_CMAKE_FIND_BLAS=ON -DBLA_VENDOR=OpenBLAS \
  -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_INSTALL_PREFIX="$HOME/opt/highs-fork"
cmake --build HiGHS-dse/build && cmake --install HiGHS-dse/build
# HiPO check: "Running HiPO" in the log
~/opt/highs-fork/bin/highs.exe --presolve off --solver hipo model.mps
```

The prefix holds `bin/libhighs.dll`, `bin/highs_extras.dll` (HiPO,
loaded by `libhighs.dll` from its own directory) and `bin/highs.exe`.
Configure gtopt with `cmake -S all --preset windows-msys2
-DHIGHS_ROOT_DIR=<prefix>`: the build copies `libhighs.dll`,
`highs_extras.dll`, `libopenblas.dll` and the other runtime DLLs next to
`gtopt.exe` and `gtoptTests.exe` (`cmake_local/WindowsRuntimeDlls.cmake`;
plugins never load DLLs through `PATH`).  `gtopt.exe --version` then
names the HiGHS build, e.g. `HiGHS 1.16.1 (gtopt-community/HiGHS-dse
gtopt-1.16.1-dse.9, githash 524937470, HiPO)`.

The same recipe cross-compiles from Linux with the clang MinGW
toolchain file (`--toolchain cmake_local/toolchains/mingw-w64-clang-msys2.cmake`,
`GTOPT_MSYS2_SYSROOT` = an unpacked MSYS2 `ucrt64` tree) and runs under
Wine (docs/design/windows-port.md, "Validating under Wine").

### Other Linux Distributions

#### Fedora/RHEL

```bash
sudo dnf install gcc-c++ cmake boost-devel
# For Arrow and CBC, you may need to build from source or use EPEL
```

#### Arch Linux

```bash
sudo pacman -S gcc cmake boost arrow coin-or-cbc
```

## Build Performance

GTOpt uses three complementary techniques for fast builds:

### Ninja build system (recommended)

Ninja provides **file-level** dependency tracking, meaning test sources
compile in parallel with library sources (unlike Make, which waits for
the full library to finish before starting tests). Install and use:

```bash
sudo apt-get install -y ninja-build
cmake -S all -B build -G Ninja ...   # add -G Ninja to any cmake configure
cmake --build build -j$(nproc)
```

### Unity builds

CMake unity builds batch multiple `.cpp` files into single translation
units, reducing redundant header parsing. This is enabled automatically
by `cmake_local/UnityBuild.cmake` with per-directory grouping and
adaptive batch sizes (clamped to 2–8 files per batch).

### lld linker

The LLVM linker `lld` is 2–3× faster than the default `ld`. When
installed, it is auto-detected by `cmake_local/FastLinker.cmake` and
used for all link steps:

```bash
sudo apt-get install -y lld
```

### Precompiled headers (PCH)

Both the library and test builds use precompiled headers for common
standard library headers (`<algorithm>`, `<string>`, `<vector>`, etc.),
reducing compile times by ~30%.

> **Tip**: For the best development experience, combine all four:
> Ninja + Unity + lld + PCH + ccache.

### Switching a solver version

The solver headers are used only by the solver's plugin, so a new solver
version needs no full rebuild.  Reconfigure the **same** build directory
with the new location, then build: Ninja recompiles the plugin and
relinks what depends on it.  A fresh build directory compiles everything
again (or, at best, reads it all back from ccache).

```bash
# HiGHS: a new HIGHS_ROOT_DIR drops the cached paths of the old one
cmake -S all -B build -DHIGHS_ROOT_DIR=$HOME/opt/highs-<version>
cmake --build build --target gtopt_solver_highs

# cuOpt: the cached paths must be dropped by hand (-U), otherwise CMake
# keeps the old cuOpt without a message
cmake -S all -B build -UCUOPT_LIBRARY -UCUOPT_INCLUDE_DIR \
  -UCUOPT_CONSTANTS_INCLUDE_DIR -D_CUOPT_PYTHON=<venv>/bin/python3
cmake --build build --target gtopt_solver_cuopt
```

- Read the `Solver plugin: ...` lines of the configure output: they name
  the version that was found.
- Pass `HIGHS_ROOT_DIR`, not `highs_DIR`, which is ignored when
  `FindHiGHS.cmake` finds a HiGHS.  The path is cached, so an existing
  build directory does not move to a newer `~/opt/highs-*` by itself.
- After a HiGHS switch also rebuild `gtopt_solver_cuopt` when it is
  built: it stores the path of the HiGHS library.
- Before running `ctest`, build everything (`cmake --build build`); this
  is also needed when a header of `include/gtopt/` or the HiGHS pin
  (`GTOPT_HIGHS_PIN_VERSION`) changed.
- `build/standalone/gtopt --solvers` shows the library that each plugin
  loads.

## Building Everything (Unified)

The `all/` sub-project is the single entry point that configures and installs
every GTOpt component in one pass: the solver binary, Python conversion scripts,
web service, and GUI service.  It is the recommended starting point for a
complete installation.

```bash
# Configure all components (use -G Ninja for fastest builds)
cmake -S all -B build-all -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang \
  -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_PREFIX_PATH="$(conda info --base)"   # if Arrow was installed via conda

# Build (C++ binary and web-service assets)
cmake --build build-all -j$(nproc)

# Install everything (defaults to ~/.local for non-root users)
cmake --install build-all
```

> **ccache**: Install `ccache` before running cmake to enable compilation
> caching. The `all/` build auto-detects ccache and enables it by default
> (`USE_CCACHE=YES`). Pass `-DUSE_CCACHE=NO` to disable. **Important**: ccache
> must be installed *before* `cmake -S all -B build-all`; CMake bakes the
> launcher path at configure time. If ccache was missing at configure time,
> delete the build directory and reconfigure.

### Component options

All components are enabled by default except documentation (which requires a
network connection).  Disable individual components by passing `-D<OPTION>=OFF`:

| CMake option | Default | Requires |
|---|---|---|
| `GTOPT_BUILD_STANDALONE` | `ON` | C++26 compiler, COIN-OR, Arrow/Parquet |
| `GTOPT_BUILD_TESTS` | `ON` | C++26 compiler, doctest (fetched via CPM) |
| `GTOPT_BUILD_SCRIPTS` | `ON` | Python ≥ 3.8, pip |
| `GTOPT_BUILD_WEBSERVICE` | `ON` | Node.js / npm (auto-skipped with warning if absent) |
| `GTOPT_BUILD_GUISERVICE` | `ON` | Python ≥ 3.10 (auto-skipped with warning if absent) |
| `GTOPT_BUILD_DOCS` | `OFF` | Doxygen + internet (m.css theme) |

Build-behaviour options:

| CMake option | Default | Effect |
|---|---|---|
| `GTOPT_PLUGIN_CHECK_DEFAULT` | `error` | What a failed solver-plugin integrity check does when neither `--plugin-check` nor `$GTOPT_PLUGIN_CHECK` is set: `error` refuses a plugin from another build, a stale install or a shadowed solver library; `warning` logs it and loads the plugin.  Any other value fails the configure step.  See [docs/solvers.md](docs/solvers.md), "Plugin integrity". |
| `GTOPT_POLICY_PUBKEY_FILE` | *(empty)* | minisign public key file of the approver, compiled in as the trusted key for signed run policies (`--policy`); several keys = rotation.  `GTOPT_POLICY_PUBKEY` takes the base64 key line(s) directly (`;`-separated).  Without either, `--policy` needs a root-owned `/etc/gtopt/policy.pub`.  See [docs/security.md](docs/security.md). |
| `GTOPT_KAPPA_MODE_DEFAULT` | `auto` | The basis condition number (`kappa_mode`) used when neither the options (`solver_options.kappa_mode`, `--set`) nor `$GTOPT_KAPPA_MODE` set it: `auto` = `off` when `NDEBUG` is defined (Release, RelWithDebInfo, MinSizeRel), `estimate` otherwise (Debug, CIFast); or `off`, `estimate`, `exact`.  `off` means kappa is neither queried nor printed.  Any other value fails the configure step.  `gtopt --version` prints the effective mode and its source.  The integration tests run with `GTOPT_KAPPA_MODE=exact`.  See [docs/planning-options.md](docs/planning-options.md). |

Example – build only the solver binary and Python scripts:

```bash
cmake -S all -B build-all -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DGTOPT_BUILD_WEBSERVICE=OFF \
  -DGTOPT_BUILD_GUISERVICE=OFF \
  -DGTOPT_BUILD_TESTS=OFF
cmake --build build-all -j$(nproc)
cmake --install build-all
```

For single-component builds, use the individual sub-project directories
(`standalone/`, `scripts/`, `webservice/`, `guiservice/`, `test/`).

## Building the Standalone Binary

Once all dependencies are installed:

```bash
# Clone the repository
git clone https://github.com/gtopt-community/gtopt.git
cd gtopt

# Configure the build (add -G Ninja for faster builds)
CC=gcc-14 CXX=g++-14 cmake -S standalone -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release

# Build (using all available CPU cores)
cmake --build build -j$(nproc)

# Test the binary
./build/gtopt --version
./build/gtopt --help
```

### Build Types

- **Release**: Optimized for performance (recommended for production)
  ```bash
  cmake -S standalone -B build -DCMAKE_BUILD_TYPE=Release
  ```

- **Debug**: Includes debug symbols and assertions (for development)
  ```bash
  cmake -S standalone -B build -DCMAKE_BUILD_TYPE=Debug
  ```

- **RelWithDebInfo**: Optimized with debug symbols (for profiling)
  ```bash
  cmake -S standalone -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
  ```

### Build Options

Additional CMake options:

```bash
# Enable test coverage reporting
cmake -S standalone -B build -DENABLE_TEST_COVERAGE=ON

# Specify a custom install prefix
cmake -S standalone -B build -DCMAKE_INSTALL_PREFIX=/opt/gtopt

# Build with HiGHS support (requires HiGHS headers/lib installed)
cmake -S standalone -B build -DHIGHS_ROOT_DIR=$HOME/.local
```

gtopt pins HiGHS to `GTOPT_HIGHS_PIN_VERSION` (1.16.1, the version the
fork `gtopt-1.16.1-dse.9` CI builds in `.github/actions/install-highs`
reports, and the goldens are generated with).  `HIGHS_ROOT_DIR` defaults
to `$HIGHS_ROOT_DIR`, else the newest `~/opt/highs-1.16.1-dse.<N>[-b<M>]`
with HiPO (natural order, so the pinned recipe's `highs-1.16.1-dse.9-b2`
wins over an old-layout `highs-1.16.1-dse.9`), else `~/opt/highs-1.16.1-hipo` / `~/opt/highs-1.16.1` when they
exist, else `/opt/highs`.  Configuring
against any other HiGHS version is an error, because another HiGHS can
end on another optimal vertex of a degenerate LP and fail the dual/cost
goldens; pass `-DGTOPT_HIGHS_ALLOW_UNPINNED=ON` to build against it
anyway (`install.sh` does, for user installs that take a newer distro
HiGHS).

The pin is also baked into the HiGHS plugin and checked when it loads:
if the `libhighs` loaded at run time is not exactly the pinned release
(for example the distro `/usr/lib/x86_64-linux-gnu/libhighs.so` 1.12
picked up instead of the one the plugin was built with), gtopt refuses
the plugin and HiGHS is unavailable; `--solver highs` then fails with the
found and expected versions and the library path.  It only warns when
the plugin was built with `-DGTOPT_HIGHS_ALLOW_UNPINNED=ON`, when
`GTOPT_HIGHS_ALLOW_UNPINNED=1` is set in the environment, or under
`--plugin-check=warning`.  See [docs/solvers.md](docs/solvers.md),
"Solver version pin (HiGHS)".  Every plugin also records the build-id
of the solver libraries it links (needs `readelf`, from binutils; without
it the SHA-256 of the file is recorded) and refuses a different library
at run time ("Solver library identity" in the same document): after
upgrading a solver library in place, rebuild gtopt.  The identity check
is not relaxed by `-DGTOPT_HIGHS_ALLOW_UNPINNED=ON` (only by
`GTOPT_HIGHS_ALLOW_UNPINNED=1` or `--plugin-check=warning`).  Configure
with `-DGTOPT_SOLVER_LIB_FULL_HASH=ON` (default `OFF`) to also record the
SHA-256 of every linked solver library and verify the content of the
loaded file at each start (refuses a modified copy that kept the
build-id; costs one hash of each solver library per process start, done
only under `security_checks = full`, the default of an installed gtopt;
see docs/security.md).  Configure
with an empty
`-DGTOPT_HIGHS_PIN_VERSION=` to build an unpinned plugin.

LP solver backends are selected at runtime via `--solver`, not at build
time. All detected solver plugins (`libgtopt_solver_*.so`) are built
automatically when their dependencies are found.

Each plugin is linked with `--build-id`, and after every link CMake writes
its build-id to `libgtopt_solver_<name>.so.build-id` next to it (with
`readelf`); the file is installed with the plugin.  gtopt refuses a plugin
that does not match this manifest, and one whose solver library version
differs from the headers it was compiled with.  See "Plugin integrity" in
[docs/solvers.md](docs/solvers.md).  When copying plugins by hand, copy
the `.build-id` file too.

### Hardening flags

`cmake_local/Hardening.cmake` applies the same hardening to the core, the
binary, the solver plugins and the tests, whatever the toolchain defaults:

| Option | Default | Effect |
|--------|---------|--------|
| `GTOPT_HARDENING` | `ON` | `-fstack-protector-strong`, `-fstack-clash-protection`, `-fcf-protection=full` (x86), `_FORTIFY_SOURCE=3` in optimised builds (`Release`, `RelWithDebInfo`, `MinSizeRel`; not under ASan/MSan), PIE, `-z relro -z now -z noexecstack` |
| `GTOPT_GLIBCXX_ASSERTIONS` | `AUTO` | libstdc++ bounds checks (`_GLIBCXX_ASSERTIONS`): `AUTO` = every configuration except `Release`; `ON` / `OFF` force it |
| `GTOPT_TEST_HOOKS` | `AUTO` | Compile the `GTOPT_TEST_*` environment hooks (`GTOPT_TEST_FORCE_SOS_BAIL`, `GTOPT_TEST_FORCE_PRICING_FAIL`, `GTOPT_TEST_FAIL_SOLVER_PROBE`, the test-only policy key `GTOPT_TEST_POLICY_PUBKEY_FILE`) that force failure branches for the test suite: `AUTO` = every configuration except `Release` and `MinSizeRel`; `ON` / `OFF` force it.  When compiled out the variables are inert (a set one is logged as ignored) and the tests that need them skip |
| `GTOPT_LOG_ACTIVE_LEVEL` | `trace` | Lowest log level compiled in (`SPDLOG_ACTIVE_LEVEL`, set once on `gtopt_core`, see `include/gtopt/logging.hpp`): `trace` keeps every `SPDLOG_DEBUG` / `SPDLOG_TRACE` line, so `--log-level debug` / `-T` work; `info` (or higher) compiles them out, arguments included, for a lean Release build.  At any value the `SPDLOG_*` macros evaluate their arguments only when the line is emitted (`tools/check_lazy_logging.py`) |

`Release` leaves the libstdc++ assertions off to keep the LP-assembly inner
loops branch-free; CI and developer builds (`CIFast`, `Debug`) and
`RelWithDebInfo` keep them on.  The `gtopt_elf_security` ctest checks the
built binary and plugins with `readelf`.

### Sealed build

For hardened production hosts (EMS/SCADA, critical infrastructure),
`-DGTOPT_SEALED=ON` makes a **sealed gtopt**: it loads a solver, NLP or
sparse-LU plugin only after verifying the file against its signed install
manifest, and loads it from the verified file descriptor. It is a
link-time switch: turning it on in a built directory relinks `gtopt`
only. The option is **off by default**; a normal build is not affected.
The design, the threat model and the licence rules are in
[docs/security/sealed-install.md](docs/security/sealed-install.md).

```bash
# Normal build, then relink sealed (refuses if anything would compile)
tools/relink_sealed.sh -B build --prefix /opt/gtopt \
  --extra-lib /path/to/highs/lib/libhighs.so.1
minisign -S -s <key> -m /opt/gtopt/share/gtopt/install-manifest.json
```

The optional **static site variant** links the dependencies statically
and builds the open-source solvers in:

```bash
# Static PIC dependencies: minimal Arrow/Parquet (pinned) + HiGHS (pinned)
tools/build_sealed_deps.sh --prefix "$HOME/opt/gtopt-sealed-deps" -j 8
# COIN-OR static archives come from coinor-libcbc-dev; LAPACK needs
# libgfortran.a (Ubuntu: libgfortran-<gcc version>-dev)
cmake -S all -B build-sealed -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DGTOPT_STATIC_BUILD=ON -DCMAKE_PREFIX_PATH="$HOME/opt/gtopt-sealed-deps"
cmake --build build-sealed
ctest --test-dir build-sealed -R 'gtopt_sealed|licence_gate'
cmake --install build-sealed --prefix /opt/gtopt   # manifest + SBOM
```

| Option | Default | Effect |
|--------|---------|--------|
| `GTOPT_SEALED` | `OFF` | Verified plugin loading, self-check before a run; link-time only |
| `GTOPT_SEALED_EXTRA_LIBS` | empty | Libraries a plugin needs (by soname), installed next to the plugins and hashed into the manifest |
| `GTOPT_STATIC_BUILD` | `OFF` | Static site variant (implies `GTOPT_SEALED`): static dependencies, built-in open-source solvers, SBOM in the install |
| `GTOPT_STATIC_LIBC` | `OFF` | Static variant only: `-static-pie` (glibc linked in, no plugins at all); site-only |
| `GTOPT_SEALED_SOLVERS` | `highs;osi` | Built-in backends of the static variant (never proprietary) |
| `GTOPT_SEALED_PUBLISH` | `OFF` | Artefact meant for publication: refuses proprietary backends and SCIP |
| `GTOPT_REPRODUCIBLE` | = `GTOPT_STATIC_BUILD` | `-ffile-prefix-map`, deterministic archives, `SOURCE_DATE_EPOCH` |

Proprietary solvers are never linked in: a site installs the vendor
library and builds the plugin, both hashed into its site-signed manifest
(sealed-install.md, "Building at the site"). The matching sealed install
of the Python tools is `tools/sealed_python_install.sh` (same document).

## Installing

### Release assets

Each release (`.github/workflows/release.yml`) attaches:

| Asset | What it is |
|-------|------------|
| `gtopt-<tag>-linux-x86_64.tar.gz` | Install tree (unpack anywhere, run `<dir>/bin/gtopt`): `bin/gtopt`, `lib/libspdlog.so.1.17`, `lib/gtopt/plugins/` (HiGHS plugin + `libhighs.so.1`, `libhighs_extras.so` (HiPO, OpenBLAS linked in)), `share/gtopt/` (defaults file, install manifest); made by `tools/package_release_tarball.sh` (`cmake --install`), which solves `cases/ieee_9b` on HiPO from the extracted tarball. Up to 1.3.0 it was a flat layout, which 1.4.0's fixed `<exe_dir>/../share/gtopt` defaults path cannot use |
| `gtopt-<tag>-linux-x86_64-sealed.tar.zst` | The sealed install tree (`GTOPT_SEALED=ON`, relinked from the same objects): every plugin the release build produced (HiGHS today) with the libraries it loads, verified against the signed install manifest; a proprietary plugin or SCIP fails the release. Other solvers: site builds |
| `gtopt.cdx.json` | CycloneDX SBOM |
| `SHA256SUMS`, `*.minisig` | Checksums and minisign signatures (when the release key is configured) |

GitHub attestations (build provenance, SBOM) cover both tarballs. Verify
with `tools/verify_release.sh [-p minisign.pub] --attestation <dir>`; the
sealed tree is described in
[docs/security/sealed-install.md](docs/security/sealed-install.md#36-published-variants).

**Building at the site.** A site makes the same sealed package from its
own normal build, with every solver it has (CPLEX, Gurobi, ... included):
`tools/package_sealed_release.sh --site --build-dir build --name NAME
--out dist --sign-key site.key`. It relinks only (exit 3 if anything
would compile), packages every built plugin with its libraries, signs the
manifest with the site key and smoke-solves IEEE 9-bus with each solver
from the installed tree. Every package holds at least one LP solver
(the pinned HiGHS is built when the build has none) and the built-in
sparse LU. A `--site` package is for that site only and is
never redistributed
([sealed-install.md §5](docs/security/sealed-install.md#5-building-at-the-site)).

### Non-root user install (default)

When configuring as a non-root user, `CMAKE_INSTALL_PREFIX` automatically
defaults to `~/.local` (the XDG user prefix) for a plain `cmake --install`.
(`install.sh` instead installs into its own directory, `~/opt/gtopt`, with
environment scripts and shell setup: [docs/install-layout.md](docs/install-layout.md);
`cmake --install build --prefix ~/opt/gtopt` gives the same tree without
the scripts.)  No `sudo` is needed:

```bash
cmake --install build
# Binary installed to: ~/.local/bin/gtopt
```

Ensure `~/.local/bin` is in your `PATH` (most modern Linux distributions
include it automatically; add the following to `~/.bashrc` or `~/.profile`
if it is missing):

```bash
export PATH="$HOME/.local/bin:$PATH"
```

Verify the installation:

```bash
gtopt --version
which gtopt
```

The install also places the built-in option defaults file at
`<prefix>/share/gtopt/gtopt-defaults.conf` (mode 0644).  The binary reads
its defaults only from that path relative to its own location
(`<prefix>/bin/../share/gtopt/`), checks the SHA-256 compiled into it and
refuses to start without it, so copy the binary together with that file
(same relative layout) when relocating an install.  `gtopt
--show-defaults` shows the file in use; see
[Built-in Defaults File](docs/planning-options.md#built-in-defaults-file).

### System-wide install (root)

To install to the system path (`/usr/local/bin/gtopt`), run as root or with
`sudo`:

```bash
sudo cmake --install build
```

### Custom prefix

Override the install location with `--prefix` at install time:

```bash
cmake --install build --prefix /opt/gtopt
# Binary will be at /opt/gtopt/bin/gtopt
# Add to PATH: export PATH=/opt/gtopt/bin:$PATH
```

Or set the prefix at configure time:

```bash
cmake -S standalone -B build -DCMAKE_INSTALL_PREFIX=/opt/gtopt
cmake --install build
```

To uninstall:

```bash
# Using the uninstall CMake target (recommended — works for all install types):
cmake --build build --target uninstall

# Or manually for a standalone binary-only install:
# System-wide install
sudo rm /usr/local/bin/gtopt

# User install
rm ~/.local/bin/gtopt
```

The `uninstall` target reads `build/install_manifest.txt` that was written by
the last `cmake --install` run and removes every file it contains.  It also
reads `build/scripts/scripts_install_manifest.txt` (written by the scripts
`install(CODE ...)` step) to remove pip-installed entry-point scripts such as
`gtopt_compare`, `cvs2parquet`, etc., which are not tracked in the main
cmake manifest.  Run `cmake --install` first if the manifests do not exist yet.

To verify that end-to-end tests work *without* installing the scripts (the
recommended development workflow):

```bash
# 1. Build
cmake -S all -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j$(nproc)

# 2. Install (records install_manifest.txt and scripts_install_manifest.txt)
cmake --install build

# 3. Uninstall — removes the gtopt binary and the pip-installed scripts
cmake --build build --target uninstall

# 4. Run e2e tests — must still pass using the source-tree gtopt_compare
cd build && ctest --output-on-failure -R gtopt_compare
```

The e2e pandapower comparison tests automatically fall back to running
`gtopt_compare` directly from the `scripts/` source tree (using
`PYTHONPATH=scripts/ python -m gtopt_compare`) when the installed
entry-point is not present.

## Building and Running Tests

### Unit Tests

Build and run the unit test suite (the **primary development target** is the
`test/` sub-project, not the root `CMakeLists.txt`):

```bash
# Configure — Arrow via APT (no CMAKE_PREFIX_PATH needed):
cmake -S test -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_COMPILER=gcc-14 \
  -DCMAKE_CXX_COMPILER=g++-14

# — or — Arrow via conda (pass conda base as prefix):
cmake -S test -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_COMPILER=gcc-14 \
  -DCMAKE_CXX_COMPILER=g++-14 \
  -DCMAKE_PREFIX_PATH="$(conda info --base)"

# Build
cmake --build build -j$(nproc)

# Run all tests
cd build && ctest --output-on-failure
# Expected: 100% tests passed, 0 tests failed out of 2000+
```

Run tests with verbose output:

```bash
cd build && ctest --output-on-failure --verbose
```

Run a specific test by name (doctest filter syntax):

```bash
./build/gtoptTests -tc="test name pattern"
# or bracket syntax:
./build/gtoptTests "[test name]"
```

### End-to-End Integration Tests

The standalone build includes end-to-end tests that run GTOpt against the sample
case in `cases/c0/` and validate output against reference results:

```bash
CC=gcc-14 CXX=g++-14 cmake -S standalone -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
ctest --test-dir build
```

### Test Coverage

To generate test coverage reports:

```bash
cmake -S test -B build/test -DENABLE_TEST_COVERAGE=ON
cmake --build build/test -j$(nproc)
ctest --test-dir build/test
# Coverage report will be generated in build/test/coverage/
```

## Formatting and Linting

The project uses clang-format and clang-tidy for code formatting and linting.

Format all source files:

```bash
cmake --build build --target format
```

Or manually:

```bash
cmake --build build --target fix-format
```

Check formatting without applying changes:

```bash
cmake --build build --target check-format
```

## Troubleshooting

### "CMake version too old"

**Error**: `CMake 3.31 or higher is required. You are running version X.XX`

**Solution**: Install a newer CMake from [cmake.org](https://cmake.org/download/).

### "Could not find GCC 14"

**Error**: `No CMAKE_CXX_COMPILER could be found` or version mismatch

**Solution**: Install GCC 14 and explicitly set the compiler:

```bash
CC=gcc-14 CXX=g++-14 cmake -S standalone -B build
```

### "Could not find Arrow" or "Could not find Parquet"

**Error**: `Could NOT find Arrow`, `Could NOT find Parquet`, or
`gtopt pins Arrow 26.x ..., but no Arrow 26 was found`

The configure accepts only the pinned Arrow/Parquet (see "Apache Arrow /
Parquet" above).  The error lists every Arrow package CMake considered
and its version.

**Solution A** — install the pinned release from the Apache APT repo
(Route A above):

```bash
pin=$(awk '$1 == "pkg-config:arrow" {print $2}' tools/dep_audit.lock)
sudo apt-get install -y --allow-downgrades \
  "libarrow-dev=${pin}-*" "libparquet-dev=${pin}-*"
pkg-config --modversion arrow parquet
```

**Solution B** — Arrow installed via conda (prefix not on default path):

```bash
# Tell CMake where to find ArrowConfig.cmake
cmake -S test -B build \
  -DCMAKE_PREFIX_PATH="$(conda info --base)" \
  -DCMAKE_C_COMPILER=gcc-14 \
  -DCMAKE_CXX_COMPILER=g++-14
```

**Solution C** — Arrow installed to a custom prefix:

```bash
export PKG_CONFIG_PATH=/path/to/arrow/lib/pkgconfig:$PKG_CONFIG_PATH
cmake -S test -B build -DCMAKE_PREFIX_PATH=/path/to/arrow
```

**Solution D** — build against the other version anyway (unsupported,
unaudited; a loud warning is printed): `-DGTOPT_ALLOW_UNPINNED_ARROW=ON`.

### "Could not find CBC"

**Error**: `Could NOT find CBC`

**Solution**: Install the CBC solver development package:

```bash
sudo apt-get install -y coinor-libcbc-dev
pkg-config --modversion cbc
```

### COIN-OR ABI Mismatch (undefined symbol errors)

**Error**:
`Failed to load plugin libgtopt_solver_osi.so: undefined symbol: _ZTv0_n24_N21OsiClpSolverInterface12initialSolveEv`
(or similar undefined symbol errors involving COIN-OR classes)

**Cause**: COIN-OR libraries (Osi, CoinUtils, Clp, OsiClp, Cbc, OsiCbc, Cgl)
are loaded from different installations with incompatible ABIs. For example,
CLP from a custom build at `/opt/coinor/lib` mixed with CBC from system
packages at `/lib/x86_64-linux-gnu/`. Use `ldd` to diagnose:

```bash
ldd /path/to/lib/gtopt/plugins/libgtopt_solver_osi.so | grep -E 'Osi|Clp|Cbc|Cgl|Coin'
```

If some libraries resolve to `/opt/coinor/lib` and others to system paths,
that's the conflict.

**Solution A** — Use all system packages (simplest):

```bash
sudo apt-get install -y coinor-libcbc-dev
```

Ensure `COIN_ROOT_DIR` is not set (or points to `/usr`) so CMake finds
everything from the system.

**Solution B** — Build all COIN-OR from source to a custom prefix:

```bash
cd /tmp
wget https://raw.githubusercontent.com/coin-or/coinbrew/master/coinbrew
chmod u+x coinbrew
./coinbrew fetch Cbc@master
./coinbrew build Cbc --prefix=/opt/coinor --tests=none
sudo ./coinbrew install Cbc --prefix=/opt/coinor
```

Then configure GTOpt with:

```bash
cmake -S all -B build -DCOIN_ROOT_DIR=/opt/coinor ...
```

> **Note**: CMake will now detect and warn about COIN-OR ABI mismatches at
> configure time. If CBC/OsiCbc are found from a different directory than the
> core Osi/CoinUtils, CBC support is automatically disabled with a warning to
> prevent runtime crashes.

### Build Fails with Compilation Errors

**Error**: Various C++ compilation errors

**Solution**: Ensure you're using GCC 14 or later:

```bash
g++-14 --version
CC=gcc-14 CXX=g++-14 cmake -S standalone -B build
```

Clear the build cache if switching compilers:

```bash
rm -rf build
CC=gcc-14 CXX=g++-14 cmake -S standalone -B build
```

### Tests Fail

**Error**: Tests fail during `ctest`

**Solution**:
1. Check that the binary runs successfully: `./build/gtopt --version`
2. Verify dependencies are correctly installed
3. Try running tests with verbose output: `ctest --test-dir build/test --verbose`
4. Check the test log files in `build/test/Testing/Temporary/`

### Installation Permission Denied

**Error**: `Permission denied` during `cmake --install`

**Cause**: The install prefix is set to a system directory (e.g.
`/usr/local`) that requires root privileges.

**Solution**: This should not happen for non-root users when configuring
with a fresh build directory, because `CMAKE_INSTALL_PREFIX` is
automatically defaulted to `~/.local`.  If it does occur:

```bash
# Option 1: install to user prefix (no sudo needed)
cmake --install build --prefix $HOME/.local
export PATH=$HOME/.local/bin:$PATH

# Option 2: system-wide install with sudo
sudo cmake --install build
```

## Next Steps

After successfully building and installing GTOpt:

- Read the [Usage Guide](docs/usage.md) for detailed usage instructions
- Try the [sample case](cases/c0/) to verify your installation
- Explore the [web service](webservice/INSTALL.md) for browser-based optimization
- Check out the [GUI service](guiservice/INSTALL.md) for visual case creation
