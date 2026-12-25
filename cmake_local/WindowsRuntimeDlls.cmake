# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#[=======================================================================[.rst:
WindowsRuntimeDlls
------------------

Windows builds: copy the runtime DLLs that ``gtopt.exe``,
``gtoptTests.exe`` and the solver plugins import next to each
executable, as an installed ``bin/`` would have them.

Why: gtopt loads its plugins with ``LoadLibraryExW`` and
``LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS``
(``platform::dynlib_open``).  That search never looks at ``PATH``: a
plugin's own imports (``libhighs.dll``, ``libstdc++-6.dll``, ...) are
found only in the plugin's directory, the executable's directory and
System32.  Without this step a build tree cannot load any plugin
("Module not found"), whatever ``PATH`` says (native MSYS2 shell or
Wine).

Include mode: ``gtopt_windows_runtime_dlls(DESTINATIONS <target>...
PLUGIN_TARGETS <target>... [SEARCH_DIRS <dir>...] [EXTRA_LIBRARIES
<dll>...])`` adds one ALL target
``gtopt_windows_runtime_dlls_<target>`` per executable that runs this
file in script mode after it and the plugins are built.

Script mode (``cmake -P``): resolves the imports with
``file(GET_RUNTIME_DEPENDENCIES)`` (PE, objdump) over ``EXECUTABLES``
and every ``*.dll`` in ``PLUGIN_DIRS``, searching ``SEARCH_DIRS``;
copies each resolved DLL that is not a system one to every directory of
``DEST_DIRS`` (only when it changed).  ``EXTRA_LIBRARIES`` are DLLs that
nothing imports but that a library loads at run time from its own
directory (HiGHS's ``highs_extras.dll`` = HiPO, loaded by
``libhighs.dll``): copied too, and their own imports (OpenBLAS, the
Fortran runtime) resolved like the others.
#]=======================================================================]

if(CMAKE_SCRIPT_MODE_FILE)
  # The lists arrive '|'-separated (a ';' would split the -D argument).
  foreach(_v EXECUTABLES PLUGIN_DIRS SEARCH_DIRS DEST_DIRS EXTRA_LIBRARIES)
    string(REPLACE "|" ";" ${_v} "${${_v}}")
    list(REMOVE_DUPLICATES ${_v})
  endforeach()
  set(CMAKE_GET_RUNTIME_DEPENDENCIES_PLATFORM "windows+pe")
  set(CMAKE_GET_RUNTIME_DEPENDENCIES_TOOL "objdump")
  set(CMAKE_GET_RUNTIME_DEPENDENCIES_COMMAND "${OBJDUMP}")

  set(_libs "")
  foreach(_dir IN LISTS PLUGIN_DIRS)
    file(GLOB _found "${_dir}/*.dll")
    list(APPEND _libs ${_found})
  endforeach()

  # CMake matches PE import names case-insensitively by lowering them,
  # which misses mixed-case files (libCbc-3.dll) on a case-sensitive file
  # system (a cross build).  Unresolved names are therefore looked up
  # case-insensitively here and fed back in until nothing new turns up.
  set(_resolved ${EXTRA_LIBRARIES})
  set(_scan ${_libs} ${EXTRA_LIBRARIES})
  set(_exes ${EXECUTABLES})
  while(_exes OR _scan)
    file(GET_RUNTIME_DEPENDENCIES
      EXECUTABLES ${_exes}
      LIBRARIES ${_scan}
      DIRECTORIES ${SEARCH_DIRS}
      PRE_EXCLUDE_REGEXES "^api-ms-" "^ext-ms-"
      POST_EXCLUDE_REGEXES "[/\\\\][Ss]ystem32[/\\\\]"
      RESOLVED_DEPENDENCIES_VAR _found
      UNRESOLVED_DEPENDENCIES_VAR _unresolved
      CONFLICTING_DEPENDENCIES_PREFIX _conflict
    )
    set(_exes "")
    set(_scan "")
    # A copy staged by an earlier run (next to the executable) conflicts
    # with its source: take the one from the search directories.
    foreach(_name IN LISTS _conflict_FILENAMES)
      foreach(_c IN LISTS _conflict_${_name})
        foreach(_dir IN LISTS SEARCH_DIRS)
          if(_c MATCHES "^${_dir}/")
            list(APPEND _found "${_c}")
          endif()
        endforeach()
      endforeach()
    endforeach()
    # Mixed-case names CMake could not find.
    foreach(_name IN LISTS _unresolved)
      string(TOLOWER "${_name}" _lname)
      foreach(_dir IN LISTS SEARCH_DIRS)
        file(GLOB _cands "${_dir}/*.dll")
        foreach(_c IN LISTS _cands)
          get_filename_component(_cn "${_c}" NAME)
          string(TOLOWER "${_cn}" _lcn)
          if(_lcn STREQUAL _lname)
            list(APPEND _found "${_c}")
          endif()
        endforeach()
      endforeach()
    endforeach()
    # Scan the imports of each DLL found for the first time.
    foreach(_dll IN LISTS _found)
      if(NOT _dll IN_LIST _resolved)
        list(APPEND _resolved "${_dll}")
        list(APPEND _scan "${_dll}")
      endif()
    endforeach()
  endwhile()
  # Unresolved = Windows system DLLs (kernel32, ucrtbase, ...): expected.
  foreach(_dest IN LISTS DEST_DIRS)
    foreach(_dll IN LISTS _resolved)
      get_filename_component(_name "${_dll}" NAME)
      if(NOT EXISTS "${_dest}/${_name}"
         OR "${_dll}" IS_NEWER_THAN "${_dest}/${_name}")
        file(COPY_FILE "${_dll}" "${_dest}/${_name}" ONLY_IF_DIFFERENT)
      endif()
    endforeach()
  endforeach()
  list(LENGTH _resolved _n)
  message(STATUS "gtopt: ${_n} runtime DLLs next to ${DEST_DIRS}")
  return()
endif()

include_guard(GLOBAL)

set(GTOPT_WINDOWS_RUNTIME_DLLS_SCRIPT "${CMAKE_CURRENT_LIST_FILE}")

# gtopt_windows_runtime_dlls(DESTINATIONS <exe target>...
#                            PLUGIN_TARGETS <module target>...
#                            [SEARCH_DIRS <dir>...]
#                            [EXTRA_LIBRARIES <dll>...])
function(gtopt_windows_runtime_dlls)
  cmake_parse_arguments(ARG "" ""
                        "DESTINATIONS;PLUGIN_TARGETS;SEARCH_DIRS;EXTRA_LIBRARIES"
                        ${ARGN})
  if(NOT WIN32)
    return()
  endif()
  set(_search ${ARG_SEARCH_DIRS})
  if(GTOPT_MSYS2_SYSROOT)
    list(APPEND _search "${GTOPT_MSYS2_SYSROOT}/bin")
  endif()
  if(NOT CMAKE_CROSSCOMPILING)
    # Native MSYS2 / MinGW: the runtime DLLs sit next to the compiler.
    get_filename_component(_cc_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    list(APPEND _search "${_cc_dir}")
  endif()
  # Build-tree shared libraries (spdlog.dll) are found where they are built.
  if(TARGET spdlog)
    get_target_property(_type spdlog TYPE)
    if(_type STREQUAL "SHARED_LIBRARY")
      list(APPEND _search "$<TARGET_FILE_DIR:spdlog>")
    endif()
  endif()
  set(_plugin_dirs "")
  set(_plugins "")
  foreach(_t IN LISTS ARG_PLUGIN_TARGETS)
    if(TARGET ${_t})
      list(APPEND _plugin_dirs "$<TARGET_FILE_DIR:${_t}>")
      list(APPEND _plugins ${_t})
    endif()
  endforeach()
  list(REMOVE_DUPLICATES _plugin_dirs)
  string(REPLACE ";" "|" _plugin_dirs "${_plugin_dirs}")
  string(REPLACE ";" "|" _search "${_search}")
  string(REPLACE ";" "|" _extra "${ARG_EXTRA_LIBRARIES}")
  # One target per executable (gtopt_windows_runtime_dlls_<target>), so
  # building gtopt.exe alone does not drag in the tests.
  foreach(_t IN LISTS ARG_DESTINATIONS)
    if(NOT TARGET ${_t})
      continue()
    endif()
    add_custom_target(gtopt_windows_runtime_dlls_${_t} ALL
      COMMAND "${CMAKE_COMMAND}"
        "-DEXECUTABLES=$<TARGET_FILE:${_t}>"
        "-DPLUGIN_DIRS=${_plugin_dirs}"
        "-DSEARCH_DIRS=${_search}"
        "-DDEST_DIRS=$<TARGET_FILE_DIR:${_t}>"
        "-DEXTRA_LIBRARIES=${_extra}"
        "-DOBJDUMP=${CMAKE_OBJDUMP}"
        -P "${GTOPT_WINDOWS_RUNTIME_DLLS_SCRIPT}"
      DEPENDS ${_t} ${_plugins}
      COMMENT "Copying the runtime DLLs next to ${_t}"
      VERBATIM)
  endforeach()
endfunction()
