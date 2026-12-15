# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# ELF / Mach-O link spellings of cmake_local/LinkerPlatform.cmake, both
# branches on any host (the platform is the APPLE variable).  Linux keeps
# exactly the values it had before the module existed.
#
# Usage: cmake -DSOURCE_DIR=<repo> -P check_linker_platform.cmake

if(NOT SOURCE_DIR)
  message(FATAL_ERROR "SOURCE_DIR must be set")
endif()
include("${SOURCE_DIR}/cmake_local/LinkerPlatform.cmake")

set(_failures 0)
function(_expect _what _got _want)
  if(NOT "${_got}" STREQUAL "${_want}")
    message(SEND_ERROR "${_what}: got '${_got}', want '${_want}'")
  else()
    message(STATUS "ok: ${_what} = '${_got}'")
  endif()
endfunction()

# ---- ELF (Linux): unchanged values ----
set(APPLE OFF)
gtopt_dead_code_link_flag(_f)
_expect("ELF dead-code flag" "${_f}" "-Wl,--gc-sections")

# ---- Mach-O (macOS) ----
set(APPLE ON)
gtopt_dead_code_link_flag(_f)
_expect("Mach-O dead-code flag" "${_f}" "-Wl,-dead_strip")

# ---- install search paths (InstallRpath.cmake's layout) ----
set(_abs "/opt/highs/lib")
set(_sys "/usr/lib/x86_64-linux-gnu")
set(APPLE OFF)
gtopt_rpath_origin(_o)
_expect("ELF origin token" "${_o}" "$ORIGIN")
gtopt_rpath_layout(_v EXECUTABLE "${_abs}" "${_sys}")
_expect("ELF executable rpath" "${_v}" "$ORIGIN;$ORIGIN/../lib;/opt/highs/lib")
gtopt_rpath_layout(_v MODULE_LIBRARY "${_abs}" "${_sys}")
_expect("ELF plugin rpath" "${_v}"
        "$ORIGIN;/opt/highs/lib;/usr/lib/x86_64-linux-gnu;$ORIGIN/../..")
gtopt_rpath_layout(_v EXECUTABLE "" "")
_expect("ELF executable rpath, no libraries" "${_v}" "$ORIGIN;$ORIGIN/../lib")

set(APPLE ON)
gtopt_rpath_origin(_o)
_expect("Mach-O origin token" "${_o}" "@loader_path")
gtopt_rpath_layout(_v EXECUTABLE "${_abs}" "")
_expect("Mach-O executable rpath" "${_v}"
        "@loader_path;@loader_path/../lib;/opt/highs/lib")
gtopt_rpath_layout(_v MODULE_LIBRARY "${_abs}" "")
_expect("Mach-O plugin rpath" "${_v}"
        "@loader_path;/opt/highs/lib;@loader_path/../..")
