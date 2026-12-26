#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# Smoke-test a gtopt binary release tarball in a clean directory:
#   - the tree resolves all shared libraries with an empty LD_LIBRARY_PATH,
#   - `gtopt --version` reports the expected version (exactly X.Y.Z, with
#     no git revision, when GTOPT_SMOKE_EXACT_VERSION=1: a clean build of
#     the release tag),
#     and its "LP solver libraries:" block names the HiGHS build: the
#     fork tag, the fork githash and HiPO,
#   - `gtopt --solvers` lists HiGHS, CLP and CBC,
#   - the bundled c0 example solves to optimality with HiGHS,
#     matching the reference objective,
#   - and again with `algorithm: barrier`, `barrier_solver: hipo`: the
#     tarball ships HiPO (lib/libhighs_extras.so, OpenBLAS linked in),
#     gtopt logs "HiGHS barrier: HiPO (parallel interior point)", HiGHS's
#     own log says "Running HiPO", and the objective matches.
#     GTOPT_SMOKE_HIPO=0 skips this check (a package built from a HiGHS
#     without HiPO).
#   - the bundled lib/libhighs.so.1 is the gtopt HiGHS fork pinned in
#     tools/highs_pin.sh (gtopt-community/HiGHS-dse): it carries the fork
#     commit's githash and the fork's DSE carry-over option, i.e. no
#     upstream HiGHS was packaged.  GTOPT_SMOKE_HIGHS_FORK=0 skips it.
#
# Run it in a clean container (ubuntu:24.04, debian:13: only glibc,
# OpenSSL 3, python3, zstd) to prove that the bundled libraries are enough;
# release.yml does.
#
# Usage: tools/release/smoke_test.sh <gtopt-X.Y.Z-linux-x86_64.tar.zst> X.Y.Z

set -euo pipefail
ulimit -c unlimited || true

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
tarball=$(readlink -f "$1")
version=$2
name=$(basename "$tarball")
name=${name%.tar.zst}
name=${name%.tar.gz}

work=$(mktemp -d "${TMPDIR:-/tmp}/gtopt-smoke-XXXXXX")
trap 'rm -rf "$work"' EXIT
cd "$work"
case $tarball in
  *.tar.zst) zstd -dc "$tarball" | tar -xf - ;;
  *.tar.gz) tar -xzf "$tarball" ;;
  *) echo "unsupported archive: $tarball" >&2; exit 1 ;;
esac
root="$work/$name"
gtopt="$root/bin/gtopt"

# A minimal environment: no LD_LIBRARY_PATH, no GTOPT_* overrides.
clean_env=(env -i HOME="$work" PATH=/usr/bin:/bin TMPDIR="$work")

echo "== ldd"
for elf in "$gtopt" "$root"/lib/gtopt/plugins/*.so; do
  if "${clean_env[@]}" ldd "$elf" | grep 'not found'; then
    echo "FAIL: unresolved libraries in $elf" >&2
    exit 1
  fi
done
echo "all libraries resolve"

if [[ ${GTOPT_SMOKE_HIGHS_FORK:-1} == 1 ]]; then
  echo "== bundled HiGHS is the pinned gtopt fork"
  # shellcheck source=tools/highs_pin.sh
  . "$here/../highs_pin.sh"
  lib="$root/lib/libhighs.so.1"
  [[ -e $lib ]] || { echo "FAIL: lib/libhighs.so.1 not packaged" >&2; exit 1; }
  # HiGHS embeds `git describe --always` of its source (highsGithash()):
  # the 9-character commit in gtopt's builds (build_highs_hipo.sh drops
  # the tag), the tag name in a build that kept it.
  if ! grep -aqF "${HIGHS_FORK_COMMIT:0:9}" "$lib" &&
    ! grep -aqF "$HIGHS_FORK_TAG" "$lib"; then
    echo "FAIL: lib/libhighs.so.1 is not $HIGHS_FORK_TAG (no githash ${HIGHS_FORK_COMMIT:0:9})" >&2
    exit 1
  fi
  grep -aqF carry_over_dse_weights_when_adding_rows "$lib" || {
    echo "FAIL: lib/libhighs.so.1 lacks the DSE fork options (upstream HiGHS?)" >&2
    exit 1
  }
  echo "libhighs.so.1 is $HIGHS_FORK_TAG (${HIGHS_FORK_COMMIT:0:9})"
fi

echo "== gtopt --version"
out=$("${clean_env[@]}" "$gtopt" --version)
echo "$out"
grep -q "$version" <<<"$out" || { echo "FAIL: version $version not reported" >&2; exit 1; }
# The first line is the version; the next ones report the run-time checks.
first_line=${out%%$'\n'*}
if [[ ${GTOPT_SMOKE_EXACT_VERSION:-} == 1 && $first_line != "$version" ]]; then
  echo "FAIL: expected exactly '$version' from a release-tag build, got '$first_line'" >&2
  exit 1
fi
# The solver-library block names the HiGHS build:
#   highs      HiGHS 1.16.1 (gtopt-community/HiGHS-dse gtopt-1.16.1-dse.9,
#              githash 524937470, HiPO)
highs_line=$(grep -E '^  highs +HiGHS ' <<<"$out" || true)
[[ -n $highs_line ]] || { echo "FAIL: --version has no HiGHS library line" >&2; exit 1; }
if [[ ${GTOPT_SMOKE_HIGHS_FORK:-1} == 1 ]]; then
  grep -qF "gtopt-community/HiGHS-dse $HIGHS_FORK_TAG," <<<"$highs_line" || {
    echo "FAIL: --version does not name the fork $HIGHS_FORK_TAG: $highs_line" >&2
    exit 1
  }
  grep -qF "githash ${HIGHS_FORK_COMMIT:0:9}" <<<"$highs_line" ||
    grep -qF "githash $HIGHS_FORK_TAG" <<<"$highs_line" || {
    echo "FAIL: --version HiGHS githash is not ${HIGHS_FORK_COMMIT:0:9}: $highs_line" >&2
    exit 1
  }
fi
if [[ ${GTOPT_SMOKE_HIPO:-1} == 1 && $highs_line != *", HiPO)" ]]; then
  echo "FAIL: --version reports HiGHS without HiPO: $highs_line" >&2
  exit 1
fi

# --version and --solvers open HiGHS, then CLP/CBC (osi): no plugin may
# fail to load after another one (a shared libopenblas.so.0 of HiPO used
# to break the system liblapack.so.3 of the osi plugin).  The loader
# reports it on stdout or stderr: check both, whatever the exit code.
no_plugin_failure() {  # no_plugin_failure LABEL ARGS...
  local label=$1 all
  shift
  all=$("${clean_env[@]}" "$gtopt" "$@" 2>&1 || true)
  if grep -q 'Failed to load plugin' <<<"$all"; then
    echo "FAIL: $label could not load every plugin:" >&2
    grep 'Failed to load plugin' <<<"$all" >&2
    exit 1
  fi
}
no_plugin_failure "gtopt --version" --version

echo "== gtopt --solvers"
out=$("${clean_env[@]}" "$gtopt" --solvers 2>&1)
echo "$out"
no_plugin_failure "gtopt --solvers" --solvers
for s in highs clp cbc; do
  grep -qiw "$s" <<<"$out" || { echo "FAIL: solver $s not listed" >&2; exit 1; }
done
for s in cplex gurobi mindopt cuopt; do
  if compgen -G "$root/lib/gtopt/plugins/*$s*" >/dev/null; then
    echo "FAIL: commercial plugin $s packaged" >&2
    exit 1
  fi
done

expected=23163.424133184093
check_objective() {
  python3 - "$1" "$expected" <<'EOF'
import csv, sys
with open(sys.argv[1], newline="", encoding="utf-8") as f:
    rows = list(csv.DictReader(f))
assert rows and rows[0]["status_name"] == "optimal", rows
obj, ref = float(rows[0]["obj_value"]), float(sys.argv[2])
assert abs(obj - ref) <= 1e-6 * abs(ref), (obj, ref)
print(f"objective {obj} matches reference {ref}")
EOF
}
# HiGHS only (release smoke solves never use CLP).
echo "== solve c0 with highs"
cp -r "$root/share/gtopt/examples/c0" "$work/c0"
(cd "$work/c0" &&
  "${clean_env[@]}" "$gtopt" system_c0.json --solver highs \
    --set output_directory=out)
cat "$work/c0/out/solution.csv"
check_objective "$work/c0/out/solution.csv"

if [[ ${GTOPT_SMOKE_HIPO:-1} == 1 ]]; then
  echo "== solve c0 with HiGHS barrier on HiPO"
  [[ -e $root/lib/libhighs_extras.so ]] ||
    { echo "FAIL: lib/libhighs_extras.so not packaged: no HiPO" >&2; exit 1; }
  # OpenBLAS is linked into libhighs_extras.so, never loaded as a shared
  # libopenblas.so.0 (that soname clashes with the distro OpenBLAS).
  if readelf -d "$root/lib/libhighs_extras.so" | grep -q 'NEEDED.*\[libopenblas'; then
    echo "FAIL: lib/libhighs_extras.so needs a shared libopenblas (must be linked in)" >&2
    exit 1
  fi
  hipo_dir="$work/c0-hipo"
  cp -r "$root/share/gtopt/examples/c0" "$hipo_dir"
  rc=0
  (cd "$hipo_dir" &&
    "${clean_env[@]}" "$gtopt" system_c0.json --solver highs \
      --set solver_options.algorithm=barrier \
      --set solver_options.barrier_solver=hipo \
      --set solver_options.log_mode=detailed \
      --set output_directory=out) >"$work/hipo.out" 2>&1 || rc=$?
  hipo_fail() {
    echo "FAIL: $*" >&2
    tail -n 40 "$work/hipo.out" >&2
    exit 1
  }
  ((rc == 0)) || hipo_fail "gtopt exited $rc"
  # gtopt's own lines: the console and the run log (out/logs/gtopt_*.log).
  glog=("$work/hipo.out")
  for f in "$hipo_dir"/out/logs/gtopt_*.log; do
    [[ -e $f ]] && glog+=("$f")
  done
  if grep -q 'HiPO is NOT available' "${glog[@]}"; then
    hipo_fail "the HiGHS plugin reports no HiPO: barrier ran on the serial IPX"
  fi
  grep -q 'HiGHS barrier: HiPO (parallel interior point)' "${glog[@]}" ||
    hipo_fail "no 'HiGHS barrier: HiPO' line: was the barrier path taken?"
  grep -rlq --include='*.log' 'Running HiPO' "$hipo_dir" ||
    hipo_fail "no HiGHS solver log has 'Running HiPO'"
  cat "$hipo_dir/out/solution.csv"
  check_objective "$hipo_dir/out/solution.csv"
  echo "HiPO ran"
fi
echo "SMOKE TEST PASSED"
