#!/usr/bin/env bash
# Arm a local install of the gtopt HiGHS DSE fork, the HiGHS gtopt uses
# (public, MIT: https://github.com/gtopt-community/HiGHS-dse).
#
#   scripts/install-highs-dse.sh [--tag TAG] [--prefix DIR] [--jobs N]
#
# TAG defaults to the tag tools/highs_pin.sh pins, gtopt-<pin>-dse.9, the
# one every gtopt release ships (dse.1: carry-over of dual
# steepest-edge weights when adding rows; dse.2: the same when an
# identical basis is set, both default off in the library; dse.3: the MIP
# user interrupt is forwarded to the inner LP solves; dse.4: adaptive HiPO
# engine; dse.5: crossover from HiPO's point, bounded DSE weights; dse.6:
# primal simplex clean-up after crossover; dse.7: no dual simplex stall on
# infeasible LPs with very large rays; dse.8: gtopt-lu 0.4.0 and the fix
# of a wrong MIP optimum with gtlu_basis; dse.9: no crash when a thread
# that ran HiGHS ends).  A thin wrapper of
# `tools/build_highs_hipo.sh --fork dse.N`: same production recipe
# (Release, shared, FAST_BUILD, -DHIPO=ON -DBUILD_OPENBLAS=ON, g++-15 when
# installed), installed into the prefix (default
# ~/opt/highs-<GTOPT_HIGHS_PIN_VERSION>-dse.N, the prefix FindHiGHS.cmake
# prefers: the newest dse.N with HiPO wins).
#
# ABI note: the fork adds members to HighsOptionsStruct, so it is NOT a
# drop-in libhighs.so for binaries built against upstream headers.  gtopt
# picks it up at configure time (GTOPT_HIGHS_DSE, default ON, or
# -DHIGHS_ROOT_DIR=<prefix>) so headers and library come from the fork.
set -euo pipefail

TAG=""
JOBS=""
PREFIX_OVERRIDE=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --tag) TAG="$2"; shift 2 ;;
    --prefix) PREFIX_OVERRIDE="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    *) echo "usage: $0 [--tag TAG] [--prefix DIR] [--jobs N]" >&2; exit 2 ;;
  esac
done

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# The pin (HIGHS_PIN_VERSION, HIGHS_FORK_TAG): tools/highs_pin.sh.
# shellcheck source=tools/highs_pin.sh
. "${REPO_ROOT}/tools/highs_pin.sh"
PIN="${HIGHS_PIN_VERSION}"
TAG="${TAG:-${HIGHS_FORK_TAG}}"
FORK="${TAG#gtopt-"${PIN}"-}"
if [[ "${FORK}" == "${TAG}" ]]; then
  echo "error: tag ${TAG} is not gtopt-${PIN}-dse.N" >&2
  exit 2
fi
# The pinned fork goes to the prefix of its build recipe (highs_pin.sh).
SUFFIX=""
[[ "${FORK}" == "${HIGHS_FORK}" ]] && SUFFIX="-${HIGHS_RECIPE}"
PREFIX="${PREFIX_OVERRIDE:-${HOME}/opt/highs-${PIN}-${FORK}${SUFFIX}}"

args=(--fork "${FORK}" --prefix "${PREFIX}")
[[ -n "${JOBS}" ]] && args+=(-j "${JOBS}")
bash "${REPO_ROOT}/tools/build_highs_hipo.sh" "${args[@]}"

echo ">> installed. A fresh gtopt configure picks it up (GTOPT_HIGHS_DSE=ON,"
echo "   the default), or pass -DHIGHS_ROOT_DIR=${PREFIX}."
echo "   Activate the DSE carry-over per case with"
echo "   carry_over_dse_weights_when_adding_rows = true"
echo "   in solvers/highs_warmstart.opts (see docs/usage.md)."
