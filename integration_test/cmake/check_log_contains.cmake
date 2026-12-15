# check_log_contains.cmake - run gtopt with its log on and assert a line.
#
# cmake -DGTOPT_BINARY=<gtopt> -DINPUT_FILE=<json> -DOUTPUT_DIR=<dir>
#       [-DWORKING_DIR=<dir>] [-DEXTRA_ARGS=<a|b|...>] -DPATTERN=<text>
#       -P check_log_contains.cmake
#
# Runs the case (no --quiet, unlike run_gtopt.cmake) and passes when the
# run succeeds and some <OUTPUT_DIR>/logs/*.log contains PATTERN.  Used by
# the N-1 islanding check: a skipped contingency is warned in the run log
# (the count is in contingency_summary_*.csv, checked by the unit tests).
# EXTRA_ARGS: more gtopt arguments, '|'-separated (e.g. --set options).

foreach(_v GTOPT_BINARY INPUT_FILE OUTPUT_DIR PATTERN)
  if(NOT ${_v})
    message(FATAL_ERROR "check_log_contains: ${_v} required")
  endif()
endforeach()
if(NOT WORKING_DIR)
  get_filename_component(WORKING_DIR "${INPUT_FILE}" DIRECTORY)
endif()
file(REMOVE_RECURSE "${OUTPUT_DIR}")
set(_extra "")
if(EXTRA_ARGS)
  string(REPLACE "|" ";" _extra "${EXTRA_ARGS}")
endif()
execute_process(
  COMMAND "${GTOPT_BINARY}" "${INPUT_FILE}" --output-directory "${OUTPUT_DIR}"
          ${_extra}
  WORKING_DIRECTORY "${WORKING_DIR}"
  RESULT_VARIABLE _rc
  OUTPUT_VARIABLE _out
  ERROR_VARIABLE _out)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "check_log_contains: gtopt exited ${_rc}\n${_out}")
endif()
file(GLOB _logs "${OUTPUT_DIR}/logs/*.log")
foreach(_log IN LISTS _logs)
  file(READ "${_log}" _text)
  string(FIND "${_text}" "${PATTERN}" _pos)
  if(NOT _pos EQUAL -1)
    message(STATUS "check_log_contains: '${PATTERN}' found in ${_log}")
    return()
  endif()
endforeach()
message(FATAL_ERROR
  "check_log_contains: '${PATTERN}' not in ${OUTPUT_DIR}/logs/*.log")
