#!/usr/bin/env bash
# Standalone build + run of fuzz_fast_float (issue #1053).
#
# Independent of gtopt's CMake / Arrow / Boost build: compiles
# fuzz/fuzz_fast_float.cpp directly against the pinned fast_float header
# (v9.0.0) with clang + libFuzzer + ASan + UBSan in a couple of seconds.
# Without clang (or with --gcc), builds the plain replay driver with
# ASan + UBSan so the committed CSV corpus can still be validated.
#
# Usage:
#   fuzz/run_fast_float.sh                 # 60 s fuzz + corpus replay
#   fuzz/run_fast_float.sh -t 300          # 5 min fuzz
#   fuzz/run_fast_float.sh --replay        # replay the committed corpus only
#   FAST_FLOAT_INCLUDE=/path/to/include fuzz/run_fast_float.sh
set -euo pipefail

SRC=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
FF_COMMIT=1ac4be29ae9c54c483732d7284cb14ad892314a0 # v9.0.0 (CMakeLists.txt)
WORK=${XDG_CACHE_HOME:-$HOME/.cache}/gtopt-fuzz/fast_float-standalone
BUILD="$WORK/build"
CORPUS="$WORK/corpus"
ARTIFACTS="$WORK/artifacts"
SECONDS=60
REPLAY=0
FORCE_GCC=0

while [ $# -gt 0 ]; do
  case "$1" in
    -t|--time) SECONDS="$2"; shift 2 ;;
    --replay) REPLAY=1; shift ;;
    --gcc) FORCE_GCC=1; shift ;;
    -h|--help) sed -n '2,16p' "$0"; exit 0 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
done

find_fast_float() {
  if [ -n "${FAST_FLOAT_INCLUDE:-}" ] && \
     [ -f "$FAST_FLOAT_INCLUDE/fast_float/fast_float.h" ]; then
    echo "$FAST_FLOAT_INCLUDE"
    return 0
  fi
  local dir
  for dir in "$HOME"/.cache/cpm/fast_float/*/include; do
    if [ -f "$dir/fast_float/fast_float.h" ]; then
      echo "$dir"
      return 0
    fi
  done
  for dir in "$SRC"/build*/_deps/fast_float-src/include; do
    if [ -f "$dir/fast_float/fast_float.h" ]; then
      echo "$dir"
      return 0
    fi
  done
  return 1
}

mkdir -p "$BUILD" "$CORPUS" "$ARTIFACTS"
if ! FF_INC=$(find_fast_float); then
  FF_INC="$WORK/fast_float-$FF_COMMIT/include"
  if [ ! -f "$FF_INC/fast_float/fast_float.h" ]; then
    echo "Fetching fast_float v9.0.0 ($FF_COMMIT) into $FF_INC"
    mkdir -p "$FF_INC/fast_float"
    curl -fsSL \
      "https://raw.githubusercontent.com/fastfloat/fast_float/$FF_COMMIT/include/fast_float/fast_float.h" \
      -o "$FF_INC/fast_float/fast_float.h"
  fi
fi
echo "fast_float headers: $FF_INC"

CXX="${CXX:-}"
if [ "$FORCE_GCC" = 0 ] && [ -z "$CXX" ] && command -v clang++ >/dev/null 2>&1; then
  CXX=clang++
fi
if [ -z "$CXX" ]; then
  CXX=c++
fi

BIN="$BUILD/fuzz_fast_float"
if [ "$FORCE_GCC" = 0 ] && "$CXX" --version 2>/dev/null | grep -qi clang; then
  echo "Building libFuzzer target with $CXX (ASan + UBSan)"
  "$CXX" -std=c++20 -O1 -g -Wall -Wextra \
    -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer \
    -I"$FF_INC" "$SRC/fuzz/fuzz_fast_float.cpp" -o "$BIN"
  if [ "$REPLAY" = 1 ]; then
    "$BIN" -runs=0 "$SRC/fuzz/corpus/fast_float"
    exit 0
  fi
  "$BIN" -max_total_time="$SECONDS" -timeout=10 -rss_limit_mb=2048 \
    -max_len=4096 -dict="$SRC/fuzz/fast_float.dict" \
    -print_final_stats=1 -artifact_prefix="$ARTIFACTS/fast_float-" \
    "$CORPUS" "$SRC/fuzz/corpus/fast_float"
else
  echo "Building standalone replay driver with $CXX (ASan + UBSan)"
  "$CXX" -std=c++20 -O1 -g -Wall -Wextra -fsanitize=address,undefined \
    -DFF_FUZZ_STANDALONE_MAIN \
    -I"$FF_INC" "$SRC/fuzz/fuzz_fast_float.cpp" -o "$BIN"
  "$BIN" "$SRC/fuzz/corpus/fast_float"
  if [ "$REPLAY" = 0 ]; then
    echo "note: libFuzzer needs clang++; ran corpus replay only." >&2
  fi
fi
