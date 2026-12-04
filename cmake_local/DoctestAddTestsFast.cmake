# Writes the CTest file of a doctest executable: one add_test +
# set_tests_properties per TEST_CASE, as doctest's doctestAddTests.cmake
# (same names, commands and properties), in linear time: the text is
# flushed to the file in chunks instead of growing one string per test.
# Used by cmake_local/DoctestDiscover.cmake, either with `cmake -P`
# (post_build) or include()d by ctest (lazy).
#
# Input: ARGS_FILE, a CMake file setting TEST_EXECUTABLE,
# TEST_WORKING_DIR, TEST_PROPERTIES and CTEST_FILE.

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
_gtopt_q(_qexe "${TEST_EXECUTABLE}")
_gtopt_q(_qwd "${TEST_WORKING_DIR}")

set(_tmp "${CTEST_FILE}.tmp")
file(WRITE "${_tmp}" "")
set(_chunk)
set(_n 0)
string(REPLACE "\n" ";" _lines "${_out}")
foreach(_test IN LISTS _lines)
  if(_test STREQUAL ""
     OR _test STREQUAL "==============================================================================="
     OR _test MATCHES "^\\[doctest\\] ")
    continue()
  endif()
  # Escape commas in the --test-case filter (doctest treats ',' as a
  # list separator), as doctestAddTests.cmake does.
  string(REPLACE "," "\\," _filter "${_test}")
  _gtopt_q(_qname "${_test}")
  _gtopt_q(_qfilter "--test-case=${_filter}")
  string(APPEND _chunk
         "add_test( ${_qname} ${_qexe} ${_qfilter})\n"
         "set_tests_properties( ${_qname} PROPERTIES WORKING_DIRECTORY "
         "${_qwd}${_props})\n")
  math(EXPR _n "${_n} + 1")
  if(_n EQUAL 200)
    file(APPEND "${_tmp}" "${_chunk}")
    set(_chunk)
    set(_n 0)
  endif()
endforeach()
file(APPEND "${_tmp}" "${_chunk}")
file(RENAME "${_tmp}" "${CTEST_FILE}")
