#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# build_tsan_highs.sh — build a ThreadSanitizer-instrumented libhighs.so.1
# (same version / SONAME as the HiGHS gtopt links), for TSan runs of gtopt.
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
#     -Dhighs_DIR=$HOME/opt/highs-1.16.1-tsan/lib/cmake/highs \
#     -DCMAKE_PREFIX_PATH=$HOME/opt/highs-1.16.1-tsan
#
# The nightly run's TSan stage does that automatically when the
# prefix exists (override: GTOPT_TSAN_HIGHS_PREFIX; empty = stock HiGHS).
# Never use this prefix for a non-TSan build.  No HiPO: the plugin falls
# back to IPX when the library has none.
#
# Usage: tools/build_tsan_highs.sh [--version 1.16.1] [--prefix DIR]
#                                  [--src DIR] [--cc clang-22]
#                                  [--cxx clang++-22] [-j N]
# Defaults: prefix = $HOME/opt/highs-<version>-tsan;
#           src    = ${TMPDIR:-/tmp}/highs-tsan-src-<version>.
set -euo pipefail

VERSION=1.16.1
PREFIX=""
SRC=""
CC_BIN=clang-22
CXX_BIN=clang++-22
JOBS=$(nproc)
while [ $# -gt 0 ]; do
  case "$1" in
    --version) VERSION=$2; shift ;;
    --prefix) PREFIX=$2; shift ;;
    --src) SRC=$2; shift ;;
    --cc) CC_BIN=$2; shift ;;
    --cxx) CXX_BIN=$2; shift ;;
    -j) JOBS=$2; shift ;;
    -h|--help) sed -n '2,37p' "$0"; exit 0 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
  shift
done
PREFIX=${PREFIX:-${HOME}/opt/highs-${VERSION}-tsan}
SRC=${SRC:-${TMPDIR:-/tmp}/highs-tsan-src-${VERSION}}

if [ ! -d "${SRC}/.git" ]; then
  git clone --depth 1 --branch "v${VERSION}" \
    https://github.com/ERGO-Code/HiGHS.git "$SRC"
fi
git -C "$SRC" checkout -q "v${VERSION}"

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
  -DHIPO=OFF -DBUILD_SHARED_EXTRAS_LIB=OFF \
  -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_INSTALL_LIBDIR=lib
cmake --build "${SRC}/build-tsan" -j "$JOBS"
cmake --install "${SRC}/build-tsan"

lib="${PREFIX}/lib/libhighs.so.1"
# Count, not `grep -q`: with pipefail an early grep exit SIGPIPEs nm.
if [ "$(nm -D "$lib" | grep -c ' U __tsan_')" -eq 0 ]; then
  echo "ERROR: ${lib} carries no __tsan_ references (not instrumented)" >&2
  exit 1
fi
echo "Instrumented HiGHS ${VERSION}: ${lib}"
echo "Use: -Dhighs_DIR=${PREFIX}/lib/cmake/highs -DCMAKE_PREFIX_PATH=${PREFIX}"
