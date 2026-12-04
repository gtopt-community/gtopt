#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# GTOpt installer — installs the prebuilt GTOpt release when one fits this
# system (Ubuntu LTS >= 24.04, x86_64, native or WSL; a minute), otherwise
# builds GTOpt from source (Release, every CPU the memory allows) and
# installs it.  The test suite is not run unless --with-tests is given.
#
#   curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash
#
# Options and solver notes: see usage() below, or run with --help.
# AI working environment (gtopt + assistant package + workspace):
#   curl -fsSL .../install.sh | bash -s -- --ai      (see --ai --help)

set -euo pipefail

# Everything runs inside main() so a partially downloaded script does nothing.
main() {
  local prefix=/usr/local ref=master python=0 deps=1 dry=0 prefix_set=0 help=0
  local from_source=0 with_tests=0 ref_set=0 repo_set=0
  local src="${XDG_CACHE_HOME:-$HOME/.cache}/gtopt/src"
  local repo=https://github.com/gtopt-community/gtopt.git
  local jobs
  jobs=$(default_jobs)

  while (($#)); do
    case $1 in
      --prefix) prefix=$(need_arg "$@"); prefix_set=1; shift 2 ;;
      --ref) ref=$(need_arg "$@"); ref_set=1; shift 2 ;;
      --src) src=$(need_arg "$@"); shift 2 ;;
      --repo) repo=$(need_arg "$@"); repo_set=1; shift 2 ;;
      --python) python=1; shift ;;
      --no-deps) deps=0; shift ;;
      --solvers | --solver) SOLVERS_ARG=$(need_arg "$@"); shift 2 ;;
      --solvers=* | --solver=*) SOLVERS_ARG=${1#*=}; shift ;;
      --without) WITHOUT_ARG+=${WITHOUT_ARG:+,}$(need_arg "$@"); shift 2 ;;
      --without=*) WITHOUT_ARG+=${WITHOUT_ARG:+,}${1#*=}; shift ;;
      --no-highs) NO_HIGHS=1; shift ;;   # deprecated: --without highs
      --no-cuopt) NO_CUOPT=1; shift ;;
      --no-detect) DETECT=0; shift ;;
      --jobs) jobs=$(need_arg "$@"); shift 2 ;;
      --dry-run) dry=1; shift ;;
      # AI working environment (install.sh --ai --help).
      --ai) AI=1; shift ;;
      --update) AI_UPDATE=1; shift ;;
      -y | --yes) AI_YES=1; shift ;;
      --profile) AI_PROFILE=$(need_arg "$@"); shift 2 ;;
      --profile=*) AI_PROFILE=${1#*=}; shift ;;
      --workspace) AI_WORKSPACE=$(need_arg "$@"); shift 2 ;;
      --workspace=*) AI_WORKSPACE=${1#*=}; shift ;;
      --team-repo) AI_TEAM_REPO=$(need_arg "$@"); shift 2 ;;
      --team-repo=*) AI_TEAM_REPO=${1#*=}; shift ;;
      --skip) AI_SKIP+=${AI_SKIP:+,}$(need_arg "$@"); shift 2 ;;
      --skip=*) AI_SKIP+=${AI_SKIP:+,}${1#*=}; shift ;;
      --mcp) AI_MCP=1; shift ;;
      --mcp-allow-run) AI_MCP_ALLOW_RUN=1; shift ;;
      --mcp-allow-network) AI_MCP_ALLOW_NETWORK=1; shift ;;
      --mcp-max-jobs) AI_MCP_MAX_JOBS=$(need_arg "$@"); shift 2 ;;
      --install-tools) AI_INSTALL_TOOLS=1; shift ;;
      --from-source) from_source=1; AI_FROM_SOURCE=1; shift ;;
      --with-tests) with_tests=1; shift ;;
      --gui-autostart) AI_GUI_AUTOSTART=1; shift ;;
      --gui-port) AI_GUI_PORT=$(need_arg "$@"); shift 2 ;;
      -h | --help) help=1; shift ;;
      *) die "unknown option: $1 (use --help)" ;;
    esac
  done

  if ((help)); then
    if ((AI)); then ai_usage; else usage; fi
    return 0
  fi
  DRY=$dry
  if ((AI)); then
    ((prefix_set)) || prefix=$HOME/.local
    ai_main
    return
  fi
  ai_reject_ai_options
  build_install
}

# The source build (the default mode).  Uses main()'s locals (prefix, ref,
# src, repo, python, deps, jobs) through bash dynamic scoping.
build_install() {
  local sudo=""
  if ((EUID != 0)); then
    command -v sudo >/dev/null || ((deps == 0)) ||
      die "sudo is required to install system packages (or use --no-deps)"
    sudo=sudo
  fi

  # sudo only for a prefix the user cannot write; a missing prefix under a
  # writable parent (e.g. a fresh ~/.local) is created as the user, so no
  # step leaves root-owned directories in the user's home.
  PSUDO=$(prefix_sudo "$prefix" "$sudo")
  if [[ -z $PSUDO && ! -e $prefix ]]; then
    run mkdir -p "$prefix"
  fi

  say "GTOpt installer: ref=$ref prefix=$prefix"
  resolve_solvers "$prefix"
  print_solver_plan

  # Fast path: the prebuilt release (seconds) instead of a source build.
  # The --ai mode makes this choice itself before calling build_install.
  if ((AI == 0)) && prebuilt_wanted; then
    ((deps)) && install_prebuilt_deps "$sudo"
    if ai_install_release; then
      if ((python)); then
        fetch_source "$repo" "$RELEASE_TAG" "$src"
        install_python "$src"
      fi
      report_install
      return 0
    fi
    warn "the prebuilt release did not install; building from source"
  elif ((AI == 0)); then
    say "Building from source: $(prebuilt_skip_reason)"
  fi

  ((deps)) && install_deps "$sudo"
  ensure_lld "$sudo"

  local cmake
  cmake=$(find_cmake)
  # Every build (HiGHS from source too) uses the same compiler, the newest
  # of gcc-15 / gcc-14 installed: with --no-install-recommends only the
  # versioned gcc-N/g++-N exist, no cc/c++.
  CC=$(pick_cc gcc) CXX=$(pick_cc g++)
  export CC CXX

  if ((deps)); then
    want highs && install_highs "$sudo" "$cmake" "$prefix" "$jobs"
    want scip && install_scip "$sudo"
    want cuopt && [[ -z $CUOPT_DIR ]] && install_cuopt "$sudo" "$prefix"
  fi

  fetch_source "$repo" "$ref" "$src"
  ((deps)) && install_arrow "$sudo" "$src"

  local build="$src/build-install"
  say "Configuring (Release)"
  local -a solver_args=() solver_env=()
  solver_cmake_args
  # User installs may take a distro HiGHS newer than the CI pin
  # (install_highs accepts apt >= the pin); only CI/goldens need the pin.
  run env CC="$CC" CXX="$CXX" "${solver_env[@]}" \
    "$cmake" -S "$src/standalone" -B "$build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DCMAKE_PREFIX_PATH="$prefix" "${solver_args[@]}" \
    -DGTOPT_HIGHS_ALLOW_UNPINNED=ON
  say "Building with $jobs jobs (this takes a while the first time)"
  run "$cmake" --build "$build" -j "$jobs"

  say "Installing into $prefix"
  run $PSUDO "$cmake" --install "$build"
  prune_plugins "$prefix" "$PSUDO"
  link_solver_tools "$prefix" "$PSUDO"

  ((python)) && install_python "$src"
  ((with_tests)) && run_unit_tests "$cmake" "$src" "$jobs" "${solver_args[@]}"
  report_install
}

# Optional (--with-tests, off by default): build and run the C++ unit
# test suite against the source just installed.  It compiles the whole
# test tree and runs ~7000 tests: about an hour on a 4-core machine.
run_unit_tests() {  # run_unit_tests CMAKE SRC JOBS SOLVER_ARGS...
  local cmake=$1 src=$2 jobs=$3 tbuild="$2/build-tests"
  shift 3
  say "Building the unit tests (--with-tests; this takes a long time)"
  run env CC="$CC" CXX="$CXX" "${solver_env[@]}" \
    "$cmake" -S "$src/test" -B "$tbuild" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$prefix" "$@" \
    -DGTOPT_HIGHS_ALLOW_UNPINNED=ON
  run "$cmake" --build "$tbuild" -j "$jobs"
  say "Running the unit tests"
  local ctest
  ctest=$(dirname "$cmake")/ctest
  [[ -x $ctest ]] || ctest=ctest
  if ((DRY)); then
    run "$ctest" --test-dir "$tbuild" -j "$jobs" --output-on-failure
  else
    (ulimit -c unlimited 2>/dev/null
      "$ctest" --test-dir "$tbuild" -j "$jobs" --output-on-failure) ||
      die "unit tests failed (build tree: $tbuild)"
  fi
}

# Parallel build jobs: every CPU, but no more than the memory allows (an
# optimised C++ compile of gtopt needs up to ~2 GiB), so a small machine
# does not swap or get OOM-killed.  --jobs N overrides it.
default_jobs() {
  local cpus mem_kb by_mem
  cpus=$(nproc 2>/dev/null || echo 4)
  mem_kb=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo 2>/dev/null)
  [[ $mem_kb =~ ^[0-9]+$ ]] || { echo "$cpus"; return; }
  by_mem=$((mem_kb / (2 * 1024 * 1024)))
  ((by_mem < 1)) && by_mem=1
  echo $((cpus < by_mem ? cpus : by_mem))
}

# The prebuilt release is used when nothing asks for a build: no
# --from-source / --with-tests / --ref / --repo, a supported system
# (Ubuntu LTS >= 24.04 x86_64, native or WSL), and only solvers it bundles
# (HiGHS and CBC/CLP; commercial and cuOpt plugins need a source build).
prebuilt_wanted() { [[ -z $(prebuilt_skip_reason) ]]; }

prebuilt_skip_reason() {
  local s
  ((from_source)) && { echo "--from-source"; return; }
  ((with_tests)) && { echo "--with-tests"; return; }
  ((ref_set)) && { echo "--ref $ref"; return; }
  ((repo_set)) && { echo "--repo $repo"; return; }
  ai_prebuilt_supported || {
    echo "no prebuilt release for this system (Ubuntu LTS >= 24.04 x86_64 only)"
    return
  }
  for s in $SELECTED; do
    case $s in highs | cbc) ;; *)
      echo "the prebuilt release has only HiGHS and CBC/CLP, and $s is selected"
      return ;;
    esac
  done
}

install_prebuilt_deps() {  # install_prebuilt_deps SUDO
  local -a pkgs=()
  command -v curl >/dev/null || pkgs+=(curl ca-certificates)
  if ((python)); then
    command -v git >/dev/null || pkgs+=(git)
    python3 -c 'import ensurepip' 2>/dev/null || pkgs+=(python3 python3-venv)
  fi
  ((${#pkgs[@]})) || return 0
  run $1 apt-get update -q
  run $1 apt-get install -y -q --no-install-recommends "${pkgs[@]}"
}

# lld links several times faster than GNU ld (gtopt's own build picks it up
# by itself through GTOPT_FAST_LINKER); install_deps installs it, and this
# makes sure it is there: installed when missing (unless --no-deps).
# Not passed to the HiGHS build: HiGHS links with GCC LTO (-flto
# -fno-fat-lto-objects), whose objects lld cannot read (undefined main).
# Without lld the build still works, slower.
ensure_lld() {  # ensure_lld SUDO
  if ! command -v ld.lld >/dev/null; then
    if ((deps)); then
      say "Installing lld (fast linker)"
      run $1 apt-get install -y -q --no-install-recommends lld
    fi
    if ((DRY == 0)) && ! command -v ld.lld >/dev/null; then
      warn "lld not found (apt install lld); linking with the default, slower linker"
      return 0
    fi
  fi
}

report_install() {
  if ((DRY == 0)); then
    local bin="$prefix/bin/gtopt"
    say "Installed: $("$bin" --version 2>/dev/null | head -1)"
    say "Solver backends (gtopt --solvers):"
    "$bin" --solvers 2>/dev/null | sed 's/^/  /' || true
    case ":$PATH:" in *":$prefix/bin:"*) ;; *)
      warn "$prefix/bin is not in your PATH; add it to use 'gtopt'." ;;
    esac
  fi
  say "Done. Try:  gtopt --help   (docs: https://github.com/gtopt-community/gtopt/tree/master/docs)"
}

# Make the solver command-line tools visible next to gtopt, so the tools
# that call them (gtopt_check_lp, LP benchmarks, ...) find them on PATH:
# symlink PREFIX/bin/<tool> -> the solver's own binary.  Skipped when the
# same binary is already on PATH; an existing non-link file is never
# overwritten.  apt-installed tools (highs, scip, cbc, clp) are in
# /usr/bin already.
link_solver_tools() {  # link_solver_tools PREFIX SUDO
  local prefix=$1 psudo=$2 entry name src f cur
  local -a entries=() linked=()
  if want cplex && [[ -n $CPLEX_DIR ]]; then
    for f in "$CPLEX_DIR"/bin/*/cplex; do entries+=("cplex=$f"); break; done
  fi
  want gurobi && [[ -n $GUROBI_DIR ]] && entries+=("gurobi_cl=$GUROBI_DIR/bin/gurobi_cl")
  want mindopt && [[ -n $MINDOPT_DIR ]] && entries+=("mindopt=$MINDOPT_DIR/bin/mindopt")
  want cuopt && entries+=("cuopt_cli=$(cuopt_venv "$prefix")/bin/cuopt_cli")
  if want scip && [[ -n ${SCIP_ROOT_DIR:-} ]]; then
    entries+=("scip=$SCIP_ROOT_DIR/bin/scip")
  fi
  for entry in "${entries[@]}"; do
    name=${entry%%=*} src=${entry#*=}
    if ((DRY == 0)) && [[ ! -x $src ]]; then continue; fi
    cur=$(command -v "$name" 2>/dev/null || true)
    if [[ -n $cur ]] && [[ $(readlink -f "$cur") == "$(readlink -f "$src")" ]]; then
      continue
    fi
    if [[ -e $prefix/bin/$name && ! -L $prefix/bin/$name ]]; then
      warn "$prefix/bin/$name exists and is not a link; not linking $src"
      continue
    fi
    run $psudo mkdir -p "$prefix/bin"
    run $psudo ln -sfn "$src" "$prefix/bin/$name"
    linked+=("$name")
  done
  ((${#linked[@]})) && say "Solver tools linked into $prefix/bin: ${linked[*]}"
  return 0
}

prefix_sudo() {  # prefix_sudo DIR SUDO -> "" if DIR (or its nearest existing parent) is writable
  local d=$1
  while [[ ! -e $d && $d != / ]]; do d=$(dirname "$d"); done
  if [[ -w $d ]]; then echo ""; else echo "$2"; fi
}

need_arg() {
  [[ $# -ge 2 && -n $2 && $2 != --* ]] || die "option $1 needs a value (use --help)"
  printf '%s\n' "$2"
}

# Help text lives in a function: under `curl ... | bash` the script is
# read from stdin, so it cannot re-read its own header comment.
usage() {
  cat <<'USAGE'
GTOpt installer — installs the prebuilt GTOpt release when one fits this
system (Ubuntu LTS >= 24.04, x86_64, native or WSL; a minute), otherwise
builds GTOpt from source (Release, every CPU the memory allows) and
installs it.  The test suite is not run unless --with-tests is given.

  curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash

With options (anything after `-s --`):

  curl -fsSL .../install.sh | bash -s -- --prefix "$HOME/.local" --python

Options:
  --prefix DIR     install prefix (default: /usr/local; uses sudo if needed)
  --ref REF        git branch, tag or commit to build (default: master)
  --src DIR        where to keep the source checkout
                   (default: ~/.cache/gtopt/src)
  --repo URL       git repository (default: the gtopt-community repo)
  --python         also install the Python tools (plp2gtopt, plexos2gtopt,
                   gtopt_diagram, run_gtopt, ...) in ~/.local/share/gtopt/venv
                   and link them into ~/.local/bin
  --solvers LIST   build exactly these solver plugins (comma list):
                   highs, cbc (= CBC/CLP), scip, cuopt, cplex, gurobi,
                   mindopt; the others are disabled.  Open-source ones are
                   installed if missing; commercial ones must already be
                   installed (error if not found).  `--solvers all`: every
                   open-source solver that applies (HiGHS, CBC/CLP, SCIP,
                   cuOpt if there is an NVIDIA GPU) plus every commercial
                   solver found.
  --without LIST   drop solvers from the default selection or from `all`
  --no-cuopt       do not install or build cuOpt (same as --without cuopt)
  --no-detect      do not search for commercial solvers; only use
                   CPLEX_ROOT_DIR / GUROBI_HOME / MINDOPT_HOME if set
  --no-highs       deprecated, same as --without highs
  --no-deps        do not install system packages or solvers (you do)
  --from-source    build from source even when a prebuilt release fits
                   (also implied by --ref, --repo, --with-tests, or a
                   solver the release does not bundle: it has HiGHS and
                   CBC/CLP only)
  --with-tests     also build and run the C++ unit test suite after a
                   source build (off by default: about an hour on 4 cores)
  --jobs N         parallel build jobs (default: every CPU, capped at one
                   job per 2 GiB of available memory)
  --dry-run        print what would be done, change nothing
  --ai             set up the AI working environment for gtopt instead
                   (prebuilt gtopt where possible, Python tools, assistant
                   package for Claude Code and other agents, workspace,
                   GUI): see `install.sh --ai --help`
  -h, --help       show this help

Default solvers (no --solvers): HiGHS and CBC/CLP (installed), every
commercial solver found installed (CPLEX, Gurobi, MindOpt; the newest
version when there are several), and NVIDIA cuOpt when an NVIDIA GPU is
present (pip wheel libcuopt-cu12/-cu13, matching the driver, installed in
PREFIX/lib/gtopt/cuopt).  Commercial solvers are never installed.

Commercial solvers are searched in:
  CPLEX    $CPLEX_ROOT_DIR, $CPLEX_STUDIO_DIR*, /opt/ibm/ILOG/CPLEX_Studio*,
           ~/opt/ibm/ILOG/CPLEX_Studio*, ~/ibm/ILOG/CPLEX_Studio*,
           /opt/cplex, ~/opt/cplex, `cplex`
  Gurobi   $GUROBI_HOME, /opt/gurobi*/linux64, ~/opt/gurobi*/linux64,
           ~/gurobi*/linux64, `gurobi_cl`
  MindOpt  $MINDOPT_HOME, /opt/mindopt/*/linux64-*, ~/opt/mindopt/*/...,
           ~/mindopt/*/linux64-*
Elsewhere, pass the location to bash (not to curl):

  curl -fsSL .../install.sh | CPLEX_ROOT_DIR=/opt/ibm/ILOG/CPLEX_Studio2211/cplex bash
  curl -fsSL .../install.sh | GUROBI_HOME=/opt/gurobi1203/linux64 bash
  curl -fsSL .../install.sh | MINDOPT_HOME=/opt/mindopt/2.3.0/linux64-x86 bash

SCIP (SCIP_ROOT_DIR) and an existing cuOpt (CUOPT_HOME) work the same way.

Supported: Ubuntu 24.04 or newer and Debian 13 or newer (x86_64, arm64).
Other platforms: see BUILDING.md.
USAGE
}

say() { printf '\033[1;34m==>\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33mwarning:\033[0m %s\n' "$*" >&2; }
die() { printf '\033[1;31merror:\033[0m %s\n' "$*" >&2; exit 1; }
run() {
  if ((DRY)); then printf '  + %s\n' "$*"; else "$@"; fi
}

install_deps() {
  local sudo=$1
  [[ -r /etc/os-release ]] || die "cannot detect the OS; install the dependencies by hand (BUILDING.md) and use --no-deps"
  # shellcheck disable=SC1091
  . /etc/os-release
  case ${ID:-} in
    ubuntu | debian) ;;
    *) case " ${ID_LIKE:-} " in
         *" ubuntu "* | *" debian "*) ;;
         *) die "unsupported distribution '${ID:-?}'; see BUILDING.md and use --no-deps" ;;
       esac ;;
  esac

  say "Installing system packages (apt)"
  local -a extra=()
  # coinor-cbc / coinor-clp: the `cbc` / `clp` command-line tools used by
  # gtopt_check_lp and the LP benchmarks (the -dev package is libraries only).
  want cbc && extra+=(coinor-libcbc-dev coinor-cbc coinor-clp)
  run $sudo apt-get update -q
  local gcc
  gcc=$(apt_gcc_version)
  say "Compiler: g++-$gcc"
  run $sudo apt-get install -y -q --no-install-recommends \
    git ca-certificates wget gnupg pkg-config ninja-build lld \
    "gcc-$gcc" "g++-$gcc" python3 python3-venv \
    libboost-container-dev zlib1g-dev libzstd-dev liblz4-dev libsnappy-dev libsodium-dev \
    "${extra[@]}"
}

# Apache Arrow/Parquet at exactly the audited version of the checkout
# (tools/dep_audit.lock; the configure refuses another major), from the
# Apache Arrow apt repository.  Runs after fetch_source: the pin is read
# from the source being built.
install_arrow() {
  local sudo=$1 src=$2 pin cur
  pin=$(awk '$1 == "pkg-config:arrow" {print $2}' "$src/tools/dep_audit.lock" 2>/dev/null || true)
  if [[ -z $pin ]]; then
    ((DRY)) || die "no pkg-config:arrow row in $src/tools/dep_audit.lock"
    pin="<tools/dep_audit.lock pin>"
  fi
  cur=$(dpkg-query -W -f='${Version}' libarrow-dev 2>/dev/null || true)
  if [[ ${cur%%-*} == "$pin" ]] && dpkg -s libparquet-dev >/dev/null 2>&1; then
    say "Apache Arrow/Parquet $pin already installed"
    return 0
  fi
  [[ -n $cur ]] && warn "libarrow-dev $cur is not the pinned Arrow $pin: replacing it"
  [[ -r /etc/os-release ]] || die "cannot detect the OS; install Arrow $pin by hand (BUILDING.md) and use --no-deps"
  # shellcheck disable=SC1091
  . /etc/os-release
  if ! dpkg -s apache-arrow-apt-source >/dev/null 2>&1; then
    say "Adding the Apache Arrow apt repository"
    local id codename deb tmp
    # From /etc/os-release (sourced above): lsb_release is not installed
    # yet under --dry-run and is absent from minimal images.
    # Derivatives (Mint, Pop!_OS, ...) set UBUNTU_CODENAME.
    if [[ -n ${UBUNTU_CODENAME:-} ]]; then
      id=ubuntu codename=$UBUNTU_CODENAME
    else
      id=$ID codename=${VERSION_CODENAME:-}
    fi
    [[ -n $codename ]] || die "cannot detect the release codename; see BUILDING.md"
    deb="apache-arrow-apt-source-latest-${codename}.deb"
    tmp=$(mktemp -d)
    run wget -q -O "$tmp/$deb" "https://packages.apache.org/artifactory/arrow/${id}/${deb}"
    run $sudo apt-get install -y -q "$tmp/$deb"
    rm -rf "$tmp"
  fi
  run $sudo apt-get update -q
  run $sudo apt-get install -y -q --no-install-recommends --allow-downgrades \
    "libarrow-dev=${pin}-*" "libparquet-dev=${pin}-*"
}

# CMake >= 3.31.6 is required; fall back to the PyPI wheel in a private venv.
find_cmake() {
  local need=3.31.6 have=""
  if command -v cmake >/dev/null; then
    have=$(cmake --version | awk 'NR==1{print $3}')
    if [[ $(printf '%s\n%s\n' "$need" "$have" | sort -V | head -1) == "$need" ]]; then
      command -v cmake
      return
    fi
  fi
  local venv="${XDG_CACHE_HOME:-$HOME/.cache}/gtopt/cmake-venv"
  local why="CMake not found"
  [[ -n $have ]] && why="CMake $have is older than $need"
  say "$why; installing CMake from PyPI into $venv" >&2
  run python3 -m venv "$venv" >&2
  run "$venv/bin/pip" install -q --upgrade "cmake>=$need" >&2
  echo "$venv/bin/cmake"
}

# HiGHS: the apt package when it is at least the pinned release, otherwise
# build the pinned release from source into the install prefix (Ubuntu
# 26.04 / Debian 13 package 1.12, older than the pin).
# Keep tag= in sync with .github/actions/install-highs (CI pin, BUILDING.md).
install_highs() {
  local sudo=$1 cmake=$2 prefix=$3 jobs=$4 tag=v1.16.1
  # The commit $tag must point to (tags can move); keep in sync with tag.
  local commit=ae2dc9ee986af5687dc9c0bf2759f3d5e8b558da
  local apt_ver
  apt_ver=$(apt-cache policy libhighs-dev 2>/dev/null \
    | awk '/Candidate:/ {print $2}')
  if [[ -n $apt_ver && $apt_ver != "(none)" ]] \
    && dpkg --compare-versions "$apt_ver" ge "${tag#v}"; then
    say "Installing HiGHS $apt_ver (apt)"
    # `highs` provides the binary that the libhighs-dev CMake config requires.
    run $sudo apt-get install -y -q --no-install-recommends libhighs-dev highs
    return
  fi
  local hdr=$prefix/include/highs/HConfig.h have=""
  if [[ -e $hdr ]]; then
    have=$(awk '/#define HIGHS_VERSION_(MAJOR|MINOR|PATCH) /{v=v (v?".":"") $3} END{print v}' "$hdr")
  fi
  if [[ $have == "${tag#v}" ]] && grep -q '^#define HIPO' "$hdr"; then
    say "HiGHS $have (with HiPO) already installed in $prefix"
    return
  fi
  local tmp
  tmp=$(mktemp -d)
  say "Building HiGHS $tag from source (no package at or above ${tag#v})"
  run git clone -q --depth 1 --branch "$tag" https://github.com/ERGO-Code/HiGHS.git "$tmp/HiGHS"
  if [[ -d $tmp/HiGHS/.git ]]; then
    local got
    got=$(git -C "$tmp/HiGHS" rev-parse HEAD)
    if [[ $got != "$commit" ]]; then
      die "HiGHS $tag is commit $got, expected $commit (tag moved?)"
    fi
  fi
  # -DHIPO=ON: the parallel interior-point solver (gtopt's `barrier`
  # algorithm); -DBUILD_OPENBLAS=ON fetches + builds the OpenBLAS it needs
  # (installed next to libhighs, with the libhighs_extras plugin).
  run "$cmake" -S "$tmp/HiGHS" -B "$tmp/build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=ON -DFAST_BUILD=ON -DBUILD_TESTING=OFF \
    -DHIPO=ON -DBUILD_OPENBLAS=ON -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_INSTALL_PREFIX="$prefix"
  run "$cmake" --build "$tmp/build" -j "$jobs"
  run $PSUDO "$cmake" --install "$tmp/build"
  rm -rf "$tmp"
}

# --------------------------------------------------------------------------
# Solver selection
#
# Canonical names: highs cbc scip cuopt cplex gurobi mindopt
# (cbc also stands for CLP/OSI: one plugin serves both).
#
#   default        HiGHS + CBC/CLP, plus every commercial solver found
#                  installed, plus cuOpt when an NVIDIA GPU is present.
#                  Solvers not chosen are left to the build's own probing.
#   --solvers L    exactly the solvers in L; the others are disabled.
#   --solvers all  every open-source solver that applies (HiGHS, CBC/CLP,
#                  SCIP, cuOpt with a GPU) + every commercial one found.
# --without / --no-highs / --no-cuopt remove solvers from default or all.
# --------------------------------------------------------------------------

ALL_SOLVERS="highs cbc scip cuopt cplex gurobi mindopt"
COMMERCIAL="cplex gurobi mindopt"
SOLVERS_ARG="" WITHOUT_ARG="" NO_HIGHS=0 NO_CUOPT=0 DETECT=1
SOLVER_MODE=default         # default | list | all
SELECTED=" "                # space-delimited selected solver names
EXPLICIT=" "                # names listed explicitly with --solvers
CPLEX_DIR="" GUROBI_DIR="" MINDOPT_DIR="" CUOPT_DIR="" CUOPT_PY=""
HAVE_GPU=0 CUOPT_WHEEL=""
# Test hook: prefix for the system paths probed (/opt, /proc, /usr).
_ROOT=${GTOPT_INSTALL_ROOT:-}

want() { [[ $SELECTED == *" $1 "* ]]; }
is_commercial() { [[ " $COMMERCIAL " == *" $1 "* ]]; }

canon_solver() {
  case ${1,,} in
    highs) echo highs ;;
    cbc | clp | osi | coin) echo cbc ;;
    scip) echo scip ;;
    cuopt) echo cuopt ;;
    cplex) echo cplex ;;
    gurobi) echo gurobi ;;
    mindopt) echo mindopt ;;
    *) die "unknown solver '$1' (known: ${ALL_SOLVERS// /, }, all)" ;;
  esac
}

# Parse a comma list into canonical, de-duplicated, space-delimited names.
parse_solver_list() {
  local item out=" " IFS=,
  for item in $1; do
    item=${item// /}
    [[ -n $item ]] || continue
    [[ ${item,,} == all ]] && die "'all' cannot be combined with other solver names"
    item=$(canon_solver "$item") || exit 1
    [[ $out == *" $item "* ]] || out+="$item "
  done
  printf '%s\n' "$out"
}

resolve_solvers() {
  local prefix=$1 without s
  without=$(parse_solver_list "$WITHOUT_ARG") || exit 1
  ((NO_HIGHS)) && without+="highs "
  ((NO_CUOPT)) && without+="cuopt "

  if [[ -n $SOLVERS_ARG ]]; then
    if [[ ${SOLVERS_ARG,,} == all ]]; then
      SOLVER_MODE=all
    else
      SOLVER_MODE=list
      EXPLICIT=$(parse_solver_list "$SOLVERS_ARG") || exit 1
      [[ $EXPLICIT != " " ]] || die "--solvers needs at least one solver name"
      for s in $EXPLICIT; do
        [[ $without == *" $s "* ]] &&
          die "--solvers lists '$s' but --without/--no-$s excludes it"
      done
      [[ -n $WITHOUT_ARG ]] && die "--without only applies to the default selection or --solvers all"
      ((NO_HIGHS)) && die "--no-highs conflicts with --solvers (just leave highs out)"
      ((NO_CUOPT)) && die "--no-cuopt conflicts with --solvers (just leave cuopt out)"
    fi
  fi
  ((NO_HIGHS)) && warn "--no-highs is deprecated; use --without highs or --solvers"

  detect_gpu && HAVE_GPU=1
  CPLEX_DIR=$(find_cplex) || CPLEX_DIR=""
  GUROBI_DIR=$(find_gurobi) || GUROBI_DIR=""
  MINDOPT_DIR=$(find_mindopt) || MINDOPT_DIR=""
  find_cuopt "$prefix" || true

  local -a cand=()
  case $SOLVER_MODE in
    default) cand=(highs cbc cplex gurobi mindopt cuopt) ;;
    all) cand=(highs cbc scip cuopt cplex gurobi mindopt) ;;
    list) read -ra cand <<<"$EXPLICIT" ;;
  esac
  SELECTED=" "
  for s in "${cand[@]}"; do
    [[ $without == *" $s "* ]] && continue
    if is_commercial "$s" && [[ -z $(solver_dir "$s") ]]; then
      [[ $SOLVER_MODE == list ]] && die "$(not_found_msg "$s")"
      continue
    fi
    if [[ $s == cuopt ]] && ((HAVE_GPU == 0)) && [[ -z $CUOPT_DIR ]]; then
      if [[ $SOLVER_MODE == list ]]; then
        warn "cuOpt requested but no NVIDIA GPU was found; skipping cuOpt"
      else
        say "No NVIDIA GPU found; skipping cuOpt" >&2
      fi
      continue
    fi
    SELECTED+="$s "
  done
  [[ $SELECTED != " " ]] || die "no solver left to build (check --solvers/--without)"
  if ((HAVE_GPU)) && want cuopt && [[ -z $CUOPT_DIR ]]; then
    CUOPT_WHEEL=$(cuopt_wheel)
  fi
}

solver_dir() {
  case $1 in
    cplex) echo "$CPLEX_DIR" ;;
    gurobi) echo "$GUROBI_DIR" ;;
    mindopt) echo "$MINDOPT_DIR" ;;
    cuopt) echo "$CUOPT_DIR" ;;
  esac
}

not_found_msg() {
  case $1 in
    cplex) echo "CPLEX requested but not found.  Looked at \$CPLEX_ROOT_DIR, \$CPLEX_STUDIO_DIR*, /opt/ibm/ILOG/CPLEX_Studio*/cplex, ~/opt/ibm/ILOG/CPLEX_Studio*/cplex, ~/ibm/ILOG/CPLEX_Studio*/cplex, /opt/cplex, ~/opt/cplex and 'cplex' on PATH.  Point to it with:  CPLEX_ROOT_DIR=/path/to/CPLEX_Studio*/cplex" ;;
    gurobi) echo "Gurobi requested but not found.  Looked at \$GUROBI_HOME, /opt/gurobi*/linux64, ~/opt/gurobi*/linux64, ~/gurobi*/linux64 and 'gurobi_cl' on PATH.  Point to it with:  GUROBI_HOME=/path/to/gurobi*/linux64" ;;
    mindopt) echo "MindOpt requested but not found.  Looked at \$MINDOPT_HOME, /opt/mindopt/*/linux64-*, ~/opt/mindopt/*/linux64-* and ~/mindopt/*/linux64-*.  Point to it with:  MINDOPT_HOME=/path/to/mindopt/<version>/linux64-x86" ;;
  esac
  ((DETECT)) || echo "(--no-detect: only the environment variable was checked)"
}

# Print "<version>\t<dir>" candidates on stdin; output the newest dir.
newest() { sort -t$'\t' -k1,1V | tail -n 1 | cut -f2; }

# Version of a CPLEX dir without CPLEX_Studio<NNN> in its path, from
# cpxconst.h, in the Studio naming (22.1.1 -> 2211, 12.10 -> 1210) so it
# sorts together with Studio installs.
cplex_header_version() {
  awk '/define CPX_VERSION_VERSION /{a=$3} /define CPX_VERSION_RELEASE /{b=$3}
       /define CPX_VERSION_MODIFICATION /{c=$3}
       END{ if (a != "") printf "%s%s%s\n", a, b, (c > 0 ? c : "") }' \
    "$1/include/ilcplex/cpxconst.h" 2>/dev/null
}

find_cplex() {
  local d v line
  if [[ -n ${CPLEX_ROOT_DIR:-} ]]; then
    [[ -e $CPLEX_ROOT_DIR/include/ilcplex/cplex.h ]] && { echo "$CPLEX_ROOT_DIR"; return; }
    warn "CPLEX_ROOT_DIR=$CPLEX_ROOT_DIR has no include/ilcplex/cplex.h; ignoring it"
  fi
  ((DETECT)) || return 1
  d=$({
    for v in $(compgen -v CPLEX_STUDIO_DIR || true); do
      printf '%s\n' "${!v}/cplex"
    done
    printf '%s\n' "$_ROOT"/opt/ibm/ILOG/CPLEX_Studio*/cplex \
      "$HOME"/opt/ibm/ILOG/CPLEX_Studio*/cplex "$HOME"/ibm/ILOG/CPLEX_Studio*/cplex
    # Flat installs: /opt/cplex or ~/opt/cplex, either the `cplex` dir
    # itself (include/ilcplex inside) or a Studio tree with cplex/ below.
    printf '%s\n' "$_ROOT"/opt/cplex "$_ROOT"/opt/cplex/cplex \
      "$HOME"/opt/cplex "$HOME"/opt/cplex/cplex
    if command -v cplex >/dev/null 2>&1; then
      line=$(readlink -f "$(command -v cplex)")
      dirname "$(dirname "$(dirname "$line")")"
    fi
  } | while read -r line; do
    [[ -e $line/include/ilcplex/cplex.h ]] || continue
    v=$(grep -o 'CPLEX_Studio[0-9]*' <<<"$line" | tail -n 1)
    v=${v#CPLEX_Studio}
    [[ -n $v ]] || v=$(cplex_header_version "$line")
    printf '%s\t%s\n' "$v" "$line"
  done | newest)
  [[ -n $d ]] && echo "$d"
}

find_gurobi() {
  local d v line
  if [[ -n ${GUROBI_HOME:-} ]]; then
    [[ -e $GUROBI_HOME/include/gurobi_c.h ]] && { echo "$GUROBI_HOME"; return; }
    warn "GUROBI_HOME=$GUROBI_HOME has no include/gurobi_c.h; ignoring it"
  fi
  ((DETECT)) || return 1
  d=$({
    printf '%s\n' "$_ROOT"/opt/gurobi*/linux64 "$HOME"/opt/gurobi*/linux64 \
      "$HOME"/gurobi*/linux64
    if command -v gurobi_cl >/dev/null 2>&1; then
      line=$(readlink -f "$(command -v gurobi_cl)")
      dirname "$(dirname "$line")"
    fi
  } | while read -r line; do
    [[ -e $line/include/gurobi_c.h ]] || continue
    v=$(grep -o 'gurobi[0-9]*' <<<"$line" | tail -n 1)
    printf '%s\t%s\n' "${v#gurobi}" "$line"
  done | newest)
  [[ -n $d ]] && echo "$d"
}

find_mindopt() {
  local d line
  if [[ -n ${MINDOPT_HOME:-} ]]; then
    [[ -e $MINDOPT_HOME/include/Mindopt.h ]] && { echo "$MINDOPT_HOME"; return; }
    warn "MINDOPT_HOME=$MINDOPT_HOME has no include/Mindopt.h; ignoring it"
  fi
  ((DETECT)) || return 1
  d=$(printf '%s\n' "$_ROOT"/opt/mindopt/*/linux64-* \
    "$HOME"/opt/mindopt/*/linux64-* "$HOME"/mindopt/*/linux64-* |
    while read -r line; do
      [[ -e $line/include/Mindopt.h ]] || continue
      printf '%s\t%s\n' "$(basename "$(dirname "$line")")" "$line"
    done | newest)
  [[ -n $d ]] && echo "$d"
}

detect_gpu() {
  if command -v nvidia-smi >/dev/null 2>&1 &&
    nvidia-smi -L 2>/dev/null | grep -q '^GPU'; then
    return 0
  fi
  compgen -G "$_ROOT/proc/driver/nvidia/gpus/*" >/dev/null
}

# libcuopt-cu13 needs a driver for CUDA 13; older drivers get cu12.
cuopt_wheel() {
  local cuda
  cuda=$(nvidia-smi 2>/dev/null | grep -o 'CUDA Version: *[0-9]*' |
    grep -o '[0-9]*$' | head -n 1)
  if [[ -n $cuda ]] && ((cuda >= 13)); then echo libcuopt-cu13; else echo libcuopt-cu12; fi
}

# >= 26.8: first C API the plugin supports.  From 26.10 the headers and
# the C API live in the libcuopt_mathopt wheel (pulled in by libcuopt);
# FindCuOpt.cmake searches both layouts.
CUOPT_SPEC=">=26.8"
cuopt_venv() { echo "$1/lib/gtopt/cuopt"; }

# Sets CUOPT_DIR (root with include/ + lib64/) and CUOPT_PY (a python that
# imports libcuopt, used by the build to read the wheel version).
# cuOpt >= 26.10 keeps cuopt_c.h in libcuopt_mathopt, <= 26.08 in libcuopt.
find_cuopt() {
  local prefix=$1 py d m
  local hdr=include/cuopt/mathematical_optimization/cuopt_c.h
  if [[ -n ${CUOPT_HOME:-} ]]; then
    [[ -e $CUOPT_HOME/$hdr ]] && { CUOPT_DIR=$CUOPT_HOME; return 0; }
    warn "CUOPT_HOME=$CUOPT_HOME has no $hdr; ignoring it"
  fi
  for py in "$(cuopt_venv "$prefix")/bin/python3" python3; do
    command -v "$py" >/dev/null 2>&1 || continue
    for m in libcuopt_mathopt libcuopt; do
      d=$("$py" -c "import $m, os; print(os.path.dirname($m.__file__))" 2>/dev/null) || continue
      [[ -e $d/$hdr ]] || continue
      CUOPT_DIR=$d CUOPT_PY=$(command -v "$py")
      return 0
    done
  done
  return 1
}

print_solver_plan() {
  local s line
  say "Solvers ($SOLVER_MODE):"
  for s in $ALL_SOLVERS; do
    want "$s" || continue
    case $s in
      highs) line="HiGHS        open source; installed if missing" ;;
      cbc) line="CBC/CLP      open source (apt coinor-libcbc-dev, coinor-cbc, coinor-clp)" ;;
      scip) line="SCIP         open source; installed if missing (scipopt .deb)" ;;
      cuopt)
        if [[ -n $CUOPT_DIR ]]; then line="cuOpt        found: $CUOPT_DIR"
        else line="cuOpt        NVIDIA GPU found; will pip-install $CUOPT_WHEEL$CUOPT_SPEC into $(cuopt_venv "${prefix:-/usr/local}")"; fi ;;
      cplex) line="CPLEX        found: $CPLEX_DIR  (CPLEX_ROOT_DIR)" ;;
      gurobi) line="Gurobi       found: $GUROBI_DIR  (GUROBI_HOME)" ;;
      mindopt) line="MindOpt      found: $MINDOPT_DIR  (MINDOPT_HOME)" ;;
    esac
    printf '  %s\n' "$line"
  done
  if [[ $SOLVER_MODE == list ]]; then
    local off=""
    for s in $ALL_SOLVERS; do want "$s" || off+="$s "; done
    [[ -n $off ]] && printf '  disabled: %s\n' "$off"
  fi
  ((DETECT)) || printf '  (--no-detect: commercial solvers only via their env variables)\n'
}

# CMake arguments/environment for the selected solvers (fills the caller's
# solver_args / solver_env arrays).  In --solvers mode the others are
# disabled with CMAKE_DISABLE_FIND_PACKAGE_<Pkg> / GTOPT_DISABLE_*; every
# switch is always passed so a re-run overrides the cached value.
solver_cmake_args() {
  local s off pkg
  want cplex && solver_args+=("-DCPLEX_ROOT_DIR=$CPLEX_DIR")
  want gurobi && solver_env+=("GUROBI_HOME=$GUROBI_DIR")
  want mindopt && solver_env+=("MINDOPT_HOME=$MINDOPT_DIR")
  [[ -n ${SCIP_ROOT_DIR:-} ]] && solver_args+=("-DSCIP_ROOT_DIR=$SCIP_ROOT_DIR")
  if want cuopt && [[ -n $CUOPT_DIR ]]; then
    solver_env+=("CUOPT_HOME=$CUOPT_DIR")
    [[ -n $CUOPT_PY ]] && solver_args+=("-D_CUOPT_PYTHON=$CUOPT_PY")
  fi
  for s in $ALL_SOLVERS; do
    off=FALSE
    if ! want "$s" && { [[ $SOLVER_MODE == list ]] || is_without "$s"; }; then
      off=TRUE
    fi
    for pkg in $(cmake_packages "$s"); do
      solver_args+=("-DCMAKE_DISABLE_FIND_PACKAGE_$pkg=$off")
    done
    case $s in
      scip) solver_args+=("-DGTOPT_DISABLE_SCIP=$([[ $off == TRUE ]] && echo ON || echo OFF)") ;;
      cuopt) solver_args+=("-DGTOPT_DISABLE_CUOPT=$([[ $off == TRUE ]] && echo ON || echo OFF)") ;;
    esac
  done
}

is_without() {
  local w
  w=$(parse_solver_list "$WITHOUT_ARG")
  ((NO_HIGHS)) && w+="highs "
  ((NO_CUOPT)) && w+="cuopt "
  [[ $w == *" $1 "* ]]
}

cmake_packages() {
  case $1 in
    highs) echo "HiGHS highs" ;;
    cbc) echo COIN ;;
    scip) echo SCIP ;;
    cuopt) echo CuOpt ;;
    cplex) echo CPLEX ;;
    gurobi) echo Gurobi ;;
    mindopt) echo MindOpt ;;
  esac
}

plugin_file() {
  case $1 in
    cbc) echo libgtopt_solver_osi.so ;;
    *) echo "libgtopt_solver_$1.so" ;;
  esac
}

# A re-run with a smaller --solvers list must not leave plugins from an
# earlier run behind in the prefix.
prune_plugins() {
  local prefix=$1 psudo=$2 s f
  [[ $SOLVER_MODE == list ]] || return 0
  for s in $ALL_SOLVERS; do
    want "$s" && continue
    f="$prefix/lib/gtopt/plugins/$(plugin_file "$s")"
    if ((DRY)) || [[ -e $f ]]; then
      run $psudo rm -f "$f" "$f.build-id"
    fi
  done
}

# SCIP: the official SCIP Opt Suite .deb for this release (scipopt.org).
SCIP_VERSION=10.1.0
install_scip() {
  local sudo=$1 codename arch deb tmp
  if [[ -n ${SCIP_ROOT_DIR:-} ]] || dpkg -s scipoptsuite >/dev/null 2>&1 ||
    compgen -G "/usr/lib/cmake/scip/*onfig.cmake" >/dev/null ||
    compgen -G "/usr/local/lib/cmake/scip/*onfig.cmake" >/dev/null; then
    say "SCIP already installed"
    return
  fi
  # shellcheck disable=SC1091
  . /etc/os-release
  codename=${UBUNTU_CODENAME:-${VERSION_CODENAME:-}}
  case $(uname -m) in
    x86_64) arch=amd64 ;;
    aarch64) arch=aarch64 ;;
    *) arch=$(uname -m) ;;
  esac
  deb="scipoptsuite_${SCIP_VERSION}-1+${codename}_${arch}.deb"
  local url="https://github.com/scipopt/scip/releases/download/v${SCIP_VERSION}/$deb"
  say "Installing SCIP $SCIP_VERSION ($deb)"
  if ((DRY)); then
    run wget -q -O "/tmp/$deb" "$url"
    run $sudo apt-get install -y -q "/tmp/$deb"
    return
  fi
  tmp=$(mktemp -d)
  chmod 755 "$tmp"   # apt's _apt sandbox user must read the .deb
  if ! wget -q -O "$tmp/$deb" "$url"; then
    rm -rf "$tmp"
    local msg="no SCIP $SCIP_VERSION package for '$codename/$arch' ($url)"
    [[ $SOLVER_MODE == list ]] && die "$msg; install SCIP by hand and set SCIP_ROOT_DIR"
    warn "$msg; skipping SCIP"
    SELECTED=${SELECTED/ scip / }
    return
  fi
  $sudo apt-get install -y -q "$tmp/$deb"
  rm -rf "$tmp"
}

# cuOpt (NVIDIA, Apache-2.0): the libcuopt wheel from PyPI in a dedicated
# venv under the prefix; the build links its stable C API.
install_cuopt() {
  local prefix=$2 venv psudo=$PSUDO
  venv=$(cuopt_venv "$prefix")
  say "Installing NVIDIA cuOpt ($CUOPT_WHEEL$CUOPT_SPEC) into $venv"
  if ((DRY)); then
    run $psudo python3 -m venv "$venv"
    run $psudo "$venv/bin/pip" install -q "$CUOPT_WHEEL$CUOPT_SPEC"
    CUOPT_DIR="$venv/lib/python3/site-packages/libcuopt" CUOPT_PY="$venv/bin/python3"
    return
  fi
  if $psudo mkdir -p "$(dirname "$venv")" && $psudo python3 -m venv "$venv" &&
    $psudo "$venv/bin/pip" install -q --upgrade pip &&
    $psudo "$venv/bin/pip" install -q "$CUOPT_WHEEL$CUOPT_SPEC" &&
    find_cuopt "$prefix"; then
    say "cuOpt installed: $CUOPT_DIR"
  else
    [[ $SOLVER_MODE == list ]] && die "installing cuOpt failed (see above)"
    warn "installing cuOpt failed; building without it"
    SELECTED=${SELECTED/ cuopt / }
  fi
}

# Newest GCC the apt sources offer, of the released versions gtopt
# supports: 15 (Ubuntu 26.04) else 14 (Ubuntu 24.04, Debian 13).
apt_gcc_version() {
  # Both gcc-N and g++-N need a real candidate: `apt-cache show` also
  # succeeds on names that only exist as virtual or cross packages
  # (Debian 13 has no gcc-15).
  local v c
  for v in 15 14; do
    c=$(LC_ALL=C apt-cache policy "gcc-$v" "g++-$v" 2>/dev/null |
      awk '/Candidate:/ && $2 != "(none)" {n++} END {print n + 0}')
    if [[ $c == 2 ]]; then
      echo "$v"
      return 0
    fi
  done
  echo 14
}

# The compiler for the build: the newest installed g++-15 / g++-14
# (gcc-15 / gcc-14), else the unversioned one.
pick_cc() {
  local v
  for v in 15 14; do
    if command -v "$1-$v" >/dev/null; then
      echo "$1-$v"
      return 0
    fi
  done
  echo "$1"
}

fetch_source() {
  local repo=$1 ref=$2 src=$3
  if [[ -d $src/.git ]]; then
    say "Updating source in $src"
    run git -C "$src" fetch -q --tags origin "$ref"
    run git -C "$src" checkout -q FETCH_HEAD
  else
    say "Cloning $repo ($ref) into $src"
    run mkdir -p "$(dirname "$src")"
    run git clone -q --filter=blob:none "$repo" "$src"
    run git -C "$src" checkout -q "$ref"
  fi
}

install_python() {
  local src=$1
  local venv="${XDG_DATA_HOME:-$HOME/.local/share}/gtopt/venv"
  say "Installing the Python tools into $venv"
  run python3 -m venv "$venv"
  run "$venv/bin/pip" install -q --upgrade pip
  run "$venv/bin/pip" install -q "$src/scripts"
  link_venv_tools "$venv" "$HOME/.local/bin"
}

# Link every console script of VENV (not python/pip/activate) into BINDIR,
# or only the scripts NAMES when given.
link_venv_tools() {  # link_venv_tools VENV BINDIR [NAMES...]
  local venv=$1 bindir=$2
  shift 2
  local only=" $* "
  run mkdir -p "$bindir"
  if ((DRY == 0)); then
    local exe n=0
    for exe in "$venv"/bin/*; do
      case $(basename "$exe") in
        python* | pip* | activate* | Activate* | *.py | cmake* | ctest | cpack) continue ;;
      esac
      [[ $only == "  " || $only == *" $(basename "$exe") "* ]] || continue
      if head -c 200 "$exe" 2>/dev/null | grep -q "$venv"; then
        ln -sf "$exe" "$bindir/$(basename "$exe")"
        n=$((n + 1))
      fi
    done
    say "Linked $n Python commands into $bindir"
  fi
}

# ===========================================================================
# AI working environment: install.sh --ai
#
# Sets up gtopt plus the user's AI working environment for it: Python
# tools, AI coding tools (detected; installed only on request), the gtopt
# assistant package (ai/ in the repo: AGENTS.md, CLAUDE.md, skills, Cursor
# rules) in a workspace, example cases, the GUI, optional MCP registration,
# and a report (<workspace>/.gtopt-ai-env.json).  Every step asks first
# (or follows --yes), can be skipped (--skip) and is idempotent.  The
# installer never logs in to any service and never asks for or stores
# API keys, tokens or passwords.
# ===========================================================================

AI_ALL_STEPS="gtopt python tools package workspace examples gui mcp verify"
AI_EXAMPLES="c0 ieee_4b_ori ieee_9b ieee_14b"
AI_SMOKE_CASE=ieee_4b_ori
AI_BEGIN="<!-- gtopt-ai:begin"
AI_END="<!-- gtopt-ai:end -->"
AI_LAUNCHER_TAG="# gtopt-ai launcher (install.sh --ai)"
AI_RELEASE_REPO=${GTOPT_RELEASE_REPO:-gtopt-community/gtopt}
AI_PUBLIC_REPO=gtopt-community/gtopt

ai_usage() {
  cat <<'USAGE'
GTOpt installer, AI working environment mode (install.sh --ai).

Sets up gtopt and an AI working environment for it in a workspace
directory: the Python tools, the gtopt assistant package for Claude Code
and other agents (AGENTS.md, CLAUDE.md, .claude/skills/gtopt-*,
.cursor/rules), example cases and the GUI.  Interactive by default: every
step asks first and can be skipped.

  curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh \
    | bash -s -- --ai

Options:
  --ai               this mode
  --profile NAME     minimal  gtopt + assistant package + examples
                     analyst  + Python tools, GUI, gh CLI   (default)
                     team     analyst + a shared team case repository
                     dev      analyst, but gtopt from the developer sandbox
                              (tools/setup_sandbox.sh --build)
  --workspace DIR    workspace directory (default: ~/gtopt-workspace)
  --team-repo URL    clone this team case repository as the workspace
  -y, --yes          unattended: answer every question with its default
  --skip LIST        skip steps (comma list): gtopt, python, tools,
                     package, workspace, examples, gui, mcp, verify
  --update           refresh only the assistant package (keeps your edits
                     outside the gtopt-ai marker blocks) and the report
  --mcp              install the gtopt MCP server (gtopt-scripts[mcp])
                     and register `gtopt-mcp --root <workspace>` with the
                     detected tools: Claude Code, Claude Desktop, Cursor,
                     Codex.  Shows a diff and backs up each config first.
                     The server is read-only unless you allow more:
  --mcp-allow-run    let the MCP server run solves (default: asked, off)
  --mcp-allow-network  let it download (default: asked, off)
  --mcp-max-jobs N   at most N concurrent solves of the MCP server
  --install-tools    with --yes, also install missing third-party tools
                     (Claude Code, uv, gh, git-lfs); without it --yes
                     only reports them
  --from-source      build gtopt from source even when a prebuilt release
                     fits this system
  --gui-autostart    with --yes, also enable the GUI systemd user unit
  --gui-port N       GUI port (default 5001, bound to 127.0.0.1 only)
  --prefix DIR       where gtopt goes (default in this mode: ~/.local)
  --ref REF          branch or tag of the assistant package, the Python
                     tools and the GUI (default: master)
  --dry-run          print what would be done, change nothing
  -h, --help         this help (plain `install.sh --help` for the build)

The other build options (--solvers, --without, --jobs, ...) apply when
gtopt is built from source.

Steps: 1 gtopt (kept if found; else the prebuilt release on Ubuntu LTS
x86_64, native or WSL; else built from source), 2 Python tools venv (uv),
3 AI tools (claude, codex, cursor, code, gh, git-lfs), 4 assistant
package, 5 workspace (template, git, Git LFS for *.parquet), 6 example
cases, 7 GUI (localhost only; optional systemd user unit), 8 MCP (with
--mcp, or when you accept it in step 2), 9 verify and write <workspace>/.gtopt-ai-env.json.

Security: nothing logs in for you and no key, token or password is asked
for or stored; the login commands are printed for you to run.  No port is
opened beyond 127.0.0.1 and nothing on the Windows side is changed.
USAGE
}

# Options that only make sense with --ai.
ai_reject_ai_options() {
  local bad=""
  ((AI_UPDATE)) && bad+=" --update"
  ((AI_YES)) && bad+=" --yes"
  [[ -n $AI_PROFILE ]] && bad+=" --profile"
  [[ -n $AI_WORKSPACE ]] && bad+=" --workspace"
  [[ -n $AI_TEAM_REPO ]] && bad+=" --team-repo"
  [[ -n $AI_SKIP ]] && bad+=" --skip"
  ((AI_MCP)) && bad+=" --mcp"
  ((AI_MCP_ALLOW_RUN)) && bad+=" --mcp-allow-run"
  ((AI_MCP_ALLOW_NETWORK)) && bad+=" --mcp-allow-network"
  [[ -n $AI_MCP_MAX_JOBS ]] && bad+=" --mcp-max-jobs"
  ((AI_INSTALL_TOOLS)) && bad+=" --install-tools"
  ((AI_GUI_AUTOSTART)) && bad+=" --gui-autostart"
  [[ $AI_GUI_PORT != 5001 ]] && bad+=" --gui-port"
  [[ -z $bad ]] || die "option(s)$bad need --ai (see install.sh --ai --help)"
}

# Steps enabled for a profile (before --skip), one line, space separated.
ai_profile_steps() {  # ai_profile_steps PROFILE
  case $1 in
    minimal) echo "gtopt tools package workspace examples verify" ;;
    analyst | team | dev) echo "gtopt python tools package workspace examples gui verify" ;;
    *) die "unknown profile '$1' (minimal, analyst, team, dev)" ;;
  esac
}

# Resolve AI_PROFILE, AI_WORKSPACE and AI_ENABLED from the options.
ai_resolve_steps() {
  local steps s
  if ! [[ $AI_GUI_PORT =~ ^[0-9]+$ ]] || ((AI_GUI_PORT < 1 || AI_GUI_PORT > 65535)); then
    die "--gui-port needs a port number (1-65535)"
  fi
  if [[ -n $AI_MCP_MAX_JOBS ]] && ! [[ $AI_MCP_MAX_JOBS =~ ^[1-9][0-9]*$ ]]; then
    die "--mcp-max-jobs needs a positive number"
  fi
  AI_WORKSPACE=${AI_WORKSPACE:-$HOME/gtopt-workspace}
  case $AI_WORKSPACE in /*) ;; *) AI_WORKSPACE=$PWD/$AI_WORKSPACE ;; esac
  AI_PROFILE=${AI_PROFILE:-analyst}
  if ((AI_UPDATE)); then
    steps="package verify"
  else
    steps=$(ai_profile_steps "$AI_PROFILE")
  fi
  # --mcp installs the server (python step) unless only updating.
  ((AI_MCP)) && steps+=" mcp"
  ((AI_MCP && !AI_UPDATE)) && steps+=" python"
  for s in ${AI_SKIP//,/ }; do
    [[ " $AI_ALL_STEPS " == *" $s "* ]] ||
      die "--skip: unknown step '$s' (steps: ${AI_ALL_STEPS// /, })"
  done
  AI_ENABLED=" "
  for s in $AI_ALL_STEPS; do   # keep the canonical order
    [[ " $steps " == *" $s "* ]] || continue
    [[ ",$AI_SKIP," == *",$s,"* ]] && continue
    AI_ENABLED+="$s "
  done
}

ai_want() { [[ $AI_ENABLED == *" $1 "* ]]; }

ai_tty_ok() { { : </dev/tty; } 2>/dev/null; }

# ai_ask QUESTION DEFAULT(y|n) -> status 0 for yes.  --yes takes DEFAULT.
ai_ask() {
  local q=$1 def=$2 ans hint="[Y/n]"
  [[ $def == n ]] && hint="[y/N]"
  if ((AI_YES)); then
    if [[ $def == y ]]; then ans=yes; else ans=no; fi
    printf '  %s %s %s (--yes)\n' "$q" "$hint" "$ans" >&2
    [[ $def == y ]]
    return
  fi
  read -r -p "  $q $hint " ans </dev/tty || ans=""
  ans=${ans:-$def}
  [[ ${ans,,} == y* ]]
}

# Installing a third-party tool: default no, unless --install-tools.
ai_ask_tool() {
  local def=n
  ((AI_INSTALL_TOOLS)) && def=y
  ai_ask "$1" "$def"
}

ai_read() {  # ai_read PROMPT DEFAULT -> answer on stdout
  local ans=""
  if ((AI_YES)); then printf '%s\n' "$2"; return; fi
  read -r -p "  $1 [${2:-none}] " ans </dev/tty || ans=""
  printf '%s\n' "${ans:-$2}"
}

ai_step_header() { printf '\n\033[1;36m[%s] %s\033[0m\n' "$1" "$2"; }

ai_next() { AI_NEXT+=("$1"); }

ai_sudo() {  # prints "sudo" or "" (root); returns 1 when neither works
  if ((EUID == 0)); then echo ""; return 0; fi
  command -v sudo >/dev/null || return 1
  echo sudo
}

ai_apt_install() {  # ai_apt_install PKG... ; 1 when apt is not usable
  local s
  command -v apt-get >/dev/null || return 1
  s=$(ai_sudo) || return 1
  run $s apt-get install -y -q --no-install-recommends "$@"
}

ai_venv() { echo "${XDG_DATA_HOME:-$HOME/.local/share}/gtopt/venv"; }

ai_is_wsl() {
  [[ -n ${WSL_DISTRO_NAME:-} ]] ||
    grep -qi microsoft "$_ROOT/proc/sys/kernel/osrelease" 2>/dev/null
}

# ---- source of the assistant package, GUI, Python tools and examples ----

# A checkout next to this script (git clone + bash install.sh), or
# $GTOPT_AI_SRC; empty when the script came through `curl | bash`.
ai_local_source() {
  local here=""
  if [[ -n ${GTOPT_AI_SRC:-} ]]; then
    printf '%s\n' "$GTOPT_AI_SRC"
    return
  fi
  if [[ -n ${BASH_SOURCE[0]:-} && -f ${BASH_SOURCE[0]} ]]; then
    here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
    [[ -f $here/ai/AGENTS.md ]] && printf '%s\n' "$here"
  fi
  return 0
}

# Sparse, shallow clone of only what --ai needs (ai, guiservice, scripts,
# the example cases), kept up to date on later runs.
ai_fetch_source() {  # ai_fetch_source REPO REF DIR
  local repo=$1 ref=$2 dir=$3 c
  local -a paths=(ai guiservice scripts)
  for c in $AI_EXAMPLES; do paths+=("cases/$c"); done
  command -v git >/dev/null ||
    die "git is required (sudo apt-get install git), then rerun"
  if [[ -d $dir/.git ]]; then
    say "Updating the gtopt files ($ref) in $dir"
    run git -C "$dir" fetch -q --depth 1 origin "$ref"
    run git -C "$dir" checkout -q FETCH_HEAD
  else
    say "Fetching the gtopt files ($ref) into $dir"
    run mkdir -p "$(dirname "$dir")"
    run git clone -q --depth 1 --filter=blob:none --sparse --branch "$ref" \
      "$repo" "$dir"
  fi
  run git -C "$dir" sparse-checkout set "${paths[@]}"
}

ai_setup_source() {
  AI_SRC=$(ai_local_source)
  if [[ -z $AI_SRC ]]; then
    AI_SRC="${XDG_CACHE_HOME:-$HOME/.cache}/gtopt/ai-src"
    ai_fetch_source "$repo" "$ref" "$AI_SRC"
  fi
  if ((DRY)) && [[ ! -f $AI_SRC/ai/AGENTS.md ]]; then
    AI_VERSION=unknown AI_SRC_REV=""
    return
  fi
  [[ -f $AI_SRC/ai/AGENTS.md ]] ||
    die "no assistant package in $AI_SRC/ai (use --ref with a gtopt version that has ai/)"
  AI_VERSION=$(tr -d '[:space:]' <"$AI_SRC/ai/VERSION" 2>/dev/null || echo unknown)
  AI_SRC_REV=$(git -C "$AI_SRC" rev-parse --short=12 HEAD 2>/dev/null || true)
}

# ---- step 1: gtopt ---------------------------------------------------------

ai_find_gtopt() {
  local c
  for c in "${GTOPT_BIN:-}" "$(command -v gtopt 2>/dev/null || true)" \
    "$prefix/bin/gtopt"; do
    if [[ -n $c && -x $c ]] && "$c" --version >/dev/null 2>&1; then
      printf '%s\n' "$c"
      return 0
    fi
  done
  return 1
}

ai_os_field() {  # ai_os_field KEY -> value from /etc/os-release
  sed -n "s/^$1=//p" "$_ROOT/etc/os-release" 2>/dev/null | head -1 | tr -d "\"'"
}

# The prebuilt release targets Ubuntu LTS (24.04 or newer) on x86_64,
# natively or in WSL.  Anything else builds from source.
ai_prebuilt_supported() {
  local arch id ver major
  arch=${GTOPT_INSTALL_ARCH:-$(uname -m)}
  [[ $arch == x86_64 ]] || return 1
  [[ -r $_ROOT/etc/os-release ]] || return 1
  id=$(ai_os_field ID)
  ver=$(ai_os_field VERSION_ID)
  [[ $id == ubuntu && $ver =~ ^([0-9]+)\.04$ ]] || return 1
  major=${BASH_REMATCH[1]}
  ((major >= 24 && major % 2 == 0))
}

ai_install_release() {
  local url tag ver asset base tmp dest
  command -v curl >/dev/null || { warn "curl is needed for the prebuilt release"; return 1; }
  tag=${GTOPT_RELEASE_TAG:-}
  if [[ -z $tag ]]; then
    url=$(curl -fsSLI -o /dev/null -w '%{url_effective}' \
      "https://github.com/$AI_RELEASE_REPO/releases/latest") || return 1
    tag=${url##*/}
  fi
  [[ $tag == v* ]] || { warn "cannot find the latest gtopt release"; return 1; }
  RELEASE_TAG=$tag
  ver=${tag#v}
  asset="gtopt-$ver-linux-x86_64.tar.gz"
  base="https://github.com/$AI_RELEASE_REPO/releases/download/$tag"
  dest="$prefix/opt/gtopt-$ver-linux-x86_64"
  say "Installing the prebuilt gtopt $ver into $dest"
  if ((DRY)); then
    printf '  + curl %s/{%s,SHA256SUMS}; sha256sum -c; tar -xzf -C %s/opt\n' \
      "$base" "$asset" "$prefix"
    printf '  + ln -sfn %s/bin/gtopt %s/bin/gtopt\n' "$dest" "$prefix"
    AI_GTOPT_BIN=$prefix/bin/gtopt AI_GTOPT_SOURCE=release
    return 0
  fi
  tmp=$(mktemp -d)
  if ! curl -fsSL -o "$tmp/$asset" "$base/$asset" ||
    ! curl -fsSL -o "$tmp/SHA256SUMS" "$base/SHA256SUMS"; then
    rm -rf "$tmp"
    warn "download failed"
    return 1
  fi
  if ! grep -q " $asset\$" "$tmp/SHA256SUMS" ||
    ! (cd "$tmp" && grep " $asset\$" SHA256SUMS | sha256sum --strict -c - >/dev/null); then
    rm -rf "$tmp"
    warn "checksum of $asset does not match SHA256SUMS"
    return 1
  fi
  $PSUDO mkdir -p "$prefix/opt" "$prefix/bin"
  $PSUDO tar -xzf "$tmp/$asset" -C "$prefix/opt"
  rm -rf "$tmp"
  if [[ -e $prefix/bin/gtopt && ! -L $prefix/bin/gtopt ]]; then
    warn "$prefix/bin/gtopt exists and is not a link; leaving it (new one: $dest/bin/gtopt)"
    AI_GTOPT_BIN=$dest/bin/gtopt
  else
    $PSUDO ln -sfn "$dest/bin/gtopt" "$prefix/bin/gtopt"
    AI_GTOPT_BIN=$prefix/bin/gtopt
  fi
  AI_GTOPT_SOURCE=release
  case ":$PATH:" in *":$prefix/bin:"*) ;; *)
    ai_next "Add $prefix/bin to your PATH to run gtopt" ;;
  esac
}

ai_dev_sandbox() {
  local full=$src
  say "dev profile: the developer sandbox (tools/setup_sandbox.sh --build)"
  ai_ask "Clone the full gtopt source into $full and run tools/setup_sandbox.sh --build (installs packages with sudo, builds and tests)?" y ||
    return 0
  fetch_source "$repo" "$ref" "$full"
  (cd "$full" && run bash tools/setup_sandbox.sh --build) ||
    { warn "setup_sandbox.sh failed; see its output"; return 0; }
  AI_GTOPT_BIN=$full/build/standalone/gtopt AI_GTOPT_SOURCE=dev-sandbox
}

ai_step_gtopt() {
  local bin
  if ((AI_FROM_SOURCE == 0)) && bin=$(ai_find_gtopt); then
    say "gtopt found: $bin ($("$bin" --version 2>/dev/null | head -1))"
    AI_GTOPT_BIN=$bin AI_GTOPT_SOURCE=existing
    return 0
  fi
  if [[ $AI_PROFILE == dev ]]; then
    ai_dev_sandbox
    return 0
  fi
  if ((AI_FROM_SOURCE == 0)) && ai_prebuilt_supported; then
    if ai_ask "Install the prebuilt gtopt release (Ubuntu LTS x86_64) into $prefix?" y; then
      ai_install_release && return 0
      warn "the prebuilt release did not install; trying the source build"
    fi
  elif ((AI_FROM_SOURCE == 0)); then
    say "No prebuilt gtopt for this system (it targets Ubuntu LTS x86_64, native or WSL)"
  fi
  if ai_ask "Build gtopt from source into $prefix (system packages with sudo; 20-40 min)?" y; then
    build_install
    AI_GTOPT_BIN=$prefix/bin/gtopt AI_GTOPT_SOURCE=source-build
  else
    warn "gtopt is not installed; rerun later or see BUILDING.md"
  fi
}

# ---- step 2: Python tools ---------------------------------------------------

ai_step_python() {
  local venv py uv="" gui=0 what=""
  venv=$(ai_venv) py="$venv/bin/python"
  [[ $AI_PROFILE == minimal ]] || gui=1 what=", GUI"
  ai_ask "Install the gtopt Python tools (converters, results, cost recovery, Excel export$what) into $venv?" y ||
    return 0
  if ! command -v uv >/dev/null; then
    if ai_ask_tool "uv (Python package manager) is missing.  Install it with its official installer (astral.sh, into ~/.local/bin; your shell profile is not changed)?"; then
      run env UV_NO_MODIFY_PATH=1 sh -c 'curl -LsSf https://astral.sh/uv/install.sh | sh'
      PATH="$HOME/.local/bin:$PATH"
    fi
  fi
  uv=$(command -v uv 2>/dev/null || true)
  # The MCP server is the optional extra gtopt-scripts[mcp].
  local spec="$AI_SRC/scripts"
  if ((AI_MCP == 0)) && [[ $AI_PROFILE == analyst || $AI_PROFILE == team ]] &&
    ai_ask "Also install the gtopt MCP server (gtopt-mcp: gtopt for Claude Desktop, Cursor, Codex, ...; read-only by default)?" n; then
    AI_MCP=1
    AI_ENABLED+="mcp "
  fi
  ((AI_MCP)) && spec="$AI_SRC/scripts[mcp]"
  local -a reqs=("$spec")
  ((gui)) && reqs+=(-r "$AI_SRC/guiservice/requirements.txt")
  if [[ -n $uv ]]; then
    [[ -x $py ]] || run "$uv" venv -q "$venv"
    run "$uv" pip install -q --python "$py" "${reqs[@]}"
  else
    say "uv not available; using python3 -m venv + pip"
    [[ -x $py ]] || run python3 -m venv "$venv"
    run "$venv/bin/pip" install -q --upgrade pip
    run "$venv/bin/pip" install -q "${reqs[@]}"
  fi
  # Only gtopt's own commands go on PATH, not those of its dependencies.
  local -a names=()
  if ((DRY == 0)); then
    mapfile -t names < <("$py" -c 'from importlib.metadata import distribution
for e in distribution("gtopt-scripts").entry_points:
    if e.group == "console_scripts":
        print(e.name)' 2>/dev/null)
  fi
  ((${#names[@]})) || names=(gtopt_check_json)
  link_venv_tools "$venv" "$HOME/.local/bin" "${names[@]}"
  case ":$PATH:" in *":$HOME/.local/bin:"*) ;; *)
    ai_next "Add ~/.local/bin to your PATH (e.g. in ~/.bashrc: export PATH=\"\$HOME/.local/bin:\$PATH\")" ;;
  esac
}

# ---- step 3: AI tools ---------------------------------------------------------

ai_tool_path() {  # ai_tool_path NAME -> path or empty
  case $1 in
    git-lfs) git lfs version >/dev/null 2>&1 && command -v git-lfs 2>/dev/null; return 0 ;;
    *) command -v "$1" 2>/dev/null; return 0 ;;
  esac
}

# Detect the tools; fills AI_TOOLS ("name=path" lines).  Pure detection:
# safe to call any number of times.
ai_detect_tools() {
  local t p
  AI_TOOLS=""
  for t in claude codex cursor code gh git-lfs; do
    p=$(ai_tool_path "$t")
    AI_TOOLS+="$t=$p"$'\n'
  done
}

ai_tool() {  # ai_tool NAME -> path (empty when missing)
  local line
  while IFS= read -r line; do
    [[ ${line%%=*} == "$1" ]] && { printf '%s\n' "${line#*=}"; return 0; }
  done <<<"$AI_TOOLS"
}

ai_step_tools() {
  local t p
  ai_detect_tools
  for t in claude codex cursor code gh git-lfs; do
    p=$(ai_tool "$t")
    printf '  %-8s %s\n' "$t" "${p:-not found}"
  done
  if [[ -z $(ai_tool claude) ]]; then
    if ai_ask_tool "Claude Code is not installed.  Install it with the official installer (https://claude.ai/install.sh)?"; then
      run bash -c 'curl -fsSL https://claude.ai/install.sh | bash'
      PATH="$HOME/.local/bin:$PATH"
    else
      ai_next "Install Claude Code (optional): curl -fsSL https://claude.ai/install.sh | bash"
    fi
  fi
  if [[ $AI_PROFILE != minimal && -z $(ai_tool gh) ]]; then
    if ai_ask_tool "The GitHub CLI (gh) is missing (used to file issues and PRs to $AI_PUBLIC_REPO).  Install it with apt?"; then
      ai_apt_install gh || warn "could not install gh with apt; see https://cli.github.com"
    else
      ai_next "Install the GitHub CLI (optional, for issues and PRs): sudo apt-get install gh"
    fi
  fi
  if [[ -z $(ai_tool git-lfs) ]]; then
    if ai_ask_tool "Git LFS is missing (Parquet files in the workspace).  Install it with apt?"; then
      ai_apt_install git-lfs || warn "could not install git-lfs with apt"
    else
      ai_next "Install Git LFS for Parquet files: sudo apt-get install git-lfs"
    fi
  fi
  ai_detect_tools
  [[ -n $(ai_tool claude) ]] &&
    ai_next "Log in to Claude Code yourself: cd $AI_WORKSPACE && claude  (the installer never logs in or stores keys)"
  [[ -n $(ai_tool codex) ]] && ai_next "Codex CLI: run 'codex login' yourself"
  [[ -n $(ai_tool gh) && $AI_PROFILE != minimal ]] &&
    ai_next "To file issues or PRs to $AI_PUBLIC_REPO: run 'gh auth login' yourself"
  return 0
}

# ---- step 4: assistant package ------------------------------------------------

# ai_merge_managed SRC DST: install SRC into DST inside a marker block.
# A YAML front matter of SRC (--- ... ---) is placed first.  Text of DST
# outside the block is kept; a DST without a block keeps its text after
# the new block.  Writes DST only when it changes.  Prints "new",
# "updated" or "unchanged"; status 1 (DST untouched) on a broken block.
ai_merge_managed() {
  local src=$1 dst=$2 out rc=0
  out=$(mktemp)
  local -a files=("$src")
  [[ -s $dst ]] && files+=("$dst")
  awk -v begin="$AI_BEGIN" -v beginl="$AI_BEGIN version=$AI_VERSION: managed by install.sh --ai; text inside this block is replaced on update, add yours outside it -->" \
    -v endm="$AI_END" '
    FNR == 1 { f++ }
    f == 1 {
      if (FNR == 1 && $0 == "---") { infm = 1; sfm = $0 "\n"; next }
      if (infm) { sfm = sfm $0 "\n"; if ($0 == "---") infm = 0; next }
      if (!started && $0 == "") next
      started = 1; body[++nb] = $0; next
    }
    { dl[++n] = $0 }
    END {
      while (nb > 0 && body[nb] == "") nb--
      i = 1
      if (sfm != "" && n > 0 && dl[1] == "---") {
        for (i = 2; i <= n && dl[i] != "---"; i++) ;
        i++
      }
      b = 0; e = 0
      for (j = i; j <= n; j++) {
        if (!b && index(dl[j], begin) == 1) b = j
        else if (b && dl[j] == endm) { e = j; break }
      }
      if (b && !e) exit 3
      printf "%s", sfm
      if (b) for (j = i; j < b; j++) print dl[j]
      print beginl
      for (j = 1; j <= nb; j++) print body[j]
      print endm
      if (b) for (j = e + 1; j <= n; j++) print dl[j]
      else if (n >= i) { print ""; for (j = i; j <= n; j++) print dl[j] }
    }' "${files[@]}" >"$out" || rc=$?
  if ((rc)); then
    rm -f "$out"
    warn "$dst has a gtopt-ai begin marker without an end marker; not changed"
    return 1
  fi
  if [[ ! -e $dst ]]; then
    echo new
  elif cmp -s "$out" "$dst"; then
    rm -f "$out"
    echo unchanged
    return 0
  else
    echo updated
  fi
  if ((DRY)); then rm -f "$out"; return 0; fi
  mkdir -p "$(dirname "$dst")"
  cat "$out" >"$dst"
  rm -f "$out"
}

# The Cursor rule file, generated from AGENTS.md.
ai_cursor_rule() {  # ai_cursor_rule AGENTS.md OUT
  {
    printf -- '---\n'
    printf 'description: gtopt assistant rules (generated from AGENTS.md by install.sh --ai)\n'
    printf 'globs:\n'
    printf 'alwaysApply: true\n'
    printf -- '---\n\n'
    cat "$1"
  } >"$2"
}

ai_ensure_workspace() {
  local ws=$AI_WORKSPACE
  if [[ -e $ws ]]; then
    [[ -d $ws ]] || die "workspace $ws exists and is not a directory"
    return 0
  fi
  if [[ -n $AI_TEAM_REPO ]]; then
    say "Cloning the team case repository into $ws"
    run git clone -q "$AI_TEAM_REPO" "$ws" ||
      die "could not clone $AI_TEAM_REPO (check the URL and your git access; run 'gh auth login' yourself for GitHub)"
  else
    run mkdir -p "$ws"
  fi
}

ai_step_package() {
  local pkg=$AI_SRC/ai ws=$AI_WORKSPACE d name st tmp
  local -a items=()
  ai_ensure_workspace
  say "Installing the gtopt assistant package $AI_VERSION into $ws"
  st=$(ai_merge_managed "$pkg/AGENTS.md" "$ws/AGENTS.md") && items+=("AGENTS.md:$st")
  st=$(ai_merge_managed "$pkg/CLAUDE.md" "$ws/CLAUDE.md") && items+=("CLAUDE.md:$st")
  for d in "$pkg"/skills/*/; do
    name=$(basename "$d")
    [[ -f $d/SKILL.md ]] || continue
    st=$(ai_merge_managed "$d/SKILL.md" "$ws/.claude/skills/$name/SKILL.md") &&
      items+=(".claude/skills/$name:$st")
  done
  tmp=$(mktemp)
  ai_cursor_rule "$pkg/AGENTS.md" "$tmp"
  st=$(ai_merge_managed "$tmp" "$ws/.cursor/rules/gtopt.mdc") && items+=(".cursor/rules/gtopt.mdc:$st")
  rm -f "$tmp"
  printf '  %s\n' "${items[@]}"
  AI_PACKAGE_FILES=("${items[@]%%:*}")
}

# ---- step 5: workspace ----------------------------------------------------------

ai_step_workspace() {
  local ws=$AI_WORKSPACE tpl=$AI_SRC/ai/workspace-template f
  ai_ensure_workspace
  if [[ -z $AI_TEAM_REPO ]]; then
    while IFS= read -r f; do
      [[ -e $ws/$f ]] && continue
      run mkdir -p "$(dirname "$ws/$f")"
      run cp "$tpl/$f" "$ws/$f"
    done < <(cd "$tpl" && find . -type f | sed 's|^\./||' | sort)
  fi
  if command -v git >/dev/null; then
    [[ -e $ws/.git ]] || run git -C "$ws" init -q
    if ((DRY == 0)) && [[ -d $ws/.git/info ]] &&
      ! grep -qx '.gtopt-ai-env.json' "$ws/.git/info/exclude" 2>/dev/null; then
      printf '.gtopt-ai-env.json\n' >>"$ws/.git/info/exclude"
    fi
    if git lfs version >/dev/null 2>&1; then
      run git -C "$ws" lfs install --local >/dev/null
    else
      warn "Git LFS is not installed: Parquet files will be stored as plain git blobs"
      ai_next "Install Git LFS, then run 'git lfs install --local' in $ws"
    fi
  else
    warn "git is not installed; the workspace is not a git repository"
  fi
  say "Workspace $ws ready ($([[ -d $ws/.git ]] && echo git)$(git lfs version >/dev/null 2>&1 && echo ', Git LFS for *.parquet'))"
  if [[ -n $AI_TEAM_REPO ]]; then
    ai_next "Team repository: commit with a clear message; ask before pushing to shared branches"
  fi
}

# ---- step 6: example cases -----------------------------------------------------

ai_step_examples() {
  local c n=0 dst=$AI_WORKSPACE/cases
  ai_ask "Copy the bundled example cases ($AI_EXAMPLES) into $dst?" y || return 0
  for c in $AI_EXAMPLES; do
    [[ -e $dst/$c ]] && continue
    [[ -d $AI_SRC/cases/$c ]] || { warn "example $c not found in $AI_SRC/cases"; continue; }
    run mkdir -p "$dst"
    if ((DRY)); then
      printf '  + copy %s -> %s (no output*)\n' "$AI_SRC/cases/$c" "$dst/$c"
    else
      tar -C "$AI_SRC/cases" --exclude="$c/output*" -cf - "$c" | tar -C "$dst" -xf -
    fi
    n=$((n + 1))
  done
  say "Example cases copied: $n (existing ones are left untouched)"
  ai_next "More cases (inputs only): git clone https://github.com/gtopt-community/gtopt-cases"
}

# ---- step 7: GUI ------------------------------------------------------------------

ai_systemd_user_ok() {
  command -v systemctl >/dev/null && systemctl --user show-environment >/dev/null 2>&1
}

ai_step_gui() {
  local venv share guidir launcher unit
  venv=$(ai_venv)
  share="${XDG_DATA_HOME:-$HOME/.local/share}/gtopt"
  guidir=$share/guiservice launcher=$HOME/.local/bin/gtopt_guisrv
  unit="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user/gtopt-guiservice.service"
  AI_GUI_URL="http://localhost:$AI_GUI_PORT"
  if [[ ! -x $venv/bin/python ]] && ((DRY == 0)); then
    warn "the GUI needs the Python tools venv (step python); skipping the GUI"
    return 0
  fi
  ai_ask "Install the gtopt GUI (guiservice, bound to 127.0.0.1:$AI_GUI_PORT only)?" y || return 0
  run mkdir -p "$share" "$HOME/.local/bin"
  run rm -rf "$guidir.new"
  run cp -r "$AI_SRC/guiservice" "$guidir.new"
  run rm -rf "$guidir.new/tests" "$guidir"
  run mv "$guidir.new" "$guidir"
  if [[ -e $launcher ]] && ! grep -qF "$AI_LAUNCHER_TAG" "$launcher"; then
    warn "$launcher exists and was not written by install.sh --ai; not replacing it"
  elif ((DRY == 0)); then
    printf '#!/bin/sh\n%s\nexec "%s" "%s" "$@"\n' "$AI_LAUNCHER_TAG" \
      "$venv/bin/python" "$guidir/gtopt_guisrv.py" >"$launcher"
    chmod 755 "$launcher"
  fi
  ((DRY)) || AI_GUI_INSTALLED=1
  if ai_systemd_user_ok; then
    local def=n
    ((AI_GUI_AUTOSTART)) && def=y
    if ai_ask "Start the GUI at login (systemd user unit, localhost only)?" "$def"; then
      if ((DRY == 0)); then
        mkdir -p "$(dirname "$unit")"
        cat >"$unit" <<EOF
# gtopt GUI service, user unit written by install.sh --ai.
[Unit]
Description=gtopt GUI service (user)

[Service]
Environment=GTOPT_GUI_HOST=127.0.0.1
ExecStart=$launcher --port $AI_GUI_PORT
Restart=on-failure
RestartSec=10

[Install]
WantedBy=default.target
EOF
      fi
      run systemctl --user daemon-reload
      run systemctl --user enable --now gtopt-guiservice.service
      AI_GUI_AUTOSTARTED=1
    fi
  fi
  ((AI_GUI_AUTOSTARTED)) ||
    ai_next "Start the GUI: gtopt_guisrv --port $AI_GUI_PORT, then open $AI_GUI_URL"
  if ai_is_wsl; then
    say "WSL: open $AI_GUI_URL in the Windows browser (WSL2 forwards localhost)."
    say "Nothing was changed on the Windows side (no startup task, port proxy or firewall rule)."
  fi
}

# ---- step 8: MCP registration ------------------------------------------------------

# Add the gtopt server to a JSON config (mcpServers.gtopt: Claude Desktop,
# Cursor) or to Codex's TOML (a marked [mcp_servers.gtopt] block).  Other
# entries are kept; shows the diff, asks, keeps a backup.
ai_mcp_config() {  # ai_mcp_config KIND(json|toml) FILE LABEL PY EXE [ARG...]
  local kind=$1 file=$2 label=$3 py=$4 new rc=0
  shift 4
  new=$(mktemp)
  "$py" - "$kind" "$file" "$new" "$@" <<'PY' || rc=$?
import json, os, re, sys
kind, path, new, exe = sys.argv[1:5]
args = sys.argv[5:]
text = ""
if os.path.exists(path):
    with open(path, encoding="utf-8") as fh:
        text = fh.read()
if kind == "json":
    data = json.loads(text) if text.strip() else {}
    if not isinstance(data, dict):
        sys.exit(12)
    servers = data.setdefault("mcpServers", {})
    want = {"command": exe, "args": args}
    if servers.get("gtopt") == want:
        sys.exit(10)
    servers["gtopt"] = want
    out = json.dumps(data, indent=2) + "\n"
else:
    begin, end = "# gtopt-ai:begin mcp", "# gtopt-ai:end mcp"
    block = "\n".join([
        begin,
        "[mcp_servers.gtopt]",
        "command = " + json.dumps(exe),
        "args = " + json.dumps(args),
        end,
    ])
    pat = re.compile(re.escape(begin) + r".*?" + re.escape(end), re.S)
    if pat.search(text):
        out = pat.sub(lambda _m: block, text)
    elif re.search(r"^\[mcp_servers\.gtopt\]", text, re.M):
        sys.exit(11)
    else:
        out = text + ("\n" if text and not text.endswith("\n") else "")
        out += ("\n" if text else "") + block + "\n"
    if out == text:
        sys.exit(10)
with open(new, "w", encoding="utf-8") as fh:
    fh.write(out)
PY
  case $rc in
    0) ;;
    10) say "$label: gtopt MCP server already registered ($file)"; rm -f "$new"; return 0 ;;
    11) warn "$label: $file has its own [mcp_servers.gtopt]; not changed"; rm -f "$new"; return 0 ;;
    *) warn "$label: cannot read $file (not valid $kind?); not changed"; rm -f "$new"; return 0 ;;
  esac
  say "$label: proposed change to $file"
  if [[ -e $file ]]; then diff -u "$file" "$new" | sed 's/^/    /' || true
  else sed 's/^/    + /' "$new"; fi
  if ai_ask "Apply it (a backup of the current file is kept)?" y && ((DRY == 0)); then
    mkdir -p "$(dirname "$file")"
    [[ -e $file ]] && cp -p "$file" "$file.gtopt-bak-$(date +%Y%m%d%H%M%S)"
    cat "$new" >"$file"
    AI_MCP_REGISTERED+=("$label")
  fi
  rm -f "$new"
}

# The registered command: gtopt-mcp --root <workspace> [options].
ai_mcp_args() {  # ai_mcp_args EXE -> fills AI_MCP_CMD
  local bin def
  AI_MCP_CMD=("$1" --root "$AI_WORKSPACE")
  bin=${AI_GTOPT_BIN:-}
  [[ -n $bin && -x $bin ]] || bin=$(ai_find_gtopt) || bin=""
  [[ -n $bin ]] && AI_MCP_CMD+=(--gtopt-bin "$bin")
  def=n
  ((AI_MCP_ALLOW_RUN)) && def=y
  ai_ask "Allow the MCP server to run solves (--allow-run; otherwise read-only)?" "$def" &&
    AI_MCP_CMD+=(--allow-run)
  def=n
  ((AI_MCP_ALLOW_NETWORK)) && def=y
  ai_ask "Allow the MCP server to download (--allow-network)?" "$def" &&
    AI_MCP_CMD+=(--allow-network)
  [[ -n $AI_MCP_MAX_JOBS ]] && AI_MCP_CMD+=(--max-jobs "$AI_MCP_MAX_JOBS")
  return 0
}

ai_step_mcp() {
  local venv exe py cfg rc=0 err
  venv=$(ai_venv)
  exe=$venv/bin/gtopt-mcp
  [[ -x $exe ]] || exe=$(command -v gtopt-mcp 2>/dev/null || true)
  if [[ -z $exe ]]; then
    say "gtopt-mcp (the gtopt MCP server) is not installed; skipping MCP registration."
    say "Install it with 'install.sh --ai --mcp' (step python installs gtopt-scripts[mcp])."
    AI_MCP_STATUS=not-installed
    return 0
  fi
  # Check the server: --list-tools prints its tools as JSON and exits 0;
  # exit 2 = the optional 'mcp' extra is missing (it prints a hint).
  err=$(mktemp)
  "$exe" --root "$AI_WORKSPACE" --list-tools >/dev/null 2>"$err" || rc=$?
  case $rc in
    0) AI_MCP_STATUS=available ;;
    2)
      say "gtopt-mcp: the MCP extra is not installed; skipping MCP registration."
      sed 's/^/    /' "$err" | tail -3
      AI_MCP_STATUS="extra-missing"
      rm -f "$err"
      return 0
      ;;
    *)
      warn "gtopt-mcp --list-tools failed (exit $rc); skipping MCP registration"
      sed 's/^/    /' "$err" | tail -5 >&2
      AI_MCP_STATUS=failed
      rm -f "$err"
      return 0
      ;;
  esac
  rm -f "$err"
  say "gtopt-mcp --list-tools: ok"
  ai_mcp_args "$exe"
  py=$venv/bin/python
  [[ -x $py ]] || py=$(command -v python3)
  ai_detect_tools
  if [[ -n $(ai_tool claude) ]]; then
    if claude mcp get gtopt >/dev/null 2>&1; then
      say "Claude Code: gtopt MCP server already registered (claude mcp get gtopt; to change it: claude mcp remove -s user gtopt, then rerun)"
    else
      say "Claude Code: claude mcp add -s user gtopt -- ${AI_MCP_CMD[*]}"
      if ai_ask "Register the gtopt MCP server with Claude Code (user scope)?" y; then
        run claude mcp add -s user gtopt -- "${AI_MCP_CMD[@]}" >/dev/null &&
          AI_MCP_REGISTERED+=("claude-code")
      fi
    fi
  fi
  cfg="${XDG_CONFIG_HOME:-$HOME/.config}/Claude"
  [[ -d $cfg ]] &&
    ai_mcp_config json "$cfg/claude_desktop_config.json" "Claude Desktop" "$py" "${AI_MCP_CMD[@]}"
  if [[ -d $HOME/.cursor || -n $(ai_tool cursor) ]]; then
    ai_mcp_config json "$HOME/.cursor/mcp.json" "Cursor" "$py" "${AI_MCP_CMD[@]}"
  fi
  if [[ -d $HOME/.codex || -n $(ai_tool codex) ]]; then
    ai_mcp_config toml "$HOME/.codex/config.toml" "Codex" "$py" "${AI_MCP_CMD[@]}"
  fi
  ai_is_wsl &&
    say "WSL: Windows-side apps (Claude Desktop, Cursor for Windows) are not configured; see the gtopt-wsl-setup skill."
  return 0
}

# ---- step 9: verify and report ----------------------------------------------------

ai_json() {  # ai_json STRING -> JSON string literal
  local s=$1
  s=${s//\\/\\\\} s=${s//\"/\\\"} s=${s//$'\n'/\\n} s=${s//$'\t'/\\t} s=${s//$'\r'/}
  printf '"%s"' "$s"
}

ai_json_list() {  # ai_json_list ITEM... -> JSON array
  local first=1 x
  printf '['
  for x in "$@"; do
    ((first)) || printf ', '
    first=0
    ai_json "$x"
  done
  printf ']'
}

ai_gui_health() {  # -> ok | failed | skipped
  local launcher=$HOME/.local/bin/gtopt_guisrv port pid i st=failed log
  if ! ((AI_GUI_INSTALLED)) && [[ ! -x $launcher ]]; then echo skipped; return; fi
  command -v curl >/dev/null || { echo skipped; return; }
  if curl -fsS -o /dev/null "http://127.0.0.1:$AI_GUI_PORT/api/schemas" 2>/dev/null; then
    echo ok
    return
  fi
  [[ -x $launcher ]] || { echo failed; return; }
  # Not running: start it briefly on a free loopback port (admin probe).
  port=$("$(ai_venv)/bin/python" -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])' 2>/dev/null) ||
    { echo failed; return; }
  log=$(mktemp)
  GTOPT_GUI_HOST=127.0.0.1 GTOPT_GUI_LOG_FILE="$log.app" "$launcher" --port "$port" >"$log" 2>&1 &
  pid=$!
  for ((i = 0; i < 60; i++)); do
    if curl -fsS -o /dev/null "http://127.0.0.1:$port/api/schemas" 2>/dev/null; then st=ok; break; fi
    kill -0 "$pid" 2>/dev/null || break
    sleep 0.5
  done
  kill "$pid" 2>/dev/null || true
  wait "$pid" 2>/dev/null || true
  [[ $st == ok ]] || sed 's/^/    gui: /' "$log" | tail -5 >&2
  rm -f "$log" "$log.app"
  echo "$st"
}

ai_smoke() {  # ai_smoke GTOPT -> ok | failed | skipped
  local bin=$1 case_src tmp st=failed
  case_src=$AI_WORKSPACE/cases/$AI_SMOKE_CASE
  [[ -d $case_src ]] || case_src=$AI_SRC/cases/$AI_SMOKE_CASE
  [[ -n $bin && -d $case_src ]] || { echo skipped; return; }
  tmp=$(mktemp -d)
  tar -C "$(dirname "$case_src")" --exclude="$AI_SMOKE_CASE/output*" -cf - "$AI_SMOKE_CASE" |
    tar -C "$tmp" -xf -
  if (cd "$tmp/$AI_SMOKE_CASE" && "$bin" "$AI_SMOKE_CASE.json" -d out >run.log 2>&1) &&
    grep -q ',optimal,' "$tmp/$AI_SMOKE_CASE/out/solution.csv" 2>/dev/null; then
    st=ok
  else
    tail -5 "$tmp/$AI_SMOKE_CASE/run.log" 2>/dev/null | sed 's/^/    smoke: /' >&2
  fi
  rm -rf "$tmp"
  echo "$st"
}

ai_step_verify() {
  local bin ver="" solvers=() smoke=skipped gui=skipped t p os="" venv pyver=""
  local report=$AI_WORKSPACE/.gtopt-ai-env.json
  bin=${AI_GTOPT_BIN:-}
  [[ -n $bin && -x $bin ]] || bin=$(ai_find_gtopt) || bin=""
  if [[ -n $bin ]]; then
    ver=$("$bin" --version 2>/dev/null | head -1)
    mapfile -t solvers < <("$bin" --solvers 2>/dev/null | awk '
      /^Available LP solvers:/ { f = 1; next }
      f && /^[[:space:]]*$/ { exit }
      f { print $1 }')
    say "gtopt: $bin ($ver); solvers: ${solvers[*]:-none}"
    smoke=$(ai_smoke "$bin")
    say "smoke case $AI_SMOKE_CASE: $smoke"
  else
    warn "gtopt not found; skipping the gtopt checks"
  fi
  if ai_want gui || [[ -x $HOME/.local/bin/gtopt_guisrv ]]; then
    gui=$(ai_gui_health)
    say "GUI health (/api/schemas): $gui"
  fi
  venv=$(ai_venv)
  [[ -x $venv/bin/python ]] && pyver=$("$venv/bin/python" -c 'import sys; print(sys.version.split()[0])')
  os=$(ai_os_field PRETTY_NAME)
  ai_detect_tools
  ((DRY)) && { say "dry run: not writing $report"; return 0; }
  mkdir -p "$AI_WORKSPACE"
  {
    printf '{\n'
    printf '  "schema": 1,\n'
    printf '  "generated": %s,\n' "$(ai_json "$(date -u +%Y-%m-%dT%H:%M:%SZ)")"
    printf '  "installer": "install.sh --ai",\n'
    printf '  "profile": %s,\n' "$(ai_json "$AI_PROFILE")"
    printf '  "workspace": %s,\n' "$(ai_json "$AI_WORKSPACE")"
    printf '  "platform": {"os": %s, "arch": %s, "wsl": %s},\n' "$(ai_json "$os")" \
      "$(ai_json "$(uname -m)")" "$(ai_is_wsl && echo true || echo false)"
    printf '  "assistant_package": {"version": %s, "source_rev": %s, "files": %s},\n' \
      "$(ai_json "$AI_VERSION")" "$(ai_json "$AI_SRC_REV")" \
      "$(ai_json_list "${AI_PACKAGE_FILES[@]}")"
    printf '  "gtopt": {"path": %s, "version": %s, "source": %s, "solvers": %s, "smoke_case": %s, "smoke": %s},\n' \
      "$(ai_json "$bin")" "$(ai_json "$ver")" "$(ai_json "${AI_GTOPT_SOURCE:-existing}")" \
      "$(ai_json_list "${solvers[@]}")" "$(ai_json "$AI_SMOKE_CASE")" "$(ai_json "$smoke")"
    printf '  "python": {"venv": %s, "version": %s},\n' "$(ai_json "$venv")" "$(ai_json "$pyver")"
    printf '  "ai_tools": {'
    local first=1
    for t in claude codex cursor code gh git-lfs; do
      p=$(ai_tool "$t")
      ((first)) || printf ', '
      first=0
      if [[ -n $p ]]; then printf '"%s": %s' "$t" "$(ai_json "$p")"; else printf '"%s": null' "$t"; fi
    done
    printf '},\n'
    printf '  "gui": {"url": %s, "health": %s, "autostart": %s},\n' \
      "$(ai_json "http://localhost:$AI_GUI_PORT")" "$(ai_json "$gui")" \
      "$( ((AI_GUI_AUTOSTARTED)) && echo true || echo false)"
    printf '  "mcp": {"status": %s, "registered": %s, "command": %s},\n' \
      "$(ai_json "${AI_MCP_STATUS:-not-requested}")" \
      "$(ai_json_list "${AI_MCP_REGISTERED[@]}")" "$(ai_json_list "${AI_MCP_CMD[@]}")"
    printf '  "team_repo": %s\n' "$(ai_json "$AI_TEAM_REPO")"
    printf '}\n'
  } >"$report"
  say "Wrote $report"
}

ai_main() {
  local given=$AI_PROFILE
  ai_resolve_steps
  if ((AI_YES == 0)) && ! ai_tty_ok; then
    die "no terminal for the questions: rerun with --yes (and --profile NAME)"
  fi
  if ((AI_YES == 0 && AI_UPDATE == 0)) && [[ -z $given ]]; then
    AI_PROFILE=$(ai_read "Profile (minimal, analyst, team, dev)" "$AI_PROFILE")
    ai_resolve_steps
  fi
  if [[ $AI_PROFILE == team && -z $AI_TEAM_REPO && ! -e $AI_WORKSPACE ]] &&
    ((AI_UPDATE == 0)); then
    AI_TEAM_REPO=$(ai_read "Team case repository URL to clone (empty: a new local workspace)" "")
  fi
  if [[ $AI_PROFILE == team ]]; then
    say "Team cases server: coming.  Share cases through the team git repository for now."
  fi
  say "GTOpt AI working environment: profile=$AI_PROFILE workspace=$AI_WORKSPACE"
  say "Steps:${AI_ENABLED% }"
  ai_setup_source
  local s n=0 title
  for s in $AI_ALL_STEPS; do
    ai_want "$s" || continue
    n=$((n + 1))
    case $s in
      gtopt) title="gtopt" ;;
      python) title="Python tools" ;;
      tools) title="AI tools" ;;
      package) title="Assistant package" ;;
      workspace) title="Workspace" ;;
      examples) title="Example cases" ;;
      gui) title="GUI" ;;
      mcp) title="MCP server registration" ;;
      verify) title="Verify and report" ;;
    esac
    ai_step_header "$n" "$title"
    "ai_step_$s"
  done
  printf '\n'
  say "Done.  Workspace: $AI_WORKSPACE"
  if ((${#AI_NEXT[@]})); then
    say "Next steps:"
    printf '  - %s\n' "${AI_NEXT[@]}"
  fi
}

DRY=0 PSUDO="" RELEASE_TAG=""
AI=0 AI_UPDATE=0 AI_YES=0 AI_PROFILE="" AI_WORKSPACE="" AI_TEAM_REPO=""
AI_MCP_ALLOW_RUN=0 AI_MCP_ALLOW_NETWORK=0 AI_MCP_MAX_JOBS="" AI_MCP_CMD=()
AI_SKIP="" AI_MCP=0 AI_INSTALL_TOOLS=0 AI_FROM_SOURCE=0 AI_GUI_AUTOSTART=0
AI_GUI_PORT=5001 AI_ENABLED=" " AI_SRC="" AI_VERSION="" AI_SRC_REV=""
AI_GTOPT_BIN="" AI_GTOPT_SOURCE="" AI_GUI_INSTALLED=0
AI_GUI_AUTOSTARTED=0 AI_GUI_URL="" AI_MCP_STATUS="" AI_TOOLS=""
AI_NEXT=() AI_PACKAGE_FILES=() AI_MCP_REGISTERED=()
# GTOPT_INSTALL_NO_MAIN=1: define the functions only (used by the tests).
[[ -n ${GTOPT_INSTALL_NO_MAIN:-} ]] || main "$@"
