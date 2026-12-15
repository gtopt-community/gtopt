#[=======================================================================[.rst:
DoctestDiscover
---------------

Registers every doctest TEST_CASE of a test executable as its own CTest
test, like doctest's ``doctest_discover_tests``, but cheaper.

Usage::

  include(DoctestDiscover)
  gtopt_doctest_discover_tests(<target> [PROPERTIES <prop> <value> ...]
                               [ENVIRONMENT <VAR=value> ...]
                               [COST_FILE <table>] [COST_DATA <file>])

``ENVIRONMENT``: the ENVIRONMENT property of every test case, as a list
(several variables; a list value inside ``PROPERTIES`` would be split
into separate property arguments).

Labels: every ``doctest::test_suite("x")`` becomes the ctest label ``x``
(as doctest's ``ADD_LABELS``), found with one ``--list-test-suites`` call
plus one ``--list-test-cases --test-suite=<x>`` call per suite, never one
process per test case.

Costs (``COST_FILE`` / ``COST_DATA``): ctest cannot read back its own
``Testing/Temporary/CTestCostData.txt`` for test names holding a space
(every doctest name: it splits the line at the first space), so the
longest test cases were never started first.  The script sets the
``COST`` property instead: from ``COST_DATA`` (that file, parsed from the
end of each line) when it holds the test, else from ``COST_FILE``
(``<seconds> <test name>`` per line, ``#`` comments).  A ``COST_FILE``
name that matches no test case gives a warning, so the table does not
go stale silently.

``GTOPT_DOCTEST_DISCOVERY`` (cache string) picks the mode:

``lazy`` (default)
  Nothing runs after the link.  The first ``ctest`` after a relink lists
  the test cases (``--list-test-cases``) and writes the CTest file; later
  ``ctest`` runs reuse it until the executable changes again.  A build
  that is not followed by ``ctest`` pays nothing.

``post_build``
  The same listing runs as a POST_BUILD step of the link, as doctest does.

``doctest``
  doctest's own ``doctest_discover_tests`` (the previous behaviour).

Why: doctest's discovery script grows the CTest file one string
concatenation per test case.  With ~7000 test cases that is quadratic and
took 28 s (quiet host) to 75 s (loaded) after every relink of
``gtoptTests``, against ~5 s for the link itself.  The script used here
(``DoctestAddTestsFast.cmake``) writes the file in chunks, so its cost is
linear.  Test names, commands and properties are the same as doctest's
(names with ``,`` escaped in the ``--test-case`` filter; same
WORKING_DIRECTORY).

#]=======================================================================]

set(GTOPT_DOCTEST_DISCOVERY "lazy" CACHE STRING
    "doctest test discovery: lazy (at ctest time), post_build, or doctest (upstream script)")
set_property(CACHE GTOPT_DOCTEST_DISCOVERY PROPERTY STRINGS
             lazy post_build doctest)

set(_GTOPT_DOCTEST_FAST_SCRIPT
    "${CMAKE_CURRENT_LIST_DIR}/DoctestAddTestsFast.cmake")

function(gtopt_doctest_discover_tests target)
  cmake_parse_arguments(ARG "" "COST_FILE;COST_DATA"
                        "PROPERTIES;ENVIRONMENT" ${ARGN})

  if(GTOPT_DOCTEST_DISCOVERY STREQUAL "doctest")
    # doctest's script splits a list-valued property: one variable only.
    set(_env)
    list(LENGTH ARG_ENVIRONMENT _n_env)
    if(_n_env GREATER 0)
      list(GET ARG_ENVIRONMENT 0 _env0)
      set(_env ENVIRONMENT "${_env0}")
      if(_n_env GREATER 1)
        message(WARNING "GTOPT_DOCTEST_DISCOVERY=doctest applies only "
                        "'${_env0}' of the test ENVIRONMENT "
                        "'${ARG_ENVIRONMENT}'; use lazy or post_build")
      endif()
    endif()
    doctest_discover_tests(${target} ADD_LABELS 1
                           PROPERTIES ${ARG_PROPERTIES} ${_env})
    return()
  endif()
  if(NOT GTOPT_DOCTEST_DISCOVERY MATCHES "^(lazy|post_build)$")
    message(FATAL_ERROR
            "GTOPT_DOCTEST_DISCOVERY='${GTOPT_DOCTEST_DISCOVERY}': "
            "use lazy, post_build or doctest")
  endif()

  set(_dir "${CMAKE_CURRENT_BINARY_DIR}")
  set(_tests_file "${_dir}/${target}_tests-gtopt.cmake")
  set(_include_file "${_dir}/${target}_include-gtopt.cmake")
  set(_args_file "${_dir}/${target}_discover_args-gtopt.cmake")

  # The properties go through a file: a list of (name value) pairs whose
  # values may hold ';' or '=' (ENVIRONMENT) survives that unchanged.
  set(_props_q)
  foreach(_p IN LISTS ARG_PROPERTIES)
    string(APPEND _props_q " [==[${_p}]==]")
  endforeach()
  file(GENERATE OUTPUT "${_args_file}" CONTENT
"set(TEST_EXECUTABLE [==[$<TARGET_FILE:${target}>]==])
set(TEST_WORKING_DIR [==[${_dir}]==])
set(TEST_PROPERTIES${_props_q})
set(CTEST_FILE [==[${_tests_file}]==])
set(TEST_ENVIRONMENT [==[${ARG_ENVIRONMENT}]==])
set(TEST_COST_FILE [==[${ARG_COST_FILE}]==])
set(TEST_COST_DATA [==[${ARG_COST_DATA}]==])
")

  if(GTOPT_DOCTEST_DISCOVERY STREQUAL "post_build")
    add_custom_command(
      TARGET ${target} POST_BUILD
      BYPRODUCTS "${_tests_file}"
      COMMAND "${CMAKE_COMMAND}" -D "ARGS_FILE=${_args_file}"
              -P "${_GTOPT_DOCTEST_FAST_SCRIPT}"
      VERBATIM)
    file(WRITE "${_include_file}"
"if(EXISTS [==[${_tests_file}]==])
  include([==[${_tests_file}]==])
else()
  add_test(${target}_NOT_BUILT ${target}_NOT_BUILT)
endif()
")
  else()
    # lazy: ctest evaluates this file on every run; it regenerates the
    # list only when the executable is newer than it.
    file(WRITE "${_include_file}"
"include([==[${_args_file}]==])
if(EXISTS \"\${TEST_EXECUTABLE}\")
  if(NOT EXISTS [==[${_tests_file}]==]
     OR \"\${TEST_EXECUTABLE}\" IS_NEWER_THAN [==[${_tests_file}]==]
     OR [==[${_args_file}]==] IS_NEWER_THAN [==[${_tests_file}]==]
     OR (NOT \"\${TEST_COST_FILE}\" STREQUAL \"\"
         AND \"\${TEST_COST_FILE}\" IS_NEWER_THAN [==[${_tests_file}]==]))
    set(ARGS_FILE [==[${_args_file}]==])
    include([==[${_GTOPT_DOCTEST_FAST_SCRIPT}]==])
  endif()
  include([==[${_tests_file}]==])
else()
  add_test(${target}_NOT_BUILT ${target}_NOT_BUILT)
endif()
")
  endif()

  set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES
               "${_include_file}")
endfunction()
