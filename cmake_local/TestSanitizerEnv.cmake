#[=======================================================================[.rst:
TestSanitizerEnv
----------------

Run-time environment every CTest test needs under a sanitizer build
(``USE_SANITIZER`` set).

Usage::

  include(TestSanitizerEnv)

Safe to include many times; it runs once, at the end of the top-level
directory, and reaches every test registered at configure time anywhere
in the tree (the doctest-discovered ``gtoptTests`` cases get the same
variables through ``_gtopt_doctest_env`` in ``test/CMakeLists.txt``).

``OMPI_MCA_memory=^patcher``: loading the Ipopt NLP plugin runs
``MPI_Init`` from libipopt's ELF initialiser, and Open MPI's memory
patcher segfaults under the ASan/TSan interceptors
(``opal_common_ucx_mca_register``; nightly 2026-12-18: ``cli_solvers``,
``gtopt.plugin_trust`` and every ``gtopt --solvers`` run).  The patcher
only feeds Open MPI's registration-cache hooks, which gtopt never uses.

#]=======================================================================]

include_guard(GLOBAL)

function(_gtopt_sanitizer_env_apply_dir DIR)
  get_property(_tests DIRECTORY "${DIR}" PROPERTY TESTS)
  foreach(_t IN LISTS _tests)
    # Plain value, set here: the deferred call runs in the top-level
    # scope, where a variable of the including directory is not visible.
    set_property(TEST "${_t}" DIRECTORY "${DIR}" APPEND
                 PROPERTY ENVIRONMENT_MODIFICATION
                 "OMPI_MCA_memory=set:^patcher")
  endforeach()
  get_property(_subdirs DIRECTORY "${DIR}" PROPERTY SUBDIRECTORIES)
  foreach(_sub IN LISTS _subdirs)
    _gtopt_sanitizer_env_apply_dir("${_sub}")
  endforeach()
endfunction()

function(_gtopt_sanitizer_env_apply)
  _gtopt_sanitizer_env_apply_dir("${CMAKE_SOURCE_DIR}")
  message(STATUS "USE_SANITIZER='${USE_SANITIZER}': every test runs with "
                 "OMPI_MCA_memory=^patcher")
endfunction()

if(USE_SANITIZER)
  cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}"
                 CALL _gtopt_sanitizer_env_apply)
endif()
