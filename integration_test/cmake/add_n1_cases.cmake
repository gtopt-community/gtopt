# add_n1_cases.cmake - N-1 validation cases against independent references
#
# Usage:
#   add_n1_case(<case_dir> [REQUIRE <token> ...] [LABELS <list>])
#
# Reads <CASES_DIR>/<case_dir>/expected.json (written by
# tools/n1_cases.py from the reference solver tools/n1_reference.py, which
# does not use gtopt) and registers, per variant key whose <key>.json
# exists (cases with downloaded data skip their missing JSON files):
#
#   e2e_n1_<key>_solve  - run gtopt (run_gtopt.cmake); "expect":
#                         "infeasible" / "error" variants pass only when
#                         the run fails (tools/n1_gate.py --expect fail)
#   e2e_n1_<key>_check  - tools/check_expected_values.py: objective,
#                         unique generation / shedding / flows
#
# Every test goes through tools/n1_gate.py, which exits 77 (skipped)
# unless `gtopt --json-schema options` lists each REQUIRE token (default
# contingency_mode): master stays green until the feature lands.

include_guard(GLOBAL)

function(add_n1_case case_dir)
  cmake_parse_arguments(ARG "" "" "REQUIRE;LABELS" ${ARGN})
  if(NOT ARG_REQUIRE)
    set(ARG_REQUIRE contingency_mode)
  endif()
  set(_require "")
  foreach(_t IN LISTS ARG_REQUIRE)
    list(APPEND _require --require ${_t})
  endforeach()

  if(NOT DEFINED GTOPT_EXECUTABLE_FILE)
    if(NOT DEFINED GTOPT_EXECUTABLE_TARGET)
      set(GTOPT_EXECUTABLE_TARGET "${PROJECT_NAME}")
    endif()
    set(GTOPT_EXECUTABLE_FILE "$<TARGET_FILE:${GTOPT_EXECUTABLE_TARGET}>")
  endif()

  set(_dir "${CASES_DIR}/${case_dir}")
  set(_expected "${_dir}/expected.json")
  set(_tools "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../tools")
  if(NOT EXISTS "${_expected}")
    message(WARNING "add_n1_case(${case_dir}): ${_expected} not found")
    return()
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
               "${_expected}")
  file(READ "${_expected}" _spec)
  string(JSON _n LENGTH "${_spec}")
  math(EXPR _last "${_n} - 1")
  set(_count 0)
  foreach(_i RANGE ${_last})
    string(JSON _key MEMBER "${_spec}" ${_i})
    string(JSON _expect GET "${_spec}" ${_key} expect)
    if(_expect STREQUAL "benchmark")
      continue()  # heavy reference MILP: benchmark, never a test
    endif()
    if(NOT EXISTS "${_dir}/${_key}.json")
      continue()
    endif()
    set(_out "${CMAKE_CURRENT_BINARY_DIR}/test_output/n1_${_key}")
    set(_gate ${Python3_EXECUTABLE} "${_tools}/n1_gate.py"
        --gtopt "${GTOPT_EXECUTABLE_FILE}" ${_require})
    set(_expect_args "")
    if(NOT _expect STREQUAL "optimal")
      set(_expect_args --expect fail --output-dir "${_out}")
    endif()
    add_test(
      NAME e2e_n1_${_key}_solve
      COMMAND ${_gate} ${_expect_args} --
        ${CMAKE_COMMAND}
        -DGTOPT_BINARY=${GTOPT_EXECUTABLE_FILE}
        -DINPUT_FILE=${_dir}/${_key}.json
        -DOUTPUT_DIR=${_out}
        -DWORKING_DIR=${_dir}
        -P ${CMAKE_SCRIPTS_DIR}/run_gtopt.cmake
      WORKING_DIRECTORY "${_dir}"
    )
    set(_tests e2e_n1_${_key}_solve)
    if(_expect STREQUAL "optimal")
      add_test(
        NAME e2e_n1_${_key}_check
        COMMAND ${_gate} --
          ${Python3_EXECUTABLE} "${_tools}/check_expected_values.py"
          --output-dir "${_out}"
          --expected "${_expected}"
          --case "${_key}"
      )
      set_tests_properties(e2e_n1_${_key}_check
        PROPERTIES DEPENDS e2e_n1_${_key}_solve)
      list(APPEND _tests e2e_n1_${_key}_check)
    endif()
    set_tests_properties(${_tests} PROPERTIES
      SKIP_RETURN_CODE 77
      TIMEOUT 300
      LABELS "n1;${ARG_LABELS}")
    math(EXPR _count "${_count} + 1")
  endforeach()
  message(STATUS "add_n1_case(${case_dir}): ${_count} variant(s)")
endfunction()
