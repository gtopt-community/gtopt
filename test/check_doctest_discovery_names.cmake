# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
# TEST ONLY (ctest cmake.doctest_discovery_names): the lazy / post_build
# doctest discovery (cmake_local/DoctestAddTestsFast.cmake) registers ONE
# ctest entry per test case whatever the name holds.
#
#   cmake -DCMAKE_LOCAL=<cmake_local dir> -DWORK=<scratch dir>
#         -P check_doctest_discovery_names.cmake
#
# A fake test executable (POSIX sh) lists names with an unbalanced '[',
# an unbalanced ']', balanced brackets, a trailing '\', a ',' and UTF-8.
# Before the fix the name "... partitions [0, n)" opened a CMake bracket
# that hid every later ';' of the listing: all the test cases after it
# became one ctest entry (8130 names on master 90e49e7c4) whose
# --test-case filter matched none of them, so none ran on its own.
# Checks, through `ctest --show-only=json-v1` and a real `ctest` run:
# the entry count and names, the filter of every entry selects exactly
# its test case, the label of a suite and a COST from a cost table line
# holding '['.

cmake_minimum_required(VERSION 3.25)
foreach(_v CMAKE_LOCAL WORK)
  if(NOT ${_v})
    message(FATAL_ERROR "check_doctest_discovery_names: ${_v} is required")
  endif()
endforeach()

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

# The names, one per line, exactly as the executable prints them.
set(_names_txt [==[a - partitions [0, n)
b - plain name
c - closes ] alone
d - [balanced] brackets
e - trailing backslash \
f - comma, separated
g - utf8 ñandú · Δt ≤ 1
]==])
file(WRITE "${WORK}/names.txt" "${_names_txt}")
set(_n_expected 7)

# Fake doctest executable: --list-test-cases (optionally per suite),
# --list-test-suites, and --test-case=<filter> that exits 0 only when the
# filter (with doctest's '\,' unescaped) names exactly one listed case.
file(WRITE "${WORK}/fake_tests.sh" [==[#!/bin/sh
dir=$(dirname "$0")
case "$*" in
  *--list-test-suites*)
    printf '[doctest] doctest version is "2.4"\n'
    printf '[doctest] run with "--help" for options\n'
    printf '===============================================================================\n'
    printf 'suite_x\n'
    exit 0 ;;
  *--test-suite=suite_x*)
    printf '[doctest] doctest version is "2.4"\n'
    printf 'a - partitions [0, n)\n'
    exit 0 ;;
  *--list-test-cases*)
    printf '[doctest] doctest version is "2.4"\n'
    printf '===============================================================================\n'
    cat "$dir/names.txt"
    printf '===============================================================================\n'
    printf '[doctest] unskipped test cases passing the current filters: 7\n'
    exit 0 ;;
esac
for a in "$@"; do
  case "$a" in
    --test-case=*)
      f=${a#--test-case=}
      f=$(printf '%s' "$f" | sed 's/\\,/,/g')
      n=$(grep -cxF -- "$f" "$dir/names.txt")
      [ "$n" = 1 ] && exit 0
      echo "filter matches $n test cases: $f" >&2
      exit 1 ;;
  esac
done
echo "no --test-case filter" >&2
exit 2
]==])
file(CHMOD "${WORK}/fake_tests.sh" PERMISSIONS OWNER_READ OWNER_WRITE
     OWNER_EXECUTE GROUP_READ GROUP_EXECUTE)

file(WRITE "${WORK}/costs.txt"
     "# seconds name\n42 a - partitions [0, n)\n7 c - closes ] alone\n")

set(_ctest_file "${WORK}/fake_tests-gtopt.cmake")
file(WRITE "${WORK}/args.cmake"
"set(TEST_EXECUTABLE [==[${WORK}/fake_tests.sh]==])
set(TEST_WORKING_DIR [==[${WORK}]==])
set(TEST_PROPERTIES [==[TIMEOUT]==] [==[60]==])
set(CTEST_FILE [==[${_ctest_file}]==])
set(TEST_ENVIRONMENT [==[A=1;B=2]==])
set(TEST_COST_FILE [==[${WORK}/costs.txt]==])
set(TEST_COST_DATA [==[]==])
")
execute_process(
  COMMAND "${CMAKE_COMMAND}" "-DARGS_FILE=${WORK}/args.cmake"
          -P "${CMAKE_LOCAL}/DoctestAddTestsFast.cmake"
  RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "discovery failed (${_rc}):\n${_out}\n${_err}")
endif()
set(_failures "")
if(_err MATCHES "name no test case")
  list(APPEND _failures "cost table entries not matched:\n${_err}")
endif()
file(WRITE "${WORK}/CTestTestfile.cmake" "include([==[${_ctest_file}]==])\n")

execute_process(
  COMMAND "${CMAKE_CTEST_COMMAND}" --show-only=json-v1
  WORKING_DIRECTORY "${WORK}"
  RESULT_VARIABLE _rc OUTPUT_VARIABLE _json ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "ctest --show-only failed (${_rc}):\n${_err}")
endif()

string(JSON _n LENGTH "${_json}" tests)
if(NOT _n EQUAL _n_expected)
  list(APPEND _failures "${_n} ctest entries, want ${_n_expected}")
endif()

math(EXPR _last "${_n} - 1")
set(_got_names "")
foreach(_i RANGE 0 ${_last})
  string(JSON _name GET "${_json}" tests ${_i} name)
  string(APPEND _got_names "${_name}\n")
  string(JSON _np LENGTH "${_json}" tests ${_i} properties)
  set(_labels "")
  set(_cost "")
  math(EXPR _plast "${_np} - 1")
  foreach(_j RANGE 0 ${_plast})
    string(JSON _pn GET "${_json}" tests ${_i} properties ${_j} name)
    if(_pn STREQUAL "LABELS")
      string(JSON _labels GET "${_json}" tests ${_i} properties ${_j} value)
    elseif(_pn STREQUAL "COST")
      string(JSON _cost GET "${_json}" tests ${_i} properties ${_j} value)
    endif()
  endforeach()
  if(_name STREQUAL "a - partitions [0, n)")
    if(NOT _labels MATCHES "suite_x")
      list(APPEND _failures "'${_name}': label suite_x missing (${_labels})")
    endif()
    if(NOT _cost EQUAL 42)
      list(APPEND _failures "'${_name}': COST '${_cost}', want 42")
    endif()
  elseif(_name STREQUAL "c - closes ] alone")
    if(NOT _cost EQUAL 7)
      list(APPEND _failures "'${_name}': COST '${_cost}', want 7")
    endif()
  endif()
endforeach()
if(NOT _got_names STREQUAL _names_txt)
  list(APPEND _failures "names differ:\n--- got\n${_got_names}--- want\n${_names_txt}")
endif()

# Every entry runs, and its filter names exactly its own test case.
execute_process(
  COMMAND "${CMAKE_CTEST_COMMAND}" --output-on-failure
  WORKING_DIRECTORY "${WORK}"
  RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
  list(APPEND _failures "ctest run failed (${_rc}):\n${_out}\n${_err}")
endif()

if(_failures)
  list(JOIN _failures "\n  " _msg)
  message(FATAL_ERROR "doctest discovery:\n  ${_msg}")
endif()
message(STATUS "doctest discovery: ${_n} names -> ${_n} ctest entries, OK")
file(REMOVE_RECURSE "${WORK}")
