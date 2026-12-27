#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# check_gdb_debuggable.sh -- a gtopt that has loaded its solver plugins
# can be debugged with gdb, live and from a core (1.4.0 regression: the
# race-free plugin load recorded "/proc/self/fd/<n>" as the plugin's
# link-map name; gdb opens that path in ITS OWN process, where the fd is
# its event pipe, and blocked forever).
#
#   tools/check_gdb_debuggable.sh GTOPT  # exit 0 ok, 1 fail, 77 skipped
#                                        # (no gdb, or a sanitizer build)
#
# 1. live: gdb runs `gtopt --solvers` to _exit, prints a backtrace with
#    gtopt's main and the shared library list, and writes a core;
# 2. core: a second gdb loads that core and prints a backtrace.
# Each gdb must finish within GDB_LIMIT seconds.  The limit tells a hang
# (gdb never returns) from a slow run: on a host at full load a healthy one
# took more than 60 s (nightly 2026-12-27).
set -uo pipefail
GDB_LIMIT=300

gtopt=${1:?usage: check_gdb_debuggable.sh GTOPT}
command -v gdb > /dev/null || { echo "check_gdb_debuggable: no gdb, skipped"; exit 77; }
# A sanitizer build maps tens of TB of shadow memory (22 TB for ASan,
# nightly 2026-12-18): gdb's generate-core-file walks it and cannot finish
# in time, so the check would report a hang that is not gtopt's.  The
# check is about plugin link-map names, the same in the plain build.
if command -v readelf > /dev/null \
  && san=$(readelf --dyn-syms -W "$gtopt" 2> /dev/null \
    | grep -oE ' __(asan|tsan|msan|hwasan)_init$' | head -n 1) \
  && [ -n "$san" ]; then
  echo "check_gdb_debuggable: sanitizer build (${san# }), skipped:" \
    "a core of its shadow address space cannot be written in time"
  exit 77
fi
base=${TMPDIR:-$HOME/tmp}
mkdir -p "$base"
work=$(mktemp -d -p "$base" gdb-debuggable.XXXXXX)
trap 'rm -rf "$work"' EXIT
fail=0
ulimit -c unlimited

run_gdb() {  # run_gdb LOG ARGS...: timeout GDB_LIMIT, rc in $rc, seconds in $secs
  local log=$1
  shift
  local t0=$SECONDS
  timeout -k 5 "$GDB_LIMIT" gdb -nx -batch "$@" > "$log" 2>&1 < /dev/null
  rc=$?
  secs=$((SECONDS - t0))
}

run_gdb "$work/live.log" -ex 'set pagination off' -ex 'set confirm off' \
  -ex 'break _exit' -ex run -ex bt -ex 'info sharedlibrary' \
  -ex "generate-core-file $work/gtopt.core" -ex kill \
  --args "$gtopt" --solvers
if [ "$rc" = 124 ] || [ "$rc" = 137 ]; then
  echo "FAIL: live gdb did not finish in ${GDB_LIMIT} s (hung)"; fail=1
elif ! grep -qE '\bmain\b' "$work/live.log"; then
  echo "FAIL: live backtrace has no gtopt main (rc $rc)"; fail=1
else
  echo "ok: live gdb ${secs} s, backtrace with main"
fi
if grep -q 'libgtopt_solver_\|/proc/[0-9]*/fd/' "$work/live.log"; then
  echo "ok: a solver plugin was loaded under gdb"
else
  echo "FAIL: no solver plugin in the shared library list"; fail=1
fi
if grep -q '/proc/self/fd/' "$work/live.log"; then
  echo "FAIL: a link-map name is /proc/self/fd/<n> (gdb resolves it in itself)"
  fail=1
fi

if [ -s "$work/gtopt.core" ]; then
  run_gdb "$work/core.log" -ex 'set pagination off' -ex bt "$gtopt" "$work/gtopt.core"
  if [ "$rc" = 124 ] || [ "$rc" = 137 ]; then
    echo "FAIL: gdb on the core did not finish in ${GDB_LIMIT} s (hung)"; fail=1
  elif ! grep -qE '\bmain\b' "$work/core.log"; then
    echo "FAIL: core backtrace has no gtopt main (rc $rc)"; fail=1
  else
    echo "ok: core gdb ${secs} s, backtrace with main"
  fi
else
  echo "FAIL: gdb wrote no core"; fail=1
fi
if [ "$fail" != 0 ]; then
  for f in "$work"/live.log "$work"/core.log; do
    [ -f "$f" ] && { echo "--- $f"; tail -n 40 "$f"; }
  done
fi
exit "$fail"
