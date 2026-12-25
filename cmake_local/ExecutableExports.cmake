# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#[=======================================================================[.rst:
ExecutableExports
-----------------

Limit the dynamic symbol table of an ELF executable to an explicit
whitelist.

Why
^^^

An executable that is not linked with ``--export-dynamic`` still puts a
symbol in its ``.dynsym`` when a shared library seen at link time defines
the same symbol: the linker makes the executable's copy the canonical,
preemptible definition so that the library binds to it.  ``libspdlog.so``
(built with ``SPDLOG_USE_STD_FORMAT``) and Arrow define hundreds of weak
``std::`` template instantiations, so ``gtopt`` and ``gtoptTests``
exported ~680 symbols, 370 of them ``std::`` and 66 ``std::format``
internals (``std::__format::*``, ``std::vformat``).

A plugin ``dlopen``'d later binds its own weak instantiations to those
copies.  libcuopt (a prebuilt binary from another GCC) has 88 such symbols
in common with ``gtopt``, 45 of them ``std::format`` -- and libstdc++'s
``std::format`` ABI is not stable across GCC releases: a crash waiting to
happen.  ``RTLD_DEEPBIND`` (the other usual fix) makes the cuOpt plugin
validation probe crash, so it is not used.

No plugin imports anything from the executable (checked with
``nm -D --undefined-only`` over every plugin; the fake test plugins are
plain C tables), so the exports are incidental and are dropped.

How
^^^

A linker version script ``{ global: <whitelist>; local: *; };``.  Both
lld and GNU ld apply version scripts to executables: a ``local`` symbol is
left out of ``.dynsym`` even when a shared library defines it, so each
library keeps (and binds to) its own copy.  Notes:

* ``local: *`` also overrides ``--export-dynamic-symbol``, so every symbol
  that must stay visible is listed under ``global:``.
* lld (default ``--no-undefined-version``) rejects a ``global:`` name the
  link does not define, so the list is per target.
* Sanitizer builds (``USE_SANITIZER``): Clang links the runtime statically
  into the executable and exports its interceptors (``malloc``,
  ``pthread_*``, ...) with ``--dynamic-list``; ``local: *`` would hide
  them from uninstrumented shared libraries (measured: ASan no longer saw
  a heap overflow inside one).  There the script localizes only the C++
  standard library (mangled globs ``_ZSt*``, ``_ZNSt*``, ``_ZTVNSt*``,
  ...), which still keeps every ``std::`` symbol out of ``.dynsym``
  (measured with clang-22 ASan, lld and GNU ld: 0 ``std::`` exports, the
  overflow still caught).
* Copy relocations stay (``std::cout@GLIBCXX_3.4``, ``environ``, a
  ``spdlog::logger`` vtable in a g++ PIE): such an entry is the shared
  library's own data object, moved into the executable, the single
  instance the library uses as well; no version script can hide it, and
  the check skips it (``R_*_COPY``).
* STB_GNU_UNIQUE objects of the executable (function-local statics of
  inline ``std::`` code, constant tables) become local: none of them
  carries identity across modules that gtopt relies on (``shared_ptr``'s
  ``_Sp_make_shared_tag`` compares ``typeid`` under RTTI, and GCC compares
  ``type_info`` by name).
* Non-ELF targets (Windows PE, macOS Mach-O) do not have the problem and
  are left alone.

Usage::

  include(ExecutableExports)
  gtopt_limit_executable_exports(<target> [EXPORTS <sym>...])

``EXPORTS`` lists the symbols the executable must keep exporting (with
the reason next to each call).  The function also registers the CTest
check ``<target>.dynamic_exports`` (CheckExecutableExports.cmake), which
fails when the linked executable exports a ``std::`` symbol or anything
outside the whitelist.
#]=======================================================================]

include_guard(GLOBAL)

function(gtopt_limit_executable_exports target)
  cmake_parse_arguments(PARSE_ARGV 1 _arg "" "" "EXPORTS")
  if(NOT CMAKE_EXECUTABLE_FORMAT STREQUAL "ELF" OR WIN32 OR APPLE)
    return()
  endif()

  set(_map "${CMAKE_CURRENT_BINARY_DIR}/${target}_exports.map")
  if(USE_SANITIZER)
    set(_mode std_only)
    # Mangled globs (a quoted extern "C++" name is matched exactly, never
    # as a glob): the same set CheckExecutableExports.cmake calls std --
    # _Z, _ZN, _ZNK, _ZT{V,T,I,S}[N], _ZGV[Z][N], _ZZ[N] followed by St or
    # a std abbreviation (Sa Sb Ss Si So Sd).
    set(_s "S[tabsiod]*")
    string(CONCAT _text
        "/* sanitizer build: hide the C++ standard library\n"
        "   only; the static sanitizer runtime's interceptors stay exported\n"
        "   (cmake_local/ExecutableExports.cmake). */\n"
        "{\n  local:\n"
        "    _Z${_s}; _ZN${_s}; _ZNK${_s};\n"
        "    _ZT[VTIS]${_s}; _ZT[VTIS]N${_s};\n"
        "    _ZGV${_s}; _ZGVN${_s}; _ZGVZ${_s}; _ZGVZN${_s};\n"
        "    _ZZ${_s}; _ZZN${_s};\n"
        "};\n")
  else()
    set(_mode whitelist)
    set(_globals "")
    foreach(_sym IN LISTS _arg_EXPORTS)
      string(APPEND _globals "    ${_sym};\n")
    endforeach()
    if(NOT _globals STREQUAL "")
      set(_globals "  global:\n${_globals}")
    endif()
    string(CONCAT _text
        "/* export only the whitelist\n"
        "   (cmake_local/ExecutableExports.cmake). */\n"
        "{\n${_globals}  local:\n    *;\n};\n")
  endif()
  # (string(CONCAT): the text holds ';', which a CMake list would eat.)
  file(CONFIGURE OUTPUT "${_map}" CONTENT "${_text}" @ONLY)

  target_link_options(${target} PRIVATE "LINKER:--version-script=${_map}")
  set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${_map}")

  # ---- CTest: the linked executable honours the whitelist ----
  if(NOT CMAKE_NM)
    find_program(CMAKE_NM NAMES nm llvm-nm)
  endif()
  if(NOT CMAKE_READELF)
    find_program(CMAKE_READELF NAMES readelf llvm-readelf)
  endif()
  if(CMAKE_NM)
    string(JOIN "," _allowed ${_arg_EXPORTS})
    add_test(NAME ${target}.dynamic_exports
             COMMAND ${CMAKE_COMMAND} "-DBINARY=$<TARGET_FILE:${target}>"
                     "-DNM=${CMAKE_NM}" "-DREADELF=${CMAKE_READELF}"
                     "-DMODE=${_mode}"
                     "-DALLOWED=${_allowed}" -P
                     "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/CheckExecutableExports.cmake")
    # Not a hang: the check reads `readelf -rW` of the whole binary.  The
    # sanitizer build of gtoptTests is 5 GB with 3.6 M relocations (a
    # 308 MB listing): ~10 s on an idle server, past 60 s under the
    # nightly's ctest -j16 ASan load (2026-12-18 Timeout).  Sanitizer
    # builds get 300 s; the plain builds keep the 60 s guard.
    set(_timeout 60)
    if(USE_SANITIZER)
      set(_timeout 300)
    endif()
    set_tests_properties(${target}.dynamic_exports
                         PROPERTIES TIMEOUT ${_timeout})
  endif()
endfunction()
