# TEST ONLY (ctest gtopt.plugin_runpath, gtopt.plugin_runpath.ipopt): an
# installed plugin must load the solver library it was linked against,
# never a stray same-soname copy left in <prefix>/lib.
#
#   cmake -DPLUGIN=<built plugin .so> [-DLIB=highs|ipopt|...]
#         -DINSTALL_RPATH=<its INSTALL_RPATH, ':'-joined>
#         -DREADELF=<readelf> -DWORK=<scratch dir> -P check_plugin_runpath.cmake
#
# LIB (default highs) names the solver library: lib<LIB>.so*.  The search
# path is DT_RUNPATH, or DT_RPATH for a plugin linked with
# --disable-new-dtags (the Ipopt NLP plugin); both are checked the same way.
#
# 1. Installs a copy of the plugin into <WORK>/prefix/lib/gtopt/plugins and
#    sets its RUNPATH the way gtopt_install_with_rpath() does (the Ipopt
#    plugin must have one at all: before #804's follow-up it had no Ipopt
#    directory, so a non-system Ipopt did not load from an install).
# 2. readelf -d: RUNPATH starts with $ORIGIN, ends with $ORIGIN/../..
#    (<prefix>/lib), and lists the directory of the lib<LIB> the build-tree
#    plugin resolves to (ldd) before it.
# 3. Puts a stray lib<LIB> (a copy of the real one) into <prefix>/lib:
#    ldd of the installed copy must still resolve lib<LIB> to the linked
#    directory.  With the old order ($ORIGIN:$ORIGIN/../..:<highs lib>) it
#    resolved to the stray.

# Script mode (-P) starts with default (OLD) policies: set them.
cmake_minimum_required(VERSION 3.25)
foreach(_v PLUGIN INSTALL_RPATH READELF WORK)
  if(NOT ${_v})
    message(FATAL_ERROR "check_plugin_runpath: ${_v} is required")
  endif()
endforeach()
if(NOT LIB)
  set(LIB highs)
endif()

function(_lib_of _file _out)
  execute_process(COMMAND ldd "${_file}" OUTPUT_VARIABLE _ldd
                  RESULT_VARIABLE _rc)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "ldd ${_file} failed (${_rc}):\n${_ldd}")
  endif()
  if(NOT _ldd MATCHES "lib${LIB}\\.so[^ \t]*[ \t]+=>[ \t]+([^ \t\n]+)")
    message(FATAL_ERROR "ldd ${_file}: no lib${LIB} line:\n${_ldd}")
  endif()
  set(${_out} "${CMAKE_MATCH_1}" PARENT_SCOPE)
endfunction()

# The lib<LIB> the plugin was linked against (build-tree RUNPATH).
_lib_of("${PLUGIN}" _linked)
if(_linked STREQUAL "not")
  message(FATAL_ERROR "the build-tree plugin does not find lib${LIB}")
endif()
get_filename_component(_linked_dir "${_linked}" DIRECTORY)
file(REAL_PATH "${_linked_dir}" _linked_dir_real)
file(REAL_PATH "${_linked}" _linked_real)
get_filename_component(_linked_name "${_linked}" NAME)

# 1. Install a copy, RUNPATH as gtopt_install_with_rpath() sets it.
file(REMOVE_RECURSE "${WORK}")
set(_plugdir "${WORK}/prefix/lib/gtopt/plugins")
file(MAKE_DIRECTORY "${_plugdir}")
get_filename_component(_pname "${PLUGIN}" NAME)
set(_inst "${_plugdir}/${_pname}")
file(COPY_FILE "${PLUGIN}" "${_inst}")
file(RPATH_SET FILE "${_inst}" NEW_RPATH "${INSTALL_RPATH}")

# 2. RUNPATH order (readelf -d).
execute_process(COMMAND "${READELF}" -d "${_inst}" OUTPUT_VARIABLE _dyn
                RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0
   OR NOT _dyn MATCHES "\\((RUNPATH|RPATH)\\)[^\n]*\\[([^]\n]*)\\]")
  message(FATAL_ERROR "readelf -d ${_inst}: no RUNPATH / RPATH:\n${_dyn}")
endif()
set(_tag "${CMAKE_MATCH_1}")
set(_runpath "${CMAKE_MATCH_2}")
message(STATUS "installed ${_pname} ${_tag}: ${_runpath}")
message(STATUS "linked lib${LIB}: ${_linked_real}")
string(REPLACE ":" ";" _entries "${_runpath}")
list(GET _entries 0 _first)
list(GET _entries -1 _last)
if(NOT _first STREQUAL "$ORIGIN")
  message(FATAL_ERROR "RUNPATH must start with $ORIGIN: ${_runpath}")
endif()
if(NOT _last STREQUAL "$ORIGIN/../..")
  message(FATAL_ERROR
    "RUNPATH must end with $ORIGIN/../.. (<prefix>/lib), after the solver "
    "library directories: ${_runpath}")
endif()
set(_found -1)
set(_i 0)
foreach(_e IN LISTS _entries)
  if(NOT _e MATCHES "^\\$ORIGIN" AND EXISTS "${_e}")
    file(REAL_PATH "${_e}" _e_real)
    if(_e_real STREQUAL _linked_dir_real)
      set(_found ${_i})
      break()
    endif()
  endif()
  math(EXPR _i "${_i} + 1")
endforeach()
list(FIND _entries "$ORIGIN/../.." _prefix_lib)
if(_found LESS 0 OR _found GREATER _prefix_lib)
  message(FATAL_ERROR
    "RUNPATH must list the linked lib${LIB} directory ${_linked_dir} before "
    "$ORIGIN/../..: ${_runpath}")
endif()

# 3. A stray lib<LIB> in <prefix>/lib is not loaded.
file(COPY_FILE "${_linked_real}" "${WORK}/prefix/lib/${_linked_name}")
_lib_of("${_inst}" _resolved)
get_filename_component(_resolved_dir "${_resolved}" DIRECTORY)
if(_resolved STREQUAL "not" OR NOT EXISTS "${_resolved_dir}")
  message(FATAL_ERROR "installed plugin: lib${LIB} not found (${_resolved})")
endif()
file(REAL_PATH "${_resolved_dir}" _resolved_dir_real)
if(NOT _resolved_dir_real STREQUAL _linked_dir_real)
  message(FATAL_ERROR
    "installed plugin loads ${_resolved} (stray in <prefix>/lib?), not the "
    "linked ${_linked}; RUNPATH: ${_runpath}")
endif()
message(STATUS "stray ${WORK}/prefix/lib/${_linked_name} ignored; "
               "lib${LIB} -> ${_resolved}")
