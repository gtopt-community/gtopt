#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# build_highs_hipo.sh -- build the pinned HiGHS (shared) WITH HiPO, the
# parallel interior point gtopt's `barrier` runs (a dependency since gtopt
# 1.4.0), into a prefix.  Same recipe as .github/actions/install-highs and
# install.sh: -DHIPO=ON -DBUILD_OPENBLAS=ON, so the prefix holds
# libhighs.so.1 and libhighs_extras.so (HiPO + METIS/AMD + OpenBLAS,
# linked in and hidden; loaded by libhighs from its own directory), both
# with RUNPATH $ORIGIN.  No libopenblas.so.0: see PRIVATE_OPENBLAS_ARGS.
#
#   tools/build_highs_hipo.sh --prefix DIR [--fork dse.N] [--src DIR]
#                             [--work DIR] [--cc gcc-15] [--cxx g++-15]
#                             [-j N] [--force]
#   tools/build_highs_hipo.sh --check DIR [--fork dse.N|--fork pinned]
#                             # rc 0 = pinned HiGHS with HiPO (and, with
#                             # --fork, that fork tag's commit)
#
#   --prefix DIR  install prefix (e.g. ~/opt/highs-1.16.1-hipo; for the
#                 fork ~/opt/highs-1.16.1-dse.9-b2, the prefix FindHiGHS.cmake
#                 prefers); default with --fork: ~/opt/highs-<pin>-<fork>,
#                 plus -<HIGHS_RECIPE> for the pinned fork (tools/highs_pin.sh)
#   --fork dse.N  build the gtopt HiGHS DSE fork instead of upstream: tag
#                 gtopt-<pin>-dse.N of https://github.com/gtopt-community/HiGHS-dse
#                 (MIT), same HiPO recipe.  `--fork pinned` = the fork
#                 tools/highs_pin.sh pins (dse.9, what every release and
#                 CI job ships: dse.2 + the MIP user interrupt forwarded to
#                 the inner LP solves).  --check reports a fork prefix
#                 ("DSE fork") and its HConfig.h githash; --check with
#                 --fork also fails unless the githash is that tag's commit.
#   --src DIR     offline HiGHS checkout (must be the pinned commit)
#   --openblas-src DIR  offline OpenBLAS checkout (must be the pinned
#                 commit, HIGHS_OPENBLAS_* in tools/highs_pin.sh)
#   --work DIR    build dir (default: a fresh dir under $TMPDIR or ~/tmp)
#   --cc/--cxx    compilers; default gcc-15/g++-15 when installed (the
#                 fastest HiGHS), else $CC/$CXX, else gcc/g++
#   --force       rebuild even when DIR already has the pinned HiGHS + HiPO
#
# Idempotent: a prefix that already holds the pinned HiGHS with HiPO is
# left alone.  It never installs over a prefix that holds another build
# (another version, or the pin without HiPO): pick a new prefix, so jobs
# that use the old one keep running.  OpenBLAS (0.3.30, linked into
# libhighs_extras.so) is cloned here at the tag tools/highs_pin.sh pins,
# checked against the pinned commit and handed to HiGHS's FetchContent
# (FETCHCONTENT_SOURCE_DIR_OPENBLAS), so the build needs network unless
# --openblas-src is given.
set -euo pipefail

# The pin (fork tag + commit, upstream tag + commit): tools/highs_pin.sh.
# shellcheck source=tools/highs_pin.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/highs_pin.sh"
HIGHS_TAG=$HIGHS_UPSTREAM_TAG
HIGHS_COMMIT=$HIGHS_UPSTREAM_COMMIT
PIN=$HIGHS_PIN_VERSION
# gtopt HiGHS DSE fork (--fork): repository and the commit of each tag
# (older tags kept for A/B runs; the shipped one comes from the pin file).
FORK_URL=$HIGHS_FORK_URL
fork_commit() {
  case "$1" in
    "$HIGHS_FORK") echo "$HIGHS_FORK_COMMIT" ;;
    dse.1) echo a2f170d3d9cdf4538bc895c8329c93d52c7a9dff ;;
    dse.2) echo 745993b60ce3d3cf368f242e199f8be24252245d ;;
    dse.3) echo e74aa38ac4f91d39de8b9902942fb28433d0f499 ;;
    dse.4) echo 2e3fdb31a12b87054fe1e0255f63fd664b4d9f24 ;;
    dse.5) echo 47258c7ee4573e5ba1843f3beb257c86e10962c8 ;;
    dse.6) echo 617e7216459bb98d757b5b8443b7c24bc97c5dd8 ;;
    dse.7) echo 40c4b4e26411073378c8a3503bb0666c03f8efe6 ;;
    dse.8) echo b82917cea8ae81c47f1021ddfbe10edb08ad670c ;;
    dse.9) echo 524937470e126d407b8931796990d31327837864 ;;
    *) return 1 ;;
  esac
}

prefix="" src="" work="" jobs="" force=0 check="" fork="" obsrc=""
cc_bin="" cxx_bin=""
while [ $# -gt 0 ]; do
  case "$1" in
    --prefix) prefix=$2; shift ;;
    --src) src=$2; shift ;;
    --openblas-src) obsrc=$2; shift ;;
    --work) work=$2; shift ;;
    --cc) cc_bin=$2; shift ;;
    --cxx) cxx_bin=$2; shift ;;
    -j) jobs=$2; shift ;;
    --fork) fork=$2; shift ;;
    --force) force=1 ;;
    --check) check=$2; shift ;;
    -h|--help) sed -n '2,46p' "$0"; exit 0 ;;
    *) echo "build_highs_hipo.sh: unknown option $1" >&2; exit 2 ;;
  esac
  shift
done
[ "$fork" = pinned ] && fork=$HIGHS_FORK

# has_hipo DIR: the pinned HiGHS with HiPO (HConfig.h `#define HIPO`,
# libhighs_extras.so with its OpenBLAS linked in privately: the stub of a
# HiGHS built without HiPO holds none, and one that needs a shared
# libopenblas.so.0 is the old layout that clashes with the distro
# OpenBLAS, see PRIVATE_OPENBLAS_ARGS).  Sets HIPO_WHY when it fails.
HIPO_WHY=""
has_hipo() {
  local hdr=$1/include/highs/HConfig.h ver x=$1/lib/libhighs_extras.so
  HIPO_WHY="no HiGHS $PIN with HiPO"
  [ -f "$hdr" ] || return 1
  ver=$(awk '/#define HIGHS_VERSION_(MAJOR|MINOR|PATCH) /{v=v (v?".":"") $3} END{print v}' "$hdr")
  [ "$ver" = "$PIN" ] || return 1
  grep -q '^#define HIPO$' "$hdr" || return 1
  [ -e "$x" ] || return 1
  if readelf -d "$x" 2>/dev/null | grep -q 'NEEDED.*\[libopenblas'; then
    HIPO_WHY="HiGHS $PIN with HiPO, but its libhighs_extras.so needs a shared"
    HIPO_WHY+=" libopenblas.so.0, which clashes with the distro OpenBLAS"
    HIPO_WHY+=" (rebuild into a new prefix: OpenBLAS is now linked in)"
    return 1
  fi
  # OpenBLAS's run-time settings: present only when it is linked in.
  grep -aq OPENBLAS_NUM_THREADS "$x" || return 1
  HIPO_WHY=""
}

# is_fork DIR: the gtopt DSE fork (its HighsOptions.h has the carry-over
# options; it reports the same version as the upstream pin).
is_fork() {
  grep -q carry_over_dse_weights_when_adding_rows \
    "$1/include/highs/lp_data/HighsOptions.h" 2>/dev/null
}

# githash DIR: HIGHS_GITHASH of DIR's HConfig.h (`git describe --always`
# of the HiGHS source: the short commit, or the tag name when the build
# kept an annotated tag; "" when there is none).
githash() {
  sed -n 's/^#define HIGHS_GITHASH "\([^"]*\)".*/\1/p' \
    "$1/include/highs/HConfig.h" 2>/dev/null | head -n1
}

# githash_is GITHASH COMMIT TAG: rc 0 when GITHASH names COMMIT (a
# hex prefix of at least 7 characters) or is exactly TAG.
githash_is() {
  [ -n "$1" ] || return 1
  [ "$1" = "$3" ] && return 0
  case $1 in *[!0-9a-f]*) return 1 ;; esac
  [ "${#1}" -ge 7 ] && [ "${2#"$1"}" != "$2" ]
}

if [ -n "$check" ]; then
  if ! has_hipo "$check"; then
    echo "$HIPO_WHY at $check" >&2
    exit 1
  fi
  gh=$(githash "$check")
  if [ -n "$fork" ]; then
    want=$(fork_commit "$fork") || {
      echo "build_highs_hipo.sh: unknown fork tag '$fork'" >&2; exit 2; }
    if ! is_fork "$check" || ! githash_is "$gh" "$want" "gtopt-$PIN-$fork"; then
      echo "HiGHS at $check is not the DSE fork $fork (githash '${gh}'," \
           "want ${want:0:9})" >&2
      exit 1
    fi
  fi
  if is_fork "$check"; then
    echo "HiGHS $PIN DSE fork with HiPO at $check (githash $gh)"
  else
    echo "HiGHS $PIN with HiPO at $check (githash $gh)"
  fi
  exit 0
fi

# OpenBLAS stays PRIVATE to libhighs_extras.so: HiGHS's
# FetchContent build of OpenBLAS also makes libopenblas.a
# (BUILD_STATIC_LIBS, an OpenBLAS option; its `openblas` target then names
# the archive, which HiGHS links into libhighs_extras.so) and
# --exclude-libs hides its symbols there.  A shared libopenblas.so.0 next
# to libhighs shares its soname with the distro OpenBLAS: once HiPO had
# loaded it, the system liblapack.so.3 of the OpenBLAS alternative (needed
# by CoinUtils, so by the CLP/CBC plugin) bound to it and failed
# (`undefined symbol: sgetrs_N_parallel`: this OpenBLAS is CBLAS-only),
# and in the other load order HiPO silently ran on the distro OpenBLAS.
PRIVATE_OPENBLAS_ARGS=(
  -DBUILD_STATIC_LIBS=ON
  "-DCMAKE_SHARED_LINKER_FLAGS=-Wl,--exclude-libs,libopenblas.a"
)

# drop_openblas_install MANIFEST: remove what OpenBLAS's own install
# rules put in the prefix (libopenblas.so*/.a, its headers, CMake and
# pkg-config files): nothing links them, and a libopenblas.so.0 there is
# the clash above.
drop_openblas_install() {
  local f
  [ -f "$1" ] || return 0
  while IFS= read -r f; do
    case ${f##*/} in
      libopenblas* | openblas* | OpenBLAS* | cblas.h | f77blas.h | lapack*.h)
        rm -f -- "$f" ;;
    esac
  done <"$1"
  rmdir "$prefix/lib/cmake/OpenBLAS" "$prefix/include/openblas" 2>/dev/null || true
}

src_url=$HIGHS_UPSTREAM_URL
src_tag=$HIGHS_TAG
src_commit=$HIGHS_COMMIT
what="HiGHS $PIN"
if [ -n "$fork" ]; then
  src_commit=$(fork_commit "$fork") || {
    echo "build_highs_hipo.sh: unknown fork tag '$fork' (known: dse.1 dse.2 dse.3 dse.4 dse.5 dse.6 dse.7 dse.8 dse.9)" >&2
    exit 2
  }
  src_url=$FORK_URL
  src_tag=gtopt-$PIN-$fork
  what="HiGHS $PIN (DSE fork $src_tag)"
  # The pinned fork goes to the prefix of its build recipe (highs_pin.sh).
  if [ "$fork" = "$HIGHS_FORK" ]; then
    [ -n "$prefix" ] || prefix=$HOME/opt/highs-$PIN-$fork-$HIGHS_RECIPE
  fi
  [ -n "$prefix" ] || prefix=$HOME/opt/highs-$PIN-$fork
fi
[ -n "$prefix" ] || { echo "build_highs_hipo.sh: --prefix is required" >&2; exit 2; }
# The prefix already holds what was asked: the pin with HiPO, and the
# fork exactly when --fork was given.
want_fork=0
[ -n "$fork" ] && want_fork=1
have_fork=0
is_fork "$prefix" && have_fork=1
# A fork prefix must hold that very tag (githash = its commit), not
# another dse.N.
if [ "$want_fork" = 1 ] && [ "$have_fork" = 1 ]; then
  have_gh=$(githash "$prefix")
  if ! githash_is "$have_gh" "$src_commit" "$src_tag"; then
    have_fork=2
  fi
fi
if [ "$force" = 0 ] && has_hipo "$prefix" && [ "$have_fork" = "$want_fork" ]; then
  echo "$what with HiPO already in $prefix"
  exit 0
fi
if [ "$force" = 0 ] && [ -e "$prefix/include/highs/HConfig.h" ]; then
  echo "build_highs_hipo.sh: $prefix holds another HiGHS build (not $what" \
       "with HiPO${HIPO_WHY:+: $HIPO_WHY}); refusing to install over it (jobs may use" \
       "it).  Use a new prefix (e.g. $prefix-b2), or --force." >&2
  exit 1
fi

if [ -z "$cxx_bin" ]; then
  if command -v g++-15 >/dev/null; then cxx_bin=g++-15
  else cxx_bin=${CXX:-g++}; fi
fi
if [ -z "$cc_bin" ]; then
  if command -v gcc-15 >/dev/null; then cc_bin=gcc-15
  else cc_bin=${CC:-gcc}; fi
fi
[ -n "$jobs" ] || jobs=$(($(nproc) < 16 ? $(nproc) : 16))
gen=()
command -v ninja >/dev/null && gen=(-G Ninja)

base=${TMPDIR:-$HOME/tmp}
mkdir -p "$base"
own_work=0
if [ -z "$work" ]; then
  work=$(mktemp -d -p "$base" highs-hipo-build.XXXXXX)
  own_work=1
fi
if [ -z "$src" ]; then
  src=$work/HiGHS
  [ -d "$src" ] || git clone -q --depth 1 --branch "$src_tag" \
    "$src_url" "$src"
fi
if [ -d "$src/.git" ]; then
  got=$(git -C "$src" rev-parse HEAD)
  if [ "$got" != "$src_commit" ]; then
    echo "build_highs_hipo.sh: $src_tag is $got, pinned $src_commit (tag moved?)" >&2
    exit 1
  fi
  # HiGHS bakes `git describe --always` into HConfig.h (HIGHS_GITHASH)
  # and libhighs: an annotated tag (the fork's) would give the tag name.
  # Drop the local tag and fix the abbreviation, so every build reports
  # the 9-character commit (e74aa38ac for dse.3), what --check and the
  # release smoke test look for.
  git -C "$src" tag -d "$src_tag" >/dev/null 2>&1 || true
  git -C "$src" config core.abbrev 9
fi
# OpenBLAS: HiGHS's FetchContent would clone tag v0.3.30 unverified (a
# moved upstream tag would ship other code inside libhighs_extras.so).
[ -n "$obsrc" ] || obsrc=$work/OpenBLAS
if [ ! -d "$obsrc" ]; then
  git clone -q --depth 1 --branch "$HIGHS_OPENBLAS_TAG" \
    "$HIGHS_OPENBLAS_URL" "$obsrc"
fi
got=$(git -C "$obsrc" rev-parse HEAD 2>/dev/null) || got="(not a git checkout)"
if [ "$got" != "$HIGHS_OPENBLAS_COMMIT" ]; then
  echo "build_highs_hipo.sh: OpenBLAS $HIGHS_OPENBLAS_TAG at $obsrc is $got," \
       "pinned $HIGHS_OPENBLAS_COMMIT (tag moved?)" >&2
  exit 1
fi
# The pinned fork carries gtopt-lu (its CMakeLists.txt pins the commit):
# gtopt's plugin runs the simplex on it (solver_options.basis_lu).
gtlu_args=()
[ "$fork" = "$HIGHS_FORK" ] && gtlu_args=(-DHIGHS_WITH_GTLU=ON)
echo "Building $what with HiPO ($cxx_bin, -j$jobs) -> $prefix"
cmake -S "$src" -B "$work/build" "${gen[@]}" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="$cc_bin" -DCMAKE_CXX_COMPILER="$cxx_bin" \
  -DBUILD_SHARED_LIBS=ON -DFAST_BUILD=ON -DBUILD_TESTING=OFF \
  -DHIPO=ON -DBUILD_OPENBLAS=ON "${PRIVATE_OPENBLAS_ARGS[@]}" \
  "${gtlu_args[@]}" \
  -DFETCHCONTENT_SOURCE_DIR_OPENBLAS="$obsrc" \
  -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_INSTALL_PREFIX="$prefix"
cmake --build "$work/build" -j "$jobs"
cmake --install "$work/build"
drop_openblas_install "$work/build/install_manifest.txt"
[ "$own_work" = 1 ] && rm -rf "$work"
if ! has_hipo "$prefix"; then
  echo "build_highs_hipo.sh: $prefix has no working HiPO after the build" >&2
  exit 1
fi
echo "$what with HiPO installed in $prefix"
