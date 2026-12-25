#!/bin/bash -eu
# ClusterFuzzLite / OSS-Fuzz build script (fuzz/README.md, "ClusterFuzzLite").
#
# Builds every libFuzzer target in fuzz/ with the engine's compiler and
# flags ($CC, $CXX, $CFLAGS, $CXXFLAGS, $LIB_FUZZING_ENGINE) and puts them
# in $OUT with a seed-corpus zip per target (fuzz/corpus/<target>).
#
# The fuzzers link shared system libraries the runner image does not have
# (Arrow/Parquet, Boost, spdlog, ...): those are copied to $OUT/lib and the
# binaries load them through an RPATH of $ORIGIN/lib.

# Arrow/Parquet, Boost and spdlog's users are libstdc++ builds: drop the
# engine's libc++ (mixing the two standard libraries does not link).
CXXFLAGS="${CXXFLAGS//-stdlib=libc++/}"
export CXXFLAGS

src="$SRC/gtopt"
build="$WORK/gtopt-fuzz-build"

# Build type "Fuzz": no project optimisation flags (the engine's CFLAGS
# carry -O1 and the sanitizer), no _FORTIFY_SOURCE (it hides overflows from
# ASan), libstdc++ assertions on (GTOPT_GLIBCXX_ASSERTIONS=AUTO).
cmake -S "$src/all" -B "$build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Fuzz \
  -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
  -DGTOPT_FUZZ_ENGINE="$LIB_FUZZING_ENGINE" \
  -DGTOPT_BUILD_FUZZERS=ON \
  -DGTOPT_USE_JEMALLOC=OFF \
  -DGTOPT_BUILD_TESTS=OFF \
  -DGTOPT_BUILD_STANDALONE=OFF \
  -DGTOPT_BUILD_INTEGRATION_TESTS=OFF \
  -DGTOPT_BUILD_SCRIPTS=OFF \
  -DGTOPT_BUILD_WEBSERVICE=OFF \
  -DGTOPT_BUILD_GUISERVICE=OFF \
  -DUSE_CCACHE=NO
cmake --build "$build" -j "$(nproc)" --target gtopt_fuzzers

targets=()
for f in "$src"/fuzz/fuzz_*.cpp; do
  t=$(basename "$f" .cpp)
  bin=$(find "$build" -type f -name "$t" -perm -u+x | head -1)
  # Optional targets are not built here (fuzz_solver_options_apply needs
  # HiGHS, which the image does not install): skip them, never fail the
  # whole build on an empty `cp ""` under `bash -e`.
  if [ -z "$bin" ]; then
    echo "build.sh: $t not built, skipped"
    continue
  fi
  targets+=("$t")
  cp "$bin" "$OUT/"
  seeds="$src/fuzz/corpus/${t#fuzz_}"
  if [ -d "$seeds" ] && [ -n "$(ls -A "$seeds")" ]; then
    zip -jq "$OUT/${t}_seed_corpus.zip" "$seeds"/*
  fi
done
# Real ELF files make better seeds for the plugin identity reader than
# anything committable.
zip -jq "$OUT/fuzz_elf_identity_seed_corpus.zip" /bin/true
# The PAMPL grammar dictionary serves both grammar targets
# (<target>.dict is picked up by the fuzzing engine).
cp "$src/fuzz/pampl.dict" "$OUT/fuzz_pampl.dict"
cp "$src/fuzz/pampl.dict" "$OUT/fuzz_constraint_expr.dict"
cp "$src/fuzz/fast_float.dict" "$OUT/fuzz_fast_float.dict"
# The planning JSON dictionary (member names, tokens, UTF-8 names and
# invalid byte sequences, number edge literals, --set keys) serves the
# planning JSON, round-trip and number targets.
for t in fuzz_planning_json fuzz_planning_json_roundtrip fuzz_json_number; do
  cp "$src/fuzz/planning_json.dict" "$OUT/$t.dict"
done

# Bundle the shared libraries the runner lacks; glibc stays the runner's.
mkdir -p "$OUT/lib"
for t in "${targets[@]}"; do
  ldd "$OUT/$t" | awk '$2 == "=>" && $3 ~ /^\// {print $3}'
done | sort -u | while read -r lib; do
  case "$(basename "$lib")" in
    libc.so.* | libm.so.* | libpthread.so.* | libdl.so.* | librt.so.* | \
    libresolv.so.* | ld-linux*) ;;
    *) cp -L "$lib" "$OUT/lib/" ;;
  esac
done
# DT_RPATH (not RUNPATH) on the fuzzers: it also covers the dependencies'
# own dependencies; the bundled libraries look next to themselves.
for t in "${targets[@]}"; do
  # shellcheck disable=SC2016  # literal $ORIGIN for the loader
  patchelf --force-rpath --set-rpath '$ORIGIN/lib' "$OUT/$t"
done
for lib in "$OUT"/lib/*.so*; do
  # shellcheck disable=SC2016
  patchelf --set-rpath '$ORIGIN' "$lib"
done
