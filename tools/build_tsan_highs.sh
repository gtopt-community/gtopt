#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# build_tsan_highs.sh — build a ThreadSanitizer-instrumented libhighs.so.1
# (same version / SONAME as the HiGHS gtopt links), for TSan runs of gtopt.
# It builds the gtopt fork pinned in tools/highs_pin.sh, gtopt-lu included:
# the HiGHS that releases ship.  `--upstream` builds plain HiGHS.
#
# HiGHS 1.16 solves a MIP with one tree-search worker per thread
# (HighsMipWorker, on its own HighsTaskExecutor threads).  The workers and
# the calling thread hand HighsMipSolverData over through lock-free atomics
# inside libhighs; an uninstrumented libhighs hides both that
# synchronisation and its own stack frames from TSan (TSan stacks hold
# instrumented functions only), so a report shows libstdc++ string /
# stringstream code directly under gtopt's LinearInterface::resolve and
# escapes the `race:libhighs.so` suppression (the UC-pricing
# MIP cases).  HiGHS carries its own TSan annotations
# (highs/parallel/HighsSplitDeque.h, TSAN_ENABLED), which only an
# instrumented build compiles in.
#
# Unlike the instrumented snappy, this library cannot be swapped in through
# LD_LIBRARY_PATH: the plugin identity check refuses a libhighs other than
# the one the plugin was built against.  Configure the TSan build against
# the prefix instead:
#
#   cmake ... -DUSE_SANITIZER=Thread \
#     -DHIGHS_ROOT_DIR=<prefix>
#
# The nightly run's TSan stage does that automatically when the
# prefix exists (override: GTOPT_TSAN_HIGHS_PREFIX; empty = stock HiGHS).
# Never use this prefix for a non-TSan build.  No HiPO: the plugin falls
# back to IPX when the library has none.
#
# Usage: tools/build_tsan_highs.sh [--upstream] [--prefix DIR]
#                                  [--src DIR] [--cc clang-22]
#                                  [--cxx clang++-22] [-j N]
# Defaults: prefix = the release prefix + "-tsan", where the nightly looks:
#             $HOME/opt/highs-<pin>-<fork>-<recipe>-tsan
#             ($HOME/opt/highs-<pin>-tsan with --upstream);
#           src    = ${TMPDIR:-/tmp}/highs-tsan-src-<pin>[-<fork>].
# The checkout must be at the pinned commit, else the build stops.
set -euo pipefail

# shellcheck source=tools/highs_pin.sh
. "$(dirname "${BASH_SOURCE[0]}")/highs_pin.sh"
UPSTREAM=0
PREFIX=""
SRC=""
CC_BIN=clang-22
CXX_BIN=clang++-22
JOBS=$(nproc)
while [ $# -gt 0 ]; do
  case "$1" in
    --upstream) UPSTREAM=1 ;;
    --prefix) PREFIX=$2; shift ;;
    --src) SRC=$2; shift ;;
    --cc) CC_BIN=$2; shift ;;
    --cxx) CXX_BIN=$2; shift ;;
    -j) JOBS=$2; shift ;;
    -h|--help) sed -n '2,/^set -euo/{/^#/p}' "$0"; exit 0 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
  shift
done
if [ "$UPSTREAM" = 1 ]; then
  NAME=$HIGHS_PIN_VERSION
  DIR=$NAME
  URL=$HIGHS_UPSTREAM_URL TAG=$HIGHS_UPSTREAM_TAG COMMIT=$HIGHS_UPSTREAM_COMMIT
  fork_args=()
else
  NAME=${HIGHS_PIN_VERSION}-${HIGHS_FORK}
  DIR=${NAME}-${HIGHS_RECIPE}
  URL=$HIGHS_FORK_URL TAG=$HIGHS_FORK_TAG COMMIT=$HIGHS_FORK_COMMIT
  fork_args=(-DHIGHS_WITH_GTLU=ON)
fi
PREFIX=${PREFIX:-${HOME}/opt/highs-${DIR}-tsan}
SRC=${SRC:-${TMPDIR:-/tmp}/highs-tsan-src-${NAME}}

[ -e "${SRC}/.git" ] || git clone -q --depth 1 --branch "$TAG" "$URL" "$SRC"
got=$(git -C "$SRC" rev-parse HEAD)
if [ "$got" != "$COMMIT" ]; then
  echo "ERROR: ${SRC} is at ${got}, the pin is ${COMMIT} (${TAG})" >&2
  exit 1
fi

flags="-fsanitize=thread -O1 -g"
# HiPO stays OFF here (gtopt 1.4.0 otherwise requires it): this HiGHS
# exists to show races of HiGHS's own MIP workers, and HiPO's OpenBLAS
# runs its own thread pool that would need TSan instrumentation too (else
# false reports).  TSan barrier solves therefore run IPX; the gtopt
# configure only warns (TSan builds are not Release).
cmake -S "$SRC" -B "${SRC}/build-tsan" -G Ninja \
  -DCMAKE_BUILD_TYPE=None \
  -DCMAKE_C_COMPILER="$CC_BIN" -DCMAKE_CXX_COMPILER="$CXX_BIN" \
  -DCMAKE_C_FLAGS="$flags" -DCMAKE_CXX_FLAGS="$flags" \
  -DBUILD_SHARED_LIBS=ON -DFAST_BUILD=ON \
  -DBUILD_TESTING=OFF -DBUILD_EXAMPLES=OFF -DBUILD_CXX_EXE=OFF \
  -DHIPO=OFF -DBUILD_SHARED_EXTRAS_LIB=OFF "${fork_args[@]}" \
  -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_INSTALL_LIBDIR=lib
cmake --build "${SRC}/build-tsan" -j "$JOBS"
cmake --install "${SRC}/build-tsan"

lib="${PREFIX}/lib/libhighs.so.1"
# Count, not `grep -q`: with pipefail an early grep exit SIGPIPEs nm.
if [ "$(nm -D "$lib" | grep -c ' U __tsan_')" -eq 0 ]; then
  echo "ERROR: ${lib} carries no __tsan_ references (not instrumented)" >&2
  exit 1
fi
echo "Instrumented HiGHS ${NAME}: ${lib}"
echo "Use: -DHIGHS_ROOT_DIR=${PREFIX}"
