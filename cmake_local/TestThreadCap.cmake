#[=======================================================================[.rst:
TestThreadCap
-------------

Caps the cores each CTest test process uses, so ``ctest -jN`` does not
oversubscribe the host.

Usage::

  include(TestThreadCap)

Include it from every project that registers tests (safe to include many
times).  Option:

``GTOPT_TEST_THREAD_CAP`` (default ``2``)
  ``N > 0``: every test runs with ``GTOPT_TEST_THREADS=N``.  gtopt reads
  it (``include/gtopt/hardware_info.hpp``): ``physical_concurrency()``,
  and so every work pool sized from it, returns at most ``N``, and the
  solvers whose default is "every core" (CPLEX, MindOpt with
  ``threads = 0``; HiGHS for a MIP) use at most ``N`` threads.  An
  explicit ``threads`` option still wins.  ``0`` restores the old
  behaviour (no cap).

Why: without a cap each of the ``-jN`` test processes sizes its pools and
solver threads for the whole host.  In the nightly (``ctest -j20`` on 20
cores) ``e2e_uc_pricing_*`` took 30-80 s; the same case alone takes 1 s.

Effect (when ``N > 0``)
^^^^^^^^^^^^^^^^^^^^^^^

* At the end of the top-level directory (``cmake_language(DEFER)``), every
  test registered at configure time anywhere in the tree gets
  ``GTOPT_TEST_THREADS=N`` via ``ENVIRONMENT_MODIFICATION``, unless it
  sets ``GTOPT_TEST_THREADS`` itself.
* The doctest-discovered unit tests (registered at ctest time) get it from
  ``test/CMakeLists.txt`` through their ``ENVIRONMENT``.

#]=======================================================================]

include_guard(GLOBAL)

set(GTOPT_TEST_THREAD_CAP "2" CACHE STRING
    "GTOPT_TEST_THREADS for every ctest test (cores per test process; 0 = no cap)")
if(NOT GTOPT_TEST_THREAD_CAP MATCHES "^[0-9]+$")
  message(FATAL_ERROR "GTOPT_TEST_THREAD_CAP='${GTOPT_TEST_THREAD_CAP}': "
                      "use a non-negative integer (0 = no cap)")
endif()

function(_gtopt_test_thread_cap_has TEST_NAME DIR OUT_VAR)
  set(_found FALSE)
  foreach(_prop ENVIRONMENT ENVIRONMENT_MODIFICATION)
    get_property(_env TEST "${TEST_NAME}" DIRECTORY "${DIR}" PROPERTY ${_prop})
    foreach(_entry IN LISTS _env)
      if(_entry MATCHES "^GTOPT_TEST_THREADS=")
        set(_found TRUE)
      endif()
    endforeach()
  endforeach()
  set(${OUT_VAR} ${_found} PARENT_SCOPE)
endfunction()

function(_gtopt_test_thread_cap_apply_dir DIR)
  get_property(_tests DIRECTORY "${DIR}" PROPERTY TESTS)
  foreach(_t IN LISTS _tests)
    _gtopt_test_thread_cap_has("${_t}" "${DIR}" _has)
    if(NOT _has)
      set_property(TEST "${_t}" DIRECTORY "${DIR}" APPEND
                   PROPERTY ENVIRONMENT_MODIFICATION
                   "GTOPT_TEST_THREADS=set:${GTOPT_TEST_THREAD_CAP}")
      set_property(GLOBAL APPEND PROPERTY _GTOPT_TEST_THREAD_CAPPED "${_t}")
    endif()
  endforeach()
  get_property(_subdirs DIRECTORY "${DIR}" PROPERTY SUBDIRECTORIES)
  foreach(_sub IN LISTS _subdirs)
    _gtopt_test_thread_cap_apply_dir("${_sub}")
  endforeach()
endfunction()

function(_gtopt_test_thread_cap_apply)
  _gtopt_test_thread_cap_apply_dir("${CMAKE_SOURCE_DIR}")
  get_property(_capped GLOBAL PROPERTY _GTOPT_TEST_THREAD_CAPPED)
  list(LENGTH _capped _n)
  message(STATUS "GTOPT_TEST_THREAD_CAP: ${_n} configure-time tests run "
                 "with GTOPT_TEST_THREADS=${GTOPT_TEST_THREAD_CAP}")
endfunction()

if(GTOPT_TEST_THREAD_CAP GREATER 0)
  cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}"
                 CALL _gtopt_test_thread_cap_apply)
endif()
