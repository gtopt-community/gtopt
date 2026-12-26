#!/usr/bin/env bash
# setup_sandbox.sh — Bootstrap a fresh Ubuntu 24.04 sandbox for building gtopt
#
# Usage:
#   bash tools/setup_sandbox.sh [OPTIONS]
#
# Options:
#   --no-python      Skip pre-installing Python scripts dependencies
#   --configure      Also run cmake configure after deps are installed
#   --build          Also run cmake --build after configure (implies --configure)
#   --build-type T   CMake build type: CIFast (default) | Debug | Release | RelWithDebInfo
#   --debug          Shortcut for --build-type Debug (full symbols, asserts)
#   --no-tidy-db     Skip creating the clang-tidy compile DB (build-tidy/)
#                    (--no-save-ccjson is accepted as an old alias)
#   --help           Show this help and exit
#   --check          Dependency check only: install nothing, report every
#                    missing tool with the exact command that installs it
#                    (exit 1 when a required one is missing)
#   --with-docs      Also install the docs toolchain: Doxygen (+ Pygments
#                    for m.css) and TeX Live for the white paper
#                    (latexmk, pdflatex, bibtex, IEEEtran, siunitx, ...)
#   --with-julia     Also install Julia (juliaup) + the packages of the
#                    tools/*.jl golden generators (optional; CPLEX.jl not
#                    installed -- it needs a licensed CPLEX)
#   --with-sparse-lu Also install the optional sparse LU backends of the
#                    AC power flow: KLU, SuperLU, Eigen (the builtin LU
#                    needs nothing).  They are opt-in at configure time:
#                    with --configure/--build this also passes
#                    -DGTOPT_SPARSE_LU_{KLU,SUPERLU,EIGEN}=ON
#   --with-ipopt     Also install Ipopt (coinor-libipopt-dev, EPL-2.0) for
#                    the optional NLP plugin of the AC-OPF (ac_opf_solver
#                    = ipopt; docs/methods/ac-opf.md)
#   --no-highs       Skip the pinned HiGHS with HiPO (built by default)
#   --highs-upstream Build upstream HiGHS (ERGO-Code tag v<pin>) instead of
#                    the gtopt DSE fork gtopt-community/HiGHS-dse tag
#                    gtopt-<pin>-dse.9 (the default, the HiGHS gtopt uses)
#
# Dependency groups (see also BUILDING.md):
#   required  compilers (Clang 22 / GCC 14 fallback), clang-format-22,
#             clang-tidy-23 (+ clang-format-23), ccache,
#             lld, ninja, COIN-OR CBC/CLP, Arrow/Parquet, Boost, spdlog,
#             LAPACK/BLAS, jemalloc, zlib/zstd/lz4/snappy, libsodium, lcov,
#             Graphviz (dot/neato: gtopt_diagram tests), cairo
#             (cairosvg), mdbtools (cen2gtopt / plexos2gtopt .accdb),
#             poppler-utils (pdftotext/pdfimages: leap2gtopt fetch-freedonia,
#             cen2gtopt heat rates, opendss2gtopt ATD),
#             uv, Python scripts[dev,lint] (ruff, pylint, mypy, ty,
#             pytest-cov, pytest-xdist, actionlint, shellcheck,
#             pre-commit), ctcache (tools/install_ctcache.sh),
#             HiGHS 1.16.1 WITH HiPO (+ OpenBLAS; METIS/AMD embedded):
#             the gtopt DSE fork (github.com/gtopt-community/HiGHS-dse,
#             tag gtopt-1.16.1-dse.9) built from source by
#             tools/build_highs_hipo.sh --fork dse.9 into
#             ~/opt/highs-1.16.1-dse.9-b2 (FindHiGHS prefers it); with
#             --highs-upstream upstream 1.16.1 into ~/opt/highs-1.16.1 (or
#             ~/opt/highs-1.16.1-hipo when the former holds a build
#             without HiPO: never overwritten)
#   optional  --with-docs, --with-julia, --with-sparse-lu, --with-ipopt; commercial / GPU LP solvers
#             (CPLEX, Gurobi, MindOpt, cuOpt) and SCIP are never
#             auto-installed -- see BUILDING.md.
#
# Build-type rationale:
#   CIFast is -O0 -g1 with gc-sections — no optimisation (fast compile) and
#   only minimal line-number debug info (backtraces still work on test
#   failures).  This is what CI and agent-driven iteration want: a pass/fail
#   signal plus a readable stack trace.  Reconfigure with --debug when you
#   actually need to step through code in gdb.
#
# What this script does (in the same order as .github/workflows/ubuntu.yml):
#   1. Install ccache + base APT packages (COIN-OR, Boost, spdlog, LAPACK, etc.)
#   2-3. Install Arrow/Parquet (conda) AND Clang 21 compiler IN PARALLEL.
#      If the LLVM APT repository is unavailable, fall back to GCC 14.
#   4. Pre-install Python scripts dev dependencies (speeds up CTest fixture).
#   5. (Optional) cmake configure — uses whichever compiler was installed.
#   6. (Optional) cmake --build + ctest.
#   7. (With --configure, Clang only) Create the clang-tidy compile DB in
#      build-tidy/ (configure-only, one entry per file, tests included):
#        tools/run_tidy.sh --configure
#      tools/run_tidy.sh then finds it automatically.  Use --no-tidy-db
#      to skip this step.
#
# Environment:
#   REPO_ROOT   Path to the repository root (default: directory containing this
#               script's parent, i.e. the repo root when called as
#               bash tools/setup_sandbox.sh from the repo root).
#
# Notes:
#   • Run from the repository root: bash tools/setup_sandbox.sh
#   • Idempotent: safe to run more than once; already-installed packages are
#     skipped automatically by apt-get / conda.
#   • Clang 21 is the preferred compiler (same as CI).  If the LLVM APT
#     repository is unreachable, GCC 14 is used as a fallback.  Both produce
#     a fully working build; the summary at the end reports which was chosen.
#   • Clang 22 (apt.llvm.org / Ubuntu 26.04) is the default toolchain.
#   • The clang-tidy DB lives in build-tidy/ (git-ignored, machine-local
#     paths); run the pre-commit tidy step with tools/run_tidy.sh.


set -euo pipefail

# ── Resolve repo root ──────────────────────────────────────────────────────────
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="${REPO_ROOT:-$(dirname "$SCRIPT_DIR")}"
cd "$REPO_ROOT"

# ── Defaults ──────────────────────────────────────────────────────────────────
INSTALL_PYTHON=true
CHECK_ONLY=false
WITH_DOCS=false
WITH_JULIA=false
WITH_SPARSE_LU=false
WITH_IPOPT=false
WITH_HIGHS=true
# The HiGHS pin (tools/highs_pin.sh): HIGHS_PIN_VERSION and HIGHS_FORK,
# the fork tag gtopt ships; --highs-upstream: HIGHS_FORK empty = upstream.
# shellcheck source=tools/highs_pin.sh
. "$SCRIPT_DIR/highs_pin.sh"
DO_CONFIGURE=false
DO_BUILD=false
BUILD_TYPE=CIFast
CLANG_VERSION=22
# Fingerprint of the apt.llvm.org signing key (llvm-snapshot.gpg.key).
LLVM_KEY_FPR=6084F3CF814B57C1CF12EFD515CF4D18AF4F7421
# Private scratch dir (never fixed, shared /tmp names) for downloads and
# the compiler hand-off between the parallel install jobs.
SANDBOX_TMP=$(mktemp -d "${TMPDIR:-/tmp}/gtopt-sandbox-XXXXXX")
trap 'rm -rf "$SANDBOX_TMP"' EXIT
TIDY_DB=true
# The sparse LU backends are opt-in at configure time (default OFF).
SPARSE_LU_CMAKE_ARGS=(-DGTOPT_SPARSE_LU_KLU=ON -DGTOPT_SPARSE_LU_SUPERLU=ON
                      -DGTOPT_SPARSE_LU_EIGEN=ON)

# ── Argument parsing ──────────────────────────────────────────────────────────
while [[ $# -gt 0 ]]; do
  case "$1" in
    --check)        CHECK_ONLY=true ;;
    --with-docs)    WITH_DOCS=true ;;
    --with-julia)   WITH_JULIA=true ;;
    --with-sparse-lu) WITH_SPARSE_LU=true ;;
    --with-ipopt)   WITH_IPOPT=true ;;
    --no-highs)     WITH_HIGHS=false ;;
    --highs-upstream) HIGHS_FORK="" ;;
    --no-python)    INSTALL_PYTHON=false ;;
    --configure)    DO_CONFIGURE=true ;;
    --build)        DO_CONFIGURE=true; DO_BUILD=true ;;
    --build-type)   shift; BUILD_TYPE="$1" ;;
    --debug)        BUILD_TYPE=Debug ;;
    --no-tidy-db|--no-save-ccjson) TIDY_DB=false ;;
    --help|-h)
      sed -n '2,/^# Notes:/p' "$0" | sed 's/^# \?//'
      exit 0 ;;
    *)
      echo "Unknown option: $1" >&2; exit 1 ;;
  esac
  shift
done

log()  { echo "▶ $*"; }
ok()   { echo "✓ $*"; }
warn() { echo "⚠ $*" >&2; }

# Arrow/Parquet pin: the audited version in tools/dep_audit.lock (the same
# rows cmake_local/ArrowPin.cmake reads; configure refuses another major).
ARROW_PIN=$(awk '$1 == "pkg-config:arrow" {print $2}' \
              "${REPO_ROOT}/tools/dep_audit.lock" 2>/dev/null || true)
ARROW_PIN=${ARROW_PIN:-unknown}
ARROW_MAJOR=${ARROW_PIN%%.*}
# arrow_installs: one "<version> <ArrowConfigVersion.cmake dir>" line per
# Arrow CMake package in the usual prefixes (APT, /usr/local, ~/.local,
# conda base, $CONDA_PREFIX, $CMAKE_PREFIX_PATH).
arrow_installs() {
  # Runs under set -euo pipefail: every probe must tolerate "not there".
  local prefixes=(/usr /usr/local "${HOME}/.local")
  local p d
  if command -v conda &>/dev/null; then
    p=$(conda info --base 2>/dev/null || true)
    if [[ -n "$p" ]]; then prefixes+=("$p"); fi
  fi
  if [[ -n "${CONDA_PREFIX:-}" ]]; then prefixes+=("$CONDA_PREFIX"); fi
  local -a extra=()
  IFS=':;' read -r -a extra <<< "${CMAKE_PREFIX_PATH:-}" || true
  prefixes+=("${extra[@]}")
  for p in "${prefixes[@]}"; do
    for d in "$p/lib" "$p/lib64" "$p/lib/$(uname -m)-linux-gnu"; do
      if [[ -d "$d" ]]; then
        find "$d" -maxdepth 3 \
          -path '*/cmake/Arrow/ArrowConfigVersion.cmake' 2>/dev/null || true
      fi
    done
  done | sort -u | while read -r f; do
    local v
    v=$(sed -n 's/^set(PACKAGE_VERSION "\([0-9][0-9.]*\)")$/\1/p' "$f" | head -1)
    echo "${v:-?} $(dirname "$f")"
  done
}
ARROW_CONDA_SPEC=("libarrow=${ARROW_MAJOR}.*" "libparquet=${ARROW_MAJOR}.*")
ARROW_APT_SPEC=("libarrow-dev=${ARROW_PIN}-*" "libparquet-dev=${ARROW_PIN}-*")

# ── Detect OS codename (needed for LLVM APT) ──────────────────────────────────
CODENAME=$(lsb_release --codename --short 2>/dev/null || \
           awk -F= '/^VERSION_CODENAME/{gsub(/["[:space:]]/, "", $2); print $2}' \
             /etc/os-release)
if [[ -z "$CODENAME" ]]; then
  echo "ERROR: could not determine OS codename (lsb_release and /etc/os-release failed)." >&2
  exit 1
fi

# ── Dependency lists (single source for install AND --check) ─────────────────
# Mirrors .github/actions/install-apt-deps plus what the Python test
# suite needs at runtime (graphviz, cairo, mdbtools, poppler-utils).
APT_BASE=(
  ccache lld ninja-build git
  coinor-libcbc-dev
  libboost-container-dev libspdlog-dev
  liblapack-dev libblas-dev
  libjemalloc-dev
  zlib1g-dev libzstd-dev zstd liblz4-dev lz4 libsnappy-dev libsodium-dev
  lcov
  graphviz libcairo2-dev
  mdbtools
  poppler-utils
  ca-certificates lsb-release wget curl
)
# White paper (docs/white_paper/main.tex \usepackage set) + Doxygen.
APT_DOCS=(
  doxygen latexmk
  texlive-latex-base texlive-latex-recommended texlive-latex-extra
  texlive-science texlive-publishers texlive-pictures
  texlive-fonts-recommended texlive-bibtex-extra
  # --no-install-recommends drops these; the white papers need them
  # (plain-generic macros pulled by tikz/xurl, cm-super T1 fonts).
  texlive-plain-generic cm-super
)
# Graphviz >= 14 (Ubuntu 26.04+) ships the neato layout engine -- the
# gtopt_diagram default -- as a separate plugin package; without it the
# `neato` binary exists but every -Kneato render fails.
if apt-cache show libgvplugin-neato-layout8 &>/dev/null; then
  APT_BASE+=(libgvplugin-neato-layout8)
fi
PIP_DOCS=(Pygments jinja2)
# Optional sparse LU backends of the AC power flow (the builtin LU needs
# nothing): KLU (LGPL, dlopen'd plugin), SuperLU (plugin), Eigen (headers).
APT_SPARSE_LU=(libsuitesparse-dev libsuperlu-dev libeigen3-dev)
# Imported by the integration-test validators (e2e_*_validate*, numstab_*);
# versions come from scripts/pyproject.toml.
TEST_PY_DEPS=(pandas pyarrow numpy pynacl)
test_py_deps_ok() { "$1" -c "import pandas, pyarrow, numpy, nacl" &>/dev/null; }
# Print the pinned requirement ("pandas>=2.0.0,<3.0") of each TEST_PY_DEPS.
test_py_dep_specs() {
  local d
  for d in "${TEST_PY_DEPS[@]}"; do
    grep -m1 -oE "\"${d}[<>=~][^\"]*\"" "$REPO_ROOT/scripts/pyproject.toml" | tr -d '"'
  done
}
# Standalone Python CLIs: `uv tool install` (one isolated env per tool,
# shims in ~/.local/bin -- works where the system Python has no pip).
UV_TOOLS=(ruff ty==0.0.107 actionlint-py shellcheck-py pre-commit)
JULIA_PKGS='["JSON","JuMP","HiGHS","DataFrames","UnitCommitment","PowerSystems","PowerSimulations","PowerSystemCaseBuilder","HydroPowerSimulations","StorageSystemsSimulations"]'
CLANG_TIDY_NEXT=23   # clang-tidy.yml TIDY_VERSION

# ── HiGHS with HiPO (required since gtopt 1.4.0) ─────────────────────────────
# The pinned HiGHS must have HiPO (the parallel interior point of gtopt's
# `barrier`).  Default: the gtopt DSE fork (gtopt-community/HiGHS-dse, tag
# gtopt-<pin>-$HIGHS_FORK) in ~/opt/highs-<pin>-$HIGHS_FORK-$HIGHS_RECIPE,
# the prefix FindHiGHS prefers (a new recipe = a new prefix: an older
# layout in use by other jobs is never overwritten).  --highs-upstream: upstream HiGHS;
# ~/opt/highs-<pin> is FindHiGHS's upstream default; a host whose
# ~/opt/highs-<pin> was built WITHOUT HiPO gets ~/opt/highs-<pin>-hipo
# instead (FindHiGHS prefers it) -- the old prefix is never overwritten,
# so jobs using it keep running.
HIGHS_PIN=$HIGHS_PIN_VERSION
HIGHS_PLAIN_PREFIX="$HOME/opt/highs-${HIGHS_PIN}"
HIGHS_HIPO_PREFIX="$HOME/opt/highs-${HIGHS_PIN}-hipo"
HIGHS_FORK_PREFIX="$HOME/opt/highs-${HIGHS_PIN}-${HIGHS_FORK}-${HIGHS_RECIPE}"
highs_hipo_found() {  # prints the prefix with HiPO, rc 1 if none
  local d cands=("$HIGHS_HIPO_PREFIX" "$HIGHS_PLAIN_PREFIX")
  local -a fork_arg=()
  [[ -n $HIGHS_FORK ]] && cands=("$HIGHS_FORK_PREFIX") fork_arg=(--fork "$HIGHS_FORK")
  for d in "${cands[@]}"; do
    if bash "$REPO_ROOT/tools/build_highs_hipo.sh" --check "$d" "${fork_arg[@]}" &>/dev/null; then
      echo "$d"; return 0
    fi
  done
  return 1
}
highs_hipo_target() {  # where a missing HiPO build goes
  if [[ -n $HIGHS_FORK ]]; then
    echo "$HIGHS_FORK_PREFIX"
  elif [[ -e "$HIGHS_PLAIN_PREFIX/include/highs/HConfig.h" ]]; then
    echo "$HIGHS_HIPO_PREFIX"
  else
    echo "$HIGHS_PLAIN_PREFIX"
  fi
}

# ── ccache configuration (advisory) ──────────────────────────────────────────
CCACHE_MIN_GB=20
# home_is_shared: $HOME is an NFS mount, or this host exports it over NFS
# (the server sees a local disk).  NFS_ETAB: the server's export table.
home_is_shared() {
  local path
  [[ $(stat -f -c %T "$HOME" 2>/dev/null) == nfs* ]] && return 0
  while read -r path _; do
    [[ $path != / && "$HOME/" == "${path%/}/"* ]] && return 0
  done < <(cat "${NFS_ETAB:-/var/lib/nfs/etab}" 2>/dev/null)
  return 1
}
# check_ccache_config: warn when the EFFECTIVE configuration (`ccache -p`,
# so environment included) has a small cache, or no second level on hosts
# that share $HOME.  CCACHE_DIR makes ccache read $CCACHE_DIR/ccache.conf
# and skip ~/.config/ccache/ccache.conf: settings there are then lost.
check_ccache_config() {
  command -v ccache &>/dev/null || return 0
  local conf size remote gb good=true hint=""
  conf=$(ccache -p 2>/dev/null) || { warn "ccache -p failed"; return 0; }
  size=$(sed -n 's/^([^)]*) max_size = //p' <<<"$conf")
  remote=$(sed -n 's/^([^)]*) remote_storage = *//p' <<<"$conf")
  if [[ -n "${CCACHE_DIR:-}" ]]; then
    hint=" (CCACHE_DIR is set: ccache reads $CCACHE_DIR/ccache.conf, not ~/.config/ccache/ccache.conf)"
  fi
  # "120.0 GB", "5.0G", "30.0 GiB", "500.0 MB"; 0 = no limit.
  gb=$(awk '{
      n = $1 + 0; u = toupper($0); gsub(/[^KMGT]/, "", u); u = substr(u, 1, 1)
      f = u == "T" ? 1000 : u == "M" ? 0.001 : u == "K" ? 0.000001 : 1
      printf "%.3f", n * f
    }' <<<"$size")
  if [[ -n "$size" ]] &&
     awk -v g="$gb" -v m="$CCACHE_MIN_GB" 'BEGIN { exit !(g > 0 && g < m) }'; then
    good=false
    warn "ccache max_size is $size, below ${CCACHE_MIN_GB} GB: concurrent builds evict each other  -> ccache --max-size=30G$hint"
  fi
  if [[ -z "$remote" ]] && home_is_shared; then
    good=false
    warn "ccache has no remote_storage, and \$HOME is shared between hosts: each host compiles everything again  -> ccache --set-config 'remote_storage=file:$HOME/.cache/ccache-shared|update-mtime=true'$hint"
  fi
  if $good; then ok "ccache config: max_size ${size:-default}, remote_storage ${remote:-none}"; fi
}

# ── --check: report only, install nothing ────────────────────────────────────
if $CHECK_ONLY; then
  missing_apt=() missing_other=() req_missing=0
  apt_ok() { dpkg-query -W -f='${Status}' "$1" 2>/dev/null \
               | grep -q 'install ok installed'; }
  need_cmd() {  # need_cmd <required|optional> <cmd> <how-to-install>
    if command -v "$2" &>/dev/null; then ok "$2"; return; fi
    warn "missing ($1): $2  -> $3"
    if [[ "$1" == required ]]; then
      missing_other+=("$2: $3")
      req_missing=1
    fi
    return 0
  }
  echo "== APT packages (required)"
  for p in "${APT_BASE[@]}"; do
    apt_ok "$p" || { missing_apt+=("$p"); req_missing=1; }
  done
  echo "== Arrow/Parquet (pinned ${ARROW_PIN}, tools/dep_audit.lock)"
  arrow_pinned=0
  while read -r v dir; do
    [[ -z "$v" ]] && continue
    if [[ "${v%%.*}" == "$ARROW_MAJOR" ]]; then
      if [[ "$v" == "$ARROW_PIN" ]]; then
        ok "Arrow $v at $dir"
      else
        warn "Arrow $v at $dir: pinned major, but not the audited $ARROW_PIN (configure fails; run the input-parser audit or install $ARROW_PIN)"
      fi
      arrow_pinned=1
    else
      warn "Arrow $v at $dir: NOT the pinned major ${ARROW_MAJOR} (configure skips it; remove it so no binary links it by accident)"
    fi
  done < <(arrow_installs)
  if (( ! arrow_pinned )); then
    missing_other+=("Arrow/Parquet ${ARROW_PIN}: APT apt-get install ${ARROW_APT_SPEC[*]} (Apache Arrow repo, BUILDING.md) or conda install -c conda-forge ${ARROW_CONDA_SPEC[*]}")
    req_missing=1
  fi
  echo "== Tools (required)"
  if ! command -v "clang-${CLANG_VERSION}" &>/dev/null && \
     ! command -v g++-14 &>/dev/null; then
    missing_other+=("clang-${CLANG_VERSION} (or g++-14): bash tools/setup_sandbox.sh")
    req_missing=1
  fi
  for t in "clang-format-${CLANG_VERSION}" "clang-tidy-${CLANG_VERSION}" \
           "clang-tidy-${CLANG_TIDY_NEXT}"; do
    need_cmd required "$t" "apt.llvm.org llvm-toolchain-${CODENAME}-${t##*-} (bash tools/setup_sandbox.sh)"
  done
  for t in cmake dot mdb-export pdftotext pdfimages python3; do
    need_cmd required "$t" "see the APT list above"
  done
  need_cmd required uv "curl -LsSf https://astral.sh/uv/install.sh | sh"
  if command -v dot &>/dev/null; then
    if echo 'graph { a }' | dot -Kneato -Tsvg > /dev/null 2>&1; then
      ok "graphviz neato layout engine"
    else
      [[ " ${missing_apt[*]} " == *" libgvplugin-neato-layout8 "* ]] \
        || missing_apt+=(libgvplugin-neato-layout8)
      req_missing=1
      warn "missing (required): graphviz neato layout engine"
    fi
  fi
  need_cmd required ruff "uv tool install ruff  (fallback: pip install --user ruff)"
  need_cmd required ty "uv tool install ty==0.0.107  (pin: scripts/pyproject.toml)"
  need_cmd required actionlint "uv tool install actionlint-py"
  need_cmd required shellcheck "uv tool install shellcheck-py"
  need_cmd required pre-commit "uv tool install pre-commit"
  for t in pylint mypy pytest; do
    need_cmd required "$t" 'uv pip install -e "./scripts[dev]" (needs the scripts deps in the same env)'
  done
  # Integration-test validators (e2e_*_validate*, numstab_*) import these;
  # integration_test/cmake/SelectTestPython.cmake picks the first Python
  # that has them (GTOPT_TEST_PYTHON, venv, then PATH).
  test_py="${GTOPT_TEST_PYTHON:-${VIRTUAL_ENV:+$VIRTUAL_ENV/bin/python}}"
  test_py="${test_py:-python3}"
  if test_py_deps_ok "$test_py"; then
    ok "test Python deps: ${TEST_PY_DEPS[*]} ($test_py)"
  else
    missing_other+=("pandas/pyarrow/numpy/pynacl for $test_py: uv pip install -e \"./scripts[dev]\" (or set GTOPT_TEST_PYTHON)")
    req_missing=1
  fi
  ctc="${CTCACHE_HOME:-$HOME/.local/opt/ctcache}"
  if [[ -x "$ctc/clang-tidy" || -x "$HOME/opt/ctcache/clang-tidy" ]]; then
    ok "ctcache"
  else
    missing_other+=("ctcache: bash tools/install_ctcache.sh")
    req_missing=1
  fi
  echo "== ccache configuration (advisory)"
  check_ccache_config
  echo "== HiGHS ${HIGHS_PIN} with HiPO (required)"
  if hp=$(highs_hipo_found); then
    ok "HiGHS ${HIGHS_PIN} with HiPO at $hp"
  else
    if [[ -e "$HIGHS_PLAIN_PREFIX/include/highs/HConfig.h" ]]; then
      warn "$HIGHS_PLAIN_PREFIX has HiGHS WITHOUT HiPO (barrier = serial IPX)"
    fi
    missing_other+=("HiGHS ${HIGHS_PIN} with HiPO: bash tools/build_highs_hipo.sh --prefix $(highs_hipo_target)${HIGHS_FORK:+ --fork $HIGHS_FORK}  (or bash tools/setup_sandbox.sh)")
    req_missing=1
  fi
  echo "== Optional: --with-docs"
  for p in "${APT_DOCS[@]}"; do apt_ok "$p" || warn "missing (optional docs): $p"; done
  command -v tectonic &>/dev/null && ok "tectonic (white paper, CI engine)"
  echo "== Optional: --with-sparse-lu"
  for p in "${APT_SPARSE_LU[@]}"; do apt_ok "$p" || warn "missing (optional sparse LU): $p"; done
  echo "== Optional: --with-julia"
  need_cmd optional julia "bash tools/setup_sandbox.sh --with-julia"
  echo "== Optional: --with-ipopt"
  apt_ok coinor-libipopt-dev || pkg-config --exists ipopt \
    || warn "missing (optional AC-OPF NLP plugin): coinor-libipopt-dev"
  echo "== Optional: LP solvers (never auto-installed)"
  for t in highs cbc clp cplex gurobi_cl scip; do
    command -v "$t" &>/dev/null && ok "$t" || echo "  - $t not on PATH"
  done
  # A gtopt distribution in the user / system site-packages can shadow
  # this checkout's packages; an editable install of this
  # checkout is fine.  Same scan as `install.sh --check`.
  echo "== Stray gtopt Python distributions (user / system site-packages)"
  stray=$(GTOPT_INSTALL_NO_MAIN=1 bash -c \
    'source "$0"; stray_gtopt_dists "$1"' "$REPO_ROOT/install.sh" "$REPO_ROOT")
  stray_found=0
  if [[ -n "$stray" ]]; then
    stray_found=1
    while IFS=$'\t' read -r label dir; do
      warn "stray: $label in $dir  -> python3 -m pip uninstall [--user] ${label%% *}"
    done <<<"$stray"
  else
    ok "no stray gtopt distributions"
  fi
  echo ""
  if ((${#missing_apt[@]})); then
    echo "Install missing required APT packages with:"
    echo "  sudo apt-get install -y --no-install-recommends ${missing_apt[*]}"
  fi
  for m in "${missing_other[@]}"; do echo "  * $m"; done
  if ((req_missing)); then
    echo "RESULT: required dependencies missing"; exit 1
  fi
  if ((stray_found)); then
    echo "RESULT: stray gtopt Python distributions (remove them: they shadow this checkout)"; exit 1
  fi
  echo "RESULT: all required dependencies present"; exit 0
fi

# ── Step 1: ccache + base APT packages ────────────────────────────────────────
# ccache MUST be installed before cmake configure; cmake bakes the launcher
# path into the build system at configure time.  Installing it later requires
# deleting the build directory and reconfiguring from scratch.
log "Installing ccache and base APT packages..."
sudo apt-get update -q
sudo apt-get install -y --no-install-recommends "${APT_BASE[@]}"
ok "ccache and base packages installed"

# ccache sizing: one full CIFast build is ~0.2 GB, but each worktree /
# build type / compiler adds its own set and the 5 GB default thrashes
# with several concurrent builds.  Only raise the limit while it is
# still the built-in default (a user setting wins).  base_dir /
# hash_dir / sloppiness are passed per invocation by
# cmake_local/Ccache.cmake; keep the cache dir on local disk (export
# CCACHE_DIR per host when $HOME is an NFS mount).
if ccache -p 2>/dev/null | grep -q '^(default) max_size'; then
  ccache --max-size=30G > /dev/null && ok "ccache max_size set to 30G"
fi

# ── Steps 2-3: Arrow/Parquet + Compiler (in parallel) ────────────────────────
# These two installations are independent and can run concurrently, saving
# ~1-2 minutes on fresh setups.

# --- Arrow / Parquet via conda-forge ---
install_arrow() {
  # Always use conda-forge.  The APT Arrow packages (packages.apache.org) are
  # NOT used in sandbox/agent environments because the APT libarrow version can
  # conflict with the conda libarrow at link time.
  # Conda gives a self-consistent Arrow+Parquet+Boost set that always matches.

  # Ensure conda itself works.  Some sandbox images ship a broken certifi
  # package (ImportError: cannot import name 'where') or a libmamba solver
  # that cannot load.  Fix both before proceeding.
  if command -v conda &>/dev/null; then
    if ! python3 -c "import certifi; certifi.where()" &>/dev/null; then
      warn "certifi is broken in conda's Python -- reinstalling..."
      pip install certifi --force-reinstall --upgrade --quiet 2>/dev/null || true
    fi
    if ! conda info --base &>/dev/null 2>&1; then
      warn "conda default solver is broken -- switching to classic solver"
      conda config --set solver classic 2>/dev/null || true
    fi
  fi

  # Check that the *real* Arrow library at the pinned major is installed
  # (not just the dummy arrow-cpp transitional package v0.2.post, nor
  # another major: configure refuses it).
  local CONDA_PREFIX_DIR found_ver=""
  CONDA_PREFIX_DIR="$(conda info --base 2>/dev/null || echo "")"
  if [[ -n "$CONDA_PREFIX_DIR" ]]; then
    local cfg="$CONDA_PREFIX_DIR/lib/cmake/Arrow/ArrowConfigVersion.cmake"
    [[ -f "$cfg" ]] && found_ver=$(sed -n \
      's/^set(PACKAGE_VERSION "\([0-9][0-9.]*\)")$/\1/p' "$cfg" | head -1)
  fi
  if [[ "${found_ver%%.*}" == "$ARROW_MAJOR" ]]; then
    ok "Arrow/Parquet ${found_ver} already installed via conda (pin ${ARROW_PIN})"
    [[ "$found_ver" == "$ARROW_PIN" ]] || \
      warn "conda Arrow ${found_ver} is not the audited ${ARROW_PIN}: configure will fail until it is audited or replaced"
    return 0
  fi
  [[ -n "$found_ver" ]] && \
    warn "conda Arrow ${found_ver} is not the pinned major ${ARROW_MAJOR}: replacing it"

  if ! command -v conda &>/dev/null; then
    echo "ERROR: conda not found.  Install Miniconda/Anaconda first." >&2
    return 1
  fi
  log "Installing Arrow/Parquet ${ARROW_MAJOR}.x via conda-forge..."
  conda remove -y --force arrow-cpp parquet-cpp 2>/dev/null || true
  if ! conda install -y -c conda-forge "${ARROW_CONDA_SPEC[@]}" boost-cpp 2>/dev/null; then
    warn "conda install failed with default solver -- retrying with classic solver..."
    conda install -y --solver=classic -c conda-forge "${ARROW_CONDA_SPEC[@]}" boost-cpp
  fi
  ok "Arrow/Parquet installed via conda-forge"
}

# --- Compiler: Clang 21 preferred, GCC 14 fallback ---
install_compiler() {
  local VER=$CLANG_VERSION

  if (
    set -e

    local key="${SANDBOX_TMP}/llvm-snapshot.gpg.key"
    for attempt in 1 2 3; do
      wget -qO "$key" \
        https://apt.llvm.org/llvm-snapshot.gpg.key && break
      echo "Attempt ${attempt}/3: wget gpg key failed; retrying in 15 s..." >&2
      if [[ $attempt -lt 3 ]]; then sleep 15; else exit 1; fi
    done
    if ! gpg --show-keys --with-colons "$key" 2>/dev/null \
        | grep -q ":${LLVM_KEY_FPR}:"; then
      echo "LLVM APT key fingerprint mismatch (expected ${LLVM_KEY_FPR})" >&2
      exit 1
    fi

    sudo gpg --yes --dearmor -o /usr/share/keyrings/llvm-snapshot.gpg "$key"

    echo "deb [signed-by=/usr/share/keyrings/llvm-snapshot.gpg] \
    https://apt.llvm.org/${CODENAME}/ llvm-toolchain-${CODENAME}-${VER} main" \
      | sudo tee /etc/apt/sources.list.d/llvm-${VER}.list

    for attempt in 1 2 3; do
      sudo apt-get update -q \
        -o "Dir::Etc::sourcelist=/etc/apt/sources.list.d/llvm-${VER}.list" \
        -o "Dir::Etc::sourceparts=-" && break
      echo "Attempt ${attempt}/3: apt-get update failed; retrying in 15 s..." >&2
      if [[ $attempt -lt 3 ]]; then sleep 15; else exit 1; fi
    done

    sudo apt-get install -y --no-install-recommends \
      clang-${VER} clang-tools-${VER} clang-format-${VER} clang-tidy-${VER} \
      lld-${VER} \
      llvm-${VER}-dev llvm-${VER}-tools libomp-${VER}-dev \
      libc++-${VER}-dev libc++abi-${VER}-dev \
      libclang-common-${VER}-dev libclang-${VER}-dev libclang-cpp${VER}-dev
  ); then
    for versioned in /usr/bin/clang*-"${VER}" /usr/bin/llvm*-"${VER}" /usr/bin/lld-"${VER}" /usr/bin/ld.lld-"${VER}" /usr/bin/wasm-ld-"${VER}" /usr/bin/lld-link-"${VER}"; do
      [ -e "$versioned" ] || continue
      base=$(basename "$versioned" "-${VER}")
      sudo update-alternatives --remove-all "$base" 2>/dev/null || true
      sudo update-alternatives --install /usr/bin/"$base" "$base" \
        "$versioned" 100
    done
    ok "Clang ${VER} installed and registered as default 'clang'/'clang++'"
    echo "clang" > "${SANDBOX_TMP}/compiler"
  else
    warn "Clang ${VER} installation failed (LLVM APT repo unreachable?)."
    warn "Falling back to GCC 14."
    sudo apt-get install -y --no-install-recommends gcc-14 g++-14
    ok "GCC 14 installed as fallback compiler"
    echo "gcc" > "${SANDBOX_TMP}/compiler"
  fi
}

log "Installing Arrow/Parquet and compiler in parallel..."
install_arrow &
ARROW_PID=$!
install_compiler &
COMPILER_PID=$!

ARROW_OK=true
COMPILER_OK=true
wait $ARROW_PID || ARROW_OK=false
wait $COMPILER_PID || COMPILER_OK=false

if ! $ARROW_OK; then
  echo "ERROR: Arrow/Parquet installation failed." >&2
  exit 1
fi
if ! $COMPILER_OK; then
  echo "ERROR: Compiler installation failed." >&2
  exit 1
fi

ARROW_INSTALLED_VIA="conda"
if [[ -f "${SANDBOX_TMP}/compiler" ]] && [[ "$(cat "${SANDBOX_TMP}/compiler")" == "clang" ]]; then
  CLANG_INSTALLED=true
  CC=clang
  CXX=clang++
else
  CLANG_INSTALLED=false
  CC=gcc-14
  CXX=g++-14
fi

# ── Step 4: Python scripts dependencies ──────────────────────────────────────
# Pre-installing BEFORE cmake configure ensures cmake's
# find_program(PYTHON_EXECUTABLE) picks the same Python that already has all
# packages, reducing the scripts-install-deps CTest fixture from ~35 s to ~3 s.
if $INSTALL_PYTHON; then
  if ! command -v uv &>/dev/null; then
    log "uv not found -- installing..."
    pip install --break-system-packages uv -q 2>/dev/null \
      || pip install uv -q 2>/dev/null \
      || { curl -LsSf https://astral.sh/uv/install.sh | sh \
           && export PATH="$HOME/.local/bin:$PATH"; }
    ok "uv installed"
  fi
  log "Pre-installing Python scripts dev dependencies..."
  uv pip install --system --break-system-packages -q -e "./scripts[dev,lint]" 2>/dev/null \
    || uv pip install --system -q -e "./scripts[dev,lint]" 2>/dev/null \
    || pip install --break-system-packages -q -e "./scripts[dev,lint]" 2>/dev/null \
    || warn "scripts[dev,lint] was not installed in the system Python (no write access?)"
  # Without root the system Python is read-only: the user site is enough for
  # the integration tests.
  if ! test_py_deps_ok python3; then
    mapfile -t specs < <(test_py_dep_specs)
    uv pip install -q --python "$(command -v python3)" --break-system-packages \
      --target "$(python3 -m site --user-site)" "${specs[@]}" \
      || warn "could not install ${specs[*]}"
  fi
  if test_py_deps_ok python3; then
    ok "test Python deps: ${TEST_PY_DEPS[*]}"
  else
    warn "python3 cannot import ${TEST_PY_DEPS[*]}: the integration tests will fail"
    exit 1
  fi
  for t in "${UV_TOOLS[@]}"; do
    uv tool install -q "$t" 2>/dev/null || warn "uv tool install $t failed"
  done
  ok "standalone Python CLIs installed with uv tool (~/.local/bin)"
fi

# ── Step 4b: clang-tidy-23 (CI clang-tidy job) + ctcache ─────────────────────
# Best effort: clang-tidy-${CLANG_TIDY_NEXT} is installed versioned only (no
# update-alternatives), so the default clang/clang-format stay at
# ${CLANG_VERSION}.  clang-${CLANG_TIDY_NEXT} is installed too: run_tidy.sh
# configures the tidy DB with the clang++ matching clang-tidy.
if command -v "clang-tidy-${CLANG_TIDY_NEXT}" &>/dev/null; then
  ok "clang-tidy-${CLANG_TIDY_NEXT} already installed"
elif (
  set -e
  V=$CLANG_TIDY_NEXT
  [[ -f /usr/share/keyrings/llvm-snapshot.gpg ]]
  echo "deb [signed-by=/usr/share/keyrings/llvm-snapshot.gpg] \
  https://apt.llvm.org/${CODENAME}/ llvm-toolchain-${CODENAME}-${V} main" \
    | sudo tee "/etc/apt/sources.list.d/llvm-${V}.list" > /dev/null
  sudo apt-get update -q \
    -o "Dir::Etc::sourcelist=/etc/apt/sources.list.d/llvm-${V}.list" \
    -o "Dir::Etc::sourceparts=-"
  sudo apt-get install -y --no-install-recommends \
    "clang-${V}" "clang-tidy-${V}" "clang-format-${V}"
); then
  ok "clang-tidy-${CLANG_TIDY_NEXT} installed"
else
  warn "clang-tidy-${CLANG_TIDY_NEXT} not installed (LLVM repo unavailable?)"
fi

# ctcache: pinned checkout, the pin lives in tools/install_ctcache.sh
# (shared with .github/workflows/clang-tidy.yml).
if [[ -f tools/install_ctcache.sh ]]; then
  bash tools/install_ctcache.sh || warn "ctcache install failed"
else
  warn "tools/install_ctcache.sh not present -- ctcache not installed"
fi

# ── Step 4b2: HiGHS with HiPO (required, built from source) ──────────────────
if $WITH_HIGHS; then
  if hp=$(highs_hipo_found); then
    ok "HiGHS ${HIGHS_PIN} with HiPO at $hp"
  else
    hp=$(highs_hipo_target)
    log "Building HiGHS ${HIGHS_PIN} with HiPO into $hp (~5-10 min)..."
    fork_args=()
    [[ -n $HIGHS_FORK ]] && fork_args=(--fork "$HIGHS_FORK")
    if bash tools/build_highs_hipo.sh --prefix "$hp" "${fork_args[@]}"; then
      ok "HiGHS ${HIGHS_PIN} with HiPO at $hp"
    else
      warn "HiGHS with HiPO build failed; see BUILDING.md (HiGHS)"
    fi
  fi
fi

# ── Step 4c: optional groups ─────────────────────────────────────────────────
if $WITH_DOCS; then
  log "Installing docs toolchain (Doxygen + TeX Live for the white paper)..."
  sudo apt-get install -y --no-install-recommends "${APT_DOCS[@]}"
  uv pip install --system --break-system-packages -q "${PIP_DOCS[@]}" 2>/dev/null \
    || pip install --break-system-packages -q "${PIP_DOCS[@]}"
  ok "docs toolchain installed (white paper: cmake --build build --target white_paper)"
fi

if $WITH_SPARSE_LU; then
  log "Installing the optional sparse LU backends (KLU, SuperLU, Eigen)..."
  sudo apt-get install -y --no-install-recommends "${APT_SPARSE_LU[@]}"
  ok "sparse LU backends installed; they are opt-in: configure with ${SPARSE_LU_CMAKE_ARGS[*]} (--configure/--build pass them; gtopt --list-linear-solvers)"
fi

if $WITH_IPOPT; then
  log "Installing Ipopt (NLP plugin of the AC-OPF)..."
  sudo apt-get install -y --no-install-recommends coinor-libipopt-dev \
    && ok "Ipopt installed (reconfigure: plugin libgtopt_nlp_ipopt.so)" \
    || warn "coinor-libipopt-dev unavailable; see BUILDING.md (Ipopt)"
fi

if $WITH_JULIA; then
  if ! command -v julia &>/dev/null && [[ ! -x "$HOME/.juliaup/bin/julia" ]]; then
    log "Installing Julia via juliaup..."
    curl -fsSL https://install.julialang.org | sh -s -- --yes
  fi
  JULIA_BIN="$(command -v julia || echo "$HOME/.juliaup/bin/julia")"
  log "Installing Julia packages for tools/*.jl goldens..."
  "$JULIA_BIN" -e "using Pkg; Pkg.add(${JULIA_PKGS})" \
    || warn "Julia package install failed"
  ok "Julia ready (ucjl_solve_golden.jl also needs CPLEX.jl + a CPLEX licence)"
fi

# ── Steps 5-6: Configure and build (optional) ─────────────────────────────────
if $DO_CONFIGURE; then
  # Determine the cmake prefix path – always conda for Arrow in sandboxes
  CMAKE_PREFIX_ARG="-DCMAKE_PREFIX_PATH=$(conda info --base)"

  # CPM package cache – reuse downloaded CMake packages across repeated runs.
  # Matches the CPM_SOURCE_CACHE env variable used by ubuntu.yml CI.
  CPM_CACHE="${HOME}/.cache/cpm_modules"
  mkdir -p "${CPM_CACHE}"

  log "Configuring cmake (${BUILD_TYPE}, ${CC}/${CXX})..."
  CMAKE_ARGS=(
    -S all -B build
    "-DCMAKE_BUILD_TYPE=${BUILD_TYPE}"
    "-DCMAKE_C_COMPILER=${CC}"
    "-DCMAKE_CXX_COMPILER=${CXX}"
    -DCMAKE_C_COMPILER_LAUNCHER=ccache
    -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
    "-DCPM_SOURCE_CACHE=${CPM_CACHE}"
  )
  if [[ -n "${CMAKE_PREFIX_ARG}" ]]; then
    CMAKE_ARGS+=("${CMAKE_PREFIX_ARG}")
  fi
  TIDY_SPARSE_LU=""
  if $WITH_SPARSE_LU; then
    CMAKE_ARGS+=("${SPARSE_LU_CMAKE_ARGS[@]}")
    TIDY_SPARSE_LU="${SPARSE_LU_CMAKE_ARGS[*]}"
  fi
  cmake "${CMAKE_ARGS[@]}"
  ok "cmake configure done"

  # clang-tidy compile DB (configure-only, non-unity, no PCH) — see
  # tools/run_tidy.sh.  Needs Clang: a GCC command line does not parse.
  if $TIDY_DB && $CLANG_INSTALLED; then
    log "Configuring the clang-tidy compile DB (build-tidy/)..."
    CXX="${CXX}" CC="${CC}" \
      GTOPT_TIDY_CMAKE_ARGS="${CMAKE_PREFIX_ARG} -DCPM_SOURCE_CACHE=${CPM_CACHE} ${TIDY_SPARSE_LU}" \
      bash tools/run_tidy.sh --configure "${REPO_ROOT}/build-tidy" \
      && ok "clang-tidy DB ready: tools/run_tidy.sh [files]" \
      || warn "clang-tidy DB configure failed (tools/run_tidy.sh --configure)"
  fi
fi

if $DO_BUILD; then
  log "Building..."
  cmake --build build -j"$(nproc)"
  ok "Build complete"

  log "Running tests..."
  (cd build && ctest --output-on-failure -j"$(nproc)")
  ok "All tests passed"
fi

# ── Summary ────────────────────────────────────────────────────────────────────
if $CLANG_INSTALLED; then
  COMPILER_LINE=" Compiler     : Clang ${CLANG_VERSION} ($(clang --version 2>/dev/null | head -1))"
else
  COMPILER_LINE=" Compiler     : GCC 14 fallback ($(${CXX} --version 2>/dev/null | head -1))"
fi
echo ""
echo "======================================================="
echo " gtopt sandbox setup complete"
echo " Arrow source : ${ARROW_INSTALLED_VIA}"
echo "${COMPILER_LINE}"
echo " ccache       : $(ccache --version 2>/dev/null | head -1)"
if $DO_BUILD; then
  echo " Build        : build/"
  if [[ -f build-tidy/compile_commands.json ]]; then
    echo " clang-tidy DB: build-tidy/ (tools/run_tidy.sh)"
  fi
fi
if ! $CLANG_INSTALLED; then
  echo ""
  echo " NOTE: CI always uses Clang 21.  GCC 14 is a local-only fallback."
  echo "       Re-run this script when the LLVM APT repository is reachable"
  echo "       to switch to Clang 21."
fi
echo "======================================================="
echo ""
echo "Next steps:"
if ! $DO_CONFIGURE; then
  if [[ "$ARROW_INSTALLED_VIA" == "conda" ]]; then
    # shellcheck disable=SC2016  # printed literally for the user
    PREFIX_HINT='  -DCMAKE_PREFIX_PATH="$(conda info --base)"'
  else
    PREFIX_HINT=""
  fi
  echo "  cmake -S all -B build \\"
  echo "    -DCMAKE_BUILD_TYPE=CIFast \\"
  echo "    -DCMAKE_C_COMPILER=${CC} \\"
  echo "    -DCMAKE_CXX_COMPILER=${CXX} \\"
  if [[ -n "$PREFIX_HINT" ]]; then
    echo "    -DCMAKE_C_COMPILER_LAUNCHER=ccache \\"
    echo "    -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \\"
    echo "    -DCPM_SOURCE_CACHE=\${HOME}/.cache/cpm_modules \\"
    echo "    ${PREFIX_HINT}"
  else
    echo "    -DCMAKE_C_COMPILER_LAUNCHER=ccache \\"
    echo "    -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \\"
    echo "    -DCPM_SOURCE_CACHE=\${HOME}/.cache/cpm_modules"
  fi
  echo "  cmake --build build -j\$(nproc)"
  echo "  cd build && ctest --output-on-failure"
  if $WITH_SPARSE_LU; then
    echo "  (sparse LU backends are opt-in: add ${SPARSE_LU_CMAKE_ARGS[*]})"
  fi
fi
