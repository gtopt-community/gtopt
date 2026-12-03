# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#[=======================================================================[.rst:
CheckSealedBinary
-----------------

Script mode (ctest ``gtopt_sealed_binary``): check a sealed (static)
``gtopt`` executable.

  cmake -DEXE=<gtopt> -DREADELF=<readelf> -DSTATIC_LIBC=ON|OFF
        [-DPUBLISH=ON|OFF] -P CheckSealedBinary.cmake

* ``STATIC_LIBC=ON``: no ``PT_INTERP`` (no dynamic loader, so
  ``LD_PRELOAD`` / ``LD_LIBRARY_PATH`` / ``LD_AUDIT`` are never honoured)
  and no ``DT_NEEDED`` at all; still a position-independent executable
  (``ET_DYN``, static-pie).
* ``STATIC_LIBC=OFF``: the only ``DT_NEEDED`` entries are glibc's
  (``libc.so.6``, ``libm.so.6``, ``libmvec.so.1``, the loader) and the
  C++ runtime (``libstdc++.so.6``, ``libgcc_s.so.1``, kept dynamic so a
  verified site plugin shares it) -- no solver, Arrow, Boost or
  compression library is resolved at run time.
* always: no ``DT_RPATH`` / ``DT_RUNPATH`` (nothing is searched).
* ``PUBLISH=ON`` (a build marked for publication): the executable must not
  contain a proprietary solver library (CPLEX, Gurobi, MindOpt entry
  points); fails otherwise.
#]=======================================================================]

cmake_minimum_required(VERSION 3.25)
foreach(_v EXE READELF)
  if(NOT ${_v})
    message(FATAL_ERROR "CheckSealedBinary: ${_v} is required")
  endif()
endforeach()
if(NOT EXISTS "${EXE}")
  message(FATAL_ERROR "CheckSealedBinary: ${EXE} does not exist")
endif()

set(_problems "")
execute_process(COMMAND "${READELF}" -h -l -d "${EXE}"
                OUTPUT_VARIABLE _elf ERROR_VARIABLE _err RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "readelf failed on ${EXE}: ${_err}")
endif()

if(NOT _elf MATCHES "Type:[ \t]+DYN")
  list(APPEND _problems "not a position-independent executable (ET_DYN)")
endif()
string(REGEX MATCHALL "Shared library: \\[[^]]+\\]" _needed "${_elf}")
set(_libs "")
foreach(_n IN LISTS _needed)
  string(REGEX REPLACE "Shared library: \\[([^]]+)\\]" "\\1" _n "${_n}")
  list(APPEND _libs "${_n}")
endforeach()
if(STATIC_LIBC)
  if(_elf MATCHES "INTERP")
    list(APPEND _problems "has a PT_INTERP (dynamic loader) segment")
  endif()
  if(_libs)
    list(APPEND _problems "DT_NEEDED entries in a fully static build: ${_libs}")
  endif()
else()
  foreach(_l IN LISTS _libs)
    if(NOT _l MATCHES "^(libc\\.so\\.6|libm\\.so\\.6|libmvec\\.so\\.1|libstdc\\+\\+\\.so\\.6|libgcc_s\\.so\\.1|ld-linux[-a-z0-9_.]*\\.so\\.[0-9]+)$")
      list(APPEND _problems "run-time dependency on ${_l} (only glibc and the C++ runtime allowed)")
    endif()
  endforeach()
endif()
if(_elf MATCHES "\\((RPATH|RUNPATH)\\)")
  list(APPEND _problems "carries an RPATH/RUNPATH")
endif()

if(PUBLISH)
  # Entry points every build of these libraries carries.
  file(STRINGS "${EXE}" _prop
       REGEX "(CPXopenCPLEX|CPXLopenCPLEX|GRBloadenv|GRBemptyenv|MDOemptyenv|MDOcreatemdl)")
  if(_prop)
    list(REMOVE_DUPLICATES _prop)
    list(APPEND _problems
         "build marked for publication links a proprietary solver library "
         "(${_prop}); published sealed binaries carry open-source backends only")
  endif()
endif()

if(_problems)
  list(JOIN _problems "\n  - " _msg)
  message(FATAL_ERROR "sealed binary check FAILED for ${EXE}:\n  - ${_msg}")
endif()
list(LENGTH _libs _nlibs)
message(STATUS "sealed binary check OK: ${EXE} (${_nlibs} DT_NEEDED)")
