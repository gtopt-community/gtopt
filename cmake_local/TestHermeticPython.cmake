#[=======================================================================[.rst:
TestHermeticPython
------------------

Every CTest test imports gtopt's Python packages from THIS checkout,
never from a copy installed in the user or system site-packages
(a stale ``gtopt_scripts`` in ``~/.local`` shadowed the
checkout's ``gtopt_shared`` and broke the ``e2e_*_sddp_validate`` tests).

Usage::

  include(TestHermeticPython)

Include it from every project that registers tests (safe to include many
times; it runs once, at the end of the top-level directory).

Option ``GTOPT_TEST_HERMETIC_PYTHON`` (default ``ON``): every test
registered at configure time anywhere in the tree gets
``PYTHONPATH=path_list_prepend:<checkout>/scripts`` through
``ENVIRONMENT_MODIFICATION``, so a Python tool started by a test (a
validator, a converter, ``python -m <tool>``, pytest) resolves
``gtopt_shared``, ``plp2gtopt``, ... from the checkout first.  It composes
with a test's own ``PYTHONPATH`` (``ENVIRONMENT_MODIFICATION`` applies
after ``ENVIRONMENT``).  C++ tests are unaffected.  The pytest sessions
also refuse foreign gtopt packages or stray gtopt distributions
(``scripts/gtopt_shared/testing/hermetic.py``; opt-out
``GTOPT_TEST_ALLOW_EXTERNAL=1`` at run time).

``OFF`` restores the old behaviour (each registration sets its own
``PYTHONPATH``, or none).

Not done: a project venv (``uv venv`` from ``scripts/pyproject.toml``)
for the CTest Python tests.  The dev and CI hosts install the scripts
dependencies into the system or user site (``uv pip install --system -e
./scripts[dev]``); the third-party packages may come from there, only
gtopt's own packages are pinned to the checkout.

#]=======================================================================]

include_guard(GLOBAL)

option(GTOPT_TEST_HERMETIC_PYTHON
       "Every CTest test imports gtopt's Python packages from this checkout"
       ON)

# The gtopt checkout this module belongs to (cmake_local/..).
get_filename_component(_gtopt_hermetic_scripts
                       "${CMAKE_CURRENT_LIST_DIR}/../scripts" REALPATH)

function(_gtopt_hermetic_python_apply_dir DIR)
  get_property(_tests DIRECTORY "${DIR}" PROPERTY TESTS)
  foreach(_t IN LISTS _tests)
    set_property(TEST "${_t}" DIRECTORY "${DIR}" APPEND
                 PROPERTY ENVIRONMENT_MODIFICATION
                 "PYTHONPATH=path_list_prepend:${_gtopt_hermetic_scripts}")
    set_property(GLOBAL APPEND PROPERTY _GTOPT_HERMETIC_TESTS "${_t}")
  endforeach()
  get_property(_subdirs DIRECTORY "${DIR}" PROPERTY SUBDIRECTORIES)
  foreach(_sub IN LISTS _subdirs)
    _gtopt_hermetic_python_apply_dir("${_sub}")
  endforeach()
endfunction()

function(_gtopt_hermetic_python_apply)
  _gtopt_hermetic_python_apply_dir("${CMAKE_SOURCE_DIR}")
  get_property(_all GLOBAL PROPERTY _GTOPT_HERMETIC_TESTS)
  list(LENGTH _all _n)
  message(STATUS "GTOPT_TEST_HERMETIC_PYTHON: ${_n} tests import gtopt's "
                 "Python packages from ${_gtopt_hermetic_scripts}")
endfunction()

if(GTOPT_TEST_HERMETIC_PYTHON AND IS_DIRECTORY "${_gtopt_hermetic_scripts}")
  cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}"
                 CALL _gtopt_hermetic_python_apply)
endif()
