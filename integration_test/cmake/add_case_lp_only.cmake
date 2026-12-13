# add_case_lp_only.cmake - Build the LP of every committed case JSON
#
# Usage:
#   add_case_lp_only_tests(<prefix> <cases_root> [LABELS <list>]
#                          [TIMEOUT <seconds>])
#
# Globs `<cases_root>/*/*.json` and `*.json.zst` (committed JSON >= 1 MiB
# is stored zstd-compressed, docs/input-data.md; a plain file wins over its
# `.json.zst` twin), keeps the planning files (those that carry
# a `"system"` object next to `"simulation"` or `"options"`), and registers
# one CTest per file:
#
#   <prefix>_<case_dir>_<json_stem>
#
# Each test runs `gtopt <json> --lp-only` from the case directory, so the
# JSON is parsed with the current schema and every input table it points at
# is read and turned into LP rows/columns, without solving.  A case left
# behind by a schema change (e.g. a stale converter output that fails with
# "Could not find member in JSON class") therefore fails CI instead of
# rotting silently.
#
# Skipped files: converter state snapshots (`*_state.json`), golden
# reference outputs (`golden*.json`), pandapower exports (`*_pp.json`)
# and `expected.json` reference values.
#
# Cases that use N-1 (`"contingency_mode"`) run through
# tools/n1_gate.py, which skips them (exit 77) on a binary without the
# option.  N-1 expansion cases (`"expmod"` too) register only with
# -DGTOPT_N1_TEP_TESTS=ON, where they fail by design until N-1 in
# expansion exists (roadmap Phase 3: the MVP rejects expansion candidates
# with contingency_mode).

function(add_case_lp_only_tests prefix cases_root)
  cmake_parse_arguments(ARG "" "TIMEOUT" "LABELS" ${ARGN})
  if(NOT DEFINED ARG_TIMEOUT)
    set(ARG_TIMEOUT 300)
  endif()

  if(NOT DEFINED GTOPT_EXECUTABLE_FILE)
    if(NOT DEFINED GTOPT_EXECUTABLE_TARGET)
      set(GTOPT_EXECUTABLE_TARGET "${PROJECT_NAME}")
    endif()
    set(GTOPT_EXECUTABLE_FILE "$<TARGET_FILE:${GTOPT_EXECUTABLE_TARGET}>")
  endif()

  # MIP-capable backend for the unit-commitment cases (see below).
  set(_mip_solver "")
  if(TARGET gtopt_solver_highs)
    set(_mip_solver highs)
  elseif(TARGET gtopt_solver_osi)
    set(_mip_solver cbc)
  endif()

  get_filename_component(_root "${cases_root}" ABSOLUTE)
  file(GLOB _plain_jsons CONFIGURE_DEPENDS "${_root}/*/*.json")
  file(GLOB _zst_jsons CONFIGURE_DEPENDS "${_root}/*/*.json.zst")
  set(_jsons ${_plain_jsons})
  foreach(_zst IN LISTS _zst_jsons)
    string(REGEX REPLACE "\\.zst$" "" _twin "${_zst}")
    if(NOT _twin IN_LIST _plain_jsons)
      list(APPEND _jsons "${_zst}")
    endif()
  endforeach()
  list(SORT _jsons)
  # The content of a `.json.zst` is inspected through the zstd CLI; without
  # it the file is still registered (no UC / N-1 detection).
  find_program(GTOPT_ZSTD_EXECUTABLE zstd)

  set(_count 0)
  foreach(_json IN LISTS _jsons)
    get_filename_component(_name "${_json}" NAME)
    if(_name MATCHES "_state\\.json$" OR _name MATCHES "^golden"
       OR _name MATCHES "_pp\\.json$" OR _name STREQUAL "expected.json")
      continue()
    endif()

    if(_name MATCHES "\\.zst$")
      set(_content "\"system\" \"options\"")
      if(GTOPT_ZSTD_EXECUTABLE)
        execute_process(
          COMMAND "${GTOPT_ZSTD_EXECUTABLE}" -dc "${_json}"
          OUTPUT_VARIABLE _content
          RESULT_VARIABLE _zstd_rc)
        if(NOT _zstd_rc EQUAL 0)
          message(WARNING "add_case_lp_only_tests: cannot decompress ${_json}")
          continue()
        endif()
      endif()
    else()
      file(READ "${_json}" _content)
    endif()
    string(FIND "${_content}" "\"system\"" _has_system)
    string(FIND "${_content}" "\"simulation\"" _has_simulation)
    string(FIND "${_content}" "\"options\"" _has_options)
    if(_has_system EQUAL -1
       OR (_has_simulation EQUAL -1 AND _has_options EQUAL -1))
      continue()
    endif()

    get_filename_component(_case_dir "${_json}" DIRECTORY)
    get_filename_component(_case "${_case_dir}" NAME)
    get_filename_component(_stem "${_json}" NAME_WE)
    set(_test "${prefix}_${_case}_${_stem}")
    set(_out "${CMAKE_CURRENT_BINARY_DIR}/test_output/${_test}")

    # Unit-commitment cases carry integer columns, which an LP-only
    # backend (CLP) refuses even under --lp-only (e.g. a local
    # GTOPT_SOLVER=clp run): load them into a MIP-capable solver that
    # this build actually provides (HiGHS first -- the only plugin on CI
    # -- then CBC via the OSI plugin; else leave it to auto-detection).
    set(_solver_args "")
    string(FIND "${_content}" "\"commitment_array\"" _has_uc)
    if(NOT _has_uc EQUAL -1 AND _mip_solver)
      set(_solver_args --solver ${_mip_solver})
    endif()

    set(_gate "")
    string(FIND "${_content}" "\"contingency_mode\"" _has_n1)
    string(FIND "${_content}" "\"expmod\"" _has_expmod)
    if(NOT _has_n1 EQUAL -1 AND NOT _has_expmod EQUAL -1
       AND NOT GTOPT_N1_TEP_TESTS)
      continue()  # N-1 in expansion: Phase 3 (GTOPT_N1_TEP_TESTS)
    endif()
    if(NOT _has_n1 EQUAL -1)
      set(_gate ${Python3_EXECUTABLE}
          "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../tools/n1_gate.py"
          --gtopt "${GTOPT_EXECUTABLE_FILE}" --)
    endif()

    add_test(
      NAME "${_test}"
      COMMAND ${_gate} "${GTOPT_EXECUTABLE_FILE}" "${_name}"
        --lp-only
        --quiet
        ${_solver_args}
        --output-directory "${_out}"
      WORKING_DIRECTORY "${_case_dir}"
    )
    set_tests_properties("${_test}" PROPERTIES
      SKIP_RETURN_CODE 77
      TIMEOUT ${ARG_TIMEOUT}
      LABELS "cases;${ARG_LABELS}")
    math(EXPR _count "${_count} + 1")
  endforeach()

  message(STATUS "add_case_lp_only_tests(${prefix}): ${_count} case(s) "
                 "under ${_root}")
endfunction()
