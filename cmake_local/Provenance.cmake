# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#[=======================================================================[.rst:
Provenance
----------

Build provenance of the install manifest.  Configure time collects
the dependencies gtopt is built against (name, version and, for a CPM
source checkout, its git commit); at the end of the configure they are
written to ``${CMAKE_BINARY_DIR}/gtopt-provenance.cmake``, which the
install step (``WriteInstallManifest.cmake``) reads and records as SLSA
``resolvedDependencies``.  Cheap: one ``git rev-parse`` per CPM package.

``gtopt_provenance_dependency(<name> [VERSION <v>] [VERSION_VARS <var>...]
[SOURCE_DIR <dir>])``
  Record one dependency.  The version is ``VERSION``, else the first
  non-empty of ``VERSION_VARS`` (read in the caller's scope), else the
  CPM package version.  ``SOURCE_DIR``: a git checkout whose ``HEAD``
  commit is recorded.  A dependency without any version is skipped.
#]=======================================================================]

include_guard(GLOBAL)

set(GTOPT_PROVENANCE_FILE "${CMAKE_BINARY_DIR}/gtopt-provenance.cmake"
    CACHE INTERNAL "Dependencies recorded in the install manifest")

function(gtopt_provenance_dependency name)
  cmake_parse_arguments(PARSE_ARGV 1 _pd "" "VERSION;SOURCE_DIR" "VERSION_VARS")
  set(_ver "${_pd_VERSION}")
  foreach(_v IN LISTS _pd_VERSION_VARS)
    if(_ver STREQUAL "" AND DEFINED ${_v} AND NOT "${${_v}}" STREQUAL "")
      set(_ver "${${_v}}")
    endif()
  endforeach()
  if(_ver STREQUAL "" AND DEFINED CPM_PACKAGE_${name}_VERSION)
    set(_ver "${CPM_PACKAGE_${name}_VERSION}")
  endif()
  set(_commit "")
  if(_pd_SOURCE_DIR AND EXISTS "${_pd_SOURCE_DIR}/.git")
    find_package(Git QUIET)
    if(GIT_FOUND)
      execute_process(
        COMMAND "${GIT_EXECUTABLE}" -C "${_pd_SOURCE_DIR}" rev-parse HEAD
        OUTPUT_VARIABLE _commit OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET RESULT_VARIABLE _rc)
      if(NOT _rc EQUAL 0 OR NOT _commit MATCHES "^[0-9a-f]+$")
        set(_commit "")
      endif()
    endif()
  endif()
  if(_ver STREQUAL "" AND _commit STREQUAL "")
    return()
  endif()
  # name|version|commit, written into a quoted CMake string: '|', ';',
  # '"', backslash and '$' cannot appear in the fields.
  string(REGEX REPLACE "[|;\"\\\\$]" "_" _ver "${_ver}")
  set_property(GLOBAL APPEND PROPERTY GTOPT_PROVENANCE_DEPS
               "${name}|${_ver}|${_commit}")
endfunction()

# Written once, at the end of the top-level directory (every plugin
# directory has recorded its solver by then).
function(gtopt_provenance_write)
  get_property(_deps GLOBAL PROPERTY GTOPT_PROVENANCE_DEPS)
  list(REMOVE_DUPLICATES _deps)
  list(SORT _deps COMPARE STRING)
  file(WRITE "${GTOPT_PROVENANCE_FILE}" "set(GTOPT_IM_DEPS \"${_deps}\")\n")
endfunction()

get_property(_gtopt_prov_deferred GLOBAL PROPERTY GTOPT_PROVENANCE_DEFERRED)
if(NOT _gtopt_prov_deferred)
  set_property(GLOBAL PROPERTY GTOPT_PROVENANCE_DEFERRED TRUE)
  cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}"
                 CALL gtopt_provenance_write)
endif()
unset(_gtopt_prov_deferred)
