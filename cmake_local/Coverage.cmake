#[=======================================================================[.rst:
Coverage
--------

Provides the ``target_enable_coverage()`` function for instrumenting C++
targets with gcov/lcov-compatible coverage flags.

Usage::

  include(cmake_local/Coverage.cmake)

  option(ENABLE_TEST_COVERAGE "Enable coverage instrumentation" OFF)

  if(ENABLE_TEST_COVERAGE)
    target_enable_coverage(<target>)           # PUBLIC flags (executable)
    target_enable_coverage(<target> PRIVATE)   # PRIVATE flags (library)
  endif()

Function synopsis
^^^^^^^^^^^^^^^^^

.. code-block:: cmake

   target_enable_coverage(<target> [PRIVATE])

Applies the following flags to *target*:

* **Compile options**: ``-O0 -g -fprofile-arcs -ftest-coverage -fprofile-update=atomic``
* **Link options**:    ``-fprofile-arcs -ftest-coverage`` (always ``PUBLIC``)

The ``PRIVATE`` keyword selects the ``PRIVATE`` visibility scope of the
*compile* options (default is ``PUBLIC``).  Use ``PRIVATE`` for library
targets to avoid leaking coverage flags into consumer compile commands.
The *link* options stay ``PUBLIC`` either way: the objects of an
instrumented static library reference the gcov runtime
(``__gcov_merge_add``, ``__gcov_exit``), so every executable that links it
-- not only the ones that are themselves instrumented (the fuzz corpus
replays, ``gtoptCoreLinkCheck``) -- must link that runtime too.

.. note::
   These flags are GCC/Clang-specific.  The function is a no-op for MSVC.

#]=======================================================================]

include_guard(GLOBAL)

function(target_enable_coverage target)
  cmake_parse_arguments(PARSE_ARGV 1 _tec "PRIVATE" "" "")
  if(_tec_PRIVATE)
    set(_scope PRIVATE)
  else()
    set(_scope PUBLIC)
  endif()

  target_compile_options(
    ${target} ${_scope}
    -O0
    -g
    -fprofile-arcs
    -ftest-coverage
    -fprofile-update=atomic
  )
  target_link_options(${target} PUBLIC -fprofile-arcs -ftest-coverage)
endfunction()
