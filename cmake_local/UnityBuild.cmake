#[=======================================================================[.rst:
UnityBuild
----------

Enables CMake unity (jumbo) builds for faster compilation.

Unity builds combine multiple ``.cpp`` files into batches that are compiled
as a single translation unit, dramatically reducing redundant header parsing
and template instantiation.

Usage::

  include(UnityBuild)
  target_enable_unity_build(<target> [BATCH_SIZE <n>])

When no BATCH_SIZE is given, the batch size is computed automatically
**per source directory** so that each directory produces enough batches
to keep all cores busy.  Files in different directories are never mixed
in the same unity batch (via ``UNITY_GROUP``).

Unity builds can be disabled globally by setting
``-DGTOPT_UNITY_BUILD=OFF`` on the cmake command line.  The library
(``source/*.cpp``) is OFF by default and ON in the nightly full builds;
the test suite forces it ON.  In a unity batch every file of the batch
shares one translation unit, so file-local helpers (anonymous namespace,
``static``) in different ``source/*.cpp`` files need distinct names, or a
named namespace inside the anonymous one (see ``lindistflow_ac.cpp``).

clang-tidy database mode
^^^^^^^^^^^^^^^^^^^^^^^^

``-DGTOPT_TIDY_NON_UNITY=ON`` turns unity batching off for *every*
target, including the test suite (which otherwise forces it on), and
skips the project PCH (``target_gtopt_pch``).  ``compile_commands.json``
then has one self-contained entry per source file, which is what
clang-tidy needs: a unity batch is analysed as one opaque TU and its
diagnostics are not attributed per file.  Use it only for a dedicated
tidy build dir (``tools/run_tidy.sh``, CI clang-tidy job); normal
builds keep unity on.

Priority scheduling
^^^^^^^^^^^^^^^^^^^

Files marked with ``SKIP_UNITY_BUILD_INCLUSION ON`` compile as standalone
translation units alongside the batches.  To minimise critical-path build
time, callers should ``list(PREPEND)`` the slowest standalone files to
the front of the source list **before** creating the target — Ninja uses
source-list order as a tiebreaker when multiple edges are ready at the
same graph depth.

Relative includes (ccache sharing across checkouts)
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

CMake's own unity files ``#include`` every source by absolute path (its
``UNITY_BUILD_RELOCATABLE`` only covers sources under
``CMAKE_SOURCE_DIR``, which is ``all/`` here, not ``test/``).  The batch
file content then differs per checkout and ccache never shares a test
object between two worktrees.  With ``GTOPT_UNITY_RELATIVE_INCLUDES``
(default ON) this module writes the batch files itself, with the same
grouping and batch size, and includes each source by a path relative to
the batch file.  Two build dirs at the same position inside their
checkouts (``tools/mk_scratch_build.sh --in-tree``) then produce identical
batch files.  ``-DGTOPT_UNITY_RELATIVE_INCLUDES=OFF`` restores CMake's
unity files.

Requires ``CMAKE_CXX_SCAN_FOR_MODULES OFF`` (set by ``CxxStandard.cmake``)
so that the Ninja generator produces unity batch files instead of
individual per-file compilations.

#]=======================================================================]

option(GTOPT_UNITY_BUILD "Enable unity (jumbo) builds for faster compilation" OFF)
option(GTOPT_TIDY_NON_UNITY
       "clang-tidy database: no unity batches, no PCH (one entry per file)"
       OFF)

option(GTOPT_UNITY_RELATIVE_INCLUDES
       "Write unity batch files with relative #include paths (ccache reuse across checkouts)"
       ON)

# Detect available CPU cores once
include(ProcessorCount)
ProcessorCount(GTOPT_NPROC)
if(GTOPT_NPROC EQUAL 0)
  set(GTOPT_NPROC 4)
endif()

function(target_enable_unity_build target)
  cmake_parse_arguments(ARG "" "BATCH_SIZE" "" ${ARGN})

  if(NOT GTOPT_UNITY_BUILD OR GTOPT_TIDY_NON_UNITY)
    return()
  endif()

  get_target_property(_all_sources ${target} SOURCES)

  # Filter to only compilable sources (.cpp/.cxx/.cc) — headers don't
  # participate in unity batching but skew the file count.
  set(_sources)
  foreach(_src IN LISTS _all_sources)
    get_filename_component(_ext "${_src}" LAST_EXT)
    if(_ext MATCHES "^\\.(cpp|cxx|cc|c)$")
      list(APPEND _sources "${_src}")
    endif()
  endforeach()
  list(LENGTH _sources _n_sources)

  # ── Per-directory grouping and batch-size computation ──
  # Always assign UNITY_GROUP per directory so files from different
  # directories are never mixed in the same unity source (even when an
  # explicit BATCH_SIZE is provided).
  # 1. Discover unique directories among the target's sources.
  set(_dirs)
  foreach(_src IN LISTS _sources)
    get_filename_component(_dir "${_src}" DIRECTORY)
    # Normalise to a short label so the log is readable.
    file(RELATIVE_PATH _rel "${CMAKE_CURRENT_SOURCE_DIR}" "${_dir}")
    if("${_rel}" STREQUAL "")
      set(_rel ".")
    endif()
    list(APPEND _dirs "${_rel}")
  endforeach()
  list(REMOVE_DUPLICATES _dirs)

  # 2. For each directory, count files and assign UNITY_GROUP.
  set(_max_batch 2)
  foreach(_dir IN LISTS _dirs)
    # Collect sources in this directory.
    set(_dir_sources)
    foreach(_src IN LISTS _sources)
      get_filename_component(_abs_dir "${_src}" DIRECTORY)
      file(RELATIVE_PATH _rel "${CMAKE_CURRENT_SOURCE_DIR}" "${_abs_dir}")
      if("${_rel}" STREQUAL "")
        set(_rel ".")
      endif()
      if("${_rel}" STREQUAL "${_dir}")
        list(APPEND _dir_sources "${_src}")
      endif()
    endforeach()

    list(LENGTH _dir_sources _n_dir)
    if(_n_dir EQUAL 0)
      continue()
    endif()

    if(ARG_BATCH_SIZE)
      # Explicit batch size — use as-is but clamp to [1, n_dir].
      set(_batch ${ARG_BATCH_SIZE})
      if(_batch LESS 1)
        set(_batch 1)
      endif()
    else()
      # Batch size: enough batches to saturate cores, capped at 8.
      math(EXPR _batch "(${_n_dir} + ${GTOPT_NPROC} - 1) / ${GTOPT_NPROC}")
      if(_batch LESS 2)
        set(_batch 2)
      endif()
      if(_batch GREATER 8)
        set(_batch 8)
      endif()
    endif()
    if(_batch GREATER _n_dir)
      set(_batch ${_n_dir})
    endif()

    # Track the maximum batch size across directories — CMake uses a single
    # UNITY_BUILD_BATCH_SIZE per target, so we use the largest one and rely
    # on UNITY_GROUP to keep directories separate.
    if(_batch GREATER _max_batch)
      set(_max_batch ${_batch})
    endif()

    # Assign a per-directory unity group so files from different
    # directories are never mixed in the same unity source.
    string(REPLACE "/" "_" _group "dir_${_dir}")
    foreach(_src IN LISTS _dir_sources)
      set_source_files_properties("${_src}" PROPERTIES UNITY_GROUP "${_group}")
    endforeach()

    message(STATUS "  unity group '${_dir}': ${_n_dir} files, batch ${_batch}")
  endforeach()

  set(_batch ${_max_batch})

  if(GTOPT_UNITY_RELATIVE_INCLUDES)
    _gtopt_write_relative_unity(${target} ${_batch})
  else()
    set_target_properties(${target} PROPERTIES
      UNITY_BUILD ON
      UNITY_BUILD_BATCH_SIZE ${_batch}
    )
  endif()

  # ── Log SKIP_UNITY priority sources ──
  # Files with SKIP_UNITY_BUILD_INCLUSION compile as standalone TUs.
  # Combined with list(PREPEND) in the calling CMakeLists.txt, they appear
  # first in the source list — Ninja uses this as a tiebreaker when multiple
  # edges are ready at the same depth.
  get_target_property(_all_srcs ${target} SOURCES)
  set(_skip_srcs)
  foreach(_src IN LISTS _all_srcs)
    get_filename_component(_ext "${_src}" LAST_EXT)
    if(NOT _ext MATCHES "^\\.(cpp|cxx|cc|c)$")
      continue()
    endif()
    get_source_file_property(_skip "${_src}" SKIP_UNITY_BUILD_INCLUSION)
    if(_skip)
      list(APPEND _skip_srcs "${_src}")
    endif()
  endforeach()
  if(_skip_srcs)
    list(LENGTH _skip_srcs _n_skip)
    message(STATUS "  priority sources (${_n_skip}, SKIP_UNITY): ${_skip_srcs}")
  endif()

  message(STATUS "Unity build enabled for ${target} (batch size ${_batch}, ${GTOPT_NPROC} cores)")
endfunction()

# Write the unity batch files of <target> with relative #include paths
# (GTOPT_UNITY_RELATIVE_INCLUDES).  Same batching as CMake's UNITY_BUILD:
# sources in target order, split by UNITY_GROUP, BATCH_SIZE files per
# batch, SKIP_UNITY_BUILD_INCLUSION sources compiled on their own.  The
# batched sources become HEADER_FILE_ONLY (still listed in the target, not
# compiled on their own).  file(CONFIGURE) rewrites a batch only when its
# content changes, so a reconfigure does not rebuild every batch.
function(_gtopt_write_relative_unity target batch)
  get_target_property(_all ${target} SOURCES)
  set(_out_dir "${CMAKE_CURRENT_BINARY_DIR}/gtopt_unity/${target}")
  set(_groups)
  foreach(_src IN LISTS _all)
    get_filename_component(_ext "${_src}" LAST_EXT)
    if(NOT _ext MATCHES "^\\.(cpp|cxx|cc)$")
      continue()
    endif()
    get_source_file_property(_skip "${_src}" SKIP_UNITY_BUILD_INCLUSION)
    if(_skip)
      continue()
    endif()
    get_source_file_property(_grp "${_src}" UNITY_GROUP)
    if(NOT _grp)
      set(_grp "default")
    endif()
    if(NOT _grp IN_LIST _groups)
      list(APPEND _groups "${_grp}")
      set(_members_${_grp})
    endif()
    get_filename_component(_abs "${_src}" ABSOLUTE
                           BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    list(APPEND _members_${_grp} "${_abs}")
  endforeach()

  set(_batches)
  foreach(_grp IN LISTS _groups)
    set(_n 0)
    set(_idx 0)
    set(_content)
    foreach(_abs IN LISTS _members_${_grp})
      file(RELATIVE_PATH _rel "${_out_dir}" "${_abs}")
      string(APPEND _content
             "/* NOLINTNEXTLINE(bugprone-suspicious-include,misc-include-cleaner) */\n"
             "#include \"${_rel}\"\n\n")
      set_source_files_properties("${_abs}" TARGET_DIRECTORY ${target}
                                  PROPERTIES HEADER_FILE_ONLY ON)
      math(EXPR _n "${_n} + 1")
      if(_n EQUAL batch)
        set(_file "${_out_dir}/unity_${_grp}_${_idx}.cxx")
        file(CONFIGURE OUTPUT "${_file}"
             CONTENT "/* generated by gtopt UnityBuild.cmake */\n\n${_content}")
        list(APPEND _batches "${_file}")
        set(_n 0)
        set(_content)
        math(EXPR _idx "${_idx} + 1")
      endif()
    endforeach()
    if(_n GREATER 0)
      set(_file "${_out_dir}/unity_${_grp}_${_idx}.cxx")
      file(CONFIGURE OUTPUT "${_file}"
           CONTENT "/* generated by gtopt UnityBuild.cmake */\n\n${_content}")
      list(APPEND _batches "${_file}")
    endif()
  endforeach()

  # Drop batch files left over from an earlier configure (fewer sources).
  file(GLOB _old "${_out_dir}/unity_*.cxx")
  foreach(_f IN LISTS _old)
    if(NOT _f IN_LIST _batches)
      file(REMOVE "${_f}")
    endif()
  endforeach()

  target_sources(${target} PRIVATE ${_batches})
  list(LENGTH _batches _nb)
  message(STATUS "  ${target}: ${_nb} unity batches with relative includes "
                 "(GTOPT_UNITY_RELATIVE_INCLUDES)")
endfunction()
