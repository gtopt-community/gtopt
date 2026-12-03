cmake_minimum_required(VERSION 3.19)

# run_bound_check_inject.cmake - Inject ONE bound inversion into an existing
# case and check that gtopt rejects it at load time.
#
# Usage:
#   cmake -DGTOPT_BINARY=<path> -DCASE_JSON=<case.json> -DWORK_DIR=<path>
#         -DGEN_INDEX=<n> -DPMIN=<value> -DEXPECT_NAME=<generator name>
#         -P run_bound_check_inject.cmake
#
# Sets `system.generator_array[GEN_INDEX].pmin = PMIN` (above the unit's
# pmax) in a copy of CASE_JSON, runs `gtopt --lp-only` on it and expects
# exit code 2 with a "Bound check" error naming EXPECT_NAME, and no LP
# build.  The untouched case must pass the same check (exit 0).

foreach(_v GTOPT_BINARY CASE_JSON WORK_DIR GEN_INDEX PMIN EXPECT_NAME)
  if(NOT DEFINED ${_v})
    message(FATAL_ERROR "${_v} is required")
  endif()
endforeach()

if(EXISTS "${WORK_DIR}")
  file(REMOVE_RECURSE "${WORK_DIR}")
endif()
file(MAKE_DIRECTORY "${WORK_DIR}")

file(READ "${CASE_JSON}" _json)
get_filename_component(_case_dir "${CASE_JSON}" DIRECTORY)
# Input tables (if any) stay in the original case directory.
string(JSON _json SET "${_json}" options input_directory "\"${_case_dir}\"")

# 1. The untouched case passes the bound check and builds its LP.
file(WRITE "${WORK_DIR}/clean.json" "${_json}")
execute_process(
  COMMAND "${GTOPT_BINARY}" clean.json --lp-only --output-directory out_clean
  WORKING_DIRECTORY "${WORK_DIR}"
  RESULT_VARIABLE _exit
  OUTPUT_VARIABLE _out
  ERROR_VARIABLE _out)
if(NOT _exit EQUAL 0 OR _out MATCHES "Bound check: [^\n]*Generator.pmin > Generator")
  message(FATAL_ERROR "clean case: exit ${_exit}\n${_out}")
endif()

# 2. One inversion injected: rejected before the LP build.
string(JSON _json SET "${_json}" system generator_array ${GEN_INDEX} pmin
       "${PMIN}")
file(WRITE "${WORK_DIR}/inverted.json" "${_json}")
execute_process(
  COMMAND "${GTOPT_BINARY}" inverted.json --lp-only --output-directory out
  WORKING_DIRECTORY "${WORK_DIR}"
  RESULT_VARIABLE _exit
  OUTPUT_VARIABLE _out
  ERROR_VARIABLE _out)
set(_fail "")
if(NOT _exit EQUAL 2)
  string(APPEND _fail "exit code ${_exit}, expected 2\n")
endif()
if(NOT _out MATCHES "Bound check: Generator '${EXPECT_NAME}'[^\n]*Generator.pmin > Generator")
  string(APPEND _fail "no bound-check error naming '${EXPECT_NAME}'\n")
endif()
if(NOT _out MATCHES "bound check failed with")
  string(APPEND _fail "no 'bound check failed' summary\n")
endif()
if(EXISTS "${WORK_DIR}/out/gtopt_state.json")
  string(APPEND _fail "the run went past the bound check (snapshot written)\n")
endif()
if(_fail)
  string(SUBSTRING "${_out}" 0 6000 _head)
  message(FATAL_ERROR "${_fail}--- output (head) ---\n${_head}")
endif()
message(STATUS "bound inversion in '${EXPECT_NAME}' rejected at load time")
