#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# Unit tests for install.sh: option parsing, solver selection and the
# commercial-solver / GPU detection, run against fake directory trees and
# a fake nvidia-smi; the self-contained layout (GTOPT_HOME), the env
# scripts in every installed shell and the rc block.  Nothing is
# installed outside a temp dir (the end-to-end install uses a sandboxed
# HOME and a fake release).
#
#   bash tools/test_install_sh.sh
#
# Exit status 0 = all tests passed.

# shellcheck disable=SC2016,SC2001
set -uo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
script="$here/install.sh"
# Physical path: the installed env scripts resolve symlinks of $TMPDIR.
work=$(cd "$(mktemp -d)" && pwd -P)
trap 'rm -rf "$work"' EXIT
pass=0 fail=0

# ---- fixtures -------------------------------------------------------------
root="$work/root" home="$work/home" bin="$work/bin"
mkdir -p "$root/opt" "$home" "$bin"
mk() { mkdir -p "$(dirname "$1")" && : >"$1"; }

# CPLEX: two in /opt, a newer one reachable only through `cplex` on PATH.
mk "$root/opt/ibm/ILOG/CPLEX_Studio129/cplex/include/ilcplex/cplex.h"
mk "$root/opt/ibm/ILOG/CPLEX_Studio2211/cplex/include/ilcplex/cplex.h"
mk "$root/opt/ibm/ILOG/CPLEX_Studio2211/cplex/bin/x86-64_linux/cplex"
cplex_path="$home/apps/CPLEX_Studio2212/cplex"
mk "$cplex_path/include/ilcplex/cplex.h"
mkdir -p "$cplex_path/bin/x86-64_linux" "$work/cplexbin"
printf '#!/bin/sh\n' >"$cplex_path/bin/x86-64_linux/cplex"
chmod +x "$cplex_path/bin/x86-64_linux/cplex"
ln -s "$cplex_path/bin/x86-64_linux/cplex" "$work/cplexbin/cplex"
# A CPLEX dir without headers must be ignored.
mkdir -p "$root/opt/ibm/ILOG/CPLEX_Studio9999/cplex"
# Gurobi: /opt and ~.
mk "$root/opt/gurobi1100/linux64/include/gurobi_c.h"
mk "$home/gurobi1203/linux64/include/gurobi_c.h"
# MindOpt: 2.10.0 must win over 2.3.0 (version sort, not lexical).
mk "$home/mindopt/2.3.0/linux64-x86/include/Mindopt.h"
mk "$root/opt/mindopt/2.10.0/linux64-x86/include/Mindopt.h"

fake_smi() {  # fake_smi none | <cuda major.minor>
  if [[ $1 == none ]]; then
    printf '#!/bin/sh\necho "NVIDIA-SMI has failed" >&2; exit 9\n' >"$bin/nvidia-smi"
  else
    cat >"$bin/nvidia-smi" <<EOF
#!/bin/sh
if [ "\$1" = -L ]; then echo "GPU 0: NVIDIA Fake (UUID: GPU-0)"; exit 0; fi
echo "| NVIDIA-SMI 595.00   Driver Version: 595.00   CUDA Version: $1 |"
EOF
  fi
  chmod +x "$bin/nvidia-smi"
}

# Run install.sh functions in a clean subshell.  Usage:
#   sel [VAR=value ...] -- <installer options>
# Prints SELECTED / CPLEX_DIR / ... after resolve_solvers, or the error.
sel() {
  local -a envs=()
  while [[ $1 != -- ]]; do envs+=("$1"); shift; done
  shift
  env -i HOME="$home" PATH="$bin:/usr/bin:/bin" GTOPT_INSTALL_ROOT="$root" \
    GTOPT_INSTALL_NO_MAIN=1 "${envs[@]}" bash -c '
      source "$0"
      DRY=1
      while (($#)); do
        case $1 in
          --solvers | --solver) SOLVERS_ARG=$2; shift 2 ;;
          --without) WITHOUT_ARG+=${WITHOUT_ARG:+,}$2; shift 2 ;;
          --no-highs) NO_HIGHS=1; shift ;;
          --no-cuopt) NO_CUOPT=1; shift ;;
          --no-detect) DETECT=0; shift ;;
          *) echo "bad test option $1"; exit 3 ;;
        esac
      done
      resolve_solvers /nonexistent-prefix
      echo "SELECTED=[${SELECTED# }]"
      echo "CPLEX=$CPLEX_DIR"
      echo "GUROBI=$GUROBI_DIR"
      echo "MINDOPT=$MINDOPT_DIR"
      echo "GPU=$HAVE_GPU WHEEL=$CUOPT_WHEEL"
      solver_args=() solver_env=()
      solver_cmake_args
      printf "ARG %s\n" "${solver_args[@]}" "${solver_env[@]}"
    ' "$script" "$@" 2>&1
}

check() {  # check <name> <output> <grep -E pattern> [!]
  local name=$1 out=$2 pat=$3 neg=${4:-}
  if { [[ -z $neg ]] && grep -qE -- "$pat" <<<"$out"; } ||
    { [[ -n $neg ]] && ! grep -qE -- "$pat" <<<"$out"; }; then
    pass=$((pass + 1))
  else
    fail=$((fail + 1))
    printf 'FAIL: %s\n  expected %s/%s/\n  got:\n%s\n' "$name" "${neg:+not }" "$pat" \
      "$(sed 's/^/    /' <<<"$out")"
  fi
}

ok() {  # ok <name> <command...>: passes when the command succeeds
  local name=$1
  shift
  if "$@" >/dev/null 2>&1; then pass=$((pass + 1)); else
    fail=$((fail + 1))
    printf 'FAIL: %s\n  command failed: %s\n' "$name" "$*"
  fi
}

# ---- no GPU, no commercial solvers on PATH -------------------------------
fake_smi none

out=$(sel -- )
check "default selection" "$out" '^SELECTED=\[highs cbc cplex gurobi mindopt \]$'
check "default: newest CPLEX in /opt" "$out" "^CPLEX=$root/opt/ibm/ILOG/CPLEX_Studio2211/cplex$"
check "default: newest Gurobi (home 1203 > opt 1100)" "$out" "^GUROBI=$home/gurobi1203/linux64$"
check "default: MindOpt version sort 2.10.0 > 2.3.0" "$out" "^MINDOPT=$root/opt/mindopt/2.10.0/linux64-x86$"
check "default: no GPU -> no cuopt" "$out" '^GPU=0 WHEEL=$'
check "default: CPLEX_ROOT_DIR passed to cmake" "$out" "^ARG -DCPLEX_ROOT_DIR=$root/opt/ibm/ILOG/CPLEX_Studio2211/cplex$"
check "default: GUROBI_HOME exported" "$out" "^ARG GUROBI_HOME=$home/gurobi1203/linux64$"
check "default: nothing disabled" "$out" '=TRUE$|DISABLE_(SCIP|CUOPT)=ON' !

out=$(sel PATH="$bin:$work/cplexbin:/usr/bin:/bin" -- )
check "cplex on PATH is newest" "$out" "^CPLEX=$cplex_path$"

out=$(sel CPLEX_ROOT_DIR="$root/opt/ibm/ILOG/CPLEX_Studio129/cplex" -- )
check "CPLEX_ROOT_DIR wins over newer installs" "$out" "^CPLEX=$root/opt/ibm/ILOG/CPLEX_Studio129/cplex$"

out=$(sel CPLEX_STUDIO_DIR2212="$home/apps/CPLEX_Studio2212" -- )
check "CPLEX_STUDIO_DIR* is probed" "$out" "^CPLEX=$cplex_path$"

# Flat CPLEX installs (/opt/cplex, ~/opt/cplex): version from cpxconst.h.
cpx_ver() {  # cpx_ver <cplex dir> <version> <release> <modification>
  mk "$1/include/ilcplex/cplex.h"
  printf '#define CPX_VERSION_VERSION       %s\n#define CPX_VERSION_RELEASE       %s\n#define CPX_VERSION_MODIFICATION  %s\n' \
    "$2" "$3" "$4" >"$1/include/ilcplex/cpxconst.h"
}
root2="$work/root2" home2="$work/home2"
cpx_ver "$root2/opt/cplex" 12 10 0
out=$(sel GTOPT_INSTALL_ROOT="$root2" HOME="$home2" -- )
check "flat /opt/cplex found" "$out" "^CPLEX=$root2/opt/cplex$"
mk "$root2/opt/ibm/ILOG/CPLEX_Studio2211/cplex/include/ilcplex/cplex.h"
out=$(sel GTOPT_INSTALL_ROOT="$root2" HOME="$home2" -- )
check "Studio2211 newer than flat 12.10" "$out" "^CPLEX=$root2/opt/ibm/ILOG/CPLEX_Studio2211/cplex$"
cpx_ver "$home2/opt/cplex/cplex" 22 1 2
out=$(sel GTOPT_INSTALL_ROOT="$root2" HOME="$home2" -- )
check "home opt/cplex/cplex 22.1.2 is newest" "$out" "^CPLEX=$home2/opt/cplex/cplex$"

out=$(sel -- --no-detect)
check "--no-detect: nothing found" "$out" '^SELECTED=\[highs cbc \]$'
out=$(sel GUROBI_HOME="$root/opt/gurobi1100/linux64" -- --no-detect)
check "--no-detect: env var still honoured" "$out" "^GUROBI=$root/opt/gurobi1100/linux64$"

out=$(sel GUROBI_HOME=/nowhere -- )
check "bad GUROBI_HOME falls back to detection" "$out" "^GUROBI=$home/gurobi1203/linux64$"

out=$(sel -- --without cplex,gurobi)
check "--without removes solvers" "$out" '^SELECTED=\[highs cbc mindopt \]$'
check "--without disables the package in cmake" "$out" '^ARG -DCMAKE_DISABLE_FIND_PACKAGE_CPLEX=TRUE$'
out=$(sel -- --no-highs)
check "--no-highs (deprecated alias)" "$out" '^SELECTED=\[cbc cplex gurobi mindopt \]$'

# ---- --solvers lists ------------------------------------------------------
out=$(sel -- --solvers highs,CLP,osi)
check "--solvers list, aliases, de-dup" "$out" '^SELECTED=\[highs cbc \]$'
check "--solvers: others disabled" "$out" '^ARG -DCMAKE_DISABLE_FIND_PACKAGE_Gurobi=TRUE$'
check "--solvers: scip disabled" "$out" '^ARG -DGTOPT_DISABLE_SCIP=ON$'
check "--solvers: listed stays enabled" "$out" '^ARG -DCMAKE_DISABLE_FIND_PACKAGE_COIN=FALSE$'
check "--solvers: detected-but-unlisted CPLEX not passed" "$out" '^ARG -DCPLEX_ROOT_DIR' !

out=$(sel -- --solvers highs,cplex)
check "--solvers with detected commercial" "$out" '^SELECTED=\[highs cplex \]$'

out=$(sel HOME="$work/empty" GTOPT_INSTALL_ROOT="$work/empty" -- --solvers highs,cplex)
check "--solvers: missing commercial is an error" "$out" 'CPLEX requested but not found'
check "--solvers: error names the env var" "$out" 'CPLEX_ROOT_DIR='

out=$(sel HOME="$work/empty" GTOPT_INSTALL_ROOT="$work/empty" -- --solvers all)
check "all: open-source set, no commercial, no error" "$out" '^SELECTED=\[highs cbc scip \]$'
out=$(sel -- --solvers all)
check "all: + detected commercial" "$out" '^SELECTED=\[highs cbc scip cplex gurobi mindopt \]$'
out=$(sel -- --solvers all --without scip,mindopt)
check "all minus --without" "$out" '^SELECTED=\[highs cbc cplex gurobi \]$'

out=$(sel -- --solvers cuopt,highs)
check "--solvers cuopt without GPU: skipped" "$out" '^SELECTED=\[highs \]$'
check "--solvers cuopt without GPU: cuopt disabled" "$out" '^ARG -DGTOPT_DISABLE_CUOPT=ON$'

for bad in "--solvers foo" "--solvers all,highs" "--solvers highs --no-highs" \
  "--solvers cplex --without cplex" "--solvers highs --without scip" \
  "--solvers highs --no-cuopt" "--solvers ,"; do
  # shellcheck disable=SC2086
  out=$(sel -- $bad)
  check "conflict/invalid: $bad" "$out" '^error|error:'
  check "conflict/invalid stops: $bad" "$out" '^SELECTED=' !
done

# ---- GPU ------------------------------------------------------------------
fake_smi 12.4
out=$(sel -- )
check "GPU + CUDA 12 -> cu12 wheel" "$out" '^GPU=1 WHEEL=libcuopt-cu12$'
check "GPU: cuopt selected by default" "$out" '^SELECTED=\[highs cbc cplex gurobi mindopt cuopt \]$'
out=$(sel -- --no-cuopt)
check "--no-cuopt" "$out" '^SELECTED=\[highs cbc cplex gurobi mindopt \]$'
check "--no-cuopt disables plugin" "$out" '^ARG -DGTOPT_DISABLE_CUOPT=ON$'
fake_smi 13.2
out=$(sel -- --solvers cuopt)
check "GPU + CUDA 13 -> cu13 wheel" "$out" '^GPU=1 WHEEL=libcuopt-cu13$'
check "--solvers cuopt with GPU" "$out" '^SELECTED=\[cuopt \]$'
out=$(env HOME="$home" PATH="$bin:/usr/bin:/bin" GTOPT_INSTALL_ROOT="$root" \
  bash "$script" --dry-run --no-deps --prefix "$work/pfxgpu" --solvers cuopt 2>&1)
cuopt_pin=$(sed -n 's/^CUOPT_SPEC="==\([0-9.]*\)"$/\1/p' "$script")
check "cuOpt: exact pin" "$cuopt_pin" '^[0-9]+\.[0-9]+\.[0-9]+$'
check "cuOpt: the plan names the pinned wheel" "$out" \
  "will pip-install libcuopt-cu13==${cuopt_pin//./\\.} into"
check "cuOpt: the pin is the tested version of docs/solvers.md" \
  "$(grep '^| cuOpt |' "$(dirname "$script")/docs/solvers.md")" "^\| cuOpt \| ${cuopt_pin//./\\.}[;| ]"

# GPU visible only through /proc (no nvidia-smi).
fake_smi none
mk "$root/proc/driver/nvidia/gpus/0000:01:00.0/information"
out=$(sel -- )
check "GPU via /proc/driver/nvidia" "$out" '^GPU=1 WHEEL=libcuopt-cu12$'
rm -rf "$root/proc"

# Existing cuOpt (CUOPT_HOME) is used as is, no install.
mk "$work/cuopt/include/cuopt/mathematical_optimization/cuopt_c.h"
out=$(sel CUOPT_HOME="$work/cuopt" -- )
check "CUOPT_HOME used even without GPU" "$out" '^SELECTED=\[.*cuopt \]$'
check "CUOPT_HOME exported to the build" "$out" "^ARG CUOPT_HOME=$work/cuopt$"

# ---- prefix ownership -------------------------------------------------------
psudo() { GTOPT_INSTALL_NO_MAIN=1 bash -c 'source "$0"; echo "[$(prefix_sudo "$1" sudo)]"' "$script" "$1"; }
check "missing prefix under writable home: no sudo" "$(psudo "$home/.local/x/y")" '^\[\]$'
mkdir -p "$work/ro" && chmod 555 "$work/ro"
if ((EUID != 0)); then
  check "prefix under read-only dir: sudo" "$(psudo "$work/ro/pfx")" '^\[sudo\]$'
fi
chmod 755 "$work/ro"

# ---- install_arrow: exactly the tools/dep_audit.lock Arrow pin ------------
arrow_pin=$(awk '$1 == "pkg-config:arrow" {print $2}' "$here/tools/dep_audit.lock")
arrow() {  # arrow <installed libarrow-dev version or "">
  local abin="$work/arrowbin"
  mkdir -p "$abin"
  printf '#!/bin/sh\n[ -n "%s" ] && { printf %%s "%s"; exit 0; }; exit 1\n' \
    "$1" "$1" >"$abin/dpkg-query"
  printf '#!/bin/sh\nexit 0\n' >"$abin/dpkg"   # repo + parquet present
  chmod +x "$abin/dpkg-query" "$abin/dpkg"
  env -i HOME="$home" PATH="$abin:/usr/bin:/bin" GTOPT_INSTALL_NO_MAIN=1 \
    bash -c 'source "$0"; DRY=1; install_arrow sudo "$1"' "$script" "$here" 2>&1
}
out=$(arrow "")
check "install_arrow pins the lock version" "$out" \
  "apt-get install .*libarrow-dev=${arrow_pin}-\\* libparquet-dev=${arrow_pin}-\\*"
out=$(arrow "23.0.1-1")
check "install_arrow replaces another Arrow" "$out" "is not the pinned Arrow ${arrow_pin}"
check "install_arrow allows the downgrade" "$out" '--allow-downgrades'
out=$(arrow "${arrow_pin}-1")
check "install_arrow keeps the pinned Arrow" "$out" "Arrow/Parquet ${arrow_pin} already installed"
check "install_arrow: nothing to install" "$out" 'apt-get' !

# ---- whole script, --help and --dry-run -----------------------------------
out=$(bash "$script" --help)
check "--help shows --solvers" "$out" '--solvers'
out=$(bash "$script" < /dev/null --help; bash -s -- --help < "$script")
check "--help works when piped (curl | bash)" "$out" 'Options:'
out=$(env HOME="$home" PATH="$bin:/usr/bin:/bin" GTOPT_INSTALL_ROOT="$root" \
  bash "$script" --dry-run --no-deps --prefix "$work/pfx" --solvers highs,cbc 2>&1)
check "dry-run --solvers prunes stale plugins" "$out" 'rm -f .*/libgtopt_solver_cplex.so'
check "dry-run keeps selected plugins" "$out" 'rm -f .*libgtopt_solver_(osi|highs).so' !
check "dry-run changed nothing" "$(ls "$work")" 'pfx' !
out=$(env HOME="$home" PATH="$bin:/usr/bin:/bin" GTOPT_INSTALL_ROOT="$root" \
  bash "$script" --dry-run --no-deps --prefix "$work/pfx2" --solvers highs,cplex 2>&1)
check "dry-run links the cplex CLI into PREFIX/bin" "$out" \
  "ln -sfn $root/opt/ibm/ILOG/CPLEX_Studio2211/cplex/bin/x86-64_linux/cplex $work/pfx2/bin/cplex"
check "dry-run: no cuopt_cli link without cuopt" "$out" 'bin/cuopt_cli' !
out=$(bash "$script" --prefix 2>&1)
check "missing option value" "$out" 'needs a value'

# ---- --all: every repository, from source, in order ------------------------
allrun() {
  env HOME="$home" PATH="$bin:/usr/bin:/bin" GTOPT_INSTALL_ROOT="$root" \
    bash "$script" --dry-run --prefix "$work/pfxall" "$@" 2>&1
}
# order_of TEXT REGEX...: "ok" when the first match of each comes after the last
order_of() {
  local text=$1 last=0 n re
  shift
  for re in "$@"; do
    n=$(grep -nE -m1 -- "$re" <<<"$text" | cut -d: -f1)
    [[ -n $n ]] || { echo "missing: $re"; return; }
    ((n > last)) || { echo "out of order: $re"; return; }
    last=$n
  done
  echo ok
}
if [[ -r /etc/os-release ]] && grep -qE '^ID(_LIKE)?=.*(ubuntu|debian)' /etc/os-release; then
  out=$(allrun --all --solvers highs)
  check "--all builds the repositories in order" "$(order_of "$out" \
    'git clone .*gtopt-lu\.git' 'git clone .*HiGHS-dse\.git' \
    'git clone .*/gtopt\.git' 'cmake -S .*/src/standalone' \
    'git clone .*gtopt-dynamics\.git' 'cmake -S .*gtopt-dynamics.*/all' \
    'git clone .*gtopt-cases')" '^ok$'
  check "--all: HiGHS compiles the gtopt-lu checkout" "$out" '-DGTLU_SOURCE_DIR=[^ ]*/gtopt-lu'
  check "--all: gtopt compiles the gtopt-lu checkout" "$out" '-DGTOPT_LU_SOURCE_DIR=[^ ]*/gtopt-lu'
  check "--all: dynamics compiles against the gtopt checkout" "$out" '-DGTOPT_SOURCE_DIR=[^ ]*/gtopt/src '
  check "--all installs the Python tools" "$out" 'Installing the Python tools'
  check "--all does not install gtopt twice" "$out" 'cmake --install [^ ]*gtopt-dynamics[^ ]*/build-install$' !
fi
out=$(allrun --with-dynamics --dynamics-ref v1.2.3 --no-deps --solvers highs)
check "--with-dynamics builds from source" "$out" 'Building from source: |Configuring'
check "--dynamics-ref is used" "$out" 'gtopt-dynamics[^ ]* checkout -q v1.2.3'
check "--with-dynamics alone: no cases" "$out" 'gtopt-cases' !
out=$(allrun --all --no-deps --solvers highs)
check "--all --no-deps still builds HiGHS" "$out" 'git clone .*HiGHS-dse\.git'
out=$(allrun --with-cases --no-deps --solvers highs)
check "--with-cases: no dynamics" "$out" 'gtopt-dynamics' !
check "--with-cases downloads the cases" "$out" 'Downloading the cases'
out=$(allrun --no-deps --solvers highs --from-source)
check "a plain source build leaves the other repositories out" "$out" 'gtopt-dynamics|gtopt-cases|gtopt-lu' !
out=$(allrun --all --ai)
check "--all refuses --ai" "$out" 'do not combine with --ai'

# install_dynamics: gtopt.lock against the gtopt just built.
gd="$work/dyn"
dynrun() {  # dynrun LOCK_SHA|same
  rm -rf "$gd"; mkdir -p "$gd/gtopt" "$gd/dyn/library/models"
  (cd "$gd/gtopt" && git init -q && git -c user.name=t -c user.email=t@example.org \
    commit -q --allow-empty -m g)
  local sha=$1
  [[ $sha == same ]] && sha=$(git -C "$gd/gtopt" rev-parse HEAD)
  printf 'sha %s\nurl x\n' "$sha" >"$gd/dyn/gtopt.lock"
  GTOPT_INSTALL_NO_MAIN=1 bash -c '
    source "$0"
    gd=$1 prefix=$1/p solver_env=() solver_args=() CC=cc CXX=c++ DRY=0
    source_cache_dir() { echo "$gd/dyn"; }
    fetch_source() { :; }
    run() { echo "RUN $*"; }
    install_dynamics cmake "$gd/gtopt" 2' "$script" "$gd" 2>&1
}
out=$(dynrun same)
check "dynamics: the locked gtopt is shared" "$out" "-DGTOPT_SOURCE_DIR=$gd/gtopt"
check "dynamics: the programs find the libraries of PREFIX" "$out" \
  '-DCMAKE_INSTALL_RPATH=[$]ORIGIN;[$]ORIGIN/../lib'
check "dynamics: with the locked gtopt the plugin is installed" "$out" 'install -D .*libgtopt_oracle_stability.so$'
out=$(dynrun 0123456789012345678901234567890123456789)
check "dynamics: another gtopt keeps the locked source" "$out" '-DGTOPT_SOURCE_DIR' !
check "dynamics: another gtopt leaves the plugin out" "$out" 'install -D .*libgtopt_oracle' !
check "dynamics: another gtopt warns" "$out" 'tested with gtopt 0123456789'

# ---- prebuilt release (fast path) vs source build -------------------------
# Fake Ubuntu 24.04 x86_64; GTOPT_RELEASE_TAG avoids asking GitHub.
mk "$root/etc/os-release"
printf 'ID=ubuntu\nVERSION_ID="24.04"\n' >"$root/etc/os-release"
dry() {  # dry <installer options>  (fake Ubuntu 24.04 x86_64)
  env HOME="$home" PATH="$bin:/usr/bin:/bin" GTOPT_INSTALL_ROOT="$root" \
    GTOPT_INSTALL_ARCH=x86_64 GTOPT_RELEASE_TAG=v9.9.9 \
    bash "$script" --dry-run --no-deps --prefix "$work/pfx3" "$@" 2>&1
}
out=$(dry --solvers highs,cbc)
check "prebuilt: used on Ubuntu LTS with HiGHS/CBC" "$out" 'Installing the prebuilt gtopt 9.9.9'
check "prebuilt: downloads the release tarball" "$out" 'curl .*/v9.9.9/\{gtopt-9.9.9-linux-x86_64.tar.gz,SHA256SUMS\}'
check "prebuilt: no source build" "$out" 'Configuring|cmake' !
check "prebuilt: no tests" "$out" 'ctest|unit tests' !
out=$(dry --solvers highs,cbc --from-source)
check "--from-source without --ai is accepted" "$out" 'need --ai' !
check "--from-source builds from source" "$out" 'Building from source: --from-source'
check "--from-source: no tests by default" "$out" 'ctest' !
out=$(dry --solvers highs,cbc --with-tests)
check "--with-tests forces a source build" "$out" 'Building from source: --with-tests'
check "--with-tests builds the unit tests" "$out" "cmake -S .*/test -B .*/build-tests"
check "--with-tests runs ctest" "$out" 'ctest --test-dir .*/build-tests'
out=$(dry --solvers highs,cbc --ref v1.2.0)
check "--ref forces a source build" "$out" 'Building from source: --ref v1.2.0'
out=$(dry --solvers highs,cplex)
check "commercial solver forces a source build" "$out" 'Building from source: .*cplex is selected'
printf 'ID=debian\nVERSION_ID="13"\n' >"$root/etc/os-release"
out=$(dry --solvers highs,cbc)
check "no prebuilt for Debian" "$out" 'Building from source: no prebuilt release for this system'
out=$(env GTOPT_INSTALL_ARCH=aarch64 HOME="$home" PATH="$bin:/usr/bin:/bin" GTOPT_INSTALL_ROOT="$root" \
  bash "$script" --dry-run --no-deps --prefix "$work/pfx3" --solvers highs,cbc 2>&1)
check "no prebuilt for arm64" "$out" 'Building from source: no prebuilt release'
rm -f "$root/etc/os-release"

# ---- build jobs: every CPU, capped by memory; lld --------------------------
out=$(GTOPT_INSTALL_NO_MAIN=1 bash -c 'source "$0"; default_jobs' "$script")
check "default_jobs is a positive number" "$out" '^[1-9][0-9]*$'
check "default_jobs <= nproc" "$(( out <= $(nproc) ))" '^1$'
echo "9999.00 1 1 1/1 1" >"$work/loadavg"
out=$(GTOPT_LOADAVG_FILE="$work/loadavg" GTOPT_INSTALL_NO_MAIN=1 \
  bash -c 'source "$0"; default_jobs' "$script")
check "default_jobs on a busy machine is at most a quarter" \
  "$(( out >= 1 && out <= ($(nproc) + 3) / 4 ))" '^1$'
out=$(env HOME="$home" PATH="$bin:/usr/bin:/bin" GTOPT_INSTALL_ROOT="$root" \
  bash "$script" --dry-run --prefix "$work/pfx4" --solvers highs,cbc 2>&1)
check "install_deps installs lld" "$out" 'apt-get install .* lld( |$)'

# ---- Python launchers: closed by default (python -I), #798 -----------------
# A real venv (no pip: fast) with one console script that reports how its
# interpreter was started.
lvenv="$work/lvenv" lbin="$work/lbin" evil="$work/evil"
if python3 -m venv --without-pip "$lvenv" 2>/dev/null; then
  mkdir -p "$evil"
  printf 'raise SystemExit("evil module imported")\n' >"$evil/evilmod.py"
  {
    printf '#!%s/bin/python3\nimport sys\n' "$lvenv"
    printf 'print("isolated=%%d" %% sys.flags.isolated)\n'
    printf 'print("evil_on_path=%%d" %% any(p == "%s" for p in sys.path))\n' "$evil"
  } >"$lvenv/bin/probe"
  chmod +x "$lvenv/bin/probe"
  links() {  # links [OPEN_LAUNCHERS]
    env -i HOME="$home" PATH="/usr/bin:/bin" GTOPT_INSTALL_NO_MAIN=1 \
      OPEN="${1:-0}" bash -c '
        source "$0"; DRY=0 OPEN_LAUNCHERS=$OPEN
        link_venv_tools "$1" "$2"' "$script" "$lvenv" "$lbin" 2>&1
  }
  # An old symlink launcher is replaced, never written through.
  mkdir -p "$lbin"
  ln -sf "$lvenv/bin/probe" "$lbin/probe"
  out=$(links)
  check "launchers: isolated by default" "$out" 'Wrote 1 isolated Python launchers'
  check "launchers: old symlink replaced by a file" \
    "$([[ -L $lbin/probe ]] && echo link || echo file)" '^file$'
  check "launchers: venv script untouched" "$(head -1 "$lvenv/bin/probe")" "^#!$lvenv/bin/python3$"
  check "launchers: python -I in the launcher" "$(cat "$lbin/probe")" "exec \"$lvenv/bin/python3\" -I \"$lvenv/bin/probe\""
  check "launchers: tagged" "$(cat "$lbin/probe")" '^# gtopt launcher \(install.sh\)$'
  check "launchers: venv records its install bindir" "$(cat "$lvenv/gtopt-bindir")" "^$lbin$"
  out=$(env PYTHONPATH="$evil" "$lbin/probe" 2>&1)
  check "launchers: run isolated" "$out" '^isolated=1$'
  check "launchers: PYTHONPATH ignored" "$out" '^evil_on_path=0$'
  check "launchers: no warning when closed" "$out" 'WARNING' !
  out=$(env PYTHONPATH="$evil" GTOPT_ALLOW_EXTERNAL_PYTHON=1 "$lbin/probe" 2>&1)
  check "GTOPT_ALLOW_EXTERNAL_PYTHON=1: opened" "$out" '^isolated=0$'
  check "GTOPT_ALLOW_EXTERNAL_PYTHON=1: PYTHONPATH honoured" "$out" '^evil_on_path=1$'
  check "GTOPT_ALLOW_EXTERNAL_PYTHON=1: warns" "$out" 'probe: WARNING: GTOPT_ALLOW_EXTERNAL_PYTHON'
  out=$(env PYTHONPATH="$evil" GTOPT_ALLOW_EXTERNAL_PYTHON=0 "$lbin/probe" 2>&1)
  check "GTOPT_ALLOW_EXTERNAL_PYTHON=0: stays closed" "$out" '^isolated=1$'
  out=$(links 1)
  check "--open-launchers: says so" "$out" 'OPEN Python launchers'
  check "--open-launchers: no -I" "$(cat "$lbin/probe")" ' -I ' !
  out=$(env PYTHONPATH="$evil" "$lbin/probe" 2>&1)
  check "--open-launchers: open" "$out" '^evil_on_path=1$'
  check "--open-launchers: warns on every run" "$out" 'probe: WARNING: open launcher'
  out=$(env HOME="$home" PATH="$bin:/usr/bin:/bin" GTOPT_INSTALL_ROOT="$root" \
    bash "$script" --help 2>&1)
  check "--help documents --open-launchers" "$out" '--open-launchers'
else
  echo "SKIP: python3 -m venv unavailable (launcher tests)"
fi

# ---- install.sh --check: stray gtopt distributions, open launchers (#798) --
chome="$work/chome" croot="$work/croot"
mkdir -p "$chome" "$croot"
runcheck() {  # runcheck [installer options]
  env -i HOME="$chome" PATH="/usr/bin:/bin" GTOPT_INSTALL_ROOT="$croot" \
    bash "$script" --check "$@" 2>&1
}
out=$(runcheck); rc=$?
check "--check: clean host" "$out" 'none'
check "--check: clean host exit 0" "$rc" '^0$'
usite="$chome/.local/lib/python3.99/site-packages"
mkdir -p "$usite/gtopt_scripts-1.1.0.dist-info"
printf 'Metadata-Version: 2.1\nName: gtopt-scripts\nVersion: 1.1.0\n' \
  >"$usite/gtopt_scripts-1.1.0.dist-info/METADATA"
out=$(runcheck); rc=$?
check "--check: stale user dist reported" "$out" "stray: gtopt-scripts 1.1.0 in $usite"
check "--check: stray -> exit 1" "$rc" '^1$'
check "--check: removal hint" "$out" 'pip uninstall'
rm -rf "$usite/gtopt_scripts-1.1.0.dist-info"
# A loose package (no metadata) in the system site.
ssite="$croot/usr/local/lib/python3.99/dist-packages"
mkdir -p "$ssite/gtopt_shared"
out=$(runcheck)
check "--check: loose system package reported" "$out" "stray: gtopt_shared \(package without metadata\) in $ssite"
rm -rf "$ssite/gtopt_shared"
# Editable installs: of the own checkout (--src) fine, of another one stray.
mkdir -p "$usite/gtopt_scripts-2.0.dist-info"
printf 'Name: gtopt-scripts\nVersion: 2.0\n' >"$usite/gtopt_scripts-2.0.dist-info/METADATA"
printf '{"url": "file://%s/scripts", "dir_info": {"editable": true}}\n' "$work/mycheckout" \
  >"$usite/gtopt_scripts-2.0.dist-info/direct_url.json"
out=$(runcheck --src "$work/mycheckout"); rc=$?
check "--check --src: own editable install is fine" "$rc" '^0$'
out=$(runcheck --src "$work/othercheckout")
check "--check: editable install of another checkout is stray" "$out" \
  "stray: gtopt-scripts 2.0 \(editable: $work/mycheckout/scripts\)"
out=$(runcheck)
check "--check: editable without --src is stray" "$out" 'stray: gtopt-scripts 2.0'
rm -rf "$usite/gtopt_scripts-2.0.dist-info"
# Open launchers: an old symlink into the gtopt venv, an --open-launchers file.
mkdir -p "$chome/.local/bin" "$chome/.local/share/gtopt/venv/bin"
: >"$chome/.local/share/gtopt/venv/bin/plp2gtopt"
ln -s "$chome/.local/share/gtopt/venv/bin/plp2gtopt" "$chome/.local/bin/plp2gtopt"
printf '#!/bin/sh\n# gtopt launcher (install.sh)\nexec "/v/bin/python3" "/v/bin/x" "$@"\n' \
  >"$chome/.local/bin/x"
printf '#!/bin/sh\n# gtopt launcher (install.sh)\nexec "/v/bin/python3" -I "/v/bin/y" "$@"\n' \
  >"$chome/.local/bin/y"
out=$(runcheck); rc=$?
check "--check: old symlink launcher reported" "$out" "open launcher: $chome/.local/bin/plp2gtopt \(symlink"
check "--check: open launcher file reported" "$out" "open launcher: $chome/.local/bin/x \(--open-launchers\)"
check "--check: isolated launcher not reported" "$out" "open launcher: $chome/.local/bin/y" !
check "--check: open launchers -> exit 1" "$rc" '^1$'
check "--help documents --check" "$(bash "$script" --help 2>&1)" '--check'

# ---- HiGHS precedence: a stray HiGHS in the prefix never wins (#804) ------
mkhighs() {  # mkhighs ROOT MAJOR MINOR PATCH [HIPO [GITHASH]]
  mkdir -p "$1/include/highs" "$1/lib/cmake/highs"
  printf '#define HIGHS_VERSION_MAJOR %s\n#define HIGHS_VERSION_MINOR %s\n#define HIGHS_VERSION_PATCH %s\n' \
    "$2" "$3" "$4" >"$1/include/highs/HConfig.h"
  if [[ -n ${6:-} ]]; then
    printf '#define HIGHS_GITHASH "%s"\n' "$6" >>"$1/include/highs/HConfig.h"
  fi
  if [[ -n ${5:-} ]]; then
    printf '#define HIPO\n' >>"$1/include/highs/HConfig.h"
  else
    printf '/* #undef HIPO */\n' >>"$1/include/highs/HConfig.h"
  fi
  # Every HiGHS >= 1.16 ships libhighs_extras.so (a stub without HiPO).
  : >"$1/lib/libhighs_extras.so"
  : >"$1/lib/libhighs.so.$2.$3.$4"
  ln -sfn "libhighs.so.$2.$3.$4" "$1/lib/libhighs.so.$2"
}
hpfx="$work/hpfx" hgood="$work/highs-1.16.1"
mkhighs "$hpfx" 1 13 1
# The pinned gtopt fork (dse.9: githash 524937470).
mkhighs "$hgood" 1 16 1 hipo 524937470
hdry() {  # hdry [VAR=value ...] -- <installer options>  (source build, no deps)
  local -a envs=()
  while [[ $1 != -- ]]; do envs+=("$1"); shift; done
  shift
  env -i HOME="$home" PATH="$bin:/usr/bin:/bin" GTOPT_INSTALL_ROOT="$root" \
    "${envs[@]}" bash "$script" --dry-run --no-deps --from-source \
    --prefix "$hpfx" "$@" 2>&1
}
cfg() { grep -E -- "cmake -S .*/$1 " <<<"$2"; }
out=$(hdry HIGHS_ROOT_DIR="$hgood" -- --solvers highs,cbc --with-tests)
for t in standalone test; do
  line=$(cfg "$t" "$out")
  check "HIGHS_ROOT_DIR: $t configure gets -DHIGHS_ROOT_DIR" "$line" "-DHIGHS_ROOT_DIR=$hgood( |$)"
  check "HIGHS_ROOT_DIR: $t configure gets -DHiGHS_ROOT" "$line" "-DHiGHS_ROOT=$hgood( |$)"
  check "HIGHS_ROOT_DIR: $t configure gets -Dhighs_DIR" "$line" "-Dhighs_DIR=$hgood/lib/cmake/highs( |$)"
  check "HIGHS_ROOT_DIR: $t configure drops cached HiGHS paths" "$line" '-UHIGHS_INCLUDE_DIR -UHIGHS_LIBRARY'
  check "HIGHS_ROOT_DIR: $t wanted HiGHS ahead of the prefix" "$line" \
    "-DCMAKE_PREFIX_PATH=$hgood;$hpfx( |$)"
done
check "stray HiGHS: warning names both paths and versions" "$out" \
  "another HiGHS is in the install prefix: HiGHS 1\.13\.1 at $hpfx/include/highs/HConfig\.h .*building against HiGHS 1\.16\.1 at $hgood"
check "stray HiGHS: warning names the stray cmake config" "$out" "also .*$hpfx/lib/cmake/highs"
check "stray HiGHS: run-time note on the stray libhighs" "$out" "before the RUNPATH fix .*may load that libhighs"
check "stray HiGHS: nothing deleted" "$out" "rm .*(include/highs|cmake/highs|libhighs)" !
check "stray HiGHS: prefix left intact" "$(ls "$hpfx/include/highs" "$hpfx/lib/cmake")" 'HConfig.h'
out=$(hdry HiGHS_ROOT="$hgood" -- --solvers highs,cbc)
check "HiGHS_ROOT env is honoured too" "$(cfg standalone "$out")" "-DHiGHS_ROOT=$hgood .*-DCMAKE_PREFIX_PATH=$hgood;$hpfx|-DCMAKE_PREFIX_PATH=$hgood;$hpfx .*-DHiGHS_ROOT=$hgood"
out=$(hdry HIGHS_ROOT_DIR="$hgood" HiGHS_ROOT="$hpfx" -- --solvers highs,cbc)
check "HIGHS_ROOT_DIR beats HiGHS_ROOT" "$(cfg standalone "$out")" "-DHiGHS_ROOT=$hgood "
out=$(hdry -- --solvers highs,cbc)
line=$(cfg standalone "$out")
check "no HiGHS root: prefix-only CMAKE_PREFIX_PATH" "$line" "-DCMAKE_PREFIX_PATH=$hpfx( |$)"
check "no HiGHS root: no HiGHS_ROOT" "$line" 'HiGHS_ROOT|HIGHS_ROOT_DIR' !
check "no HiGHS root: no stray warning" "$out" 'another HiGHS' !
out=$(hdry HIGHS_ROOT_DIR="$hgood" -- --solvers cbc)
check "HiGHS not selected: no HiGHS root args" "$(cfg standalone "$out")" 'HiGHS_ROOT|-DCMAKE_PREFIX_PATH=[^ ]*;' !
mkhighs "$work/hsame" 1 13 1
out=$(hdry HIGHS_ROOT_DIR="$work/hsame" -- --solvers highs,cbc)
check "same HiGHS version in the prefix: no warning" "$out" 'another HiGHS' !

# install_highs: an explicit root wins, else what it installed or found.
hbin="$work/hbin"
mkdir -p "$hbin"
printf '#!/bin/sh\necho "  Candidate: (none)"\n' >"$hbin/apt-cache"
chmod +x "$hbin/apt-cache"
ih() {  # ih DRY PREFIX [VAR=value ...]
  local d=$1 p=$2
  shift 2
  env -i HOME="$home" PATH="$hbin:$bin:/usr/bin:/bin" GTOPT_INSTALL_NO_MAIN=1 "$@" \
    bash -c 'source "$0"; DRY=$1 PSUDO=""
      install_highs "" cmake "$2" 1; echo "WANT=$HIGHS_ROOT_WANT"' \
    "$script" "$d" "$p" 2>&1
}
out=$(ih 1 "$hpfx" HIGHS_ROOT_DIR="$hgood")
check "install_highs: explicit root used" "$out" "Using HiGHS 1\.16\.1 from $hgood"
check "install_highs: explicit root is the wanted one" "$out" "^WANT=$hgood$"
check "install_highs: explicit root, no source build" "$out" 'git clone' !
check "install_highs: explicit fork root, no warning" "$out" 'not the gtopt HiGHS fork' !
hup="$work/highs-upstream"
mkhighs "$hup" 1 16 1 hipo ae2dc9e
out=$(ih 1 "$hpfx" HIGHS_ROOT_DIR="$hup")
check "install_highs: explicit upstream root used as asked" "$out" "^WANT=$hup$"
check "install_highs: explicit upstream root warns" "$out" \
  'not the gtopt HiGHS fork gtopt-1\.16\.1-dse\.9 \(githash ae2dc9e\)'
out=$(ih 0 "$hpfx" HIGHS_ROOT_DIR="$work/no-highs-here")
check "install_highs: explicit root without HiGHS fails" "$out" 'holds no HiGHS'
out=$(ih 1 "$hgood")
check "install_highs: pinned HiGHS in the prefix kept" "$out" 'already installed in'
check "install_highs: prefix HiGHS is the wanted one" "$out" "^WANT=$hgood$"
out=$(ih 1 "$hpfx")
check "install_highs: stale prefix HiGHS rebuilt" "$out" \
  'Building HiGHS gtopt-1\.16\.1-dse\.9 \(gtopt fork dse\.9 of HiGHS 1\.16\.1\) with HiPO from source'
check "install_highs: clones the fork tag, not upstream" "$out" \
  'git clone .*--branch gtopt-1\.16\.1-dse\.9 https://github\.com/gtopt-community/HiGHS-dse\.git'
check "install_highs: never clones upstream HiGHS" "$out" 'ERGO-Code' !
check "install_highs: rebuilt into the prefix is the wanted one" "$out" "^WANT=$hpfx$"
# A fork build that kept the annotated tag reports it as its githash.
htag="$work/highs-fork-tag"
mkhighs "$htag" 1 16 1 hipo gtopt-1.16.1-dse.9
out=$(ih 1 "$htag")
check "install_highs: fork prefix with the tag as githash kept" "$out" 'already installed in'
# A too-short or non-hex githash is never taken for the pinned commit.
hshort="$work/highs-short"
mkhighs "$hshort" 1 16 1 hipo e74a
out=$(ih 1 "$hshort")
check "install_highs: 4-char githash is not the fork" "$out" 'Building HiGHS gtopt-1\.16\.1-dse\.9'
# Upstream 1.16.1 with HiPO in the prefix: not the fork, rebuilt.
out=$(ih 1 "$hup")
check "install_highs: upstream HiGHS in the prefix rebuilt as the fork" "$out" \
  'Building HiGHS gtopt-1\.16\.1-dse\.9'
check "install_highs: upstream prefix -> prefix wanted" "$out" "^WANT=$hup$"
# HiPO is required (1.4.0): a pinned HiGHS without it is never accepted.
hnohipo="$work/highs-nohipo"
mkhighs "$hnohipo" 1 16 1
out=$(ih 1 "$hnohipo")
check "install_highs: pinned prefix HiGHS without HiPO rebuilt" "$out" \
  'Building HiGHS gtopt-1\.16\.1-dse\.9 .*with HiPO from source'
out=$(ih 0 "$hpfx" HIGHS_ROOT_DIR="$hnohipo")
check "install_highs: explicit root without HiPO fails" "$out" 'without HiPO'
check "install_highs: explicit root without HiPO, no build" "$out" 'git clone' !
# A distro libhighs-dev is never used: no distribution ships the fork.
hapt="$work/hbin-apt" hsys="$work/hsysroot"
mkdir -p "$hapt"
printf '#!/bin/sh\necho "  Installed: 1.16.1+ds-1"\necho "  Candidate: 1.16.1+ds-1"\n' >"$hapt/apt-cache"
chmod +x "$hapt/apt-cache"
iha() {  # iha PREFIX [VAR=value ...]  (dry run, distro HiGHS in $hsys/usr)
  local p=$1
  shift
  env -i HOME="$home" PATH="$hapt:$hbin:$bin:/usr/bin:/bin" GTOPT_INSTALL_NO_MAIN=1 \
    GTOPT_INSTALL_ROOT="$hsys" "$@" \
    bash -c 'source "$0"; DRY=1 PSUDO=""
      install_highs "" cmake "$1" 1; echo "WANT=$HIGHS_ROOT_WANT"' \
    "$script" "$p" 2>&1
}
rm -rf "$hsys" && mkhighs "$hsys/usr" 1 16 1
out=$(iha "$hpfx")
check "install_highs: distro without HiPO -> source build" "$out" 'git clone'
check "install_highs: distro without HiPO -> prefix wanted" "$out" "^WANT=$hpfx$"
rm -rf "$hsys" && mkhighs "$hsys/usr" 1 16 1 hipo ae2dc9e
out=$(iha "$hpfx")
check "install_highs: distro upstream HiGHS with HiPO not used" "$out" 'apt, with HiPO' !
check "install_highs: distro with HiPO -> fork source build" "$out" \
  'git clone .*gtopt-community/HiGHS-dse'
check "install_highs: distro with HiPO -> prefix wanted" "$out" "^WANT=$hpfx$"

# Post-install report: the libhighs the installed plugin resolves to.
lbin="$work/lddbin"
mkdir -p "$lbin" "$hpfx/lib/gtopt/plugins"
: >"$hpfx/lib/gtopt/plugins/libgtopt_solver_highs.so"
fake_ldd() {  # fake_ldd LIBHIGHS_PATH | none
  if [[ $1 == none ]]; then
    printf '#!/bin/sh\necho "\tlibhighs.so.1 => not found"\n' >"$lbin/ldd"
  else
    printf '#!/bin/sh\necho "\tlibhighs.so.1 => %s (0x00007f0000000000)"\n' "$1" >"$lbin/ldd"
  fi
  chmod +x "$lbin/ldd"
}
rep() {  # rep [WANT]
  env -i HOME="$home" PATH="$lbin:/usr/bin:/bin" GTOPT_INSTALL_NO_MAIN=1 \
    bash -c 'source "$0"; HIGHS_ROOT_WANT=${2:-}; highs_link_report "$1"' \
    "$script" "$hpfx" "${1:-}" 2>&1
}
fake_ldd "$hgood/lib/libhighs.so.1"
out=$(rep "$hgood")
check "report: path + version the plugin links" "$out" \
  "HiGHS plugin linked against: $hgood/lib/libhighs\.so\.1\.16\.1 \(HiGHS 1\.16\.1\)"
check "report: wanted HiGHS, no warning" "$out" 'warning' !
fake_ldd "$hpfx/lib/libhighs.so.1"
out=$(rep "$hgood")
check "report: stray libhighs loaded -> warning" "$out" \
  "loads HiGHS 1\.13\.1 .*not HiGHS 1\.16\.1 from $hgood"
fake_ldd none
out=$(rep)
check "report: libhighs not found" "$out" 'libhighs not found'

# ---- self-contained layout: GTOPT_HOME, defaults, precedence ----------------
# A fresh fake root (Ubuntu 24.04, no commercial solvers): the prebuilt
# fast path, so a dry run is quick.
lroot="$work/lroot" lh="$work/lhome"
mkdir -p "$lroot/etc" "$lh"
printf 'ID=ubuntu\nVERSION_ID="24.04"\n' >"$lroot/etc/os-release"
lay() {  # lay [VAR=value ...] -- <installer options>  (dry run)
  local -a envs=()
  while [[ $1 != -- ]]; do envs+=("$1"); shift; done
  shift
  env -i HOME="$lh" PATH="$bin:/usr/bin:/bin" GTOPT_INSTALL_ROOT="$lroot" \
    GTOPT_INSTALL_ARCH=x86_64 GTOPT_RELEASE_TAG=v9.9.9 SHELL=/bin/bash \
    "${envs[@]}" bash "$script" --dry-run --no-deps --solvers highs,cbc "$@" 2>&1
}
out=$(lay --)
check "layout: user default prefix ~/opt/gtopt" "$out" "prefix=$lh/opt/gtopt$"
check "layout: prebuilt release under the prefix" "$out" "into $lh/opt/gtopt/opt/gtopt-9\.9\.9-linux-x86_64"
check "layout: dry run prints the rc block" "$out" "Would write this block into $lh/\.bashrc"
check "layout: dry run lists the env scripts" "$out" "\+ write $lh/opt/gtopt/env$"
check "layout: dry run lists gtopt-env and the modulefile" "$out" "\+ write $lh/opt/gtopt/share/modulefiles/gtopt$"
check "layout: dry run marks the prefix" "$out" "\+ write $lh/opt/gtopt/\.gtopt-install$"
check "layout: dry run wrote nothing in HOME" "$(ls -A "$lh")" '.'  !
out=$(lay GTOPT_INSTALL_EUID=0 --)
check "layout: root default prefix /opt/gtopt" "$out" 'prefix=/opt/gtopt$'
check "layout: root never edits an rc file" "$out" 'System install: no rc file was changed'
check "layout: root prints the line for users" "$out" "if \[ -f '/opt/gtopt/env' \]; then \. '/opt/gtopt/env'; fi"
check "layout: root without --profile-d: no profile.d" "$out" 'Writing .*/etc/profile\.d' !
out=$(lay -- --system)
check "layout: --system -> /opt/gtopt" "$out" 'prefix=/opt/gtopt$'
check "layout: --system: no rc block" "$out" 'Would write this block' !
out=$(lay GTOPT_HOME="$work/gh" --)
check "layout: \$GTOPT_HOME is the default prefix" "$out" "prefix=$work/gh$"
out=$(lay GTOPT_HOME="$work/gh" -- --prefix "$work/px")
check "layout: --prefix wins over \$GTOPT_HOME" "$out" "prefix=$work/px$"
check "layout: side --prefix: no rc block" "$out" 'Would write this block' !
check "layout: side --prefix: says why" "$out" "Side install into $work/px: shell rc files not changed"
check "layout: side --prefix: env scripts still written" "$out" "\+ write $work/px/env$"
out=$(lay -- --prefix "$work/px" --shell-setup rc)
check "layout: side --prefix --shell-setup rc: rc block" "$out" "Would write this block into $lh/\.bashrc"
out=$(lay -- --prefix "$lh/opt/gtopt/")
check "layout: --prefix = the default: rc block" "$out" "Would write this block into $lh/\.bashrc"
out=$(lay -- --prefix "$work/px" --no-shell-setup)
check "--no-shell-setup = --shell-setup scripts" "$out" 'Shell not changed \(--shell-setup scripts\)'
out=$(lay GTOPT_HOME="$work/gh" -- --system)
check "layout: --system wins over \$GTOPT_HOME" "$out" 'prefix=/opt/gtopt$'
out=$(cd "$work" && lay -- --prefix rel/gt)
check "layout: relative --prefix made absolute" "$out" "prefix=$work/rel/gt$"
out=$(lay -- --legacy-layout)
check "--legacy-layout: prefix /usr/local" "$out" 'prefix=/usr/local$'
check "--legacy-layout: no shell setup" "$out" 'Would write this block|\+ write .*/env' !
out=$(lay -- --legacy-layout --system)
check "--legacy-layout --system rejected" "$out" 'exclude each other'
out=$(lay -- --shell-setup bogus)
check "--shell-setup: bad value rejected" "$out" "--shell-setup takes rc, scripts or none"
out=$(lay -- --no-modify-path)
check "--no-modify-path = --shell-setup scripts" "$out" 'Shell not changed \(--shell-setup scripts\)'
check "--no-modify-path: env scripts still written" "$out" "\+ write $lh/opt/gtopt/env$"
check "--no-modify-path: no rc block" "$out" 'Would write this block' !
out=$(lay -- --shell-setup=none)
check "--shell-setup none: no env scripts" "$out" '\+ write .*/env' !
check "--help documents the layout options" "$(bash "$script" --help)" \
  '--shell-setup M.*|--legacy-layout|--uninstall|GTOPT_HOME'

# Every dependency install.sh builds goes under GTOPT_HOME (source build,
# dry run, deps on; no HiGHS package -> built from source into the prefix).
out=$(env -i HOME="$lh" PATH="$hbin:$bin:/usr/bin:/bin" GTOPT_INSTALL_ROOT="$lroot" \
  SHELL=/bin/bash bash "$script" --dry-run --from-source --solvers highs,cbc 2>&1)
check "deps: HiGHS built into GTOPT_HOME" "$out" \
  "cmake -S /tmp/[^ ]+/HiGHS .*-DCMAKE_INSTALL_PREFIX=$lh/opt/gtopt$|cmake -S [^ ]*HiGHS .*-DCMAKE_INSTALL_PREFIX=$lh/opt/gtopt"
check "deps: gtopt installed into GTOPT_HOME" "$out" "-DCMAKE_INSTALL_PREFIX=$lh/opt/gtopt( |$)"
check "deps: no install prefix outside GTOPT_HOME" \
  "$(grep -o -- '-DCMAKE_INSTALL_PREFIX=[^ ]*' <<<"$out" | sort -u)" "^-DCMAKE_INSTALL_PREFIX=$lh/opt/gtopt$"
check "deps: nothing into ~/.local or /usr/local" "$out" "$lh/\.local|INSTALL_PREFIX=/usr/local" !

# ---- end to end: a real (non-dry) prebuilt install in a sandboxed HOME ------
# A fake release (gtopt is a shell script), a fake curl serving it and a
# sudo that fails: nothing may need root, nothing may land outside PREFIX
# except the one rc block.
sb="$work/sbhome" rel="$work/release" ebin="$work/e2ebin"
mkdir -p "$sb" "$rel/gtopt-9.9.9-linux-x86_64/bin" "$ebin"
cat >"$rel/gtopt-9.9.9-linux-x86_64/bin/gtopt" <<'EOF'
#!/bin/sh
case $1 in
  --version) echo "gtopt 9.9.9 (fake)" ;;
  --solvers) printf 'Available LP solvers:\n  highs\n' ;;
esac
EOF
chmod +x "$rel/gtopt-9.9.9-linux-x86_64/bin/gtopt"
tar -C "$rel" -czf "$rel/gtopt-9.9.9-linux-x86_64.tar.gz" gtopt-9.9.9-linux-x86_64
(cd "$rel" && sha256sum gtopt-9.9.9-linux-x86_64.tar.gz >SHA256SUMS)
cat >"$ebin/curl" <<EOF
#!/bin/sh
out=""
while [ \$# -gt 0 ]; do
  case \$1 in -o) out=\$2; shift 2 ;; -*) shift ;; *) url=\$1; shift ;; esac
done
cp "$rel/\${url##*/}" "\$out" 2>/dev/null || exit 22
EOF
# A fake minisign: the "signature" is the key, the SHA-256 of the signed
# file and the trusted comment, one per line.
cat >"$ebin/minisign" <<'EOF'
#!/bin/sh
while [ $# -gt 0 ]; do
  case $1 in
    -P) key=$2; shift 2 ;; -m) msg=$2; shift 2 ;; -x) sig=$2; shift 2 ;;
    *) shift ;;
  esac
done
[ "$(sed -n 1p "$sig")" = "$key" ] || exit 1
[ "$(sed -n 2p "$sig")" = "$(sha256sum <"$msg" | cut -d' ' -f1)" ] || exit 1
sed -n 3p "$sig"
EOF
chmod +x "$ebin/minisign"
relkey=$(tail -1 "$here/.github/release-signing/minisign.pub") || relkey=""
if [[ -z $relkey ]]; then
  echo "FAIL: no release key in $here/.github/release-signing"
  exit 1
fi
fake_sign() {  # fake_sign <key> <tag>
  printf '%s\n%s\ngtopt %s commit:abc run:1 file:SHA256SUMS\n' "$1" \
    "$(sha256sum <"$rel/SHA256SUMS" | cut -d' ' -f1)" "$2" >"$rel/SHA256SUMS.minisig"
}
fake_sign "$relkey" v9.9.9
printf '#!/bin/sh\necho "sudo $*" >>"%s"\nexit 1\n' "$work/sudo.calls" >"$ebin/sudo"
chmod +x "$ebin/curl" "$ebin/sudo"
# These installs are real, so a fallback to a source build must fail here
# instead of compiling gtopt on every core.
for t in git cmake ninja make gcc g++ clang clang++; do
  printf '#!/bin/sh\necho "test: $0 must not run here" >&2\nexit 97\n' >"$ebin/$t"
  chmod +x "$ebin/$t"
done
e2e() {  # e2e [VAR=value ...] -- <installer options>
  local -a envs=()
  while [[ $1 != -- ]]; do envs+=("$1"); shift; done
  shift
  env -i HOME="$sb" PATH="$ebin:$bin:/usr/bin:/bin" GTOPT_INSTALL_ROOT="$lroot" \
    GTOPT_INSTALL_ARCH=x86_64 GTOPT_RELEASE_TAG=v9.9.9 SHELL=/bin/bash \
    "${envs[@]}" bash "$script" --no-deps --solvers highs,cbc "$@" 2>&1
}
printf "alias ll='ls -l'\n" >"$sb/.bashrc"
stamp="$work/stamp"
: >"$stamp"
gh="$sb/opt/gtopt"
out=$(e2e --); rc=$?
check "e2e: exit 0" "$rc" '^0$'
check "e2e: installed" "$out" 'Installed: gtopt 9\.9\.9 \(fake\)'
check "e2e: signature verified with the published key" "$out" 'Release signature verified'
check "e2e: gtopt link inside GTOPT_HOME" "$(readlink "$gh/bin/gtopt")" \
  "^$gh/opt/gtopt-9\.9\.9-linux-x86_64/bin/gtopt$"
for f in env env.csh env.fish bin/gtopt-env share/modulefiles/gtopt .gtopt-install; do
  ok "e2e: $f written" test -f "$gh/$f"
done
check "e2e: only the rc file outside GTOPT_HOME" \
  "$(cd "$sb" && find . -mindepth 1 -not -path './opt' -not -path './opt/gtopt' -not -path './opt/gtopt/*' | sort)" '^\./\.bashrc$'
ok "e2e: no ~/.local" test ! -e "$sb/.local"
check "e2e: sudo never called" "$(cat "$work/sudo.calls" 2>/dev/null)" '.' !
check "e2e: /usr/local untouched" "$(find /usr/local -newer "$stamp" -print -quit 2>/dev/null)" '.' !
check "e2e: rc block added" "$out" "Shell setup \(updated\): $sb/\.bashrc sources $gh/env"
check "e2e: says how to load it now" "$out" "Open a new terminal, or run now: +if \[ -f '$gh/env' \]"
check "e2e: user rc content kept" "$(head -1 "$sb/.bashrc")" "^alias ll='ls -l'$"
check "e2e: one block" "$(grep -c '^# >>> gtopt >>>$' "$sb/.bashrc")" '^1$'
check "e2e: rc puts gtopt on PATH" \
  "$(env -i HOME="$sb" PATH=/usr/bin:/bin bash -c '. "$HOME/.bashrc"; command -v gtopt; echo "H=$GTOPT_HOME"')" \
  "^$gh/bin/gtopt$"
check "e2e: rc exports GTOPT_HOME" \
  "$(env -i HOME="$sb" PATH=/usr/bin:/bin bash -c '. "$HOME/.bashrc"; echo "H=$GTOPT_HOME"')" "^H=$gh$"
check "e2e: no LD_LIBRARY_PATH in the env scripts" "$(cat "$gh"/env "$gh"/env.csh "$gh"/env.fish)" 'LD_LIBRARY_PATH' !
cp "$sb/.bashrc" "$work/bashrc.1"
out=$(e2e --)
check "e2e rerun: rc unchanged" "$out" "already sources $gh/env"
ok "e2e rerun: rc byte-identical" cmp -s "$sb/.bashrc" "$work/bashrc.1"
# A side install into another prefix leaves the rc file alone...
out=$(e2e -- --prefix "$sb/opt/gtopt-side")
ok "e2e side prefix: rc untouched" cmp -s "$sb/.bashrc" "$work/bashrc.1"
ok "e2e side prefix: env script written" test -f "$sb/opt/gtopt-side/env"
check "e2e side prefix: prints the line" "$out" "Side install into $sb/opt/gtopt-side"
# ... unless asked: the block is replaced, never duplicated.
out=$(e2e -- --prefix "$sb/opt/gtopt2" --shell-setup rc)
check "e2e other prefix: block updated" "$out" "Shell setup \(updated\)"
check "e2e other prefix: one block" "$(grep -c '^# >>> gtopt >>>$' "$sb/.bashrc")" '^1$'
check "e2e other prefix: block points to it" "$(cat "$sb/.bashrc")" "$sb/opt/gtopt2/env'"
check "e2e other prefix: old prefix gone from rc" "$(cat "$sb/.bashrc")" "$gh/env'" !
check "e2e other prefix: user line kept" "$(cat "$sb/.bashrc")" "^alias ll='ls -l'$"
cp "$sb/.bashrc" "$work/bashrc.2"
out=$(e2e -- --prefix "$sb/opt/gtopt3" --no-modify-path)
ok "e2e --no-modify-path: rc untouched" cmp -s "$sb/.bashrc" "$work/bashrc.2"
ok "e2e --no-modify-path: env script written" test -f "$sb/opt/gtopt3/env"
check "e2e --no-modify-path: prints the line" "$out" "add to $sb/\.bashrc:"
out=$(e2e -- --prefix "$sb/opt/gtopt4" --shell-setup none)
ok "e2e --shell-setup none: no env script" test ! -e "$sb/opt/gtopt4/env"
ok "e2e --shell-setup none: rc untouched" cmp -s "$sb/.bashrc" "$work/bashrc.2"
# --uninstall: the rc block of THAT prefix, then the marked prefix.
out=$(e2e -- --uninstall --dry-run --prefix "$sb/opt/gtopt2")
ok "uninstall --dry-run: prefix kept" test -d "$sb/opt/gtopt2"
ok "uninstall --dry-run: rc kept" cmp -s "$sb/.bashrc" "$work/bashrc.2"
out=$(e2e -- --uninstall -y --prefix "$sb/opt/gtopt2")
check "uninstall: block removed" "$out" "$sb/\.bashrc: gtopt block removed"
check "uninstall: rc has no block" "$(cat "$sb/.bashrc")" 'gtopt' !
check "uninstall: user line kept" "$(cat "$sb/.bashrc")" "^alias ll='ls -l'$"
ok "uninstall: prefix removed" test ! -e "$sb/opt/gtopt2"
cp "$sb/.bashrc" "$work/bashrc.3"
out=$(e2e -- --uninstall -y)
ok "uninstall other prefix: rc untouched" cmp -s "$sb/.bashrc" "$work/bashrc.3"
ok "uninstall default prefix: removed" test ! -e "$gh"
mkdir -p "$sb/opt/foreign/bin"
out=$(e2e -- --uninstall -y --prefix "$sb/opt/foreign")
check "uninstall: unmarked prefix refused" "$out" 'not a dedicated gtopt prefix'
ok "uninstall: unmarked prefix kept" test -d "$sb/opt/foreign/bin"
out=$(e2e -- --uninstall -y --prefix "$sb/opt")
check "uninstall: shared dir refused" "$out" 'shared directory, not removed'
# Release signature.  Each case installs into a prefix of its own; a refused
# release must leave no gtopt there (the source build that follows cannot
# work here: sudo and git fail).
printf '#!/bin/sh\nexit 1\n' >"$ebin/git"
chmod +x "$ebin/git"
sig_case() {  # sig_case NAME [VAR=value ...]: install into $sb/opt/sig-NAME
  local name=$1
  shift
  out=$(e2e "$@" -- --prefix "$sb/opt/sig-$name" --shell-setup none)
}
refused() {  # refused NAME PATTERN: message shown and nothing installed
  check "signature: $1 refused" "$out" "$2"
  ok "signature: $1: nothing installed" test ! -e "$sb/opt/sig-$1/bin/gtopt"
}
# Assets and SHA256SUMS replaced together: the checksum alone would pass.
cp "$rel/SHA256SUMS" "$work/sums.good"
cp "$rel/gtopt-9.9.9-linux-x86_64.tar.gz" "$work/asset.good"
echo '# changed' >>"$rel/gtopt-9.9.9-linux-x86_64/bin/gtopt"
tar -C "$rel" -czf "$rel/gtopt-9.9.9-linux-x86_64.tar.gz" gtopt-9.9.9-linux-x86_64
(cd "$rel" && sha256sum gtopt-9.9.9-linux-x86_64.tar.gz >SHA256SUMS)
sig_case changed-sums
refused changed-sums 'signature of SHA256SUMS is not valid'
fake_sign RWQother v9.9.9
sig_case other-key
refused other-key 'signature of SHA256SUMS is not valid'
fake_sign "$relkey" v9.9.8
sig_case other-release
refused other-release 'signed for another release'
rm "$rel/SHA256SUMS.minisig"
sig_case unsigned
refused unsigned 'has no signature'
fake_sign RWQfork v9.9.9
sig_case fork GTOPT_RELEASE_PUBKEY=RWQfork
check "signature: GTOPT_RELEASE_PUBKEY" "$out" 'Release signature verified \(minisign key RWQfork'
# Without minisign: installed, and the message says it was not verified.
cp "$work/sums.good" "$rel/SHA256SUMS"
cp "$work/asset.good" "$rel/gtopt-9.9.9-linux-x86_64.tar.gz"
nomini="$work/nomini"
mkdir -p "$nomini"
for d in /usr/bin /bin; do
  for f in "$d"/*; do
    [[ ${f##*/} == minisign || -e $nomini/${f##*/} ]] || ln -sf "$f" "$nomini/${f##*/}"
  done
done
for f in curl sudo git; do ln -sf "$ebin/$f" "$nomini/$f"; done
sig_case no-tool PATH="$nomini"
check "signature: no minisign -> says NOT verified" "$out" 'was NOT verified \(minisign is not installed\)'
ok "signature: no minisign -> installed" test -x "$sb/opt/sig-no-tool/bin/gtopt"
rm "$ebin/git"
check "signature: embedded key is the published one" \
  "$(env -i PATH=/usr/bin:/bin GTOPT_INSTALL_NO_MAIN=1 bash -c 'source "$0"; echo "$RELEASE_PUBKEY"' "$script")" \
  "^$(sed 's/[+]/[+]/g' <<<"$relkey")$"

# ---- SCIP .deb: pinned hash ------------------------------------------------
scipbin="$work/scipbin"
mkdir -p "$scipbin"
printf '#!/bin/sh\nexit 1\n' >"$scipbin/dpkg"
cat >"$scipbin/wget" <<'EOF'
#!/bin/sh
while [ $# -gt 0 ]; do case $1 in -O) out=$2; shift 2 ;; *) shift ;; esac; done
printf 'fake deb' >"$out"
EOF
printf '#!/bin/sh\necho "apt-get $*"\n' >"$scipbin/apt-get"
printf '#!/bin/sh\necho x86_64\n' >"$scipbin/uname"
chmod +x "$scipbin"/*
scip() {  # scip <pinned sha256>
  env -i HOME="$home" PATH="$scipbin:/usr/bin:/bin" GTOPT_INSTALL_NO_MAIN=1 bash -c '
    source "$0"
    compgen() { return 1; }
    scip_deb_sha256() { echo "$FAKE_SHA"; }
    FAKE_SHA=$1 DRY=0 SOLVER_MODE=auto SELECTED=" highs scip "
    install_scip ""
    echo "SELECTED=[$SELECTED]"' "$script" "$1" 2>&1
}
out=$(scip "$(printf 'fake deb' | sha256sum | cut -d' ' -f1)")
check "SCIP: pinned hash matches -> installed" "$out" '^apt-get install -y -q .*/scipoptsuite_'
out=$(scip "$(printf 'other' | sha256sum | cut -d' ' -f1)")
check "SCIP: other hash -> not installed" "$out" '^apt-get' !
check "SCIP: other hash -> says why" "$out" 'does not have the pinned SHA-256'
check "SCIP: other hash -> deselected" "$out" '^SELECTED=\[ highs \]$'
out=$(scip "")
check "SCIP: no pinned hash -> not installed" "$out" '^apt-get' !
check "SCIP: every pinned hash is a SHA-256" \
  "$(env -i PATH=/usr/bin:/bin GTOPT_INSTALL_NO_MAIN=1 bash -c 'source "$0"
     for t in jammy_amd64 noble_amd64 resolute_amd64 bookworm_amd64 trixie_amd64; do scip_deb_sha256 $t; done' \
    "$script" | grep -cE '^[0-9a-f]{64}$')" '^5$'

check "e2e: sudo never called (all runs)" "$(cat "$work/sudo.calls" 2>/dev/null)" '.' !

# ---- rc file and block per shell ----------------------------------------------
rh="$work/rchome"
mkdir -p "$rh"
rcf() {  # rcf [VAR=value ...] -> "KIND RCFILE" for the user's shell
  env -i HOME="$rh" PATH=/usr/bin:/bin GTOPT_INSTALL_NO_MAIN=1 "$@" bash -c '
    source "$0"; shell_rc "$(user_shell)" | tr "\t" " "' "$script"
}
check "rc: bash -> ~/.bashrc" "$(rcf SHELL=/bin/bash)" "^sh $rh/\.bashrc$"
check "rc: zsh -> ~/.zshrc" "$(rcf SHELL=/usr/bin/zsh)" "^sh $rh/\.zshrc$"
check "rc: zsh honours ZDOTDIR" "$(rcf SHELL=/usr/bin/zsh ZDOTDIR="$rh/zd")" "^sh $rh/zd/\.zshrc$"
check "rc: fish -> conf.d/gtopt.fish" "$(rcf SHELL=/usr/bin/fish)" "^fish $rh/\.config/fish/conf\.d/gtopt\.fish$"
check "rc: fish honours XDG_CONFIG_HOME" "$(rcf SHELL=/usr/bin/fish XDG_CONFIG_HOME="$rh/xc")" "^fish $rh/xc/fish/conf\.d/gtopt\.fish$"
check "rc: tcsh -> ~/.tcshrc" "$(rcf SHELL=/usr/bin/tcsh)" "^csh $rh/\.tcshrc$"
: >"$rh/.cshrc"
check "rc: tcsh with only ~/.cshrc -> ~/.cshrc" "$(rcf SHELL=/usr/bin/tcsh)" "^csh $rh/\.cshrc$"
rm -f "$rh/.cshrc"
check "rc: csh -> ~/.cshrc" "$(rcf SHELL=/bin/csh)" "^csh $rh/\.cshrc$"
check "rc: ksh -> ~/.profile" "$(rcf SHELL=/bin/ksh)" "^sh $rh/\.profile$"
check "rc: unknown shell -> ~/.profile" "$(rcf SHELL=/opt/x/nush)" "^sh $rh/\.profile$"
check "rc: no \$SHELL -> login shell (getent)" "$(rcf)" "^(sh|csh|fish) $rh/"
blk() {  # blk KIND PREFIX
  GTOPT_INSTALL_NO_MAIN=1 bash -c 'source "$0"; rc_block "$1" "$2"' "$script" "$1" "$2"
}
check "block sh" "$(blk sh /p/gt)" "^if \[ -f '/p/gt/env' \]; then \. '/p/gt/env'; fi$"
check "block csh" "$(blk csh /p/gt)" "^if \( -f '/p/gt/env\.csh' \) source '/p/gt/env\.csh'$"
check "block fish" "$(blk fish /p/gt)" "^if test -f '/p/gt/env\.fish'; source '/p/gt/env\.fish'; end$"
check "block: begin marker" "$(blk sh /p/gt | head -1)" '^# >>> gtopt >>>$'
check "block: end marker" "$(blk sh /p/gt | tail -1)" '^# <<< gtopt <<<$'
check "block: 5 lines, only the source line is code" "$(blk sh /p/gt | grep -vc '^#')" '^1$'
check "block: quote in the prefix" "$(blk sh "/p/it's")" "\. '/p/it'\\\\''s/env'"
# rc_update: idempotent, in place, other text kept, broken block refused.
upd() {  # upd FILE PREFIX
  GTOPT_INSTALL_NO_MAIN=1 bash -c 'source "$0"; DRY=0; rc_update "$1" "$(rc_block sh "$2")"' "$script" "$1" "$2" 2>&1
}
f="$rh/rc.test"
printf 'line1\n' >"$f"
check "rc_update: new block -> updated" "$(upd "$f" /p/a)" '^updated$'
printf 'line9\n' >>"$f"
check "rc_update: same -> unchanged" "$(upd "$f" /p/a)" '^unchanged$'
check "rc_update: other prefix -> updated" "$(upd "$f" /p/b)" '^updated$'
check "rc_update: replaced in place" "$(cat "$f")" "^line9$"
check "rc_update: last line still the user's" "$(tail -1 "$f")" '^line9$'
check "rc_update: one block" "$(grep -c '>>> gtopt >>>' "$f")" '^1$'
check "rc_update: old prefix gone" "$(cat "$f")" '/p/a/' !
check "rc_update: new file -> new" "$(upd "$rh/rc.new" /p/a)" '^new$'
check "rc_update: backslash kept" "$(upd "$f" '/p/x\y' >/dev/null; cat "$f")" '/p/x\\y/env'
printf '# >>> gtopt >>>\nhalf\n' >"$rh/rc.broken"
cp "$rh/rc.broken" "$rh/rc.broken.orig"
check "rc_update: begin without end refused" "$(upd "$rh/rc.broken" /p/a)" 'without'
ok "rc_update: broken file untouched" cmp -s "$rh/rc.broken" "$rh/rc.broken.orig"
ln -s rc.test "$rh/rc.link"
upd "$rh/rc.link" /p/c >/dev/null
ok "rc_update: a symlinked rc stays a symlink" test -L "$rh/rc.link"
check "rc_update: written through the symlink" "$(cat "$f")" '/p/c/env'

# shell_setup for each shell, then that shell really starts with gtopt on
# PATH (missing shells are skipped with a note).
sp="$work/shp/gtopt"
mkdir -p "$sp/bin"
printf '#!/bin/sh\necho fake\n' >"$sp/bin/gtopt"
chmod +x "$sp/bin/gtopt"
ssetup() {  # ssetup HOME SHELL [MODE]
  env -i HOME="$1" PATH=/usr/bin:/bin SHELL="$2" GTOPT_INSTALL_NO_MAIN=1 bash -c '
    source "$0"; DRY=0 prefix=$1 SHELL_SETUP=${2:-rc}; shell_setup' "$script" "$sp" "${3:-rc}" 2>&1
}
for s in bash zsh fish tcsh csh ksh dash; do
  sh_path=$(command -v "$s" 2>/dev/null) || { echo "SKIP: $s not installed (rc test)"; continue; }
  hh="$work/sh-$s"
  mkdir -p "$hh"
  out=$(ssetup "$hh" "$sh_path")
  out2=$(ssetup "$hh" "$sh_path")
  check "shell_setup $s: idempotent" "$out2" 'already sources'
  case $s in
    bash) got=$(env -i HOME="$hh" PATH=/usr/bin:/bin bash -c '. ~/.bashrc; command -v gtopt') ;;
    zsh) got=$(env -i HOME="$hh" PATH=/usr/bin:/bin zsh -c 'source ~/.zshrc; command -v gtopt') ;;
    fish) got=$(env -i HOME="$hh" PATH=/usr/bin:/bin fish -c 'command -v gtopt') ;;
    tcsh | csh) got=$(env -i HOME="$hh" PATH=/usr/bin:/bin "$s" -c 'which gtopt') ;;
    ksh | dash) got=$(env -i HOME="$hh" PATH=/usr/bin:/bin "$s" -c '. ~/.profile; command -v gtopt') ;;
  esac
  check "shell_setup $s: new $s finds gtopt" "$got" "^$sp/bin/gtopt$"
  check "shell_setup $s: one block" \
    "$(cat "$hh"/.bashrc "$hh"/.zshrc "$hh"/.tcshrc "$hh"/.cshrc "$hh"/.profile \
      "$hh"/.config/fish/conf.d/gtopt.fish 2>/dev/null | grep -c '>>> gtopt >>>')" '^1$'
done
out=$(ssetup "$work/sh-scripts" /bin/bash scripts)
check "--shell-setup scripts: prints the source line" "$out" "if \[ -f '$sp/env' \]"
ok "--shell-setup scripts: no rc" test ! -e "$work/sh-scripts/.bashrc"
out=$(ssetup "$work/sh-unknown" /opt/x/nush)
check "unknown shell: message" "$out" "Shell 'nush' not recognised: using $work/sh-unknown/\.profile"

# System mode: profile.d only with --profile-d, never a user rc.
pdr="$work/pdroot" pdh="$work/pdhome"
mkdir -p "$pdr/etc/profile.d" "$pdh"
psys() {  # psys PROFILE_D
  env -i HOME="$pdh" PATH=/usr/bin:/bin SHELL=/bin/bash GTOPT_INSTALL_ROOT="$pdr" \
    GTOPT_INSTALL_NO_MAIN=1 bash -c '
    source "$0"; DRY=0 prefix=$1 SHELL_SETUP=rc SYSTEM_MODE=1 PROFILE_D=$2; shell_setup' \
    "$script" "$sp" "$1" 2>&1
}
out=$(psys 0)
ok "system: no profile.d without --profile-d" test ! -e "$pdr/etc/profile.d/gtopt.sh"
ok "system: no user rc" test ! -e "$pdh/.bashrc"
check "system: tells users the line" "$out" "if \[ -f '$sp/env' \]"
out=$(psys 1)
check "system --profile-d: profile.d sources env" "$(cat "$pdr/etc/profile.d/gtopt.sh" 2>&1)" \
  "^if \[ -f '$sp/env' \]; then \. '$sp/env'; fi$"
ok "system --profile-d: still no user rc" test ! -e "$pdh/.bashrc"

# ---- the env scripts: every shell, idempotent, relocatable ---------------------
ep="$work/env tree/gtopt"   # a space in the path on purpose
mkdir -p "$ep/bin" "$ep/share/man"
GTOPT_INSTALL_NO_MAIN=1 bash -c 'source "$0"
  for k in sh csh fish cmd module; do
    f="$1/$(env_file "$k")"; mkdir -p "$(dirname "$f")"; "env_$k" "$1" >"$f"
  done
  chmod 755 "$1/bin/gtopt-env"' "$script" "$ep"
if command -v shellcheck >/dev/null; then
  ok "shellcheck: generated env" shellcheck "$ep/env"
  ok "shellcheck: generated gtopt-env" shellcheck "$ep/bin/gtopt-env"
else
  echo "SKIP: shellcheck not installed (generated env scripts)"
fi
envrun() {  # envrun SHELL FILE -> GTOPT_HOME, PATH, MANPATH after sourcing FILE twice
  case $1 in
    fish) env -i HOME="$work" PATH=/usr/bin:/bin fish -c "source '$2'; source '$2'; echo \$GTOPT_HOME; string join : \$PATH; string join : \$MANPATH" ;;
    tcsh | csh) env -i HOME="$work" PATH=/usr/bin:/bin "$1" -f -c "source '$2'; source '$2'; echo \$GTOPT_HOME; echo \$PATH; echo \$MANPATH" ;;
    *) env -i HOME="$work" PATH=/usr/bin:/bin "$1" -c ". '$2'; . '$2'; echo \$GTOPT_HOME; echo \$PATH; echo \$MANPATH" ;;
  esac 2>&1
}
for s in bash dash zsh ksh tcsh csh fish; do
  command -v "$s" >/dev/null || { echo "SKIP: $s not installed (env script test)"; continue; }
  case $s in fish) f="$ep/env.fish" ;; tcsh | csh) f="$ep/env.csh" ;; *) f="$ep/env" ;; esac
  out=$(envrun "$s" "$f")
  check "env $s: GTOPT_HOME" "$(sed -n 1p <<<"$out")" "^$ep$"
  # (fish's own config may append system dirs such as /snap/bin)
  check "env $s: PATH first" "$(sed -n 2p <<<"$out")" "^$ep/bin:/usr/bin:/bin(:|$)"
  check "env $s: PATH entry once" "$(sed -n 2p <<<"$out" | tr ':' '\n' | grep -cxF "$ep/bin")" '^1$'
  check "env $s: MANPATH once, keeps defaults" "$(sed -n 3p <<<"$out")" "^$ep/share/man:$"
done
# A moved tree: bash, zsh, ksh93 and fish follow it (self-location).
mv "$work/env tree" "$work/moved tree"
mp="$work/moved tree/gtopt"
for s in bash zsh ksh fish; do
  command -v "$s" >/dev/null || { echo "SKIP: $s not installed (relocation test)"; continue; }
  f="$mp/env"; [[ $s == fish ]] && f="$mp/env.fish"
  check "env $s: relocated tree found" "$(envrun "$s" "$f" | sed -n 1p)" "^$mp$"
done
check "gtopt-env: sh line, relocated" "$(env -i PATH=/usr/bin:/bin SHELL=/bin/bash "$mp/bin/gtopt-env")" "^\. '$mp/env'$"
check "gtopt-env: csh line" "$("$mp/bin/gtopt-env" tcsh)" "^source '$mp/env\.csh'$"
check "gtopt-env: fish line" "$("$mp/bin/gtopt-env" fish)" "^source '$mp/env\.fish'$"
check "gtopt-env: eval in bash" \
  "$(env -i PATH=/usr/bin:/bin SHELL=/bin/bash bash -c "eval \"\$('$mp/bin/gtopt-env')\"; echo \$GTOPT_HOME")" "^$mp$"
if [[ -r /usr/share/modules/init/bash ]]; then
  out=$(env -i HOME="$work" PATH=/usr/bin:/bin bash -c ". /usr/share/modules/init/bash
    module use '$mp/share/modulefiles'; module load gtopt; echo \"\$GTOPT_HOME\"; echo \"\$PATH\"" 2>&1)
  check "modulefile: GTOPT_HOME (self-located)" "$(sed -n 1p <<<"$out")" "^$mp$"
  check "modulefile: PATH" "$(sed -n 2p <<<"$out")" "^$mp/bin:"
else
  echo "SKIP: environment-modules not installed (modulefile test)"
fi

# ---- --check looks at the new layout ------------------------------------------
nh="$work/nhome"
mkdir -p "$nh/opt/gtopt/bin" "$nh/.local/bin"
printf '#!/bin/sh\n# gtopt launcher (install.sh)\nexec "/v/bin/python3" "/v/bin/z" "$@"\n' \
  >"$nh/opt/gtopt/bin/z"
: >"$nh/.local/bin/gtopt"
out=$(env -i HOME="$nh" PATH=/usr/bin:/bin GTOPT_INSTALL_ROOT="$croot" bash "$script" --check 2>&1); rc=$?
check "--check: open launcher in GTOPT_HOME/bin" "$out" "open launcher: $nh/opt/gtopt/bin/z \(--open-launchers\)"
check "--check: also looks at ~/.local/bin" "$out" "Open Python launchers in $nh/\.local/bin"
check "--check: reports old-layout files" "$out" "Old-layout gtopt files"
check "--check: names ~/.local/bin/gtopt" "$out" "$nh/\.local/bin/gtopt"
check "--check: open launcher -> exit 1" "$rc" '^1$'

# ---- source cache: recreated tags, another repo URL (#1119) ------------------
gw="$work/gitsrc"
mkdir -p "$gw"
g() { git -c user.name=t -c user.email=t@t -c init.defaultBranch=master -c tag.gpgSign=false -c commit.gpgSign=false "$@"; }
mkrepo() {  # mkrepo DIR MSG: one commit tagged v1.0
  g init -q "$1" && g -C "$1" commit -q --allow-empty -m "$2" && g -C "$1" tag v1.0
}
fs() {  # fs REPO REF SRC -> the checked-out subject (set -e: a failed git step stops it)
  # fetch_source must not run inside && / || : that would disable set -e.
  GTOPT_INSTALL_NO_MAIN=1 bash -c 'source "$0"; DRY=0; fetch_source "$1" "$2" "$3" >/dev/null
    git -C "$3" log -1 --format=%s' "$script" "$@" 2>&1
}
mkrepo "$gw/up" up-1
cache="$gw/cache"
check "fetch_source: first clone at the tag" "$(fs "file://$gw/up" v1.0 "$cache")" '^up-1$'
g -C "$gw/up" commit -q --allow-empty -m up-2
g -C "$gw/up" tag -f v1.0 >/dev/null
check "fetch_source: recreated tag is followed, no clobber error" \
  "$(fs "file://$gw/up" v1.0 "$cache")" '^up-2$'
mkrepo "$gw/fork" fork-1
out=$(fs "file://$gw/fork" v1.0 "$cache")
check "fetch_source: cache from another URL is fetched from the given URL" "$out" '^fork-1$'
check "fetch_source: warns about the other origin" "$out" 'was cloned from'
check "fetch_source: no clobber error" "$out" 'clobber' !
scd() {  # scd REPO [BASE] -> source_cache_dir with XDG_CACHE_HOME=/c
  XDG_CACHE_HOME=/c GTOPT_INSTALL_NO_MAIN=1 bash -c 'source "$0"; source_cache_dir "$@"' "$script" "$@"
}
check "source_cache_dir: default repo keeps ~/.cache/gtopt/src" \
  "$(scd https://github.com/gtopt-community/gtopt.git)" '^/c/gtopt/src$'
check "source_cache_dir: another URL gets its own dir" \
  "$(scd https://github.com/example-org/gtopt-fork.git)" '^/c/gtopt/src-github\.com_example-org_gtopt-fork$'
check "source_cache_dir: ssh URL" \
  "$(scd git@github.com:example-org/gtopt-fork.git)" '^/c/gtopt/src-github\.com_example-org_gtopt-fork$'
check "source_cache_dir: ai-src base" \
  "$(scd https://example.org/x/gtopt ai-src)" '^/c/gtopt/ai-src-example\.org_x_gtopt$'
out=$(XDG_CACHE_HOME="$gw/xdg" SHELL=/bin/bash bash "$script" --dry-run --no-deps --from-source \
  --repo https://example.org/fork/gtopt.git --prefix "$gw/p" 2>&1)
check "--repo: dry run clones into the per-URL cache" "$out" "into $gw/xdg/gtopt/src-example\.org_fork_gtopt"

printf '%d passed, %d failed\n' "$pass" "$fail"
((fail == 0))
