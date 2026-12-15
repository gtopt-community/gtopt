#!/usr/bin/env bash
# Arm a local install of the gtopt HiGHS DSE fork (carry-over of dual
# steepest edge weights when adding rows, default off in the library).
#
#   scripts/install-highs-dse.sh [--tag TAG] [--prefix DIR] [--jobs N]
#
# Clones marcelomatus/HiGHS at the requested tag, builds it replicating the
# production configuration (Release, FAST_BUILD=ON, HiPO=ON) and installs
# into the prefix (default: ~/opt/highs-<GTOPT_HIGHS_PIN_VERSION>-dse.1,
# the prefix FindHiGHS.cmake resolves when -DGTOPT_HIGHS_DSE=ON).
#
# ABI note: the fork adds a member to HighsOptionsStruct, so it is NOT a
# drop-in libhighs.so for binaries built against upstream headers. Consume
# it by configuring gtopt with -DGTOPT_HIGHS_DSE=ON (or -DHIGHS_ROOT_DIR=
# pointing at the prefix) so headers and library come from the fork.
set -euo pipefail

TAG="gtopt-1.16.1-dse.1"
JOBS="$(nproc 2>/dev/null || echo 8)"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/highs-dse-build.XXXXXX")"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --tag) TAG="$2"; shift 2 ;;
    --prefix) PREFIX_OVERRIDE="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    *) echo "usage: $0 [--tag TAG] [--prefix DIR] [--jobs N]" >&2; exit 2 ;;
  esac
done

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PIN="$(sed -n 's/^set(GTOPT_HIGHS_PIN_VERSION[[:space:]]*"\([^"]*\)".*/\1/p' \
        "${REPO_ROOT}/cmake_local/FindHiGHS.cmake" | head -1)"
if [[ -z "${PIN}" ]]; then
  echo "error: could not read GTOPT_HIGHS_PIN_VERSION from cmake_local/FindHiGHS.cmake" >&2
  exit 1
fi
PREFIX="${PREFIX_OVERRIDE:-${HOME}/opt/highs-${PIN}-dse.1}"

echo ">> HiGHS DSE fork: tag ${TAG} -> ${PREFIX} (jobs ${JOBS})"
git clone --quiet --branch "${TAG}" --depth 1 \
  https://github.com/marcelomatus/HiGHS.git "${WORK}/highs"

cmake -S "${WORK}/highs" -B "${WORK}/build" \
  -DCMAKE_BUILD_TYPE=Release -DFAST_BUILD=ON -DHIPO=ON \
  -DCMAKE_INSTALL_PREFIX="${PREFIX}"
cmake --build "${WORK}/build" -j "${JOBS}"
cmake --install "${WORK}/build"

rm -rf "${WORK}"
echo ">> installed. Configure gtopt with:"
echo "     cmake -DGTOPT_HIGHS_DSE=ON ..."
echo "   and activate per case with carry_over_dse_weights_when_adding_rows = true"
echo "   in solvers/highs_warmstart.opts (see docs/usage.md)."
