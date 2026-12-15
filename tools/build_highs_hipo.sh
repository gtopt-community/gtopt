#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# build_highs_hipo.sh -- build the pinned HiGHS (shared) WITH HiPO, the
# parallel interior point gtopt's `barrier` runs (a dependency since gtopt
# 1.4.0), into a prefix.  Same recipe as .github/actions/install-highs and
# install.sh: -DHIPO=ON -DBUILD_OPENBLAS=ON, so the prefix holds
# libhighs.so.1, libhighs_extras.so (HiPO + METIS/AMD, loaded by libhighs
# from its own directory) and libopenblas.so.0, all with RUNPATH $ORIGIN.
#
#   tools/build_highs_hipo.sh --prefix DIR [--src DIR] [--work DIR]
#                             [--cc gcc-15] [--cxx g++-15] [-j N] [--force]
#   tools/build_highs_hipo.sh --check DIR     # rc 0 = pinned HiGHS with HiPO
#
#   --prefix DIR  install prefix (e.g. ~/opt/highs-1.16.1-hipo)
#   --src DIR     offline HiGHS checkout (must be the pinned commit)
#   --work DIR    build dir (default: a fresh dir under $TMPDIR or ~/tmp)
#   --cc/--cxx    compilers; default gcc-15/g++-15 when installed (the
#                 fastest HiGHS), else $CC/$CXX, else gcc/g++
#   --force       rebuild even when DIR already has the pinned HiGHS + HiPO
#
# Idempotent: a prefix that already holds the pinned HiGHS with HiPO is
# left alone.  It never installs over a prefix that holds another build
# (another version, or the pin without HiPO): pick a new prefix, so jobs
# that use the old one keep running.  OpenBLAS is fetched by HiGHS's
# CMake (FetchContent, OpenBLAS 0.3.30), so the build needs network.
set -euo pipefail

HIGHS_TAG=v1.16.1
# Keep in sync with install.sh, .github/actions/install-highs and
# tools/build_sealed_deps.sh.
HIGHS_COMMIT=ae2dc9ee986af5687dc9c0bf2759f3d5e8b558da
PIN=${HIGHS_TAG#v}

prefix="" src="" work="" jobs="" force=0 check=""
cc_bin="" cxx_bin=""
while [ $# -gt 0 ]; do
  case "$1" in
    --prefix) prefix=$2; shift ;;
    --src) src=$2; shift ;;
    --work) work=$2; shift ;;
    --cc) cc_bin=$2; shift ;;
    --cxx) cxx_bin=$2; shift ;;
    -j) jobs=$2; shift ;;
    --force) force=1 ;;
    --check) check=$2; shift ;;
    -h|--help) sed -n '2,27p' "$0"; exit 0 ;;
    *) echo "build_highs_hipo.sh: unknown option $1" >&2; exit 2 ;;
  esac
  shift
done

# has_hipo DIR: the pinned HiGHS with HiPO (HConfig.h `#define HIPO`,
# libhighs_extras.so that links an OpenBLAS: the stub of a HiGHS built
# without HiPO links none).
has_hipo() {
  local d=$1 hdr=$1/include/highs/HConfig.h ver
  [ -f "$hdr" ] || return 1
  ver=$(awk '/#define HIGHS_VERSION_(MAJOR|MINOR|PATCH) /{v=v (v?".":"") $3} END{print v}' "$hdr")
  [ "$ver" = "$PIN" ] || return 1
  grep -q '^#define HIPO$' "$hdr" || return 1
  [ -e "$d/lib/libhighs_extras.so" ] || return 1
  ldd "$d/lib/libhighs_extras.so" 2>/dev/null | grep -q 'libopenblas.*=> /' || return 1
}

if [ -n "$check" ]; then
  if has_hipo "$check"; then
    echo "HiGHS $PIN with HiPO at $check"
    exit 0
  fi
  echo "no HiGHS $PIN with HiPO at $check" >&2
  exit 1
fi

[ -n "$prefix" ] || { echo "build_highs_hipo.sh: --prefix is required" >&2; exit 2; }
if [ "$force" = 0 ] && has_hipo "$prefix"; then
  echo "HiGHS $PIN with HiPO already in $prefix"
  exit 0
fi
if [ "$force" = 0 ] && [ -e "$prefix/include/highs/HConfig.h" ]; then
  echo "build_highs_hipo.sh: $prefix holds another HiGHS build (not $PIN" \
       "with HiPO); refusing to install over it (jobs may use it)." \
       "Use a new prefix, or --force." >&2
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
  [ -d "$src" ] || git clone -q --depth 1 --branch "$HIGHS_TAG" \
    https://github.com/ERGO-Code/HiGHS.git "$src"
fi
if [ -d "$src/.git" ]; then
  got=$(git -C "$src" rev-parse HEAD)
  if [ "$got" != "$HIGHS_COMMIT" ]; then
    echo "build_highs_hipo.sh: HiGHS $HIGHS_TAG is $got, pinned $HIGHS_COMMIT (tag moved?)" >&2
    exit 1
  fi
fi
echo "Building HiGHS $PIN with HiPO ($cxx_bin, -j$jobs) -> $prefix"
cmake -S "$src" -B "$work/build" "${gen[@]}" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="$cc_bin" -DCMAKE_CXX_COMPILER="$cxx_bin" \
  -DBUILD_SHARED_LIBS=ON -DFAST_BUILD=ON -DBUILD_TESTING=OFF \
  -DHIPO=ON -DBUILD_OPENBLAS=ON \
  -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_INSTALL_PREFIX="$prefix"
cmake --build "$work/build" -j "$jobs"
cmake --install "$work/build"
[ "$own_work" = 1 ] && rm -rf "$work"
if ! has_hipo "$prefix"; then
  echo "build_highs_hipo.sh: $prefix has no working HiPO after the build" >&2
  exit 1
fi
echo "HiGHS $PIN with HiPO installed in $prefix"
