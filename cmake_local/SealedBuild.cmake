# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#[=======================================================================[.rst:
SealedBuild
-----------

Sealed ``gtopt`` for hardened production hosts (design, threat model and
standards mapping: docs/security/sealed-install.md).  Every option is OFF
by default; a default build is not affected.

``GTOPT_SEALED`` (default ``OFF``)
  The default sealed variant: an ordinary (dynamic) build whose ``gtopt``
  executable is linked with ``--defsym=gtopt_sealed_marker=main``.  Only
  the link of the executable changes (no define, no recompile), so a
  release can relink already compiled objects into it.  At run time a
  sealed ``gtopt`` (include/gtopt/sealed_mode.hpp):

  * loads solver, NLP and sparse-LU plugins only after verifying them
    against its signed install manifest (ownership and mode of the file
    and every directory above it, SHA-256 from the opened descriptor,
    ``dlopen("/proc/self/fd/N")``: include/gtopt/sealed_loader.hpp);
    unlisted files are refused, ``$GTOPT_PLUGIN_DIR`` outside the install
    is ignored;
  * checks itself against the install manifest before a run
    (``--verify-binary`` implied).

``GTOPT_STATIC_BUILD`` (default ``OFF``; optional site variant)
  A sealed build (implies ``GTOPT_SEALED``) with every dependency linked
  from its static archive (Arrow / Parquet, Boost, spdlog, zstd, lz4,
  snappy, zlib, libsodium, jemalloc) and the open-source backends of
  ``GTOPT_SEALED_SOLVERS`` compiled INTO the executable (``plugins/<x>``
  built as object libraries with a per-backend symbol prefix).  glibc,
  libstdc++ and libgcc_s stay dynamic unless ``GTOPT_STATIC_LIBC=ON``, so
  verified site plugins (a licensed vendor solver) share the C++ runtime
  of the executable.  Build the pinned static Arrow and HiGHS first with
  ``tools/build_sealed_deps.sh --prefix DIR`` and pass
  ``-DCMAKE_PREFIX_PATH=DIR``.

``GTOPT_STATIC_LIBC`` (default ``OFF``; site-only)
  ``ON``: fully static ``-static-pie`` executable (glibc linked in, ASLR
  kept); the dynamic loader is never involved, so ``LD_PRELOAD``,
  ``LD_LIBRARY_PATH`` and ``LD_AUDIT`` cannot inject code -- and no plugin
  can be loaded at all (built-in solvers only).  Never used for published
  binaries: they keep the OS's glibc and its security updates.

``GTOPT_SEALED_SOLVERS`` (default ``highs;osi``)
  Backends built into a ``GTOPT_STATIC_BUILD``.  Licence gate:
  SealedLicenceGate.cmake (proprietary backends are always refused).

``GTOPT_SEALED_PUBLISH`` (default ``OFF``)
  Mark the build for publication (release artefacts, public CI): only
  open-source backends are built in (no ``scip``), and the
  ``gtopt_sealed_binary`` test fails when the linked executable carries a
  proprietary solver library.

``GTOPT_REPRODUCIBLE`` (default: ``GTOPT_STATIC_BUILD``)
  ``-ffile-prefix-map=<source>=.`` / ``<binary>=.``, deterministic static
  archives (``ar D``, ``ranlib -D``), ``SOURCE_DATE_EPOCH`` (from the
  last commit when the environment does not set it) and a SHA-1 GNU
  build-id.
#]=======================================================================]

include_guard(DIRECTORY)

option(GTOPT_SEALED
       "Sealed gtopt: loads only plugins verified against its signed install manifest"
       OFF)
option(GTOPT_INSTALL_BUILT_PLUGINS_ONLY
       "Install only the plugins this build produced (skip configured but unbuilt ones); the release tarball"
       OFF)
option(GTOPT_STATIC_BUILD
       "Sealed, static gtopt with built-in open-source solvers (site variant)"
       OFF)
option(GTOPT_STATIC_LIBC
       "Static build: link glibc statically too (-static-pie; site-only)" OFF)
set(GTOPT_SEALED_SOLVERS
    "highs;osi"
    CACHE STRING "Sealed build: solver backends linked into gtopt")
option(GTOPT_SEALED_PUBLISH
       "Sealed build marked for publication: open-source backends only" OFF)
if(GTOPT_STATIC_BUILD)
  option(GTOPT_REPRODUCIBLE "Reproducible-build compiler/archiver settings" ON)
else()
  option(GTOPT_REPRODUCIBLE "Reproducible-build compiler/archiver settings" OFF)
endif()

include("${CMAKE_CURRENT_LIST_DIR}/SealedLicenceGate.cmake")

if(GTOPT_REPRODUCIBLE AND NOT MSVC)
  get_filename_component(_gtopt_src_root "${CMAKE_CURRENT_LIST_DIR}/.."
                         ABSOLUTE)
  add_compile_options("-ffile-prefix-map=${_gtopt_src_root}=."
                      "-ffile-prefix-map=${CMAKE_BINARY_DIR}=.")
  # Deterministic archives: zero timestamps / uid / gid / mode in `ar`.
  foreach(_lang C CXX)
    set(CMAKE_${_lang}_ARCHIVE_CREATE
        "<CMAKE_AR> qcD <TARGET> <LINK_FLAGS> <OBJECTS>")
    set(CMAKE_${_lang}_ARCHIVE_APPEND "<CMAKE_AR> qD <TARGET> <LINK_FLAGS> <OBJECTS>")
    set(CMAKE_${_lang}_ARCHIVE_FINISH "<CMAKE_RANLIB> -D <TARGET>")
  endforeach()
  if(NOT APPLE AND NOT WIN32)
    add_link_options("LINKER:--build-id=sha1")
  endif()
  # No __DATE__ / __TIME__ / __TIMESTAMP__ anywhere (-Wdate-time is an
  # error under the project's -Werror).
  add_compile_options(-Wdate-time)
  # SOURCE_DATE_EPOCH (environment, else the last commit's time) is the
  # install manifest's `finishedOn`, so two builds of one commit write the
  # same manifest.
  set(_gtopt_sde "$ENV{SOURCE_DATE_EPOCH}")
  if(_gtopt_sde STREQUAL "")
    find_package(Git QUIET)
    if(GIT_FOUND AND EXISTS "${_gtopt_src_root}/.git")
      execute_process(
        COMMAND "${GIT_EXECUTABLE}" -C "${_gtopt_src_root}" log -1
                --format=%ct
        OUTPUT_VARIABLE _gtopt_sde OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET RESULT_VARIABLE _rc)
      if(NOT _rc EQUAL 0)
        set(_gtopt_sde "")
      endif()
    endif()
  endif()
  if(_gtopt_sde MATCHES "^[0-9]+$")
    set(GTOPT_SOURCE_DATE_EPOCH "${_gtopt_sde}" CACHE INTERNAL
        "SOURCE_DATE_EPOCH of a reproducible build")
  endif()
endif()

# Mark executable @p target as a sealed gtopt (GTOPT_SEALED or
# GTOPT_STATIC_BUILD): link-time only.  libgtopt holds a weak undefined
# reference to `gtopt_sealed_marker` (source/sealed_mode.cpp); defining it
# here, and exporting it for a shared libgtopt, turns sealed mode on.
function(gtopt_sealed_mark_executable target)
  if(NOT (GTOPT_SEALED OR GTOPT_STATIC_BUILD))
    return()
  endif()
  if(WIN32 OR APPLE)
    message(FATAL_ERROR "GTOPT_SEALED is supported on Linux only")
  endif()
  target_link_options(${target} PRIVATE
                      "LINKER:--defsym=gtopt_sealed_marker=main"
                      "LINKER:--export-dynamic-symbol=gtopt_sealed_marker")
endfunction()

if(GTOPT_SEALED AND NOT GTOPT_STATIC_BUILD)
  get_property(_gtopt_sealed_msg GLOBAL PROPERTY GTOPT_SEALED_MSG_DONE)
  if(NOT _gtopt_sealed_msg)
    set_property(GLOBAL PROPERTY GTOPT_SEALED_MSG_DONE TRUE)
    message(STATUS "gtopt: SEALED build; plugins are loaded only after "
                   "verification against the signed install manifest")
  endif()
endif()

if(NOT GTOPT_STATIC_BUILD)
  return()
endif()

if(WIN32 OR APPLE)
  message(FATAL_ERROR "GTOPT_STATIC_BUILD is supported on Linux only")
endif()

# ---- Licence gate (once per configure) ----
get_property(_gtopt_gate_done GLOBAL PROPERTY GTOPT_SEALED_GATE_DONE)
if(NOT _gtopt_gate_done)
  set_property(GLOBAL PROPERTY GTOPT_SEALED_GATE_DONE TRUE)
  gtopt_sealed_licence_gate(
    SOLVERS ${GTOPT_SEALED_SOLVERS}
    PUBLISH ${GTOPT_SEALED_PUBLISH}
    ERROR_VAR _gtopt_gate_err WARNING_VAR _gtopt_gate_warn)
  if(NOT _gtopt_gate_warn STREQUAL "")
    message(WARNING "${_gtopt_gate_warn}")
  endif()
  if(NOT _gtopt_gate_err STREQUAL "")
    message(FATAL_ERROR "GTOPT_STATIC_BUILD: ${_gtopt_gate_err}")
  endif()
  if(GTOPT_STATIC_LIBC)
    set(_gtopt_libc "fully static (-static-pie, glibc linked in)")
  else()
    set(_gtopt_libc "static except glibc / libstdc++")
  endif()
  message(STATUS "gtopt: SEALED static build, ${_gtopt_libc}; built-in "
                 "solvers: ${GTOPT_SEALED_SOLVERS}; other plugins only after "
                 "verification against the signed install manifest")
endif()

# ---- Static archives first ----
set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
set(Boost_USE_STATIC_LIBS ON)
set(ZLIB_USE_STATIC_LIBS ON)
set(BZip2_USE_STATIC_LIBS ON)
set(ARROW_BUILD_STATIC ON)

# True when backend @p id (``highs``, ``osi``, ...) is built in.
function(gtopt_sealed_solver_wanted id out)
  if(id IN_LIST GTOPT_SEALED_SOLVERS)
    set(${out} TRUE PARENT_SCOPE)
  else()
    set(${out} FALSE PARENT_SCOPE)
  endif()
endfunction()

# Link executable @p target statically (sealed build).
function(gtopt_sealed_link_executable target)
  gtopt_sealed_mark_executable(${target})
  if(GTOPT_STATIC_LIBC)
    # -static-pie: glibc and every archive linked in, still a
    # position-independent executable (ASLR).
    target_link_options(${target} PRIVATE -static-pie)
  endif()
  # Otherwise glibc, libstdc++ and libgcc_s stay dynamic: a verified site
  # plugin (C++) must share the executable's C++ runtime.
endfunction()
