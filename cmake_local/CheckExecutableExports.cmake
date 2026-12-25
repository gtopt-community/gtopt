# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#[=======================================================================[.rst:
CheckExecutableExports
----------------------

CTest script of gtopt_limit_executable_exports (ExecutableExports.cmake):
fails when the executable ``BINARY`` exports, in its
dynamic symbol table,

* any C++ standard library symbol (``std::``, its vtables / typeinfo), or
* with ``MODE=whitelist``, any symbol not in ``ALLOWED`` (comma list).

Copy relocations (``R_*_COPY``; ``std::cout@GLIBCXX_3.4``, a
``spdlog::logger`` vtable in a g++ PIE) are not counted: they are the
shared library's own, single instance of a data object, never a copy of
the executable's.  ``READELF`` (optional) finds them; without it every
such entry counts as a failure.

Usage::

  cmake -DBINARY=<exe> -DNM=<nm> [-DREADELF=<readelf>]
        -DMODE=whitelist|std_only
        -DALLOWED=a,b -P CheckExecutableExports.cmake
#]=======================================================================]

cmake_minimum_required(VERSION 3.25)

foreach(_v BINARY NM MODE)
  if(NOT DEFINED ${_v} OR "${${_v}}" STREQUAL "")
    message(FATAL_ERROR "CheckExecutableExports: ${_v} is required")
  endif()
endforeach()
if(NOT EXISTS "${BINARY}")
  message(FATAL_ERROR "CheckExecutableExports: ${BINARY} does not exist")
endif()
string(REPLACE "," ";" _allowed "${ALLOWED}")

# Defined dynamic symbols with their addresses (raw names: a demangled
# C++ name may hold brackets or semicolons that a CMake list does not
# survive).
execute_process(COMMAND "${NM}" -D --defined-only "${BINARY}"
                OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "CheckExecutableExports: ${NM} failed (${_rc}): ${_err}")
endif()
string(STRIP "${_out}" _out)
string(REPLACE "\n" ";" _lines "${_out}")

# Addresses of the copy relocations (R_<arch>_COPY).  A copy relocation
# moves a shared library's data object (std::cout, a vtable, typeinfo,
# environ, ...) into the executable: it is still the library's one and
# only instance, which the library's own code binds to by design, never a
# second copy of the executable's -- and no version script can hide it.
set(_copy_addrs "")
if(READELF)
  # A PIE carries one R_*_RELATIVE per pointer (millions in the unity
  # test binary of a coverage build): never walk `readelf -r` line by
  # line in CMake (it hit the 60 s test timeout).  Write it to a file and
  # let file(STRINGS ... REGEX) keep only the copy relocations.
  get_filename_component(_bin_name "${BINARY}" NAME)
  set(_rel_file "${CMAKE_CURRENT_BINARY_DIR}/${_bin_name}.dynamic_exports.rel")
  execute_process(COMMAND "${READELF}" -rW "${BINARY}"
                  OUTPUT_FILE "${_rel_file}" ERROR_VARIABLE _err
                  RESULT_VARIABLE _rc)
  if(NOT _rc EQUAL 0)
    file(REMOVE "${_rel_file}")
    message(FATAL_ERROR "CheckExecutableExports: ${READELF} failed (${_rc}): "
                        "${_err}")
  endif()
  file(STRINGS "${_rel_file}" _rel REGEX "R_[A-Z0-9_]+_COPY ")
  file(REMOVE "${_rel_file}")
  foreach(_r IN LISTS _rel)
    if(_r MATCHES "^ *0*([0-9a-fA-F]+) +[0-9a-fA-F]+ +R_[A-Z0-9_]+_COPY ")
      string(TOLOWER "${CMAKE_MATCH_1}" _a)
      list(APPEND _copy_addrs "${_a}")
    endif()
  endforeach()
endif()

# A C++ standard library symbol: std:: entities and their vtables, VTTs,
# typeinfo (names), guard variables and local statics mangle as
# _Z[N[K]] / _ZT{V,T,I,S}[N] / _ZGV[Z][N] / _ZZ[N] followed by St (std::)
# or one of the std abbreviations Sa Sb Ss Si So Sd.
set(_std_re "^_Z(N|NK|T[VTIS]N?|GVZ?N?|ZN?)?S[tabsiod]")

set(_bad "")
set(_n 0)
set(_std 0)
set(_copy 0)
foreach(_line IN LISTS _lines)
  if(NOT _line MATCHES "^ *0*([0-9a-fA-F]+) +[A-Za-z] +([^ ]+)$")
    continue()
  endif()
  string(TOLOWER "${CMAKE_MATCH_1}" _addr)
  set(_sym "${CMAKE_MATCH_2}")
  math(EXPR _n "${_n} + 1")
  if(_addr IN_LIST _copy_addrs)
    math(EXPR _copy "${_copy} + 1")
    continue()
  endif()
  string(REGEX REPLACE "@.*$" "" _name "${_sym}")
  if(_name MATCHES "${_std_re}")
    math(EXPR _std "${_std} + 1")
    list(APPEND _bad "${_sym}")
  elseif(MODE STREQUAL "whitelist" AND NOT _name IN_LIST _allowed)
    list(APPEND _bad "${_sym}")
  endif()
endforeach()

list(LENGTH _bad _nbad)
if(_nbad GREATER 0)
  list(SUBLIST _bad 0 40 _shown)
  string(REPLACE ";" "\n  " _shown "${_shown}")
  # Demangled, for the reader only.
  execute_process(COMMAND "${NM}" -DC --defined-only "${BINARY}"
                  OUTPUT_VARIABLE _dem ERROR_QUIET)
  message(FATAL_ERROR
    "${BINARY} exports ${_nbad} symbol(s) it must not "
    "(${_std} from the C++ standard library; mode ${MODE}, whitelist: "
    "'${ALLOWED}'); cmake_local/ExecutableExports.cmake.  "
    "First ones:\n  ${_shown}\nFull demangled list (nm -DC --defined-only):\n${_dem}")
endif()
message(STATUS "${BINARY}: ${_n} defined dynamic symbol(s), all allowed "
               "(mode ${MODE}; ${_copy} copy relocation(s))")
