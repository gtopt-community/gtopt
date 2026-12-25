# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
# TEST ONLY (ctest gtopt.install_runpath): every installed ELF -- bin/gtopt
# and every plugin in lib/gtopt/plugins -- must find all its shared
# libraries from its install RUNPATH alone, and the same copies the build
# tree linked.  A non-system Arrow / Parquet (conda, ~/.local, ~/opt prefix)
# that fell out of the INSTALL_RPATH made the installed gtopt fail with
# "libparquet.so.2600: cannot open shared object file" (the RPATH scan did
# not follow gtopt -> gtopt_core -> Arrow::arrow_shared).
#
#   cmake -DEXE=<built gtopt> -DEXE_RPATH=<its INSTALL_RPATH, ':'-joined>
#         [-DPLUGINS=<p1>|<p2>...] [-DPLUGIN_RPATHS=<r1>|<r2>...]
#         -DBUILD_ROOT=<top build dir> -DWORK=<scratch dir>
#         -P check_install_runpath.cmake
#
# 1. Installs copies the way gtopt_install_with_rpath() does: file(COPY)
#    into <WORK>/prefix/{bin,lib/gtopt/plugins} + file(RPATH_SET) to the
#    target's INSTALL_RPATH.  Libraries the build tree itself produced
#    (the shared spdlog) are copied to <prefix>/lib, where `cmake
#    --install` puts them.
# 2. ldd of every installed copy, with LD_LIBRARY_PATH unset: no "not
#    found", and each library resolves to the same file as for the build
# tree copy (a stray same-soname library must not win).
#
# On a host whose Arrow is a system package this passes trivially; on one
# with a non-system Arrow (the nightly hosts, conda) it is the regression
# test.  check_install_rpath_scan.cmake tests the scan hermetically.

cmake_minimum_required(VERSION 3.25)
foreach(_v EXE EXE_RPATH BUILD_ROOT WORK)
  if(NOT ${_v})
    message(FATAL_ERROR "check_install_runpath: ${_v} is required")
  endif()
endforeach()

file(REAL_PATH "${BUILD_ROOT}" _build_root)

# ldd <file> with LD_LIBRARY_PATH unset -> list of "soname=path" (path is
# "not found" for a library the loader cannot find).
function(_ldd _file _out)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env --unset=LD_LIBRARY_PATH ldd "${_file}"
    OUTPUT_VARIABLE _txt ERROR_VARIABLE _err RESULT_VARIABLE _rc)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "ldd ${_file} failed (${_rc}):\n${_txt}\n${_err}")
  endif()
  string(REPLACE "\n" ";" _lines "${_txt}")
  set(_res "")
  foreach(_l IN LISTS _lines)
    if(_l MATCHES "^[ \t]*([^ \t]+)[ \t]+=>[ \t]+not found")
      list(APPEND _res "${CMAKE_MATCH_1}=not found")
    elseif(_l MATCHES "^[ \t]*([^ \t]+)[ \t]+=>[ \t]+([^ \t]+)[ \t]+\\(")
      list(APPEND _res "${CMAKE_MATCH_1}=${CMAKE_MATCH_2}")
    endif()
  endforeach()
  set(${_out} "${_res}" PARENT_SCOPE)
endfunction()

file(REMOVE_RECURSE "${WORK}")
set(_prefix "${WORK}/prefix")
file(MAKE_DIRECTORY "${_prefix}/bin" "${_prefix}/lib/gtopt/plugins")

set(_files "${EXE}")
set(_rpaths "${EXE_RPATH}")
set(_dests "bin")
if(PLUGINS)
  string(REPLACE "|" ";" _p "${PLUGINS}")
  string(REPLACE "|" ";" _r "${PLUGIN_RPATHS}")
  list(LENGTH _p _np)
  list(LENGTH _r _nr)
  if(NOT _np EQUAL _nr)
    message(FATAL_ERROR "check_install_runpath: ${_np} PLUGINS, ${_nr} "
                        "PLUGIN_RPATHS")
  endif()
  list(APPEND _files ${_p})
  list(APPEND _rpaths ${_r})
  foreach(_x IN LISTS _p)
    list(APPEND _dests "lib/gtopt/plugins")
  endforeach()
endif()

set(_failures "")
# sonames the installed executable resolves.  A plugin may leave them
# unresolved: the executable that dlopens it has already loaded them
# (GTOPT_INSTALL_RPATH_HOST_TARGETS, cmake_local/InstallRpath.cmake), e.g.
# an Arrow outside the system directories.
set(_host_sonames "")
set(_i 0)
foreach(_file IN LISTS _files)
  list(GET _rpaths ${_i} _rpath)
  list(GET _dests ${_i} _dest)
  math(EXPR _i "${_i} + 1")
  if(NOT EXISTS "${_file}")
    message(STATUS "skip (not built): ${_file}")
    continue()
  endif()
  get_filename_component(_name "${_file}" NAME)
  set(_inst "${_prefix}/${_dest}/${_name}")
  file(COPY_FILE "${_file}" "${_inst}")
  if(_rpath)
    file(RPATH_SET FILE "${_inst}" NEW_RPATH "${_rpath}")
  else()
    file(RPATH_REMOVE FILE "${_inst}")
  endif()

  # Build-tree resolution: the reference.  Libraries built in the tree are
  # installed to <prefix>/lib.
  _ldd("${_file}" _built)
  set(_expect "")
  foreach(_e IN LISTS _built)
    string(REGEX MATCH "^[^=]+" _so "${_e}")
    string(REGEX REPLACE "^[^=]+=" "" _path "${_e}")
    if(_path STREQUAL "not found")
      message(FATAL_ERROR "the build-tree ${_name} does not find ${_so}")
    endif()
    file(REAL_PATH "${_path}" _real)
    cmake_path(IS_PREFIX _build_root "${_real}" NORMALIZE _in_build)
    if(_in_build)
      if(NOT EXISTS "${_prefix}/lib/${_so}")
        file(COPY_FILE "${_real}" "${_prefix}/lib/${_so}")
      endif()
      file(REAL_PATH "${_prefix}/lib/${_so}" _real)
    endif()
    list(APPEND _expect "${_so}=${_real}")
  endforeach()

  _ldd("${_inst}" _got)
  message(STATUS "${_dest}/${_name}: RUNPATH ${_rpath}")
  foreach(_e IN LISTS _got)
    string(REGEX MATCH "^[^=]+" _so "${_e}")
    string(REGEX REPLACE "^[^=]+=" "" _path "${_e}")
    if(_path STREQUAL "not found")
      if(NOT _dest STREQUAL "bin" AND _so IN_LIST _host_sonames)
        continue()
      endif()
      list(APPEND _failures
           "${_dest}/${_name}: ${_so} not found (RUNPATH ${_rpath})")
      continue()
    endif()
    if(_dest STREQUAL "bin")
      list(APPEND _host_sonames "${_so}")
    endif()
    file(REAL_PATH "${_path}" _real)
    foreach(_x IN LISTS _expect)
      if(_x MATCHES "^([^=]+)=(.*)$" AND CMAKE_MATCH_1 STREQUAL _so
         AND NOT CMAKE_MATCH_2 STREQUAL _real)
        list(APPEND _failures
             "${_dest}/${_name}: ${_so} -> ${_real}, the build tree links "
             "${CMAKE_MATCH_2} (RUNPATH ${_rpath})")
      endif()
    endforeach()
  endforeach()
endforeach()

if(_failures)
  list(JOIN _failures "\n  " _msg)
  message(FATAL_ERROR "installed RUNPATH is incomplete:\n  ${_msg}")
endif()
message(STATUS "install RUNPATH: every library resolves (${_prefix})")
file(REMOVE_RECURSE "${WORK}")
