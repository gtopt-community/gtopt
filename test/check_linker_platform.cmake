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
