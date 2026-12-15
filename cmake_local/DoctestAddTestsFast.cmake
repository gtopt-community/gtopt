# Writes the CTest file of a doctest executable: one add_test +
# set_tests_properties per TEST_CASE, as doctest's doctestAddTests.cmake
# (same names, commands and properties), in linear time: the text is
# flushed to the file in chunks instead of growing one string per test.
# Used by cmake_local/DoctestDiscover.cmake, either with `cmake -P`
# (post_build) or include()d by ctest (lazy).
#
# Input: ARGS_FILE, a CMake file setting TEST_EXECUTABLE,
# TEST_WORKING_DIR, TEST_PROPERTIES and CTEST_FILE, and optionally
# TEST_ENVIRONMENT, TEST_COST_FILE / TEST_COST_DATA (see
# DoctestDiscover.cmake).
#
# Labels: each doctest test suite becomes a ctest LABELS value (one
# listing process per suite).  Costs: a COST property from the measured
# cost data or the committed table.  Per-test lookups go through
# variables keyed by the MD5 of the test name, so the whole script stays
# linear in the number of test cases.

include("${ARGS_FILE}")

if(NOT EXISTS "${TEST_EXECUTABLE}")
  message(FATAL_ERROR
          "doctest discovery: '${TEST_EXECUTABLE}' does not exist")
endif()

execute_process(
  COMMAND "${TEST_EXECUTABLE}" --list-test-cases
  OUTPUT_VARIABLE _out
  RESULT_VARIABLE _rc
  WORKING_DIRECTORY "${TEST_WORKING_DIR}")
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR
          "doctest discovery: '${TEST_EXECUTABLE}' --list-test-cases "
          "failed (${_rc}):\n${_out}")
endif()

# Names travel through CMake lists encoded: '[' / ']' / '\\' become
# control characters.  A raw '[' opens a bracket that hides every later
# ';' of the list, so a name with an unbalanced '[' (e.g. "partitions
# [0, n)") swallowed all the test cases listed after it into ONE ctest
# entry whose filter matched none of them; a trailing '\\' would escape
# the separator the same way.  _gtopt_dec restores a name for output.
string(ASCII 1 _GTOPT_LB)
string(ASCII 2 _GTOPT_RB)
string(ASCII 3 _GTOPT_BS)
function(_gtopt_enc var text)
  string(REPLACE "\\" "${_GTOPT_BS}" text "${text}")
  string(REPLACE "[" "${_GTOPT_LB}" text "${text}")
  string(REPLACE "]" "${_GTOPT_RB}" text "${text}")
  set(${var} "${text}" PARENT_SCOPE)
endfunction()
function(_gtopt_dec var text)
  string(REPLACE "${_GTOPT_LB}" "[" text "${text}")
  string(REPLACE "${_GTOPT_RB}" "]" text "${text}")
  string(REPLACE "${_GTOPT_BS}" "\\" text "${text}")
  set(${var} "${text}" PARENT_SCOPE)
endfunction()

# Keep the test-case lines of a doctest listing (encoded names).
function(_gtopt_listed_names var out)
  _gtopt_enc(out "${out}")
  string(REPLACE "\n" ";" _lines "${out}")
  set(_names)
  foreach(_l IN LISTS _lines)
    if(_l STREQUAL ""
       OR _l STREQUAL "==============================================================================="
       OR _l MATCHES "^${_GTOPT_LB}doctest${_GTOPT_RB} ")
      continue()
    endif()
    list(APPEND _names "${_l}")
  endforeach()
  set(${var} "${_names}" PARENT_SCOPE)
endfunction()

# Labels: test suite -> test cases (one process per suite).
execute_process(
  COMMAND "${TEST_EXECUTABLE}" --list-test-suites
  OUTPUT_VARIABLE _suites_out
  RESULT_VARIABLE _rc
  WORKING_DIRECTORY "${TEST_WORKING_DIR}")
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR
          "doctest discovery: '${TEST_EXECUTABLE}' --list-test-suites "
          "failed (${_rc}):\n${_suites_out}")
endif()
_gtopt_listed_names(_suites "${_suites_out}")
foreach(_suite IN LISTS _suites)
  _gtopt_dec(_suite "${_suite}")
  execute_process(
    COMMAND "${TEST_EXECUTABLE}" --list-test-cases "--test-suite=${_suite}"
    OUTPUT_VARIABLE _suite_out
    RESULT_VARIABLE _rc
    WORKING_DIRECTORY "${TEST_WORKING_DIR}")
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR
            "doctest discovery: --list-test-cases --test-suite=${_suite} "
            "failed (${_rc}):\n${_suite_out}")
  endif()
  _gtopt_listed_names(_suite_tests "${_suite_out}")
  foreach(_t IN LISTS _suite_tests)
    string(MD5 _k "${_t}")
    list(APPEND _label_${_k} "${_suite}")
  endforeach()
endforeach()

# Costs: committed table first, measured data (when present) overrides.
set(_cost_names)
if(NOT "${TEST_COST_FILE}" STREQUAL "" AND EXISTS "${TEST_COST_FILE}")
  file(READ "${TEST_COST_FILE}" _cost_text)
  _gtopt_enc(_cost_text "${_cost_text}")
  string(REPLACE "\n" ";" _cost_lines "${_cost_text}")
  foreach(_l IN LISTS _cost_lines)
    if(_l MATCHES "^[ \t]*#" OR NOT _l MATCHES "^([0-9.]+)[ \t]+(.+)$")
      continue()
    endif()
    set(_sec "${CMAKE_MATCH_1}")
    string(MD5 _k "${CMAKE_MATCH_2}")
    set(_cost_${_k} "${_sec}")
    set(_costname_${_k} "${CMAKE_MATCH_2}")
    list(APPEND _cost_names "${_k}")
  endforeach()
endif()
if(NOT "${TEST_COST_DATA}" STREQUAL "" AND EXISTS "${TEST_COST_DATA}")
  # ctest's format: "<name> <runs> <avg seconds>", then "---" and the
  # failed tests.  Names may hold spaces: match from the end of the line.
  file(READ "${TEST_COST_DATA}" _data_text)
  _gtopt_enc(_data_text "${_data_text}")
  string(REPLACE "\n" ";" _data_lines "${_data_text}")
  foreach(_l IN LISTS _data_lines)
    if(_l STREQUAL "---")
      break()
    endif()
    if(_l MATCHES "^(.+) [0-9]+ ([0-9.eE+-]+)$")
      string(MD5 _k "${CMAKE_MATCH_1}")
      set(_cost_${_k} "${CMAKE_MATCH_2}")
    endif()
  endforeach()
endif()

# Quote one argument the way doctestAddTests.cmake does.
# (a function, not a macro: macro arguments are substituted as text and
# would mangle test names holding `\` or `${`).
function(_gtopt_q var arg)
  if(arg MATCHES "[^-./:a-zA-Z0-9_]")
    set(${var} "[==[${arg}]==]" PARENT_SCOPE)
  else()
    set(${var} "${arg}" PARENT_SCOPE)
  endif()
endfunction()

set(_props)
foreach(_p IN LISTS TEST_PROPERTIES)
  _gtopt_q(_qp "${_p}")
  string(APPEND _props " ${_qp}")
endforeach()
if(NOT "${TEST_ENVIRONMENT}" STREQUAL "")
  # One argument holding the whole list (VAR=value;VAR=value).
  _gtopt_q(_qenv "${TEST_ENVIRONMENT}")
  string(APPEND _props " ENVIRONMENT ${_qenv}")
endif()
_gtopt_q(_qexe "${TEST_EXECUTABLE}")
_gtopt_q(_qwd "${TEST_WORKING_DIR}")

set(_tmp "${CTEST_FILE}.tmp")
file(WRITE "${_tmp}" "")
set(_chunk)
set(_n 0)
_gtopt_listed_names(_gtopt_names "${_out}")
foreach(_etest IN LISTS _gtopt_names)
  _gtopt_dec(_test "${_etest}")
  # Escape commas in the --test-case filter (doctest treats ',' as a
  # list separator), as doctestAddTests.cmake does.
  string(REPLACE "," "\\," _filter "${_test}")
  _gtopt_q(_qname "${_test}")
  _gtopt_q(_qfilter "--test-case=${_filter}")
  string(MD5 _k "${_etest}")
  set(_extra)
  if(DEFINED _label_${_k})
    list(JOIN _label_${_k} ";" _labels)
    _gtopt_q(_ql "${_labels}")
    string(APPEND _extra " LABELS ${_ql}")
  endif()
  if(DEFINED _cost_${_k})
    string(APPEND _extra " COST ${_cost_${_k}}")
  endif()
  set(_seen_${_k} 1)
  string(APPEND _chunk
         "add_test( ${_qname} ${_qexe} ${_qfilter})\n"
         "set_tests_properties( ${_qname} PROPERTIES WORKING_DIRECTORY "
         "${_qwd}${_props}${_extra})\n")
  math(EXPR _n "${_n} + 1")
  if(_n EQUAL 200)
    file(APPEND "${_tmp}" "${_chunk}")
    set(_chunk)
    set(_n 0)
  endif()
endforeach()
file(APPEND "${_tmp}" "${_chunk}")
file(RENAME "${_tmp}" "${CTEST_FILE}")

# A table entry that names no test case: the table went stale (renamed or
# removed test).  Warn, so it is noticed and fixed.
set(_stale)
foreach(_k IN LISTS _cost_names)
  if(NOT DEFINED _seen_${_k})
    _gtopt_dec(_name "${_costname_${_k}}")
    list(APPEND _stale "${_name}")
  endif()
endforeach()
if(_stale)
  list(LENGTH _stale _n_stale)
  list(JOIN _stale "\n  " _stale_txt)
  message(WARNING
          "doctest discovery: ${_n_stale} entries of ${TEST_COST_FILE} "
          "name no test case (update the table):\n  ${_stale_txt}")
endif()
