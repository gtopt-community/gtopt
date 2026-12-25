#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# Validation of the sealed gtopt (docs/security/sealed-install.md).
#
# Leg 1, default sealed variant (verified dynamic plugins): a normal
# dynamic build in its own dir, relinked with tools/relink_sealed.sh
# (refuses any compile), installed with libhighs.so.1 hashed into the
# manifest, then:
#   a. the sealed doctests (test_sealed_loader.cpp, test_sealed_mode.cpp);
#   (configured like the release: HiGHS only, no COIN-OR or other plugin)
#   b. --solvers lists HiGHS as a verified plugin, a plugin planted
#      through $GTOPT_PLUGIN_DIR is never loaded;
#   c. IEEE 9-bus solves with HiGHS;
#   d. a modified plugin (one byte appended) and an unlisted plugin are
#      refused; a group-writable plugin is refused;
#   (b-d opt out of the signature with GTOPT_SEALED_REQUIRE_SIGNATURE=0:
#   the manifest of this local install is unsigned)
#   e. an unsigned manifest refuses every plugin by default and with
#      GTOPT_SEALED_REQUIRE_SIGNATURE=1 (#1214 H11);
#   f. the release packaging path, tools/package_sealed_release.sh (every
#      built plugin + the libraries it loads, relink-only check,
#      publication gate, nothing unlisted, --solvers from the installed
#      tree, a smoke solve per solver, .tar.zst), then the same build
#      packaged with --site (GTOPT_SEALED_PUBLISH=OFF).
#
# Leg 2, static site variant: builds the pinned static dependencies,
# configures + builds gtopt with -DGTOPT_STATIC_BUILD=ON, then runs:
#   1. the sealed ctests (licence gate, static ELF, built-in solvers,
#      refused plugin dir) and the sealed doctests;
#   2. the small e2e cases on the static binary with built-in HiGHS
#      (smoke solves never use CLP);
#   3. cmake --install + gtopt --verify-binary + SBOM check;
#   4. the sealed Python install e2e (plp2gtopt, run_gtopt on IEEE 9-bus,
#      tamper -> refusal) and, with --slow, IEEE 118-bus.
#
#   tools/check_sealed_build.sh --work DIR [-j N] [--slow] [--cc gcc-15 --cxx g++-15]
#                               [--only dynamic|static]
#
# Needs: the static COIN-OR archives (coinor-libcbc-dev), libgfortran.a,
# static libsodium / zstd / boost_container / jemalloc_pic, network (Arrow
# + HiGHS sources, the locked Python wheels; GTOPT_SEALED_WHEELHOUSE for an
# offline wheel directory) and uv.  Exit status: 0 = every step passed.
set -euo pipefail
ulimit -c unlimited
umask 022  # a sealed gtopt refuses group-writable install files and dirs

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
src=$(cd -- "$here/.." && pwd)
work="" jobs=8 slow=0 cc=gcc-15 cxx=g++-15 only=""
while [ $# -gt 0 ]; do
  case "$1" in
    --work) work=$2; shift 2 ;;
    -j) jobs=$2; shift 2 ;;
    --slow) slow=1; shift ;;
    --cc) cc=$2; shift 2 ;;
    --cxx) cxx=$2; shift 2 ;;
    --only) only=$2; shift 2 ;;
    -h | --help) sed -n '3,38p' "$0"; exit 0 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done
[ -n "$work" ] || { echo "--work DIR is required" >&2; exit 2; }
mkdir -p "$work"
work=$(cd -- "$work" && pwd)
chmod go-w "$work"
deps=$work/deps build=$work/build prefix=$work/install
export TMPDIR=${TMPDIR:-$work/tmp}
mkdir -p "$TMPDIR"
say() { printf '\n== %s\n' "$*"; }

# ---------------------------------------------------------------------------
# Leg 1: default sealed variant (dynamic build, verified plugins)
# ---------------------------------------------------------------------------
dyn_build=$work/build-dynamic dyn_prefix=$work/install-dynamic
if [ "$only" != static ]; then
  # A sealed gtopt refuses plugins below a directory that group/others
  # may write (a root-owned sticky dir such as /tmp is fine).
  d=$work
  while [ "$d" != / ]; do
    read -r mode uid < <(stat -c '%a %u' "$d")
    if [ $(( 8#$mode & 8#022 )) -ne 0 ] &&
       ! { [ "$uid" = 0 ] && [ $(( 8#$mode & 8#1000 )) -ne 0 ]; }; then
      echo "--work $work: $d is writable by group/others (mode $mode);" \
           "a sealed gtopt refuses plugins below it -- use another dir" >&2
      exit 2
    fi
    d=$(dirname "$d")
  done
  say "dynamic build (normal configuration) -> $dyn_build"
  cmake -S "$src/all" -B "$dyn_build" -G Ninja -DCMAKE_BUILD_TYPE=CIFast \
    -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" \
    -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
    -DGTOPT_BUILD_WEBSERVICE=OFF -DGTOPT_BUILD_GUISERVICE=OFF \
    -DCMAKE_DISABLE_FIND_PACKAGE_COIN=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_CPLEX=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_MindOpt=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_Gurobi=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_CuOpt=ON -DGTOPT_DISABLE_CUOPT=ON \
    -DGTOPT_DISABLE_SCIP=ON -DGTOPT_DISABLE_IPOPT=ON \
    -DGTOPT_SPARSE_LU_KLU=OFF -DGTOPT_SPARSE_LU_SUPERLU=OFF
  # (HiGHS only, as the published sealed asset)
  cmake --build "$dyn_build" -j "$jobs"

  say "sealed doctests (normal build, sealed mode forced per test)"
  "$dyn_build/test/gtoptTests" -tc='*ealed*,*uiltin*'

  say "relink sealed (no compile) + install"
  highs_lib=$(sed -n 's/^HIGHS_LIBRARY:[A-Z]*=//p' "$dyn_build/CMakeCache.txt" | head -n1)
  extra=()
  if [ -n "$highs_lib" ] && [ -e "$(dirname "$highs_lib")/libhighs.so.1" ]; then
    extra=(--extra-lib "$(dirname "$highs_lib")/libhighs.so.1")
  fi
  rm -rf "$dyn_prefix"
  "$here/relink_sealed.sh" -B "$dyn_build" --prefix "$dyn_prefix" "${extra[@]}"
  chmod -R go-w "$dyn_prefix"
  plugins=$dyn_prefix/lib/gtopt/plugins
  # This install's manifest is unsigned (no release key here): b-d check
  # the plugin verification itself, so they opt out of the signature a
  # sealed install requires by default (#1214 H11); e checks the refusal.
  export GTOPT_SEALED_REQUIRE_SIGNATURE=0

  say "installed sealed gtopt: verified plugins, planted plugin dir ignored"
  planted=$work/planted && rm -rf "$planted" && mkdir -p "$planted"
  cp "$plugins/libgtopt_solver_highs.so" "$planted/libgtopt_solver_planted.so"
  out=$(GTOPT_PLUGIN_DIR=$planted "$dyn_prefix/bin/gtopt" --solvers 2>&1)
  printf '%s\n' "$out"
  grep -q 'highs' <<< "$out"
  # shellcheck disable=SC2016  # a literal $ in the log text
  if grep -v 'ignoring \$GTOPT_PLUGIN_DIR' <<< "$out" | grep -q 'planted'; then
    echo "FAIL: the planted plugin was looked at" >&2; exit 1
  fi
  if grep -q '\[sealed build\]' <<< "$out"; then
    echo "FAIL: a sealed refusal in a clean install" >&2; exit 1
  fi
  dsolve() {  # $1 = output dir, $2 = solver
    rm -rf "$1" && cp -r "$src/cases/ieee_9b" "$1" && rm -rf "$1/output"
    "$dyn_prefix/bin/gtopt" --solver "$2" "$1/ieee_9b.json" -d "$1/output"
    test -s "$1/output/solution.csv"
  }
  dsolve "$work/dyn_highs" highs

  say "tampered / unlisted / loose-mode plugins are refused"
  refused() {  # $1 = label; expects a sealed refusal from --solvers
    local o
    o=$("$dyn_prefix/bin/gtopt" --solvers 2>&1 || true)
    if ! grep -q '\[sealed build\]' <<< "$o"; then
      printf '%s\n' "$o" >&2
      echo "FAIL ($1): no sealed refusal" >&2
      exit 1
    fi
    echo "refused as expected: $1"
  }
  hp=$plugins/libgtopt_solver_highs.so
  cp "$hp" "$work/highs.bak"
  printf 'x' >> "$hp"
  refused "modified plugin"
  cp "$work/highs.bak" "$hp" && chmod 0644 "$hp"
  cp "$hp" "$plugins/libgtopt_solver_unlisted.so"
  refused "unlisted plugin"
  rm -f "$plugins/libgtopt_solver_unlisted.so"
  chmod g+w "$hp"
  refused "group-writable plugin"
  chmod g-w "$hp"
  unset GTOPT_SEALED_REQUIRE_SIGNATURE
  for req in default 1; do
    if [ "$req" = default ]; then
      o=$("$dyn_prefix/bin/gtopt" --solvers 2>&1 || true)
    else
      o=$(GTOPT_SEALED_REQUIRE_SIGNATURE=$req "$dyn_prefix/bin/gtopt" --solvers 2>&1 || true)
    fi
    if ! grep -q 'requires one verified' <<< "$o" ||
      ! grep -q 'GTOPT_SEALED_REQUIRE_SIGNATURE=0' <<< "$o"; then
      printf '%s\n' "$o" >&2
      echo "FAIL: an unsigned manifest was accepted (REQUIRE_SIGNATURE $req)" >&2
      exit 1
    fi
  done
  say "release packaging path (tools/package_sealed_release.sh, as release.yml)"
  rm -rf "$work/dist-sealed" "$work/stage-sealed"
  # The shared spdlog CPM builds (soname file, as release.yml ships it).
  spdlog_so=$(find "$dyn_build" -regextype posix-extended \
    -regex '.*/libspdlog\.so\.[0-9]+\.[0-9]+' | head -n1)
  rt=()
  if [ -n "$spdlog_so" ]; then rt=(--runtime-lib "$spdlog_so"); fi
  "$here/package_sealed_release.sh" --build-dir "$dyn_build" \
    --name gtopt-check-linux-x86_64-sealed --out "$work/dist-sealed" \
    --stage "$work/stage-sealed" "${rt[@]}"
  test -s "$work/dist-sealed/gtopt-check-linux-x86_64-sealed.tar.zst"
  say "on-demand site package (--site, GTOPT_SEALED_PUBLISH=OFF)"
  "$here/package_sealed_release.sh" --site --build-dir "$dyn_build" \
    --name gtopt-check-linux-x86_64-sealed-site --out "$work/dist-sealed" \
    --stage "$work/stage-sealed" "${rt[@]}"
  test -s "$work/dist-sealed/gtopt-check-linux-x86_64-sealed-site.tar.zst"
  say "sealed dynamic variant: all checks passed"
fi
[ "$only" = dynamic ] && exit 0

# ---------------------------------------------------------------------------
# Leg 2: static site variant
# ---------------------------------------------------------------------------
say "static dependencies -> $deps"
[ -f "$deps/lib/libarrow.a" ] && [ -f "$deps/lib/libhighs.a" ] ||
  "$here/build_sealed_deps.sh" --prefix "$deps" --work "$work/depswork" \
    --cc "$cc" --cxx "$cxx" -j "$jobs"

say "configure (GTOPT_STATIC_BUILD=ON)"
slow_flag=OFF
[ "$slow" = 1 ] && slow_flag=ON
cmake -S "$src/all" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=CIFast \
  -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
  -DGTOPT_STATIC_BUILD=ON -DCMAKE_PREFIX_PATH="$deps" \
  -DGTOPT_BUILD_INTEGRATION_TESTS=ON -DGTOPT_SLOW_TESTS="$slow_flag" \
  -DGTOPT_BUILD_WEBSERVICE=OFF -DGTOPT_BUILD_GUISERVICE=OFF

say "build"
cmake --build "$build" -j "$jobs"

cd "$build"
say "sealed ctests + doctests"
ctest --output-on-failure -R 'gtopt_sealed|licence_gate'
./test/gtoptTests -tc='*ealed*,*uiltin*'

# Smoke solves use HiGHS only (CLP is listed, never used to solve).
say "e2e on the static binary: built-in HiGHS"
GTOPT_SOLVER=highs ctest --output-on-failure -j "$jobs" \
  -R '^e2e_(ieee_4b_ori|ieee_9b_ori|ieee_9b|ieee_14b_ori|ieee_14b|c0)_'

say "install + --verify-binary + SBOM"
rm -rf "$prefix"
cmake --install "$build" --prefix "$prefix"
"$prefix/bin/gtopt" --solvers
solve() {  # solve IEEE 9-bus with the installed binary; $1 = output dir
  rm -rf "$1" && cp -r "$src/cases/ieee_9b" "$1" && rm -rf "$1/output"
  "$prefix/bin/gtopt" --verify-binary "$1/ieee_9b.json" -d "$1/output"
}
solve "$work/run_ok"
test -s "$work/run_ok/output/solution.csv"
test -s "$prefix/share/gtopt/gtopt.cdx.json"
python3 -I -c '
import json, sys
doc = json.load(open(sys.argv[1]))
props = {p["name"]: p["value"] for p in doc["metadata"]["component"]["properties"]}
assert props["gtopt:sealed_build"] == "true", props
assert props["gtopt:external_code_loading"].startswith("verified"), props
print("SBOM:", props["gtopt:linkage"], props["gtopt:builtin_solvers"])
' "$prefix/share/gtopt/gtopt.cdx.json"
grep -q 'gtopt.cdx.json' "$prefix/share/gtopt/install-SHA256SUMS"
# A modified binary is refused: an installed sealed build verifies itself
# at every run, even without --verify-binary.
cp "$prefix/bin/gtopt" "$work/gtopt.bak"
printf 'x' >> "$prefix/bin/gtopt"
rm -rf "$work/run_bad" && cp -r "$src/cases/ieee_9b" "$work/run_bad"
if "$prefix/bin/gtopt" "$work/run_bad/ieee_9b.json" -d "$work/run_bad/output" \
    > "$work/tamper.log" 2>&1; then
  echo "FAIL: a modified sealed binary ran" >&2
  exit 1
fi
cp "$work/gtopt.bak" "$prefix/bin/gtopt"

say "sealed Python install e2e (driving the installed static gtopt)"
cd "$src/scripts"
GTOPT_SEALED_E2E=1 GTOPT_BIN="$prefix/bin/gtopt" \
  GTOPT_SEALED_E2E_LARGE=$([ "$slow" = 1 ] && echo 1 || echo "") \
  python3 -m pytest -q -p no:cacheprovider -n 0 -m wheel \
  gtopt_sealed/tests/test_e2e_sealed.py

say "sealed build: all checks passed"
