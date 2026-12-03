# libFuzzer targets for the gtopt input parsers (fuzz/README.md).
#
# Enabled from the all/ super-project with -DGTOPT_BUILD_FUZZERS=ON; needs
# clang (libFuzzer).  Configure together with -DUSE_SANITIZER='Address;Undefined'
# so a fuzz-found bug is a sanitizer report, not silent memory corruption.
# tools/run_fuzzers.sh builds and runs them; the local nightly runs a short
# session per target.  ClusterFuzzLite (.clusterfuzzlite/build.sh) builds
# them with GTOPT_FUZZ_ENGINE set.
#
# GTOPT_FUZZ_ENGINE (default empty): the fuzzing-engine link input of an
# OSS-Fuzz style build ($LIB_FUZZING_ENGINE).  When set, the instrumentation
# comes from the caller's CFLAGS / CXXFLAGS (-fsanitize=fuzzer-no-link and the
# sanitizer) and the targets link the engine instead of -fsanitize=fuzzer.
set(GTOPT_FUZZ_ENGINE "" CACHE STRING
    "Fuzzing engine to link (OSS-Fuzz $LIB_FUZZING_ENGINE); empty = libFuzzer")

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(WARNING "GTOPT_BUILD_FUZZERS needs clang (libFuzzer); "
                  "compiler is ${CMAKE_CXX_COMPILER_ID} — no fuzz targets")
  return()
endif()

# Same C++ standard as the library and the tests (C++26).
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/../cmake_local")
include(CxxStandard)

if(NOT TARGET gtopt::gtopt)
  CPMAddPackage(NAME gtopt SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/..")
endif()

# Coverage instrumentation of the library itself, so libFuzzer is guided
# by the parser code and not only by the harness.
get_target_property(_gtopt_real gtopt::gtopt ALIASED_TARGET)
if(NOT _gtopt_real)
  set(_gtopt_real gtopt::gtopt)
endif()
if(NOT GTOPT_FUZZ_ENGINE)
  target_compile_options(${_gtopt_real} PRIVATE -fsanitize=fuzzer-no-link)
else()
  separate_arguments(_gtopt_fuzz_engine NATIVE_COMMAND "${GTOPT_FUZZ_ENGINE}")
endif()

set(GTOPT_FUZZ_TARGETS
    planning_json
    pampl
    constraint_expr
    table_csv
    table_parquet
    basis
    config
    solver_params
    elf_identity)

foreach(_t IN LISTS GTOPT_FUZZ_TARGETS)
  add_executable(fuzz_${_t} "${CMAKE_CURRENT_LIST_DIR}/fuzz_${_t}.cpp")
  target_link_libraries(fuzz_${_t} PRIVATE gtopt::gtopt)
  if(NOT GTOPT_FUZZ_ENGINE)
    target_compile_options(fuzz_${_t} PRIVATE -fsanitize=fuzzer)
    target_link_options(fuzz_${_t} PRIVATE -fsanitize=fuzzer)
  else()
    target_link_libraries(fuzz_${_t} PRIVATE ${_gtopt_fuzz_engine})
  endif()
  # Regression replay of the committed seed corpus (no mutation): a fast
  # ctest that keeps every past finding fixed.
  add_test(NAME fuzz.${_t}.corpus
           COMMAND fuzz_${_t} -runs=0 "${CMAKE_CURRENT_LIST_DIR}/corpus/${_t}")
  set_tests_properties(fuzz.${_t}.corpus PROPERTIES LABELS fuzz TIMEOUT 300)
endforeach()

add_custom_target(gtopt_fuzzers)
foreach(_t IN LISTS GTOPT_FUZZ_TARGETS)
  add_dependencies(gtopt_fuzzers fuzz_${_t})
endforeach()
