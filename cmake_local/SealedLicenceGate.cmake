# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#[=======================================================================[.rst:
SealedLicenceGate
-----------------

Licence gate of a sealed (static) gtopt build: which solver backends may be
linked INTO the ``gtopt`` executable (``GTOPT_SEALED_SOLVERS``).

======================  =========================================  =========
backend                 licence                                    class
======================  =========================================  =========
``highs``               MIT                                        open
``osi`` (CLP, CBC)      EPL-2.0 (Solver Plugin Exception, (a))     open
``scip``                Apache-2.0, with LGPL parts (PaPILO, GMP)  open-review
``cplex``               proprietary (IBM)                          proprietary
``gurobi``              proprietary (Gurobi)                       proprietary
``mindopt``             proprietary (Alibaba)                      proprietary
``cuopt``               needs the CUDA driver (dlopen)             unsupported
======================  =========================================  =========

Rules:

* an unknown or ``unsupported`` backend is an error;
* a ``proprietary`` backend is ALWAYS an error: proprietary solvers are
  never linked into gtopt.  A site that licenses one installs the vendor
  library and the gtopt plugin (built at the site) as dynamic files, both
  hashed into the site-signed install manifest; a sealed gtopt loads them
  only after verifying them (docs/security/sealed-install.md, "Building at
  the site");
* ``GTOPT_SEALED_PUBLISH=ON`` marks a build for publication (release
  artefacts, public CI): only ``open`` backends are accepted.  ``scip`` is
  not built into published binaries (1.3.0: the static-linking terms of
  its LGPL parts are not reviewed); a site may still build it in.

Function::

  gtopt_sealed_licence_gate(SOLVERS <list> [PUBLISH <bool>]
                            ERROR_VAR <var> WARNING_VAR <var>)

Script mode (unit test of the gate)::

  cmake -DSOLVERS="highs,cplex" -DPUBLISH=OFF -P cmake_local/SealedLicenceGate.cmake

prints ``sealed licence gate: OK`` (and any warning) or fails with the
error.
#]=======================================================================]

function(gtopt_sealed_licence_class backend out)
  if(backend MATCHES "^(highs|osi)$")
    set(${out} "open" PARENT_SCOPE)
  elseif(backend STREQUAL "scip")
    set(${out} "open-review" PARENT_SCOPE)
  elseif(backend MATCHES "^(cplex|gurobi|mindopt)$")
    set(${out} "proprietary" PARENT_SCOPE)
  elseif(backend STREQUAL "cuopt")
    set(${out} "unsupported" PARENT_SCOPE)
  else()
    set(${out} "unknown" PARENT_SCOPE)
  endif()
endfunction()

function(gtopt_sealed_licence_gate)
  cmake_parse_arguments(PARSE_ARGV 0 _G ""
                        "PUBLISH;ERROR_VAR;WARNING_VAR"
                        "SOLVERS")
  set(_errors "")
  set(_warnings "")
  if(NOT _G_SOLVERS)
    string(CONCAT _m
         "GTOPT_SEALED_SOLVERS is empty: a sealed build needs at least one "
         "built-in solver backend (e.g. \"highs,osi\"), or, for a sealed gtopt "
         "with verified dynamic plugins use -DGTOPT_SEALED=ON instead")
    list(APPEND _errors "${_m}")
  endif()
  foreach(_s IN LISTS _G_SOLVERS)
    gtopt_sealed_licence_class("${_s}" _class)
    if(_class STREQUAL "unknown")
      string(CONCAT _m "unknown solver backend '${_s}' in GTOPT_SEALED_SOLVERS "
                          "(known: highs, osi, scip, cplex, gurobi, mindopt)")
      list(APPEND _errors "${_m}")
    elseif(_class STREQUAL "unsupported")
      string(CONCAT _m "solver backend '${_s}' cannot be built in: it needs "
                          "a GPU driver library loaded at run time")
      list(APPEND _errors "${_m}")
    elseif(_class STREQUAL "proprietary")
      string(CONCAT _m
           "proprietary solver backend '${_s}' is never statically linked into "
           "gtopt: build gtopt with -DGTOPT_SEALED=ON and install the vendor "
           "library plus the gtopt plugin at the site, both hashed into the "
           "site-signed install manifest (docs/security/sealed-install.md, "
           "\"Building at the site\")")
      list(APPEND _errors "${_m}")
    elseif(_class STREQUAL "open-review" AND _G_PUBLISH)
      string(CONCAT _m
           "solver backend '${_s}' is not built into published sealed binaries "
           "(the static-linking terms of its LGPL parts are not reviewed)")
      list(APPEND _errors "${_m}")
    endif()
  endforeach()
  list(JOIN _errors "\n" _errors)
  list(JOIN _warnings "\n" _warnings)
  set(${_G_ERROR_VAR} "${_errors}" PARENT_SCOPE)
  set(${_G_WARNING_VAR} "${_warnings}" PARENT_SCOPE)
endfunction()

if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
  if(NOT DEFINED PUBLISH)
    set(PUBLISH OFF)
  endif()
  # A comma-separated list is accepted too (ctest arguments).
  string(REPLACE "," ";" SOLVERS "${SOLVERS}")
  gtopt_sealed_licence_gate(SOLVERS ${SOLVERS}
                            PUBLISH ${PUBLISH}
                            ERROR_VAR _err WARNING_VAR _warn)
  if(NOT _warn STREQUAL "")
    message(WARNING "${_warn}")
  endif()
  if(NOT _err STREQUAL "")
    message(FATAL_ERROR "sealed licence gate: ${_err}")
  endif()
  message(STATUS "sealed licence gate: OK")
endif()
