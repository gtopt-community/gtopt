#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# check_hipo_smoke.sh -- prove that a gtopt + HiGHS install runs HiPO
# (HiGHS's parallel interior point) for `algorithm: barrier`, not the
# serial IPX.  HiPO is shipped since gtopt 1.4.0 (BUILDING.md): the
# default barrier of the monolithic method, while SDDP and cascade use IPX
# (internal #1111), so the smoke asks for it with
# solver_options.barrier_solver=hipo.
#
#   tools/check_hipo_smoke.sh GTOPT CASE_DIR [CASE_JSON]
#
# Solves CASE_DIR (default JSON: <dirname>.json) with --solver highs,
# solver_options.algorithm=barrier, barrier_solver=hipo and per-solve
# HiGHS logs, in a scratch
# copy, and requires both
#   * gtopt's one-time plugin line "HiGHS barrier: HiPO (parallel interior
#     point)" (never "HiPO is NOT available"), and
#   * HiGHS's own "Running HiPO" banner in a solver log.
# Prints the objective (solution.csv) for comparison with an IPX run.
# Exit 0 = HiPO ran; 1 = it did not (or the solve failed).
set -euo pipefail

if [ $# -lt 2 ]; then
  echo "usage: $0 GTOPT CASE_DIR [CASE_JSON]" >&2
  exit 2
fi
gtopt=$(readlink -f "$1")
case_dir=$(readlink -f "$2")
case_json=${3:-$(basename "$case_dir").json}

base=${RUNNER_TEMP:-${TMPDIR:-$HOME/tmp}}
mkdir -p "$base"
run=$(mktemp -d -p "$base" gtopt-hipo-smoke.XXXXXX)
trap 'rm -rf "$run"' EXIT
cp -r "$case_dir/." "$run/"
rm -rf "$run/output" "$run/logs"

rc=0
(cd "$run" && "$gtopt" --solver highs \
   --set solver_options.algorithm=barrier \
   --set solver_options.barrier_solver=hipo \
   --set solver_options.log_mode=detailed \
   "$case_json" -d output) > "$run/gtopt.out" 2>&1 || rc=$?
fail() {
  echo "check_hipo_smoke: $*" >&2
  tail -n 40 "$run/gtopt.out" >&2
  exit 1
}
[ "$rc" = 0 ] || fail "gtopt exited $rc"
# gtopt's own log: the console, and the run log (output/logs/gtopt_*.log),
# where info lines of the solve go.
glog=("$run/gtopt.out")
for f in "$run"/output/logs/gtopt_*.log; do
  [ -e "$f" ] && glog+=("$f")
done
if grep -q 'HiPO is NOT available' "${glog[@]}"; then
  fail "the HiGHS plugin reports no HiPO: barrier ran on the serial IPX"
fi
grep -q 'HiGHS barrier: HiPO (parallel interior point)' "${glog[@]}" ||
  fail "no 'HiGHS barrier: HiPO' line: was the barrier path taken?"
hipo_logs=$(grep -rl --include='*.log' 'Running HiPO' "$run" || true)
[ -n "$hipo_logs" ] || fail "no HiGHS solver log has 'Running HiPO'"
test -s "$run/output/solution.csv" || fail "no output/solution.csv"
echo "check_hipo_smoke: HiPO ran ($(wc -l <<< "$hipo_logs") solver log(s))"
echo "check_hipo_smoke: solution.csv:"
cat "$run/output/solution.csv"
