#[=======================================================================[.rst:
LinkerPlatform
--------------

The few link-time spellings that differ between ELF (Linux, the GNU and
LLVM ELF linkers) and Mach-O (macOS, Apple ld / ld64.lld), as pure
functions so ``test/check_linker_platform.cmake`` checks both branches on
any host (``cmake -P``, no toolchain needed).  The platform is the
``APPLE`` variable of the caller's scope.

``gtopt_dead_code_link_flag(<out>)``
  Dropping unreferenced sections at link time: ``-Wl,--gc-sections``
  (ELF) or ``-Wl,-dead_strip`` (Mach-O; Apple ld has no
  ``--gc-sections``).

``gtopt_rpath_origin(<out>)``
  The run-time search-path token for "the directory of this binary":
  ``$ORIGIN`` (ELF ``DT_RUNPATH``) or ``@loader_path`` (Mach-O
  ``LC_RPATH``; for an executable it equals ``@executable_path``).

``gtopt_rpath_layout(<out> <EXECUTABLE|MODULE> <absolute dirs> <system dirs>)``
  The install search path of a target installed in ``<prefix>/bin``
  (``EXECUTABLE``) or ``<prefix>/lib/gtopt/plugins`` (anything else);
  see ``InstallRpath.cmake`` for the order and its reasons.

#]=======================================================================]

include_guard(GLOBAL)

function(gtopt_dead_code_link_flag _out)
  if(APPLE)
    set(${_out} "-Wl,-dead_strip" PARENT_SCOPE)
  else()
    set(${_out} "-Wl,--gc-sections" PARENT_SCOPE)
  endif()
endfunction()

function(gtopt_rpath_origin _out)
  if(APPLE)
    set(${_out} "@loader_path" PARENT_SCOPE)
  else()
    set(${_out} "$ORIGIN" PARENT_SCOPE)
  endif()
endfunction()

function(gtopt_rpath_layout _out _type _absolute _system)
  gtopt_rpath_origin(_o)
  if(_type STREQUAL "EXECUTABLE")
    # <prefix>/bin: siblings, then <prefix>/lib, then absolute dirs
    set(_value "${_o}" "${_o}/../lib" ${_absolute})
  else()
    # <prefix>/lib/gtopt/plugins: the linked solver library directories
    # before <prefix>/lib (gtopt-dev#804)
    set(_value "${_o}" ${_absolute} ${_system} "${_o}/../..")
  endif()
  set(${_out} "${_value}" PARENT_SCOPE)
endfunction()
