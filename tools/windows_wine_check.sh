#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# Validate a MinGW-w64 cross build of gtopt (gtopt.exe, gtoptTests.exe,
# the HiGHS plugin DLL) under Wine on Linux.
#
# What it runs (docs/design/windows-port.md, "Validating under Wine"):
#   1. gtopt.exe --version and --solvers (plugin discovery + loading:
#      LoadLibraryExW, GetModuleFileNameW, the in-process solver probe);
#   2. a solve of an IEEE case with --solver highs, CSV output, and the
#      objective compared with a Linux gtopt (when one is given/found);
#   3. gtoptTests.exe: the platform tests, then a fast subset.
#
# Usage:
#   tools/windows_wine_check.sh -B <win-build-dir> [options]
#
# Options:
#   -B DIR           the cross build dir (has standalone/gtopt.exe)
#   --sysroot DIR    MSYS2 ucrt64 tree with the runtime DLLs
#                    (default: $GTOPT_MSYS2_SYSROOT, else the newest
#                    ~/.local/opt/msys2-ucrt64-*/ucrt64)
#   --linux-gtopt F  Linux gtopt for the objective comparison
#                    (default: $GTOPT_BIN, else <repo>/build/standalone/gtopt)
#   --case FILE      planning JSON to solve (default cases/ieee_9b_ori)
#   --tests LIST     extra gtoptTests -tc filter
#                    (default '*json*,*output*,*atomic*')
#   --skip-tests     do not run gtoptTests.exe
#   --keep           keep the work dir (default: removed on success)
#
# WINEPREFIX defaults to ~/tmp/wineprefix-gtopt; a prefix inside the
# checkout is refused.  Nothing here has a timeout: a solve runs to its
# end (Ctrl-C stops the script).
#
# Exit status: 0 when every step passed, 1 otherwise, 2 on bad usage.

set -uo pipefail
ulimit -c unlimited

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)

build=""
sysroot="${GTOPT_MSYS2_SYSROOT:-}"
linux_gtopt="${GTOPT_BIN:-}"
case_json="$repo/cases/ieee_9b_ori/ieee_9b_ori.json"
tests_filter='*json*,*output*,*atomic*'
run_tests=1
keep=0

usage() {
  sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    -B) build="$2"; shift 2 ;;
    --sysroot) sysroot="$2"; shift 2 ;;
    --linux-gtopt) linux_gtopt="$2"; shift 2 ;;
    --case) case_json="$2"; shift 2 ;;
    --tests) tests_filter="$2"; shift 2 ;;
    --skip-tests) run_tests=0; shift ;;
    --keep) keep=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "windows_wine_check: unknown argument '$1'" >&2; exit 2 ;;
  esac
done

die() { echo "windows_wine_check: $*" >&2; exit 2; }

[[ -n "$build" ]] || die "-B <win-build-dir> is required"
build=$(cd "$build" 2>/dev/null && pwd) || die "no build dir '$build'"
gtopt_exe="$build/standalone/gtopt.exe"
tests_exe="$build/test/gtoptTests.exe"
[[ -f "$gtopt_exe" ]] || die "missing $gtopt_exe"
# The plugins' imports must sit next to the executables (LoadLibraryExW
# with LOAD_LIBRARY_SEARCH_* flags never searches PATH): built by the
# gtopt_windows_runtime_dlls_<target> targets (cmake_local/WindowsRuntimeDlls).
[[ -f "$build/standalone/libstdc++-6.dll" ]] \
  || die "no runtime DLLs next to gtopt.exe: build the target" \
         "gtopt_windows_runtime_dlls_gtoptStandalone"

if [[ -z "$sysroot" ]]; then
  for d in "$HOME"/.local/opt/msys2-ucrt64-*/ucrt64; do
    [[ -d "$d" ]] && sysroot="$d"
  done
fi
[[ -d "$sysroot/bin" ]] || die "no MSYS2 ucrt64 sysroot (--sysroot)"

if [[ -z "$linux_gtopt" && -x "$repo/build/standalone/gtopt" ]]; then
  linux_gtopt="$repo/build/standalone/gtopt"
fi
# Absolute: the Linux solve runs from the work dir.
[[ -n "$linux_gtopt" ]] && linux_gtopt=$(realpath -m "$linux_gtopt")

command -v wine >/dev/null || die "wine not found (apt install wine wine64)"
command -v winepath >/dev/null || die "winepath not found"
command -v python3 >/dev/null || die "python3 not found"

export WINEPREFIX="${WINEPREFIX:-$HOME/tmp/wineprefix-gtopt}"
case "$(realpath -m "$WINEPREFIX")/" in
  "$repo"/*) die "WINEPREFIX must not be inside the checkout ($WINEPREFIX)" ;;
esac
export WINEDEBUG="${WINEDEBUG:--all}"
export WINEARCH=win64
mkdir -p "$WINEPREFIX"
if [[ ! -f "$WINEPREFIX/system.reg" ]]; then
  echo "== creating WINEPREFIX $WINEPREFIX"
  wineboot -i >/dev/null 2>&1 || die "wineboot failed"
fi
# One persistent wineserver for the whole check, started with its output
# detached.  Otherwise the wineserver / services that the first `wine`
# of a step spawns inherit that step's stdout; a pipe there (`| tee`)
# then never sees EOF and the step hangs after the program has exited.
# Debian/Ubuntu keep wineserver out of PATH (/usr/lib/<triplet>/wine/).
wineserver_bin="${WINESERVER:-$(command -v wineserver || true)}"
if [[ -z "$wineserver_bin" ]]; then
  for c in /usr/lib/*/wine/wineserver /usr/lib/wine/wineserver \
           /usr/lib/wine/wineserver64 /opt/wine*/bin/wineserver; do
    [[ -x "$c" ]] && { wineserver_bin=$c; break; }
  done
fi
[[ -n "$wineserver_bin" ]] || die "wineserver not found (set WINESERVER)"
export WINESERVER="$wineserver_bin"
"$wineserver_bin" -p >/dev/null 2>&1 </dev/null
trap '"$wineserver_bin" -k >/dev/null 2>&1' EXIT

# PATH for the executables' own imports, as a fallback to the staged
# copies.  The solver plugins are NOT put on the path: gtopt finds them
# in the build-tree plugin dir, as on a real install.
dll_dirs=("$sysroot/bin")
while IFS= read -r -d '' d; do
  dll_dirs+=("$d")
done < <(find "$build/_deps" -maxdepth 2 -name '*.dll' -printf '%h\0' \
           | sort -zu)
winpath=""
for d in "${dll_dirs[@]}"; do
  winpath+="$(winepath -w "$d" 2>/dev/null);"
done
export WINEPATH="${winpath%;}"

work=$(mktemp -d -p "${TMPDIR:-$HOME/tmp}" gtopt-wine-check-XXXX)
fails=0
results=()

step() {  # step <name> <rc>
  if [[ "$2" -eq 0 ]]; then
    results+=("PASS  $1")
  else
    results+=("FAIL  $1 (rc=$2)")
    fails=$((fails + 1))
  fi
}

echo "== gtopt.exe --version"
wine "$gtopt_exe" --version > "$work/version.log" 2>&1
rc=$?
cat "$work/version.log"
step "gtopt.exe --version" "$rc"

echo "== gtopt.exe --solvers"
wine "$gtopt_exe" --solvers > "$work/solvers.log" 2>&1
rc=$?
cat "$work/solvers.log"
if [[ $rc -eq 0 ]] && ! grep -qi 'highs' "$work/solvers.log"; then
  echo "highs not listed" >&2
  rc=1
fi
step "gtopt.exe --solvers lists highs" "$rc"

# Objective of a CSV solution.csv (read with the csv module).
objective_of() {
  python3 -I - "$1" <<'PY'
import csv
import sys

with open(sys.argv[1], newline="", encoding="utf-8") as fh:
    rows = list(csv.DictReader(fh))
print(sum(float(r["obj_value"]) for r in rows))
PY
}

solve() {  # solve <runner...>; output in $out_dir
  "$@" --solver highs "$case_arg" \
    --set "output_directory=$out_arg" --output-format csv
}

case_name=$(basename "$case_json" .json)
echo "== solve $case_name with highs under Wine"
out_dir="$work/win-$case_name"
mkdir -p "$out_dir"
case_arg=$(winepath -w "$case_json")
out_arg=$(winepath -w "$out_dir")
(cd "$work" && solve wine "$gtopt_exe") > "$work/solve-win.log" 2>&1
rc=$?
tail -n 5 "$work/solve-win.log"
win_obj=""
if [[ $rc -eq 0 && -f "$out_dir/solution.csv" ]]; then
  win_obj=$(objective_of "$out_dir/solution.csv") || rc=1
elif [[ $rc -eq 0 ]]; then
  echo "no solution.csv in $out_dir" >&2
  rc=1
fi
step "solve $case_name (Wine, highs): obj=${win_obj:-?}" "$rc"

if [[ -n "$linux_gtopt" && -x "$linux_gtopt" && -n "$win_obj" ]]; then
  echo "== solve $case_name with highs on Linux ($linux_gtopt)"
  out_dir="$work/linux-$case_name"
  mkdir -p "$out_dir"
  case_arg="$case_json"
  out_arg="$out_dir"
  (cd "$work" && solve "$linux_gtopt") > "$work/solve-linux.log" 2>&1
  rc=$?
  lin_obj=""
  if [[ $rc -eq 0 && -f "$out_dir/solution.csv" ]]; then
    lin_obj=$(objective_of "$out_dir/solution.csv") || rc=1
  fi
  if [[ $rc -eq 0 ]]; then
    python3 -I -c '
import math, sys
a, b = float(sys.argv[1]), float(sys.argv[2])
sys.exit(0 if math.isclose(a, b, rel_tol=1e-9, abs_tol=1e-9) else 1)
' "$win_obj" "$lin_obj"
    rc=$?
  fi
  step "objective Wine $win_obj == Linux ${lin_obj:-?}" "$rc"
else
  results+=("SKIP  objective vs Linux (no Linux gtopt; --linux-gtopt)")
fi

if [[ $run_tests -eq 1 ]]; then
  if [[ -f "$tests_exe" ]]; then
    for filter in '*platform*' "$tests_filter"; do
      echo "== gtoptTests.exe -tc='$filter'"
      (cd "$work" && wine "$tests_exe" "-tc=$filter" --no-intro) \
        > "$work/tests.log" 2>&1
      rc=$?
      grep -E '^\[doctest\] (test cases|assertions|Status)' "$work/tests.log"
      [[ $rc -eq 0 ]] || grep -E 'ERROR|FATAL|CHECK' "$work/tests.log" \
        | head -n 40
      cp "$work/tests.log" "$work/tests-${filter//[^A-Za-z0-9]/_}.log"
      step "gtoptTests.exe -tc='$filter'" "$rc"
    done
  else
    results+=("SKIP  gtoptTests.exe (not built)")
  fi
fi

echo
echo "== summary ($WINEPREFIX)"
printf '%s\n' "${results[@]}"
if [[ $fails -eq 0 && $keep -eq 0 ]]; then
  rm -rf "${work:?}"
else
  echo "work dir kept: $work"
fi
[[ $fails -eq 0 ]]
