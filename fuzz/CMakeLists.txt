# Fuzz harnesses of the gtopt input parsers (fuzz/README.md).  Two builds
# of the same harness sources:
#
# - GTOPT_BUILD_FUZZERS=ON (clang): libFuzzer targets fuzz_<t> for the long,
#   opt-in runs, plus a ctest fuzz.<t>.corpus replaying each committed
#   corpus with -runs=0;
# - otherwise GTOPT_FUZZ_REPLAY=ON (default, any compiler, with the tests):
#   each harness linked to replay_main.cpp, a plain driver that runs it once
#   per committed corpus file (seeds and past crash inputs), as the ordinary
#   fast ctest fuzz.<t>.replay (label fuzz).  A regression, or a harness
#   that no longer compiles, then fails the regular suite.  gtopt-stability
#   links the same replay_main.cpp (no copy).
#
# The libFuzzer build is enabled from the all/ super-project with
# -DGTOPT_BUILD_FUZZERS=ON; needs clang (libFuzzer).  Configure together with -DUSE_SANITIZER='Address;Undefined'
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

# Same C++ standard as the library and the tests (C++26).
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/../cmake_local")
include(CxxStandard)

if(NOT TARGET gtopt::gtopt)
  CPMAddPackage(NAME gtopt SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/..")
endif()

# fast_float is the CSV layer's float parser in every configuration
# (Arrow ON and OFF), so its standalone/in-memory fuzzer is always built.
set(GTOPT_FUZZ_TARGETS
    planning_json
    enum_from_name
    planning_json_roundtrip
    json_number
    validate_planning
    pampl
    constraint_expr
    table_csv
    basis
    config
    solver_params
    elf_identity
    fast_float)

# The no-Arrow CSV layer is fuzzed on every build; the
# Parquet input reader exists only with Arrow ON.
if(GTOPT_USE_ARROW)
  list(APPEND GTOPT_FUZZ_TARGETS table_parquet)
else()
  list(APPEND GTOPT_FUZZ_TARGETS csv_native)
endif()

# fuzz_solver_options_apply links a real HiGHS and applies the fuzzed
# (name, value) pairs to it (issue #1079): the option-APPLICATION
# complement of the parser-only fuzz_solver_params.  Built only where
# HiGHS is available (same FindHiGHS module as the plugins).
find_package(HiGHS MODULE QUIET)
if(HIGHS_FOUND)
  list(APPEND GTOPT_FUZZ_TARGETS solver_options_apply)
endif()

# Extra link inputs of the HiGHS-backed target, applied to whichever
# variant (libFuzzer or replay) was created below.
function(gtopt_fuzz_target_link_highs _target)
  if(TARGET ${_target})
    target_include_directories(${_target} SYSTEM PRIVATE
      ${HIGHS_INCLUDE_DIRS})
    target_link_libraries(${_target} PRIVATE ${HIGHS_LIBRARIES})
  endif()
endfunction()

if(NOT GTOPT_BUILD_FUZZERS)
  # Corpus replay in the regular build (no libFuzzer, any compiler).
  foreach(_t IN LISTS GTOPT_FUZZ_TARGETS)
    add_executable(fuzz_replay_${_t} "${CMAKE_CURRENT_LIST_DIR}/fuzz_${_t}.cpp"
                                     "${CMAKE_CURRENT_LIST_DIR}/replay_main.cpp")
    target_link_libraries(fuzz_replay_${_t} PRIVATE gtopt::gtopt)
    if(_t STREQUAL "fast_float")
      target_compile_definitions(fuzz_replay_${_t} PRIVATE GTOPT_FUZZ_IN_TREE=1)
    endif()
    add_test(NAME fuzz.${_t}.replay
             COMMAND fuzz_replay_${_t} "${CMAKE_CURRENT_LIST_DIR}/corpus/${_t}")
    set_tests_properties(fuzz.${_t}.replay PROPERTIES LABELS fuzz TIMEOUT 300)
  endforeach()
  gtopt_fuzz_target_link_highs(fuzz_replay_solver_options_apply)
  return()
endif()

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(WARNING "GTOPT_BUILD_FUZZERS needs clang (libFuzzer); "
                  "compiler is ${CMAKE_CXX_COMPILER_ID} — no fuzz targets")
  return()
endif()

# The targets this configure defines, one per line: tools/run_fuzzers.sh
# builds and runs these, never a fuzz_<t>.cpp left out here (e.g.
# solver_options_apply without HiGHS; nightly 2026-12-18: "ninja: error:
# unknown target 'fuzz_solver_options_apply'").
list(JOIN GTOPT_FUZZ_TARGETS "\n" _gtopt_fuzz_targets_text)
file(WRITE "${CMAKE_BINARY_DIR}/gtopt_fuzz_targets.txt"
     "${_gtopt_fuzz_targets_text}\n")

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

foreach(_t IN LISTS GTOPT_FUZZ_TARGETS)
  add_executable(fuzz_${_t} "${CMAKE_CURRENT_LIST_DIR}/fuzz_${_t}.cpp")
  target_link_libraries(fuzz_${_t} PRIVATE gtopt::gtopt)
  if(_t STREQUAL "fast_float")
    target_compile_definitions(fuzz_${_t} PRIVATE GTOPT_FUZZ_IN_TREE=1)
  endif()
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

gtopt_fuzz_target_link_highs(fuzz_solver_options_apply)

add_custom_target(gtopt_fuzzers)
foreach(_t IN LISTS GTOPT_FUZZ_TARGETS)
  add_dependencies(gtopt_fuzzers fuzz_${_t})
endforeach()
