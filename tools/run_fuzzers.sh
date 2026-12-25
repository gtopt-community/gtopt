#!/usr/bin/env bash
# Build the libFuzzer targets in fuzz/ (clang + ASan + UBSan) and run each
# for a fixed time against a persisted corpus.  See fuzz/README.md.
#
#   tools/run_fuzzers.sh [-B BUILD_DIR] [-t SECONDS] [-c CORPUS_ROOT]
#                        [-j JOBS] [--build-only] [--replay] [TARGET...]
#
#   -B  build dir            [$GTOPT_FUZZ_BUILD, else ${TMPDIR:-/tmp}/gtopt-fuzz-build]
#   -t  seconds per target   [60]
#   -c  persisted corpus     [$GTOPT_FUZZ_CORPUS, else ~/.cache/gtopt-fuzz/corpus]
#                            one sub-dir per target; new interesting inputs
#                            are kept there between runs, the committed seeds
#                            in fuzz/corpus/<target> are read-only inputs
#   -j  build jobs           [nproc]
#   --build-only             configure + build, do not fuzz
#   --replay                 only replay the corpora (-runs=0), no mutation
#   TARGET...                subset (default: every target the configured
#                            build defines, gtopt_fuzz_targets.txt; a
#                            fuzz/fuzz_*.cpp left out, e.g. without HiGHS,
#                            is reported and skipped)
#
# Crash / leak / timeout inputs go to <corpus root>/../artifacts/<target>-*.
# Exit code: 0 when no target found a crash, 1 otherwise, 2 on build errors.
#
# Environment: FUZZ_CC / FUZZ_CXX (default: clang-22, else the newest
# clang-N, else clang), GTOPT_FUZZ_CMAKE_ARGS (extra configure arguments,
# e.g. -DHIGHS_ROOT_DIR=...), NICE (default "nice -n 10").
set -uo pipefail

SRC=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${GTOPT_FUZZ_BUILD:-${TMPDIR:-/tmp}/gtopt-fuzz-build}
SECONDS_PER_TARGET=60
CORPUS_ROOT=${GTOPT_FUZZ_CORPUS:-${HOME}/.cache/gtopt-fuzz/corpus}
JOBS=$(nproc)
BUILD_ONLY=0
REPLAY=0
TARGETS=()
while [ $# -gt 0 ]; do
  case "$1" in
    -B) BUILD=$2; shift 2 ;;
    -t) SECONDS_PER_TARGET=$2; shift 2 ;;
    -c) CORPUS_ROOT=$2; shift 2 ;;
    -j) JOBS=$2; shift 2 ;;
    --build-only) BUILD_ONLY=1; shift ;;
    --replay) REPLAY=1; shift ;;
    -h|--help) sed -n '2,28p' "$0"; exit 0 ;;
    -*) echo "unknown option $1" >&2; exit 2 ;;
    *) TARGETS+=("$1"); shift ;;
  esac
done
read -r -a NICE_CMD <<< "${NICE:-nice -n 10}"

# Targets named on the command line; empty = every target the configured
# build defines (see "targets" below).
EXPLICIT_TARGETS=${#TARGETS[@]}

# ---- compiler ---------------------------------------------------------------
cc=${FUZZ_CC:-}
cxx=${FUZZ_CXX:-}
if [ -z "$cc" ]; then
  for v in 22 $(seq 30 -1 15); do
    if command -v "clang-$v" >/dev/null && command -v "clang++-$v" >/dev/null
    then
      cc=clang-$v
      cxx=clang++-$v
      break
    fi
  done
fi
cc=${cc:-clang}
cxx=${cxx:-clang++}
if ! command -v "$cxx" >/dev/null; then
  echo "run_fuzzers: no clang found (set FUZZ_CC / FUZZ_CXX)" >&2
  exit 2
fi
echo "run_fuzzers: compiler ${cxx} ($("$cxx" --version | head -1))"

# ---- HiGHS pin (the library configure refuses any other release) -----------
extra=()
pin=$(grep -A2 '^set(GTOPT_HIGHS_PIN_VERSION' "$SRC/cmake_local/FindHiGHS.cmake" \
  | sed -n 's/^ *"\([0-9][0-9.]*\)"$/\1/p')
# The pinned fork (tools/highs_pin.sh) first, else the plain release.
# shellcheck source=/dev/null
fork=$(. "$SRC/tools/highs_pin.sh" \
  && echo "${HOME}/opt/highs-${HIGHS_PIN_VERSION}-${HIGHS_FORK}-${HIGHS_RECIPE}")
if [ -d "${fork}/lib/cmake/highs" ]; then
  extra+=(-DHIGHS_ROOT_DIR="$fork")
elif [ -n "$pin" ] && [ -d "${HOME}/opt/highs-${pin}/lib/cmake/highs" ]; then
  echo "run_fuzzers: pinned HiGHS fork not found (${fork}); using highs-${pin}" >&2
  extra+=(-DHIGHS_ROOT_DIR="${HOME}/opt/highs-${pin}")
fi
# shellcheck disable=SC2206  # intentional word splitting of user args
extra+=(${GTOPT_FUZZ_CMAKE_ARGS:-})

# ---- configure + build ------------------------------------------------------
# An existing build keeps its cache, but the -D values asked for now
# (HiGHS prefix of the current pin, GTOPT_FUZZ_CMAKE_ARGS) must win: a
# build first configured with another HiGHS prefix found none and left
# solver_options_apply out (nightly 2026-12-18: cached
# HIGHS_ROOT_DIR=~/opt/highs-1.16.0 after the pin moved to 1.16.1).
cache_differs() {  # true when a -DNAME[:TYPE]=VALUE of "${extra[@]}" is not cached
  local a name value
  local -A want=()
  for a in "${extra[@]}"; do  # the last -DNAME=... wins, as in cmake
    case "$a" in -D*=*) ;; *) continue ;; esac
    name=${a#-D}
    value=${name#*=}
    name=${name%%=*}
    want[${name%%:*}]=$value
  done
  for name in "${!want[@]}"; do
    grep -qxF "${name}=${want[$name]}" \
      <(sed -n "s/^${name}:[A-Z]*=/${name}=/p" "$BUILD/CMakeCache.txt") \
      || return 0
  done
  return 1
}
# Re-run configure on an existing build when its cache disagrees with the
# -D values above, or when it predates gtopt_fuzz_targets.txt.
if [ -f "$BUILD/build.ninja" ] && [ -f "$BUILD/CMakeCache.txt" ]; then
  if [ ! -f "$BUILD/gtopt_fuzz_targets.txt" ] \
    || { [ ${#extra[@]} -gt 0 ] && cache_differs; }; then
    echo "run_fuzzers: re-configuring $BUILD${extra[*]:+ with ${extra[*]}}"
    "${NICE_CMD[@]}" cmake -S "$SRC/all" -B "$BUILD" "${extra[@]}" || exit 2
  fi
fi
if [ ! -f "$BUILD/build.ninja" ]; then
  launcher=()
  if command -v ccache >/dev/null; then
    launcher=(-DCMAKE_C_COMPILER_LAUNCHER=ccache
              -DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
  fi
  "${NICE_CMD[@]}" cmake -S "$SRC/all" -B "$BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_C_FLAGS_RELWITHDEBINFO="-O1 -g -fno-omit-frame-pointer" \
    -DCMAKE_CXX_FLAGS_RELWITHDEBINFO="-O1 -g -fno-omit-frame-pointer" \
    -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" \
    "${launcher[@]}" "${extra[@]}" \
    -DUSE_SANITIZER='Address;Undefined' \
    -DGTOPT_USE_JEMALLOC=OFF \
    -DGTOPT_BUILD_FUZZERS=ON \
    -DGTOPT_BUILD_TESTS=OFF \
    -DGTOPT_BUILD_STANDALONE=OFF \
    -DGTOPT_BUILD_INTEGRATION_TESTS=OFF \
    -DGTOPT_BUILD_SCRIPTS=OFF \
    -DGTOPT_BUILD_WEBSERVICE=OFF \
    -DGTOPT_BUILD_GUISERVICE=OFF || exit 2
fi
# ---- targets: only the ones this configure defined ------------------------
# fuzz/CMakeLists.txt lists them in gtopt_fuzz_targets.txt; a fuzz_<t>.cpp
# can be left out (solver_options_apply needs HiGHS), and asking ninja for
# it is "unknown target" (nightly 2026-12-18).
configured_list="$BUILD/gtopt_fuzz_targets.txt"
if [ ! -f "$configured_list" ]; then
  echo "run_fuzzers: $configured_list missing: the configure of $BUILD" \
    "defined no fuzz targets (clang + -DGTOPT_BUILD_FUZZERS=ON?)" >&2
  exit 2
fi
mapfile -t configured < <(grep -v '^$' "$configured_list")
is_configured() {
  local c
  for c in "${configured[@]}"; do [ "$c" = "$1" ] && return 0; done
  return 1
}
if [ "$EXPLICIT_TARGETS" -gt 0 ]; then
  for t in "${TARGETS[@]}"; do
    if ! is_configured "$t"; then
      echo "run_fuzzers: target '$t' is not configured in $BUILD" \
        "(configured: ${configured[*]})" >&2
      exit 2
    fi
  done
else
  TARGETS=("${configured[@]}")
  for f in "$SRC"/fuzz/fuzz_*.cpp; do
    t=$(basename "$f" .cpp)
    t=${t#fuzz_}
    is_configured "$t" && continue
    why="not in this configure's target list"
    [ "$t" = solver_options_apply ] && why="needs HiGHS, not found by this configure"
    echo "run_fuzzers: fuzz_${t} skipped: ${why}"
  done
fi
if [ ${#TARGETS[@]} -eq 0 ]; then
  echo "run_fuzzers: no fuzz target configured in $BUILD" >&2
  exit 2
fi

build_targets=()
for t in "${TARGETS[@]}"; do
  build_targets+=(--target "fuzz_$t")
done
"${NICE_CMD[@]}" cmake --build "$BUILD" -j "$JOBS" "${build_targets[@]}" \
  || exit 2
[ "$BUILD_ONLY" = 1 ] && exit 0

# ---- fuzz -------------------------------------------------------------------
ARTIFACTS="$(dirname "$CORPUS_ROOT")/artifacts"
mkdir -p "$ARTIFACTS"
export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0 abort_on_error=1}"
export UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1 halt_on_error=1}"
crashes=0
printf '%-24s %-8s %10s %8s  %s\n' target result execs corpus note
for t in "${TARGETS[@]}"; do
  bin=$(find "$BUILD" -type f -name "fuzz_$t" -perm -u+x | head -1)
  if [ -z "$bin" ]; then
    printf '%-24s %-8s\n' "$t" "NO-BIN"
    crashes=$((crashes + 1))
    continue
  fi
  corpus="$CORPUS_ROOT/$t"
  seeds="$SRC/fuzz/corpus/$t"
  mkdir -p "$corpus"
  if [ "$t" = elf_identity ] && [ -z "$(ls -A "$corpus")" ]; then
    # Real ELF files make better seeds than anything committable.
    cp /bin/true "$corpus/true.elf" 2>/dev/null || true
    plugin=$(find "$BUILD" -name 'libgtopt_solver_*.so' | head -1)
    [ -n "$plugin" ] && cp "$plugin" "$corpus/plugin.so"
  fi
  log="$ARTIFACTS/$t.log"
  if [ "$REPLAY" = 1 ]; then
    args=(-runs=0)
  else
    args=(-max_total_time="$SECONDS_PER_TARGET" -timeout=30 -rss_limit_mb=4096)
  fi
  # Grammar dictionary of the text parsers (keywords, operators, edge
  # literals): guides mutation towards well-formed statements.
  # Both carry Spanish UTF-8 element names (accents, ñ, NFC / NFD) and
  # invalid UTF-8 byte sequences.
  if [ "$REPLAY" != 1 ]; then
    case "$t" in
      pampl|constraint_expr) args+=(-dict="$SRC/fuzz/pampl.dict") ;;
      fast_float) args+=(-dict="$SRC/fuzz/fast_float.dict") ;;
      planning_json|planning_json_roundtrip|json_number)
        args+=(-dict="$SRC/fuzz/planning_json.dict") ;;
    esac
  fi
  "${NICE_CMD[@]}" "$bin" "${args[@]}" -print_final_stats=1 \
    -artifact_prefix="$ARTIFACTS/$t-" "$corpus" "$seeds" > "$log" 2>&1
  rc=$?
  execs=$(sed -n 's/^stat::number_of_executed_units: *//p' "$log" | tail -1)
  ninputs=$(find "$corpus" -type f | wc -l)
  if [ $rc -eq 0 ]; then
    printf '%-24s %-8s %10s %8s\n' "$t" ok "${execs:-?}" "$ninputs"
  else
    crashes=$((crashes + 1))
    note=$(grep -m1 -E 'ERROR: (AddressSanitizer|libFuzzer|UndefinedBehavior)|runtime error' "$log")
    printf '%-24s %-8s %10s %8s  %s (log %s)\n' "$t" "CRASH" \
      "${execs:-?}" "$ninputs" "${note:-rc=$rc}" "$log"
  fi
done
[ $crashes -eq 0 ] || exit 1
exit 0
