cmake_minimum_required(VERSION 3.31.6)

# ---- Project ----

project(
  gtopt
  VERSION 1.6.0
  DESCRIPTION
    "GTOpt - Generation, Transmission and storage Optimization: optimization and analysis of power-system generation, transmission and storage"
  LANGUAGES CXX
)

# Pre-release marker appended to GTOPT_VERSION (and `gtopt --version`).
# project(VERSION) only accepts numbers, so between releases master
# carries `VERSION X.Y.0` plus the suffix "-dev" (scripts/pyproject.toml:
# "X.Y.0.dev0").  A release has an empty suffix; release.yml checks it.
# See docs/releasing.md.
set(GTOPT_VERSION_SUFFIX "-dev")

# ---- Ninja job pools (limit parallelism to avoid OOM) ----
# cmake -j still controls the *default* pool; these pools cap the maximums.
include(ProcessorCount)
ProcessorCount(NPROC)
if(NPROC EQUAL 0)
  set(NPROC 4)
endif()
# Link jobs are memory-heavy; allow fewer concurrent links than compiles.
math(EXPR LINK_JOBS "(${NPROC} + 1) / 2")  # ≈ nproc/2, at least 1

set_property(GLOBAL PROPERTY JOB_POOLS
  compile=${NPROC}
  link=${LINK_JOBS}
)
set(CMAKE_JOB_POOL_COMPILE compile)
set(CMAKE_JOB_POOL_LINK    link)

# ---- C++ standard, export compile commands, and cmake policy ----
# Uses cmake_local/CxxStandard.cmake to centralise standard settings.
list(APPEND CMAKE_MODULE_PATH
     "${CMAKE_CURRENT_SOURCE_DIR}/cmake_local"
     "${CMAKE_CURRENT_SOURCE_DIR}/cmake"
)
include(CxxStandard)
include(BuildTypeDefault)
# MinGW-w64: the big translation units (gtopt_json_io_*.cpp, system_lp.cpp)
# exceed the 2^15 sections of a plain COFF object ("file too big"); the
# bigobj format lifts the limit (docs/design/windows-port.md).  No effect
# on ELF builds.
if(MINGW)
  add_compile_options(-Wa,-mbig-obj)
endif()
include(FastLinker)

include(CompilerCheck)

# ---- Include guards ----

if(PROJECT_SOURCE_DIR STREQUAL PROJECT_BINARY_DIR)
  message(FATAL_ERROR "In-source builds not allowed.")
endif()

# ---- CPM dependency manager ----

set(CPM_SOURCE_CACHE "$ENV{HOME}/.cache/cpm")
set(CPM_USE_LOCAL_PACKAGES ON)
set(CPM_DOWNLOAD_ALL OFF)

set(CPPCHECK_ARGS
    "--check-level=exhaustive" "--suppress=returnDanglingLifetime" "--suppress=internalAstError"
)

include(cmake/CPM.cmake)

# A fetch interrupted between clone and checkout leaves a cache entry that
# CPM takes as populated (empty tree, "is dirty"); set such entries aside
# before the CPMAddPackage calls below (cmake_local/CpmCacheGuard.cmake).
include(cmake_local/CpmCacheGuard.cmake)
gtopt_cpm_cache_guard(
  spdlog daw daw_header_libraries daw_utf_range strong_type xxhash rapidcsv gtopt_lu
)

# ---- ccache ----
include(Ccache)

# ---- Sanitizers / static analysis (optional) ----
include(cmake/tools.cmake)

# ---- Hardening flags (no-op when already included by all/) ----
include(Hardening)

# ---- macOS + LLVM clang: the compiler's own libc++ (no-op elsewhere) ----
include(MacLibcxx)

# Sealed build (GTOPT_SEALED / GTOPT_STATIC_BUILD, default OFF; must
# precede every find_package / find_library so a static build picks
# static archives).
include(SealedBuild)

include(cmake/ClangFormat.cmake)

# ---- Install git pre-commit hook (auto-formats staged C/C++ files) ----

find_program(GIT_PROGRAM git)
if(GIT_PROGRAM)
  execute_process(
    COMMAND ${GIT_PROGRAM} config core.hooksPath .githooks
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    RESULT_VARIABLE _hooks_result
    ERROR_QUIET
  )
  if(_hooks_result EQUAL 0)
    message(STATUS "git hooks path set to .githooks (pre-commit auto-format enabled)")
  endif()
endif()

# ---- External libraries ----

# Build spdlog as a SHARED library from source.  The default static
# libspdlog.a (and the system /usr/local static lib CPM would otherwise reuse)
# is NOT position-independent, so it cannot be linked into the solver-plugin
# MODULE .so's (ld: "relocation R_X86_64_PC32 against 'vtable for
# spdlog::sinks::…'; recompile with -fPIC").  A shared libspdlog.so is PIC and,
# as a single runtime instance shared by the core and every dlopen'd plugin,
# gives ONE global logger/registry — so plugin log lines route through the same
# (level-aware, async) logger the core configured.  We must force a from-source
# build (CPM_USE_LOCAL_PACKAGES OFF for this package only) because the local
# package is the static, non-PIC variant.
#
# SPDLOG_INSTALL only with GTOPT_INSTALL_LIBRARY (a development install:
# gtoptConfig.cmake find_dependency()s spdlog).  Otherwise spdlog's own
# install rules leaked headers, lib/cmake/spdlog, spdlog.pc and the
# unversioned libspdlog.so into every install (the sealed package's
# "nothing unlisted" gate failed); standalone/CMakeLists.txt installs just
# the libspdlog.so.<soname> that bin/gtopt and the plugins load, and lists
# it in the install manifest.
#
# NOTE: do NOT add EXCLUDE_FROM_ALL here.  Installing a target that is marked
# EXCLUDE_FROM_ALL is undefined behaviour in CMake, and in practice it silently
# DROPS spdlog's own SPDLOG_INSTALL rule — so the installed bin/gtopt and the
# dlopen'd plugins end up with a DT_NEEDED on libspdlog.so.1.17 that nothing
# ships (broken `ldd` on a clean machine).  The core always links spdlog, so
# the exclusion would save nothing anyway.  Keep it in the default ALL target so
# its install rule fires and the shared library lands in <prefix>/lib.
set(_gtopt_save_cpm_local "${CPM_USE_LOCAL_PACKAGES}")
set(CPM_USE_LOCAL_PACKAGES OFF)
if(GTOPT_INSTALL_LIBRARY)
  set(_gtopt_spdlog_install YES)
else()
  set(_gtopt_spdlog_install NO)
endif()
# A sealed static build links spdlog statically (PIC from source; its
# built-in solvers share it.  A verified site plugin built against a shared
# spdlog logs through its own registry: cosmetic, not a correctness issue).
if(GTOPT_STATIC_BUILD)
  set(_gtopt_spdlog_shared OFF)
else()
  set(_gtopt_spdlog_shared ON)
endif()
CPMAddPackage(
  NAME spdlog
  GITHUB_REPOSITORY gabime/spdlog
  VERSION 1.17.0
  # Dependencies are pinned by commit (tags can move); keep the tag name
  # in the comment when bumping.
  GIT_TAG 79524ddd08a4ec981b7fea76afd08ee05f83755d # v1.17.0
  OPTIONS "SPDLOG_USE_STD_FORMAT 1" "SPDLOG_INSTALL ${_gtopt_spdlog_install}"
          "SPDLOG_BUILD_SHARED ${_gtopt_spdlog_shared}"
  SYSTEM YES
)
set(CPM_USE_LOCAL_PACKAGES "${_gtopt_save_cpm_local}")
unset(_gtopt_save_cpm_local)

# daw_json_link stays at 3.31.0: 3.36+ (3.38.1 checked, #686) mis-parses a
# cached variant real with a long significand in zero-terminated
# (std::string) input -- "0.00089999999999999998" -> 0.9 (audit D-15).  A
# bump must pass test/source/test_json_real_parse_exact.cpp.
CPMAddPackage(
  NAME daw
  GITHUB_REPOSITORY beached/daw_json_link
  VERSION 3.31.0
  GIT_TAG 507bdd08853b1ebbcc3ea90a4a871cfcd163a80a # v3.31.0
  DOWNLOAD_ONLY YES
)

# Patch daw_json_link: in daw_to_json.h the call
# `json_details::serialization::set_bits` inside `namespace json_details`
# resolves as `json_details::json_details::serialization::set_bits` on
# GCC 14/15 and Clang ≥ 21.  Replace with absolute `::daw::json::…`.
#
# This patches the *shared* CPM cache in place and re-runs on every
# configure, so it MUST be idempotent.  The replacement string itself
# contains the search substring, so guard on the already-patched marker
# first — otherwise a second configure would prepend `::daw::json::`
# again and produce the broken `::daw::json::::daw::json::…`.
set(_daw_to_json "${daw_SOURCE_DIR}/include/daw/json/daw_to_json.h")
if(EXISTS "${_daw_to_json}")
  file(READ "${_daw_to_json}" _daw_src)
  string(FIND "${_daw_src}"
    "::daw::json::json_details::serialization::set_bits" _daw_done)
  if(_daw_done EQUAL -1)
    string(FIND "${_daw_src}" "json_details::serialization::set_bits" _daw_pos)
    if(NOT _daw_pos EQUAL -1)
      string(REPLACE
        "json_details::serialization::set_bits"
        "::daw::json::json_details::serialization::set_bits"
        _daw_src "${_daw_src}")
      file(WRITE "${_daw_to_json}" "${_daw_src}")
      message(STATUS "Patched daw_to_json.h: absolute ::daw::json::json_details::serialization::set_bits")
    endif()
  endif()
endif()

CPMAddPackage(
  NAME daw_header_libraries
  GITHUB_REPOSITORY beached/header_libraries
  # Pin a release tag, never master: upstream master moved the _u64/_u32
  # literals into daw::UIntLiterals (unreleased, 2026-10/11), which
  # daw_json_link 3.31-3.38 cannot find.
  GIT_TAG 57cb8d16a9ec60f0b119482859196a92213d3273 # v2.136.0
  DOWNLOAD_ONLY YES
)
CPMAddPackage(
  NAME daw_utf_range
  GITHUB_REPOSITORY beached/utf_range
  GIT_TAG b0b9cd05ea00f73d51cda5e3a2fd8fb004f5881d # v2.2.6
  DOWNLOAD_ONLY YES
)
add_library(daw::daw-json-link INTERFACE IMPORTED)
target_include_directories(daw::daw-json-link SYSTEM INTERFACE
  "${daw_SOURCE_DIR}/include"
  "${daw_header_libraries_SOURCE_DIR}/include"
  "${daw_utf_range_SOURCE_DIR}/include"
)
# DAW_JSON_NO_SSE42: daw_json_link enables its experimental SIMD parser
# whenever __SSE4_2__/__AVX__ is defined, and that path calls the PCLMUL
# intrinsic without enabling -mpclmul, which breaks GCC builds on hosts
# that report SSE4.2 but not PCLMUL (e.g. GitHub runners).  gtopt never
# selects the SIMD exec mode, so the path is disabled outright.
target_compile_definitions(daw::daw-json-link INTERFACE
  DAW_USE_EXCEPTIONS=true
  DAW_NO_FLATTEN
  DAW_NO_FORCED_INLINE
  DAW_JSON_NO_SSE42
)
# gtopt::JsonValue (json_parse_policy.hpp) reads reals exactly
# (IEEE754Precise): daw's default policy got 0.86 % of the numbers in
# cases/ wrong by an ulp or more. OFF restores the old
# default policy; kept for one release cycle.
option(GTOPT_JSON_VALUE_PRECISE
       "gtopt::JsonValue parses reals exactly (daw IEEE754Precise)" ON)
if(NOT GTOPT_JSON_VALUE_PRECISE)
  target_compile_definitions(daw::daw-json-link INTERFACE
                             GTOPT_JSON_VALUE_PRECISE=0)
endif()

CPMAddPackage(
  NAME strong_type
  GITHUB_REPOSITORY rollbear/strong_type
  VERSION 16
  GIT_TAG 04195f8e0b4bb58fdf51edd3c66298bab47051d5 # v16
  SYSTEM YES
  EXCLUDE_FROM_ALL YES
)

# xxHash (BSD-2-Clause), header-only: XXH3-64 integrity checksum of the
# in-memory LP snapshots (sddp_options.memory_checksum).  Pinned by commit
# like every CPM dependency and used with XXH_INLINE_ALL in
# source/memory_compress.cpp only, so there is no system package to
# install on any host / CI image and no runtime library.  It only hashes
# gtopt's own in-memory bytes (no external input), hence no dep-audit row.
# Always the pinned download, never a system package: with
# CPM_USE_LOCAL_PACKAGES ON a system xxhash (Homebrew installs one as a
# ccache dependency; Debian's libxxhash-dev) is taken by find_package and
# leaves xxhash_SOURCE_DIR empty, so the header check below aborts.
set(_gtopt_save_cpm_local "${CPM_USE_LOCAL_PACKAGES}")
set(CPM_USE_LOCAL_PACKAGES OFF)
CPMAddPackage(
  NAME xxhash
  GITHUB_REPOSITORY Cyan4973/xxHash
  VERSION 0.8.4
  GIT_TAG c87183a77d67f7d37e3d2d1b7eaac5e7c695e4f0 # v0.8.4
  DOWNLOAD_ONLY YES
)
set(CPM_USE_LOCAL_PACKAGES "${_gtopt_save_cpm_local}")
unset(_gtopt_save_cpm_local)
if(NOT EXISTS "${xxhash_SOURCE_DIR}/xxhash.h")
  message(FATAL_ERROR "xxHash: xxhash.h not found in '${xxhash_SOURCE_DIR}'")
endif()

# fast_float (Apache-2.0 OR MIT, dual-licensed), header-only: the exact,
# correctly-rounded float parser of gtopt's own CSV layer
# (include/gtopt/csv_reader.hpp, issue #1053).  Pinned by commit like
# every CPM dependency; DOWNLOAD_ONLY like xxhash (no library to build).
# Used in every configuration — the native CSV layer is compiled (and
# fuzzed) with Arrow ON too, so an Arrow build never silently breaks it.
CPMAddPackage(
  NAME fast_float
  GITHUB_REPOSITORY fastfloat/fast_float
  VERSION 9.0.0
  GIT_TAG 1ac4be29ae9c54c483732d7284cb14ad892314a0 # v9.0.0
  DOWNLOAD_ONLY YES
)
if(NOT EXISTS "${fast_float_SOURCE_DIR}/include/fast_float/fast_float.h")
  message(FATAL_ERROR
    "fast_float: fast_float.h not found in '${fast_float_SOURCE_DIR}'")
endif()

# rapidcsv (BSD-3-Clause), header-only: splits, unquotes and writes the
# CSV of gtopt's layer without Arrow (source/csv_reader.cpp,
# source/csv_writer.cpp, issue #1053).  Pinned by commit and compiled in
# every configuration, like fast_float.  Always the pinned download, never
# a system package (see xxhash).
set(_gtopt_save_cpm_local "${CPM_USE_LOCAL_PACKAGES}")
set(CPM_USE_LOCAL_PACKAGES OFF)
CPMAddPackage(
  NAME rapidcsv
  GITHUB_REPOSITORY d99kris/rapidcsv
  VERSION 9.09
  GIT_TAG 2114a1aa0fc29c152717d4660d885a9dc42c10a3 # v9.09
  DOWNLOAD_ONLY YES
)
set(CPM_USE_LOCAL_PACKAGES "${_gtopt_save_cpm_local}")
unset(_gtopt_save_cpm_local)
if(NOT EXISTS "${rapidcsv_SOURCE_DIR}/src/rapidcsv.h")
  message(FATAL_ERROR
    "rapidcsv: rapidcsv.h not found in '${rapidcsv_SOURCE_DIR}'")
endif()

# gtopt-lu: the sparse LU library (namespace gtlu, MIT OR Apache-2.0),
# extracted from gtopt.  gtopt keeps the adapter <gtopt/sparse_lu.hpp>,
# the KLU / SuperLU plugins and their loader (source/sparse_lu.cpp).
# Pinned by commit (tags can move; keep the tag in the comment).
# -DGTOPT_LU_SOURCE_DIR=<checkout> builds a local gtopt-lu checkout
# instead (CPM's CPM_gtopt_lu_SOURCE override).  Its strict index types
# are gtopt's (include/gtopt/strict_index.hpp, index_vector.hpp).
# GTLU_WARNINGS_AS_ERRORS stays OFF here (gtopt-lu's own default for a
# consumer): a dependency's -Werror would break gtopt's build on a newer
# compiler's new warning; gtopt-lu's CI builds it with -Werror.
# GTOPT_TEST_GTLU builds gtopt-lu's own doctest suite (GTLU_BUILD_TESTS,
# off for a consumer by default) and labels its ctest entries `gtlu`, so
# gtopt's ctest runs the exact tests of the PINNED gtopt-lu commit: a
# repin that breaks them fails gtopt's CI.  Default: on when gtopt's own
# tests are built (`cmake -S all`, GTOPT_BUILD_TESTS), off otherwise
# (install.sh, a consumer of the library project).
# Off under ThreadSanitizer / MemorySanitizer: gtlu_band_alloc_test defines
# its own operator new, which those runtimes define too (duplicate symbol).
if(GTOPT_BUILD_TESTS AND NOT USE_SANITIZER MATCHES "[Tt]hread|[Mm]emory")
  set(_gtopt_test_gtlu_default ON)
else()
  set(_gtopt_test_gtlu_default OFF)
endif()
option(GTOPT_TEST_GTLU "Build and register gtopt-lu's own test suite (ctest -L gtlu)" ${_gtopt_test_gtlu_default})
unset(_gtopt_test_gtlu_default)
option(GTOPT_SPARSE_LU_EIGEN "Compile the Eigen SparseLU backend of gtopt-lu in (opt-in; needs libeigen3-dev)" OFF)
set(GTOPT_LU_SOURCE_DIR "" CACHE PATH
    "Local gtopt-lu checkout to build instead of the pinned commit")
if(GTOPT_LU_SOURCE_DIR)
  set(CPM_gtopt_lu_SOURCE "${GTOPT_LU_SOURCE_DIR}")
endif()
CPMAddPackage(
  NAME gtopt_lu
  GIT_REPOSITORY https://github.com/gtopt-community/gtopt-lu.git
  VERSION 0.4.0
  GIT_TAG fb7e9ba1a6b67b76cd49b128f973e667fc54143b # v0.4.0
  OPTIONS "GTLU_BUILD_TESTS ${GTOPT_TEST_GTLU}" "GTLU_BUILD_BENCH OFF"
          "GTLU_INSTALL OFF" "GTLU_WARNINGS_AS_ERRORS OFF"
          "GTLU_EIGEN ${GTOPT_SPARSE_LU_EIGEN}"
)
if(NOT TARGET gtopt-lu::gtlu)
  message(FATAL_ERROR "gtopt-lu: target gtopt-lu::gtlu not found "
                      "(GTOPT_LU_SOURCE_DIR='${GTOPT_LU_SOURCE_DIR}')")
endif()
if(GTOPT_TEST_GTLU AND NOT gtopt_lu_SOURCE_DIR)
  message(WARNING "GTOPT_TEST_GTLU: gtopt-lu was not built from source "
                  "(an installed package?): its tests are not registered")
elseif(GTOPT_TEST_GTLU)
  # gtopt-lu registers its tests in its own directory (gtlu_tests, the
  # allocation and isolated-process executables; their data paths are
  # compiled in from its source / build dirs): run there by gtopt's
  # ctest, labelled `gtlu`.  Only the full doctest suite `gtlu_tests`
  # (about 115 s) is also `slow` (the label means above 60 s, see
  # integration_test/CMakeLists.txt); the allocation, isolated-process and
  # `gtlu_svd_lapack_check` (about 23 s) executables stay in the fast
  # gate.  The names are gtopt-lu's own (all `gtlu_*`), not re-registered
  # under another name, so each runs once.
  get_property(_gtlu_tests DIRECTORY "${gtopt_lu_SOURCE_DIR}" PROPERTY TESTS)
  if(NOT _gtlu_tests)
    message(FATAL_ERROR "GTOPT_TEST_GTLU: gtopt-lu registered no test "
                        "(GTLU_BUILD_TESTS not honoured?)")
  endif()
  set_tests_properties(${_gtlu_tests} DIRECTORY "${gtopt_lu_SOURCE_DIR}"
                       PROPERTIES LABELS "gtlu")
  if("gtlu_tests" IN_LIST _gtlu_tests)
    set_tests_properties(gtlu_tests DIRECTORY "${gtopt_lu_SOURCE_DIR}"
                         PROPERTIES LABELS "gtlu;slow")
  endif()
  list(LENGTH _gtlu_tests _gtlu_ntests)
  message(STATUS "GTOPT_TEST_GTLU: ${_gtlu_ntests} gtopt-lu test(s) "
                 "(ctest -L gtlu): ${_gtlu_tests}")
  # Under `cmake -S all` this project is a CPM subproject without
  # enable_testing(), so no CTestTestfile chains gtopt-lu's build dir to
  # the top: ctest silently saw 0 gtlu tests.  Include it from the top.
  if(NOT PROJECT_IS_TOP_LEVEL)
    set_property(DIRECTORY "${CMAKE_SOURCE_DIR}" APPEND
                 PROPERTY TEST_INCLUDE_FILES
                          "${gtopt_lu_BINARY_DIR}/CTestTestfile.cmake")
  endif()
  unset(_gtlu_tests)
  unset(_gtlu_ntests)
endif()

# Runtime CPU dispatch of XXH3 (xxHash's xxh_x86dispatch.c, compiled via
# source/xxhash_x86dispatch.cpp): picks AVX512 / AVX2 / SSE2 by CPUID at
# load time with per-function target attributes, so no -march is needed
# and the binary still runs on baseline x86-64 (falls back to SSE2).
# Same hash value on every path.  x86-64 only: elsewhere (aarch64 NEON)
# the vector path is chosen at compile time and the option is ignored.
option(GTOPT_XXHASH_DISPATCH
       "XXH3 memory checksum: runtime AVX2/AVX512 dispatch on x86-64" ON)
set(GTOPT_XXHASH_DISPATCH_ACTIVE OFF)
if(GTOPT_XXHASH_DISPATCH
   AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|x64)$")
  if(NOT EXISTS "${xxhash_SOURCE_DIR}/xxh_x86dispatch.c")
    message(FATAL_ERROR
      "xxHash: xxh_x86dispatch.c not found in '${xxhash_SOURCE_DIR}'")
  endif()
  set(GTOPT_XXHASH_DISPATCH_ACTIVE ON)
endif()
message(STATUS "xxHash XXH3 runtime dispatch: ${GTOPT_XXHASH_DISPATCH_ACTIVE} "
               "(GTOPT_XXHASH_DISPATCH=${GTOPT_XXHASH_DISPATCH}, "
               "${CMAKE_SYSTEM_PROCESSOR})")

# ---- Solver configuration ----
# COIN_ROOT_DIR, CPLEX_ROOT_DIR, COIN_SOLVER, and CMAKE_MODULE_PATH are
# all managed inside cmake_local/Solver.cmake.
include(cmake_local/Solver.cmake)

# ---- Apache Arrow / Parquet ----
# ON (default): the full table I/O stack of gtopt (Parquet + Arrow CSV).
# OFF (issue #1053, small platforms: Raspberry/arm64, future riscv64):
# Arrow and Parquet are neither searched nor linked; every table gtopt
# writes or reads (cuts, profiles, solutions, audits, ...) goes through
# the native CSV backend (include/gtopt/table.hpp, csv_reader/writer) and
# a build asks for a Parquet file with a clear error.  With Arrow OFF the
# dependency audit rows for arrow/parquet are not checked either.
option(GTOPT_USE_ARROW
       "Use Apache Arrow/Parquet for table I/O (OFF = native CSV only, no Arrow/Parquet)"
       ON)

if(GTOPT_USE_ARROW)
  # Arrow/Parquet at the audited major (tools/dep_audit.lock): any other
  # version fails the configure unless -DGTOPT_ALLOW_UNPINNED_ARROW=ON.
  include(cmake_local/ArrowPin.cmake)
  gtopt_find_pinned_arrow()
endif()

# Hard-require snappy support in the Arrow build that gtopt links to.
# Snappy is the parquet spec default codec — any parquet file produced
# by pyarrow / pandas / plp2gtopt / external pipelines without an
# explicit codec override is snappy-compressed, and an Arrow built
# without snappy fails to read those files at runtime with the cryptic
# "Arrow can't open file …" path-fallback message.  ArrowOptions.cmake
# (shipped by Arrow under <prefix>/lib/cmake/Arrow/) records each
# `ARROW_WITH_<CODEC>` boolean from Arrow's own configure step, so we
# can check it directly here.  Only with Arrow ON: without Arrow there
# is no parquet to read (CSV backend, issue #1053).
if(GTOPT_USE_ARROW AND NOT ARROW_WITH_SNAPPY)
  message(FATAL_ERROR
    "The Arrow library at '${ARROW_INSTALL_PREFIX}' was built WITHOUT "
    "snappy support (ARROW_WITH_SNAPPY=OFF in ArrowOptions.cmake).  "
    "gtopt requires it because snappy is the parquet spec default and "
    "is what pyarrow / plp2gtopt / external pipelines produce by "
    "default.  Rebuild Arrow with `-DARROW_WITH_SNAPPY=ON` after "
    "installing libsnappy-dev (Ubuntu/Debian: "
    "`apt install libsnappy-dev`), then re-install Arrow.")
endif()
find_package(Boost REQUIRED COMPONENTS container)
find_package(ZLIB REQUIRED)
find_package(zstd REQUIRED)

# In-memory compression codecs for low_memory mode AND parquet I/O.
# LZ4 is required (preferred codec for in-memory LP snapshots).
# Snappy is required with Arrow ON only:
#   * It's the parquet spec default (apache/parquet-format), so any
#     parquet file produced by the wider ecosystem (pyarrow, pandas,
#     plp2gtopt without an explicit `-c <codec>` override on a snappy-
#     enabled build) is snappy-compressed.  gtopt MUST be able to
#     read those files.
#   * Apache Arrow's parquet reader links snappy at build time only
#     when libsnappy-dev is present at Arrow's configure step; the
#     check here ensures the Arrow build that gtopt links against
#     was itself built with snappy support (otherwise reads of any
#     snappy parquet fail with "Arrow can't open file …").
# Install: `apt install libsnappy-dev` (Ubuntu/Debian).
# Without Arrow (issue #1053) there is no parquet I/O, so snappy is not
# searched at all.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(LZ4 REQUIRED IMPORTED_TARGET liblz4)
  # Not REQUIRED: Homebrew's snappy ships only a CMake package config
  # (SnappyConfig.cmake), no snappy.pc, so fall back below.
  if(GTOPT_USE_ARROW)
    pkg_check_modules(SNAPPY QUIET IMPORTED_TARGET snappy)
    if(NOT SNAPPY_FOUND)
      find_package(Snappy CONFIG QUIET)
      if(Snappy_FOUND)
        set(SNAPPY_FOUND TRUE)
      endif()
    endif()
  endif()
else()
  find_library(LZ4_LIBRARY NAMES lz4)
  find_path(LZ4_INCLUDE_DIR NAMES lz4.h)
  if(LZ4_LIBRARY AND LZ4_INCLUDE_DIR)
    set(LZ4_FOUND TRUE)
  else()
    message(FATAL_ERROR "LZ4 not found. Install liblz4-dev (required for in-memory compression).")
  endif()
endif()
if(GTOPT_USE_ARROW AND NOT SNAPPY_FOUND)
  find_library(SNAPPY_LIBRARY NAMES snappy)
  find_path(SNAPPY_INCLUDE_DIR NAMES snappy.h)
  if(SNAPPY_LIBRARY AND SNAPPY_INCLUDE_DIR)
    set(SNAPPY_FOUND TRUE)
  else()
    message(FATAL_ERROR
      "Snappy not found.  Install libsnappy-dev (required: parquet "
      "spec default codec; gtopt must read snappy parquet files "
      "produced by pyarrow / plp2gtopt / external pipelines).")
  endif()
endif()

# ---- libsodium (required): Ed25519 verification of signed run policies ----
# `--policy FILE` / `integrity_options.policy_file` verify a minisign
# signature of the approver before solving (docs/design/integrity.md,
# section 6).  gtopt only verifies; it never signs.
# Install: `apt install libsodium-dev` (Ubuntu/Debian).
if(PkgConfig_FOUND)
  pkg_check_modules(SODIUM REQUIRED IMPORTED_TARGET libsodium>=1.0.18)
else()
  find_library(SODIUM_LIBRARY NAMES sodium)
  find_path(SODIUM_INCLUDE_DIR NAMES sodium.h)
  if(NOT SODIUM_LIBRARY OR NOT SODIUM_INCLUDE_DIR)
    message(FATAL_ERROR
      "libsodium not found.  Install libsodium-dev (required: Ed25519 "
      "verification of signed run policies).")
  endif()
  set(SODIUM_FOUND TRUE)
endif()

# ---- Trusted policy public key(s), compiled into the binary ----
# The key that signed run policies are verified against.  Never read from
# the case directory, `.gtopt.conf` or the environment; a root-owned
# `/etc/gtopt/policy.pub` may replace it at run time (docs/security.md).
#   -DGTOPT_POLICY_PUBKEY_FILE=approver.pub   minisign public key file
#                                             (several keys = rotation)
#   -DGTOPT_POLICY_PUBKEY="RWQ..."            base64 key line(s), ';'-separated
# Empty (default): no compiled-in key, so `--policy` needs /etc/gtopt/policy.pub.
set(GTOPT_POLICY_PUBKEY "" CACHE STRING
    "Trusted minisign public key line(s) for signed run policies (';'-separated)")
set(GTOPT_POLICY_PUBKEY_FILE "" CACHE FILEPATH
    "minisign public key file compiled in as the trusted run-policy key")
set(_gtopt_policy_keys "")
if(GTOPT_POLICY_PUBKEY)
  string(REPLACE ";" " " _gtopt_policy_keys "${GTOPT_POLICY_PUBKEY}")
endif()
if(GTOPT_POLICY_PUBKEY_FILE)
  if(NOT EXISTS "${GTOPT_POLICY_PUBKEY_FILE}")
    message(FATAL_ERROR
      "GTOPT_POLICY_PUBKEY_FILE '${GTOPT_POLICY_PUBKEY_FILE}' does not exist")
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
               "${GTOPT_POLICY_PUBKEY_FILE}")
  file(STRINGS "${GTOPT_POLICY_PUBKEY_FILE}" _gtopt_policy_key_lines
       REGEX "^RW[A-Za-z0-9+/=]+$")
  foreach(_line IN LISTS _gtopt_policy_key_lines)
    if(_gtopt_policy_keys)
      string(APPEND _gtopt_policy_keys " ")
    endif()
    string(APPEND _gtopt_policy_keys "${_line}")
  endforeach()
endif()
if(NOT _gtopt_policy_keys MATCHES "^[A-Za-z0-9+/= ]*$")
  message(FATAL_ERROR "GTOPT_POLICY_PUBKEY: only base64 key lines are allowed")
endif()
set(GTOPT_POLICY_PUBKEYS_VALUE "${_gtopt_policy_keys}")
if(GTOPT_POLICY_PUBKEYS_VALUE)
  message(STATUS "gtopt: compiled-in run-policy key(s): yes")
else()
  message(STATUS "gtopt: compiled-in run-policy key(s): none")
endif()

# ---- Add source files ----

file(GLOB_RECURSE headers CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/include/[a-zA-Z]*.hpp"
)
file(GLOB_RECURSE sources CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/source/[a-zA-Z]*.cpp"
)

# gtopt_core: the shared infrastructure (cmake_local/GtoptCoreSources.cmake)
# is its own library; libgtopt links it.  Its files leave the glob.
include(cmake_local/GtoptCoreSources.cmake)
list(REMOVE_ITEM sources ${GTOPT_CORE_SOURCES})

# ---- Naming-dialects registry: compiled-in default dictionary ----
# The JSON is embedded at configure time below and is the registry's
# default: it always matches the binary, so a stale copy in an install
# or user share dir (e.g. ~/.local/share/gtopt) can never shadow it.
# An external file is read only when `$GTOPT_NAMING_DIALECTS_FILE` names
# one explicitly (see source/names_registry.cpp).
include(GNUInstallDirs)
set(GTOPT_NAMING_DIALECTS_SOURCE_PATH
    "${CMAKE_CURRENT_SOURCE_DIR}/share/gtopt/naming_dialects.json")
# Re-run configure when the dictionary changes, so the compiled-in
# fallback never goes stale after an edit of the JSON file.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${GTOPT_NAMING_DIALECTS_SOURCE_PATH}")
file(READ "${GTOPT_NAMING_DIALECTS_SOURCE_PATH}"
     GTOPT_NAMING_DIALECTS_JSON_CONTENT)
# Embed the dictionary as raw-string chunks cut at line ends: a single
# literal must stay below the 65536 characters every C++ compiler has to
# support (clang `-Woverlength-strings`, MSVC's hard limit), and the
# dictionary (with its `passthrough[]` declarations) is larger than that.
set(_gtopt_names_rest "${GTOPT_NAMING_DIALECTS_JSON_CONTENT}")
set(GTOPT_NAMING_DIALECTS_JSON_CHUNKS "")
set(_gtopt_names_chunk_max 60000)
while(TRUE)
  string(LENGTH "${_gtopt_names_rest}" _gtopt_names_len)
  if(_gtopt_names_len LESS_EQUAL _gtopt_names_chunk_max)
    set(_gtopt_names_chunk "${_gtopt_names_rest}")
    set(_gtopt_names_rest "")
  else()
    string(SUBSTRING "${_gtopt_names_rest}" 0 ${_gtopt_names_chunk_max}
                     _gtopt_names_head)
    string(FIND "${_gtopt_names_head}" "\n" _gtopt_names_nl REVERSE)
    if(_gtopt_names_nl LESS 0)
      message(FATAL_ERROR "naming_dialects.json: a line is longer than "
                          "${_gtopt_names_chunk_max} bytes")
    endif()
    math(EXPR _gtopt_names_cut "${_gtopt_names_nl} + 1")
    string(SUBSTRING "${_gtopt_names_rest}" 0 ${_gtopt_names_cut}
                     _gtopt_names_chunk)
    string(SUBSTRING "${_gtopt_names_rest}" ${_gtopt_names_cut} -1
                     _gtopt_names_rest)
  endif()
  string(APPEND GTOPT_NAMING_DIALECTS_JSON_CHUNKS
         "    std::string_view {R\"gtopt_names_v1(${_gtopt_names_chunk})gtopt_names_v1\"},\n")
  if(_gtopt_names_rest STREQUAL "")
    break()
  endif()
endwhile()
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/include/gtopt/names_builtin.hpp.in"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/names_builtin.hpp"
  @ONLY
)
list(APPEND headers
     "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/names_builtin.hpp")

# ---- Unit-dialects registry: same wiring, sibling file ----
# Bakes `share/gtopt/unit_dialects.json` into the compiled-in default
# dictionary of the runtime UnitRegistry (`source/unit_registry.cpp`);
# `$GTOPT_UNIT_DIALECTS_FILE` is the only external override.
set(GTOPT_UNIT_DIALECTS_SOURCE_PATH
    "${CMAKE_CURRENT_SOURCE_DIR}/share/gtopt/unit_dialects.json")
# Re-run configure when the dictionary changes, so the compiled-in
# fallback never goes stale after an edit of the JSON file.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${GTOPT_UNIT_DIALECTS_SOURCE_PATH}")
file(READ "${GTOPT_UNIT_DIALECTS_SOURCE_PATH}"
     GTOPT_UNIT_DIALECTS_JSON_CONTENT)
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/include/gtopt/units_builtin.hpp.in"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/units_builtin.hpp"
  @ONLY
)
list(APPEND headers
     "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/units_builtin.hpp")

# ---- SI unit catalog: same wiring, compiled in ----
# Bakes `share/gtopt/units_catalog.json` into `gtopt::units::UnitCatalog::
# instance()` (`source/units.cpp`).  The runtime catalog never reads a
# file; `$GTOPT_UNITS_CATALOG_FILE` is honoured by the test loader only.
set(GTOPT_UNITS_CATALOG_SOURCE_PATH
    "${CMAKE_CURRENT_SOURCE_DIR}/share/gtopt/units_catalog.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${GTOPT_UNITS_CATALOG_SOURCE_PATH}")
file(READ "${GTOPT_UNITS_CATALOG_SOURCE_PATH}"
     GTOPT_UNITS_CATALOG_JSON_CONTENT)
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/include/gtopt/units_catalog_builtin.hpp.in"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/units_catalog_builtin.hpp"
  @ONLY
)
list(APPEND headers
     "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/units_catalog_builtin.hpp")
# ---- Built-in option defaults file ----
# `share/gtopt/gtopt-defaults.conf` holds the value of every built-in
# option default (INI, same dialect as .gtopt.conf; schema in
# include/gtopt/*_defaults.hpp).  The binary reads it at run time from a
# path fixed here: `<bindir>/<relpath>` of the install, or the build
# tree's copy for executables inside this build directory.  Its SHA-256
# is compiled in and a mismatching file is refused (see
# include/gtopt/builtin_defaults.hpp).  An edit of the source file re-runs
# configure, which refreshes the copy and the hash.
set(GTOPT_DEFAULTS_SOURCE_PATH
    "${CMAKE_CURRENT_SOURCE_DIR}/share/gtopt/gtopt-defaults.conf")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${GTOPT_DEFAULTS_SOURCE_PATH}")
# Cached so the standalone / test projects (siblings of this one) see
# them (install-layout test, standalone/CMakeLists.txt).
set(GTOPT_DEFAULTS_BUILD_ROOT "${CMAKE_BINARY_DIR}" CACHE INTERNAL
    "Build root whose executables may read the build-tree defaults file")
set(GTOPT_DEFAULTS_BUILD_FILE
    "${CMAKE_BINARY_DIR}/share/gtopt/gtopt-defaults.conf" CACHE INTERNAL
    "Build-tree copy of share/gtopt/gtopt-defaults.conf")
configure_file("${GTOPT_DEFAULTS_SOURCE_PATH}" "${GTOPT_DEFAULTS_BUILD_FILE}"
               COPYONLY)
file(SHA256 "${GTOPT_DEFAULTS_SOURCE_PATH}" GTOPT_DEFAULTS_SHA256)
file(RELATIVE_PATH GTOPT_DEFAULTS_INSTALL_RELPATH
     "/gtopt-prefix/${CMAKE_INSTALL_BINDIR}"
     "/gtopt-prefix/${CMAKE_INSTALL_DATADIR}/gtopt/gtopt-defaults.conf")
# Install marker (security_checks = auto): written ONLY by the install
# step, at <datadir>/gtopt/gtopt-installed.  Its build-tree source lives
# outside share/, so neither a build tree nor a copy of one ever has the
# file at the install-relative path the binary checks
# (include/gtopt/security_checks.hpp).
file(RELATIVE_PATH GTOPT_INSTALL_MARKER_RELPATH
     "/gtopt-prefix/${CMAKE_INSTALL_BINDIR}"
     "/gtopt-prefix/${CMAKE_INSTALL_DATADIR}/gtopt/gtopt-installed")
set(_gtopt_install_marker_src
    "${CMAKE_CURRENT_BINARY_DIR}/install-only/gtopt-installed")
file(WRITE "${_gtopt_install_marker_src}"
     "# gtopt install marker (written by cmake --install).  Its presence\n"
     "# makes security_checks=auto run the full (costly) integrity checks.\n"
     "gtopt ${PROJECT_VERSION}\n")
install(FILES "${_gtopt_install_marker_src}"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/gtopt"
        PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
# Install manifest: <datadir>/gtopt/install-manifest.json, written
# by the install step of the standalone binary (WriteInstallManifest.cmake)
# after the binary and the plugins are in place.  `--verify-binary` and
# security_checks = full compare the running binary and the plugins with it.
file(RELATIVE_PATH GTOPT_INSTALL_MANIFEST_RELPATH
     "/gtopt-prefix/${CMAKE_INSTALL_BINDIR}"
     "/gtopt-prefix/${CMAKE_INSTALL_DATADIR}/gtopt/install-manifest.json")
set(GTOPT_INSTALL_MANIFEST_VERSION "${PROJECT_VERSION}${GTOPT_VERSION_SUFFIX}"
    CACHE INTERNAL "Version recorded in the install manifest")
set(GTOPT_INSTALL_SIGN_KEY "" CACHE FILEPATH
    "Unencrypted minisign release key that signs the install manifest at "
    "install time (also $GTOPT_INSTALL_SIGN_KEY); empty = unsigned")
# Build provenance: the dependencies gtopt is built against, recorded
# in the install manifest as SLSA resolvedDependencies (cmake_local/
# Provenance.cmake); the solver plugins record theirs in plugins/.
include(cmake_local/Provenance.cmake)
foreach(_gtopt_cpm IN ITEMS spdlog daw daw_header_libraries daw_utf_range
                            strong_type xxhash fast_float rapidcsv)
  gtopt_provenance_dependency(${_gtopt_cpm}
                              SOURCE_DIR "${${_gtopt_cpm}_SOURCE_DIR}")
endforeach()
unset(_gtopt_cpm)
if(GTOPT_USE_ARROW)
  gtopt_provenance_dependency(arrow VERSION_VARS Arrow_VERSION ARROW_VERSION)
  gtopt_provenance_dependency(parquet VERSION_VARS Parquet_VERSION PARQUET_VERSION)
endif()
gtopt_provenance_dependency(boost VERSION_VARS Boost_VERSION_STRING Boost_VERSION)
gtopt_provenance_dependency(zlib VERSION_VARS ZLIB_VERSION ZLIB_VERSION_STRING)
gtopt_provenance_dependency(zstd VERSION_VARS zstd_VERSION ZSTD_VERSION)
gtopt_provenance_dependency(lz4 VERSION_VARS LZ4_VERSION lz4_VERSION)
if(GTOPT_USE_ARROW)
  gtopt_provenance_dependency(snappy VERSION_VARS SNAPPY_VERSION Snappy_VERSION)
endif()
gtopt_provenance_dependency(libsodium VERSION_VARS SODIUM_VERSION)
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/include/gtopt/defaults_file_hash.hpp.in"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/defaults_file_hash.hpp"
  @ONLY
)
list(APPEND headers
     "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/defaults_file_hash.hpp")
message(STATUS "gtopt: defaults file sha256 ${GTOPT_DEFAULTS_SHA256} "
               "(install: <bindir>/${GTOPT_DEFAULTS_INSTALL_RELPATH})")

# ---- Solver-plugin integrity check: compiled-in default mode ----
# What a failed plugin integrity check does when neither `--plugin-check`
# nor `$GTOPT_PLUGIN_CHECK` is given (precedence: CLI > env > this).
# `error` refuses a plugin from another build tree, a stale install or a
# shadowed solver library; `warning` logs and loads it anyway.  A cache
# variable of the library project, so the `all/` super-project, the
# standalone binary and the test suite all see one value.  See
# docs/solvers.md, "Plugin integrity".
set(GTOPT_PLUGIN_CHECK_DEFAULT "error" CACHE STRING
    "Default solver-plugin integrity check mode: error or warning")
set_property(CACHE GTOPT_PLUGIN_CHECK_DEFAULT PROPERTY STRINGS error warning)
string(TOLOWER "${GTOPT_PLUGIN_CHECK_DEFAULT}" _gtopt_plugin_check_default)
set(_gtopt_plugin_check_modes error warning)
if(NOT _gtopt_plugin_check_default IN_LIST _gtopt_plugin_check_modes)
  message(FATAL_ERROR
    "GTOPT_PLUGIN_CHECK_DEFAULT must be 'error' or 'warning', got "
    "'${GTOPT_PLUGIN_CHECK_DEFAULT}'")
endif()
# Normalise the cache entry, so every sub-project compares lowercase.
set_property(CACHE GTOPT_PLUGIN_CHECK_DEFAULT
             PROPERTY VALUE "${_gtopt_plugin_check_default}")
set(GTOPT_PLUGIN_CHECK_DEFAULT_VALUE "${_gtopt_plugin_check_default}")
message(STATUS "gtopt: solver-plugin check default: "
               "${GTOPT_PLUGIN_CHECK_DEFAULT_VALUE}")
# Full-library hash of the solver libraries (on top of the build-id check):
# each plugin records the SHA-256 of every shared library it links, and
# gtopt hashes the mapped file at load and refuses a different content.
# Costs one hash of each solver library per process start.  See
# docs/solvers.md, "Solver library identity".
option(GTOPT_SOLVER_LIB_FULL_HASH
       "Record and verify the SHA-256 of every linked solver library" OFF)
if(GTOPT_SOLVER_LIB_FULL_HASH)
  set(GTOPT_SOLVER_LIB_FULL_HASH_VALUE true)
else()
  set(GTOPT_SOLVER_LIB_FULL_HASH_VALUE false)
endif()
message(STATUS "gtopt: solver-library full hash: ${GTOPT_SOLVER_LIB_FULL_HASH_VALUE}")
# Plugin trust (opt-in production mode, docs/security.md): `strict` loads
# plugins only from the pinned directory, refuses plugin files not owned by
# root / the running user or writable by group / others, and drops solver
# parameters that name files.  Runtime: --plugin-trust / $GTOPT_PLUGIN_TRUST.
set(GTOPT_PLUGIN_TRUST_DEFAULT "standard" CACHE STRING
    "Default solver-plugin trust mode: standard or strict")
set_property(CACHE GTOPT_PLUGIN_TRUST_DEFAULT PROPERTY STRINGS standard strict)
string(TOLOWER "${GTOPT_PLUGIN_TRUST_DEFAULT}" GTOPT_PLUGIN_TRUST_DEFAULT_VALUE)
if(NOT GTOPT_PLUGIN_TRUST_DEFAULT_VALUE MATCHES "^(standard|strict)$")
  message(FATAL_ERROR
    "GTOPT_PLUGIN_TRUST_DEFAULT must be 'standard' or 'strict', got "
    "'${GTOPT_PLUGIN_TRUST_DEFAULT}'")
endif()
# Directory `strict` mode loads plugins from; empty = <exe>/../lib/gtopt/plugins.
set(GTOPT_PLUGIN_PINNED_DIR "" CACHE PATH
    "Plugin directory pinned for --plugin-trust=strict (empty: <exe>/../lib/gtopt/plugins)")
message(STATUS "gtopt: solver-plugin trust default: "
               "${GTOPT_PLUGIN_TRUST_DEFAULT_VALUE}")
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/include/gtopt/plugin_check_default.hpp.in"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/plugin_check_default.hpp"
  @ONLY
)
list(APPEND headers
     "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/plugin_check_default.hpp")

# ---- Compiled-in default of solver_options.kappa_mode ----
# Used when neither `solver_options.kappa_mode` (JSON / --set) nor
# `$GTOPT_KAPPA_MODE` selects one.  `auto` (default) resolves at compile
# time: `off` when NDEBUG is defined (Release, RelWithDebInfo,
# MinSizeRel), `estimate` otherwise (Debug and CIFast).  Kappa is
# telemetry; `estimate` costs a few solves per LP, `exact` is for
# diagnostics only.  See docs/planning-options.md.
set(GTOPT_KAPPA_MODE_DEFAULT "auto" CACHE STRING
    "Default solver kappa mode: auto, off, estimate or exact")
set_property(CACHE GTOPT_KAPPA_MODE_DEFAULT
             PROPERTY STRINGS auto off estimate exact)
string(TOLOWER "${GTOPT_KAPPA_MODE_DEFAULT}" _gtopt_kappa_mode_default)
set(_gtopt_kappa_modes auto off estimate exact)
if(NOT _gtopt_kappa_mode_default IN_LIST _gtopt_kappa_modes)
  message(FATAL_ERROR
    "GTOPT_KAPPA_MODE_DEFAULT must be auto, off, estimate or exact, got "
    "'${GTOPT_KAPPA_MODE_DEFAULT}'")
endif()
set_property(CACHE GTOPT_KAPPA_MODE_DEFAULT
             PROPERTY VALUE "${_gtopt_kappa_mode_default}")
set(GTOPT_KAPPA_MODE_DEFAULT_VALUE "${_gtopt_kappa_mode_default}")
message(STATUS "gtopt: kappa mode default: ${GTOPT_KAPPA_MODE_DEFAULT_VALUE}")
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/include/gtopt/kappa_mode_default.hpp.in"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/kappa_mode_default.hpp"
  @ONLY
)
list(APPEND headers
     "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/kappa_mode_default.hpp")
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/include/gtopt/policy_pubkeys.hpp.in"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/policy_pubkeys.hpp"
  @ONLY
)
list(APPEND headers
     "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/policy_pubkeys.hpp")

# Move gtopt_main.cpp to the front of the source list so that Ninja
# schedules its compilation before the unity batches.  It is the slowest
# file (~209s) and compiles standalone (SKIP_UNITY_BUILD_INCLUSION ON),
# so starting it first minimises the critical-path build time.
set(_priority_src "${CMAKE_CURRENT_SOURCE_DIR}/source/gtopt_main.cpp")
list(REMOVE_ITEM sources "${_priority_src}")
list(PREPEND sources "${_priority_src}")

# ---- Build revision ----
# `git describe` of the source tree, refreshed on every build (the header
# is rewritten only when the revision changes).  Only build_info.cpp
# includes it, and it is kept out of the unity batches, so a new commit
# recompiles a single small file.
set(GTOPT_GIT_REVISION_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/gtopt/git_revision.hpp")
# Build-tree identity: a short hash of the build directory, compiler and
# build type.  Together with the git revision it forms the "build tag" that
# the host and every solver plugin embed, so SolverRegistry can tell a
# plugin from this build apart from one picked up from another build tree
# or a stale install (see docs/solvers.md, "Plugin integrity").
string(SHA256 _gtopt_tree_hash
  "${CMAKE_BINARY_DIR}|${CMAKE_CXX_COMPILER_ID}-${CMAKE_CXX_COMPILER_VERSION}|${CMAKE_BUILD_TYPE}"
)
string(SUBSTRING "${_gtopt_tree_hash}" 0 12 GTOPT_BUILD_TREE_ID)
add_custom_target(
  gtopt_git_revision
  COMMAND
    ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
    -DTEMPLATE=${CMAKE_CURRENT_SOURCE_DIR}/include/gtopt/git_revision.hpp.in
    -DOUTPUT=${GTOPT_GIT_REVISION_HEADER}
    -DBUILD_TREE_ID=${GTOPT_BUILD_TREE_ID} -P
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake_local/GitRevision.cmake
  BYPRODUCTS "${GTOPT_GIT_REVISION_HEADER}"
  COMMENT "Refreshing gtopt git revision"
  VERBATIM
)
# Seed the header at configure time when it does not exist yet: a
# configure-only tree (the clang-tidy compile DB of tools/run_tidy.sh,
# clangd) never runs the target above, and build_info.cpp /
# plugin_build_tag.cpp would then fail with "file not found".  The
# target still refreshes it on every build.
if(NOT EXISTS "${GTOPT_GIT_REVISION_HEADER}")
  execute_process(
    COMMAND
      ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
      -DTEMPLATE=${CMAKE_CURRENT_SOURCE_DIR}/include/gtopt/git_revision.hpp.in
      -DOUTPUT=${GTOPT_GIT_REVISION_HEADER}
      -DBUILD_TREE_ID=${GTOPT_BUILD_TREE_ID} -P
      ${CMAKE_CURRENT_SOURCE_DIR}/cmake_local/GitRevision.cmake
    COMMAND_ERROR_IS_FATAL ANY
  )
endif()
set_source_files_properties(
  "${CMAKE_CURRENT_SOURCE_DIR}/source/build_info.cpp"
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON
)
# Only builtin_defaults.cpp includes the generated defaults hash: keep it
# out of the unity batches so an edit of the defaults file recompiles one
# small file.
set_source_files_properties(
  "${CMAKE_CURRENT_SOURCE_DIR}/source/builtin_defaults.cpp"
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON
)
# Standalone under GTOPT_UNITY_BUILD=ON (g++-15):
# - ac_power_flow.cpp: a type of its anonymous namespace is a member of
#   the exported Solver::Impl.  Inside a unity batch the .cpp is an
#   included file, so g++ raises -Werror=subobject-linkage;
# - gpu_monitor.cpp: g++-15 hits an internal compiler error on
#   GpuMonitor::Nvml inside its unity batch.
set_source_files_properties(
  "${CMAKE_CURRENT_SOURCE_DIR}/source/ac_power_flow.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/source/gpu_monitor.cpp"
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON
)

# ---- Create library ----

# gtopt_core (libgtopt_core.a): the infrastructure shared with
# gtopt-stability (JSON canonical form + merge_by_uid, PluginLoader,
# ResourcePool, AC power flow, sparse LU, integrity / sealed steps).  It
# carries every PUBLIC usage requirement below (include dirs, third-party
# libraries, definitions); libgtopt links it PUBLIC and inherits them.
add_library(gtopt_core STATIC ${GTOPT_CORE_SOURCES})
add_library(gtopt::gtopt_core ALIAS gtopt_core)
add_dependencies(gtopt_core gtopt_git_revision)
set_target_properties(gtopt_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
# gtopt/version.hpp (build_info.cpp): written by package_target() below.
target_include_directories(
  gtopt_core PUBLIC "$<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/PackageProjectInclude>"
)

add_library(${PROJECT_NAME} ${headers} ${sources})
add_dependencies(${PROJECT_NAME} gtopt_git_revision)
target_link_libraries(${PROJECT_NAME} PUBLIC gtopt_core)
# the sparse LU library: the strict index types of every gtopt header
target_link_libraries(gtopt_core PUBLIC gtopt-lu::gtlu)
# 32-bit platforms (armv7, i386): 64-bit atomics live in libatomic; Arrow
# and std::atomic<std::int64_t> reference __atomic_*_8 symbols. PUBLIC so
# every consumer (standalone, solver plugins, tests) links -latomic after
# the Arrow libraries; the compiler driver finds libatomic on its own.
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
  target_link_libraries(${PROJECT_NAME} PUBLIC atomic)
endif()

# PIC is required because the static libgtopt.a is linked into shared
# library solver plugins (libgtopt_solver_*.so).  Without PIC, linkers
# like mold reject the R_X86_64_PC32 relocations.
set_target_properties(${PROJECT_NAME} PROPERTIES POSITION_INDEPENDENT_CODE ON)

# being a cross-platform target, we enforce standards conformance on MSVC
target_compile_options(
  gtopt_core PUBLIC "$<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/permissive->"
)

# Work around g++-15 tree-DSE bug exposed by the LP build path
# (`source/linear_problem.cpp::flatten` and `source/line_losses.cpp`):
# under `-O3` the SSA-level Dead Store Elimination pass eliminates a
# live store and the IEEE 9-bus line-losses tests SEGFAULT at every
# optimisation level >= -O1.  Bisect localised the trigger to
# `-ftree-dse` only (not the RTL-level `-fdse`).  Same source compiles
# and passes under g++-15 `-Og` and clang++23 `-O3`, so the work-
# around is gcc-specific.  Tree-DSE removal costs ~0–1% on this
# workload — well worth the correctness recovery.
#
# Scope: g++ 15.x ONLY, and only on the optimised build configs
# (Release, RelWithDebInfo, MinSizeRel).  Pinning to the 15.x major
# lets g++-14 builds still exercise tree-DSE (useful for cross-
# version validation), and lets a future g++ 16+ build skip the
# work-around entirely so we discover whether upstream has fixed
# the underlying issue.  Debug / CIFast use `-O0` where
# `-ftree-dse` is a no-op anyway, so they remain unaffected.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
   AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 15
   AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
  target_compile_options(
    gtopt_core
    PUBLIC
      "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:-fno-tree-dse>"
  )
endif()

target_include_directories(
  gtopt_core PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
                         $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/generated>
)

# Install the dialect dictionaries alongside the library as a
# human-readable reference and as a starting point for a custom
# dictionary.  The runtime never probes the install dir: the binary uses
# its compiled-in copy unless `$GTOPT_NAMING_DIALECTS_FILE` /
# `$GTOPT_UNIT_DIALECTS_FILE` point at an override file.
install(FILES "${GTOPT_NAMING_DIALECTS_SOURCE_PATH}"
              "${GTOPT_UNIT_DIALECTS_SOURCE_PATH}"
              "${GTOPT_UNITS_CATALOG_SOURCE_PATH}"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/gtopt")

# The defaults file is read by the binary (fixed install-relative path,
# hash checked): read-only for everyone but the owner.
install(FILES "${GTOPT_DEFAULTS_SOURCE_PATH}"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/gtopt"
        PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)

target_include_directories(
  gtopt_core SYSTEM PUBLIC ${Boost_INCLUDE_DIRS}
)
# xxHash is an implementation detail of memory_compress.cpp (header-only).
target_include_directories(
  ${PROJECT_NAME} SYSTEM PRIVATE "$<BUILD_INTERFACE:${xxhash_SOURCE_DIR}>"
)
# fast_float: the CSV layer's float parser (header-only, PUBLIC: the
# native CSV reader is a public header).
target_include_directories(
  gtopt_core SYSTEM PUBLIC "$<BUILD_INTERFACE:${fast_float_SOURCE_DIR}/include>"
)
# rapidcsv: an implementation detail of csv_reader.cpp / csv_writer.cpp.
target_include_directories(
  gtopt_core SYSTEM PRIVATE "$<BUILD_INTERFACE:${rapidcsv_SOURCE_DIR}/src>"
)

if(GTOPT_USE_ARROW)
  if(GTOPT_STATIC_BUILD)
    # Sealed build: the static Arrow / Parquet / zstd archives.
    set(_gtopt_arrow_libs Arrow::arrow_static Parquet::parquet_static)
  else()
    set(_gtopt_arrow_libs Arrow::arrow_shared Parquet::parquet_shared)
  endif()
else()
  # No Arrow/Parquet (issue #1053): table I/O is the native CSV backend.
  set(_gtopt_arrow_libs "")
endif()
if(GTOPT_STATIC_BUILD)
  set(_gtopt_zstd_lib
      $<IF:$<TARGET_EXISTS:zstd::libzstd_static>,zstd::libzstd_static,zstd::libzstd_shared>)
else()
  set(_gtopt_zstd_lib
      $<IF:$<TARGET_EXISTS:zstd::libzstd_shared>,zstd::libzstd_shared,zstd::libzstd_static>)
endif()
target_link_libraries(
  gtopt_core
  PUBLIC spdlog::spdlog
         daw::daw-json-link
         strong_type::strong_type
         ${_gtopt_arrow_libs}
         Boost::container
         ZLIB::ZLIB
         ${_gtopt_zstd_lib}
         ${CMAKE_DL_LIBS}
         m
)
# GTOPT_USE_ARROW selects the table backend in the public headers
# (arrow_types.hpp): 1 = Apache Arrow/Parquet, 0 = the native CSV table
# layer (include/gtopt/table.hpp).  PUBLIC: every consumer (standalone,
# plugins, tests) compiles against the same backend.
if(GTOPT_USE_ARROW)
  target_compile_definitions(gtopt_core PUBLIC GTOPT_USE_ARROW=1)
  message(STATUS "Table backend: Apache Arrow/Parquet (GTOPT_USE_ARROW=ON)")
else()
  target_compile_definitions(gtopt_core PUBLIC GTOPT_USE_ARROW=0)
  message(STATUS "Table backend: native CSV, no Arrow/Parquet "
                 "(GTOPT_USE_ARROW=OFF, issue #1053)")
endif()

# Imported targets are directory-scoped: without IMPORTED_GLOBAL the
# standalone / plugin directories do not see them, and
# configure_install_rpath() (cmake_local/InstallRpath.cmake) silently
# leaves their directories out of the install RPATH.  An installed gtopt
# linked against a non-system Arrow (conda, ~/opt prefix) then fails with
# "libarrow.so.<N>: cannot open shared object file".
foreach(
  _gtopt_imported
  Arrow::arrow_shared
  Parquet::parquet_shared
  PkgConfig::SODIUM
  PkgConfig::LZ4
  PkgConfig::SNAPPY
  Snappy::snappy
)
  if(TARGET ${_gtopt_imported})
    get_target_property(_gtopt_is_imported ${_gtopt_imported} IMPORTED)
    get_target_property(_gtopt_is_global ${_gtopt_imported} IMPORTED_GLOBAL)
    if(_gtopt_is_imported AND NOT _gtopt_is_global)
      set_property(TARGET ${_gtopt_imported} PROPERTY IMPORTED_GLOBAL TRUE)
    endif()
  endif()
endforeach()

# Required: libsodium (Ed25519 verification of signed run policies)
if(TARGET PkgConfig::SODIUM)
  target_link_libraries(gtopt_core PUBLIC PkgConfig::SODIUM)
else()
  target_link_libraries(gtopt_core PUBLIC ${SODIUM_LIBRARY})
  target_include_directories(gtopt_core SYSTEM PUBLIC ${SODIUM_INCLUDE_DIR})
endif()

# Required compression codec for low_memory mode (in-memory LP snapshots)
if(TARGET PkgConfig::LZ4)
  target_link_libraries(gtopt_core PUBLIC PkgConfig::LZ4)
  target_compile_definitions(gtopt_core PUBLIC GTOPT_HAS_LZ4=1)
  message(STATUS "LZ4 found — in-memory codec lz4 enabled")
elseif(LZ4_FOUND)
  target_link_libraries(gtopt_core PUBLIC ${LZ4_LIBRARY})
  target_include_directories(gtopt_core SYSTEM PUBLIC ${LZ4_INCLUDE_DIR})
  target_compile_definitions(gtopt_core PUBLIC GTOPT_HAS_LZ4=1)
  message(STATUS "LZ4 found — in-memory codec lz4 enabled")
endif()

# ---- Test hooks (GTOPT_TEST_* environment variables) ----
# A few cold paths read GTOPT_TEST_* variables that force failure branches
# for the test suite (GTOPT_TEST_FORCE_SOS_BAIL, GTOPT_TEST_FORCE_PRICING_FAIL).
# AUTO (default) compiles them into every configuration except Release and
# MinSizeRel, so an installed solver cannot be steered by them; ON / OFF
# force it.  The tests that need a hook skip when it is compiled out
# (gtopt::test_hooks_enabled()).  See BUILDING.md.
set(GTOPT_TEST_HOOKS "AUTO" CACHE STRING
    "Compile GTOPT_TEST_* hooks: AUTO (all but Release/MinSizeRel), ON, OFF")
set_property(CACHE GTOPT_TEST_HOOKS PROPERTY STRINGS AUTO ON OFF)
string(TOUPPER "${GTOPT_TEST_HOOKS}" _gtopt_test_hooks_mode)
if(_gtopt_test_hooks_mode STREQUAL "AUTO")
  set(_gtopt_test_hooks_cond "$<NOT:$<CONFIG:Release,MinSizeRel>>")
elseif(_gtopt_test_hooks_mode)  # ON / TRUE / 1 ...
  set(_gtopt_test_hooks_cond "1")
else()
  set(_gtopt_test_hooks_cond "0")
endif()
target_compile_definitions(
  gtopt_core PUBLIC "$<${_gtopt_test_hooks_cond}:GTOPT_TEST_HOOKS=1>")
message(STATUS "gtopt: GTOPT_TEST_* hooks: ${GTOPT_TEST_HOOKS}")

# ---- Compile-time log level (SPDLOG_ACTIVE_LEVEL) ----
# The one place that sets SPDLOG_ACTIVE_LEVEL (include/gtopt/logging.hpp
# documents it).  PUBLIC on gtopt_core, so the library, the precompiled
# header, the tests, the standalone binary and the plugins all see the same
# value.  Default `trace` keeps every SPDLOG_DEBUG / SPDLOG_TRACE line
# compiled in (`--log-level debug|trace` works everywhere); `info` drops
# them at compile time, arguments included (e.g. a lean Release build).
set(GTOPT_LOG_ACTIVE_LEVEL "trace" CACHE STRING
    "Lowest log level compiled in: trace, debug, info, warn, error, critical, off")
set_property(CACHE GTOPT_LOG_ACTIVE_LEVEL
             PROPERTY STRINGS trace debug info warn error critical off)
string(TOUPPER "${GTOPT_LOG_ACTIVE_LEVEL}" _gtopt_log_level)
if(NOT _gtopt_log_level MATCHES "^(TRACE|DEBUG|INFO|WARN|ERROR|CRITICAL|OFF)$")
  message(FATAL_ERROR "GTOPT_LOG_ACTIVE_LEVEL='${GTOPT_LOG_ACTIVE_LEVEL}': "
                      "expected trace, debug, info, warn, error, critical or off")
endif()
target_compile_definitions(
  gtopt_core PUBLIC "SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_${_gtopt_log_level}")
message(STATUS "gtopt: compile-time log level: ${GTOPT_LOG_ACTIVE_LEVEL}")

# Optional compression codec for low_memory mode
if(TARGET PkgConfig::SNAPPY)
  target_link_libraries(gtopt_core PUBLIC PkgConfig::SNAPPY)
  target_compile_definitions(gtopt_core PUBLIC GTOPT_HAS_SNAPPY=1)
  message(STATUS "Snappy found — in-memory codec snappy enabled")
elseif(TARGET Snappy::snappy)
  # CMake package fallback (Homebrew: SnappyConfig.cmake, no snappy.pc).
  target_link_libraries(${PROJECT_NAME} PUBLIC Snappy::snappy)
  target_compile_definitions(${PROJECT_NAME} PUBLIC GTOPT_HAS_SNAPPY=1)
  message(STATUS "Snappy found — in-memory codec snappy enabled")
elseif(TARGET Snappy::snappy)
  # CMake package fallback (Homebrew: SnappyConfig.cmake, no snappy.pc).
  target_link_libraries(${PROJECT_NAME} PUBLIC Snappy::snappy)
  target_compile_definitions(${PROJECT_NAME} PUBLIC GTOPT_HAS_SNAPPY=1)
  message(STATUS "Snappy found — in-memory codec snappy enabled")
elseif(SNAPPY_FOUND)
  target_link_libraries(gtopt_core PUBLIC ${SNAPPY_LIBRARY})
  target_include_directories(gtopt_core SYSTEM PUBLIC ${SNAPPY_INCLUDE_DIR})
  target_compile_definitions(gtopt_core PUBLIC GTOPT_HAS_SNAPPY=1)
  message(STATUS "Snappy found — in-memory codec snappy enabled")
endif()

# ---- Mixed-compiler C++ standard library linkage ----
# When the CXX compiler is Clang and the C compiler is a different toolchain
# (e.g. CC=gcc-14 CXX=clang-21), the linker may not receive -lstdc++ on the
# command line, causing "DSO missing from command line" errors for libstdc++
# symbols referenced by the static libgtopt.a.  Explicitly link libstdc++ on
# non-Apple platforms where Clang uses libstdc++ by default.
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND NOT APPLE)
  target_link_libraries(gtopt_core PUBLIC stdc++)
endif()

# Mach-O: the library holds two weak undefined references that an ELF link
# resolves to null when nothing defines them: gtopt_sealed_marker
# (sealed_mode.cpp; defined only by the Linux sealed link) and mallctl
# (gtopt_main.cpp; jemalloc, off on macOS).  ld64 rejects an undefined
# symbol, weak or not, unless told to leave it for dyld (-U); dyld then
# binds the weak import to null, as on Linux.
if(APPLE)
  target_link_options(${PROJECT_NAME} PUBLIC "LINKER:-U,_gtopt_sealed_marker"
                      "LINKER:-U,_mallctl")
endif()

# MinGW-w64 libstdc++ keeps std::print's Windows console helpers
# (std::__open_terminal, std::__write_to_terminal) in libstdc++exp, which
# g++ does not link by default (the clang cross toolchain file adds it
# through CMAKE_CXX_STANDARD_LIBRARIES; a duplicate is harmless).
if(MINGW)
  target_link_libraries(${PROJECT_NAME} PUBLIC stdc++exp)
endif()

# Mach-O: the library holds two weak undefined references that an ELF link
# resolves to null when nothing defines them: gtopt_sealed_marker
# (sealed_mode.cpp; defined only by the Linux sealed link) and mallctl
# (gtopt_main.cpp; jemalloc, off on macOS).  ld64 rejects an undefined
# symbol, weak or not, unless told to leave it for dyld (-U); dyld then
# binds the weak import to null, as on Linux.
if(APPLE)
  target_link_options(${PROJECT_NAME} PUBLIC "LINKER:-U,_gtopt_sealed_marker"
                      "LINKER:-U,_mallctl")
endif()

# MinGW-w64 libstdc++ keeps std::print's Windows console helpers
# (std::__open_terminal, std::__write_to_terminal) in libstdc++exp, which
# g++ does not link by default (the clang cross toolchain file adds it
# through CMAKE_CXX_STANDARD_LIBRARIES; a duplicate is harmless).
if(MINGW)
  target_link_libraries(${PROJECT_NAME} PUBLIC stdc++exp)
endif()

# ---- Unity build ----
# Exclude gtopt_main.cpp from unity batching — it pulls in the full JSON
# and LP machinery (json_planning.hpp, planning_lp.hpp, etc.) and takes
# ~209s to compile vs ~30-50s for other files.  Compiling it standalone
# lets it run in parallel with unity batches instead of blocking one.
set_source_files_properties(
  "${CMAKE_CURRENT_SOURCE_DIR}/source/gtopt_main.cpp"
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON
)
# sha256.cpp hashes whole solver libraries at plugin load under
# GTOPT_SOLVER_LIB_FULL_HASH (tens of MB): keep it optimised even in -O0
# build types (CIFast / Debug), where it is ~10x slower.
if(NOT MSVC)
  set_source_files_properties(
    "${CMAKE_CURRENT_SOURCE_DIR}/source/sha256.cpp"
    PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON SKIP_PRECOMPILE_HEADERS ON
               COMPILE_OPTIONS "-O2"
  )
endif()
# SHA-NI backend of sha256.cpp (x86 SHA extensions, picked at run time
# when the CPU has them; ~10x the portable code).  OFF = portable only.
# GTOPT_SHA256_BACKEND=portable forces the portable one at run time.
option(GTOPT_SHA256_SHANI "SHA-256 with the x86 SHA extensions when the CPU has them" ON)
if(GTOPT_SHA256_SHANI)
  set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/source/sha256.cpp"
               APPEND PROPERTY COMPILE_DEFINITIONS GTOPT_SHA256_SHANI=1)
endif()
# xxHash dispatch TU: standalone (its XXH_INLINE_ALL copy of xxhash.h
# must not share a unity batch with memory_compress.cpp), no PCH; empty
# unless GTOPT_XXHASH_DISPATCH_ACTIVE.
set_source_files_properties(
  "${CMAKE_CURRENT_SOURCE_DIR}/source/xxhash_x86dispatch.cpp"
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON SKIP_PRECOMPILE_HEADERS ON
)
if(GTOPT_XXHASH_DISPATCH_ACTIVE)
  target_compile_definitions(${PROJECT_NAME} PRIVATE GTOPT_XXHASH_DISPATCH=1)
endif()

include(UnityBuild)
target_enable_unity_build(gtopt_core)
target_enable_unity_build(${PROJECT_NAME})

# ---- Precompiled headers ----
include(PrecompiledHeaders)
target_gtopt_pch(gtopt_core)
target_gtopt_pch(${PROJECT_NAME})

# enable compiler warnings
include(cmake_local/CompilerWarnings.cmake)
target_set_warnings(gtopt_core)
target_set_warnings(${PROJECT_NAME})


# ---- Solver plugins (dlopen-loaded at runtime) ----
add_subdirectory(plugins)

# ---- Create an installable target ----
# this allows users to install and find the library via `find_package()`. When
# included as a subproject (e.g. from standalone), only the namespaced alias and
# version header are created; install rules are skipped.

# ---- What an installed gtopt::gtopt_core needs (gtoptConfig.cmake.in) ----
# libgtopt_core.a is static: the consumer links every library it uses.
# The pkg-config ones (libsodium, lz4, snappy) are recorded as the plain
# library paths found here; the definitions that change public headers
# (GTOPT_TEST_HOOKS: process_util.hpp) as this build had them.
set(GTOPT_CONFIG_EXTRA_LIBS)
foreach(_gtopt_pc IN ITEMS SODIUM LZ4 SNAPPY)
  if(TARGET PkgConfig::${_gtopt_pc})
    get_target_property(_gtopt_pc_libs PkgConfig::${_gtopt_pc}
                        INTERFACE_LINK_LIBRARIES)
    if(_gtopt_pc_libs)
      list(APPEND GTOPT_CONFIG_EXTRA_LIBS ${_gtopt_pc_libs})
    endif()
  elseif(${_gtopt_pc}_LIBRARY)
    list(APPEND GTOPT_CONFIG_EXTRA_LIBS ${${_gtopt_pc}_LIBRARY})
  endif()
endforeach()
unset(_gtopt_pc)
unset(_gtopt_pc_libs)
set(GTOPT_CONFIG_DEFINITIONS)
if(TARGET PkgConfig::LZ4 OR LZ4_FOUND)
  list(APPEND GTOPT_CONFIG_DEFINITIONS GTOPT_HAS_LZ4=1)
endif()
if(TARGET PkgConfig::SNAPPY OR SNAPPY_FOUND)
  list(APPEND GTOPT_CONFIG_DEFINITIONS GTOPT_HAS_SNAPPY=1)
endif()
string(TOUPPER "${CMAKE_BUILD_TYPE}" _gtopt_bt)
if(_gtopt_test_hooks_cond STREQUAL "1"
   OR (_gtopt_test_hooks_mode STREQUAL "AUTO"
       AND NOT _gtopt_bt MATCHES "^(RELEASE|MINSIZEREL)$"))
  list(APPEND GTOPT_CONFIG_DEFINITIONS GTOPT_TEST_HOOKS=1)
endif()
unset(_gtopt_bt)
if(NOT GTOPT_JSON_VALUE_PRECISE)
  list(APPEND GTOPT_CONFIG_DEFINITIONS GTOPT_JSON_VALUE_PRECISE=0)
endif()

string(TOLOWER ${PROJECT_NAME}/version.hpp VERSION_HEADER_LOCATION)

include(cmake_local/PackageTarget.cmake)
package_target(
  NAME
  ${PROJECT_NAME}
  VERSION
  ${PROJECT_VERSION}
  VERSION_SUFFIX
  "${GTOPT_VERSION_SUFFIX}"
  NAMESPACE
  ${PROJECT_NAME}
  BINARY_DIR
  ${PROJECT_BINARY_DIR}
  INCLUDE_DIR
  ${PROJECT_SOURCE_DIR}/include
  INCLUDE_DESTINATION
  include/${PROJECT_NAME}-${PROJECT_VERSION}
  VERSION_HEADER
  "${VERSION_HEADER_LOCATION}"
  COMPATIBILITY
  SameMajorVersion
  DEPENDENCIES
  "spdlog 1.17.0"
  "strong_type 16"
  "daw 3.31.0"
)

# gtopt_core is installed next to libgtopt (gtoptConfig.cmake makes
# gtopt::gtopt_core and links gtopt::gtopt to it).
if(GTOPT_INSTALL_LIBRARY)
  include(GNUInstallDirs)
  install(TARGETS gtopt_core
          LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
          ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
          RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
  # gtopt-lu (libgtlu.a + <gtlu/...>): gtopt_core links it and every
  # gtopt header with an index type includes it; gtoptConfig.cmake makes
  # gtopt-lu::gtlu from it unless the consumer has its own.
  install(TARGETS gtlu
          LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
          ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
          RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
  if(GTOPT_INSTALL_HEADERS)
    # Configure-generated headers (kappa_mode_default.hpp, names_builtin,
    # ...): public headers include them.
    install(DIRECTORY "${PROJECT_BINARY_DIR}/generated/gtopt/"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/gtopt"
            FILES_MATCHING PATTERN "*.hpp")
    install(DIRECTORY "${gtopt_lu_SOURCE_DIR}/include/gtlu"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
    # The header-only dependencies gtopt was compiled with, at their
    # pinned versions: daw_json_link 3.31.0 WITH gtopt's patch (the
    # public gtopt/json/ headers instantiate it, so a consumer must use
    # the same copy) + daw_header_libraries + daw_utf_range, and
    # strong_type v16.  gtoptConfig.cmake makes daw::daw-json-link and
    # strong_type::strong_type from them unless the consumer has them.
    set(_gtopt_deps_dir "${CMAKE_INSTALL_INCLUDEDIR}/gtopt-deps")
    foreach(_gtopt_dep_inc IN ITEMS "${daw_SOURCE_DIR}/include"
                                    "${daw_header_libraries_SOURCE_DIR}/include"
                                    "${daw_utf_range_SOURCE_DIR}/include")
      # A CPM *local* package leaves <pkg>_SOURCE_DIR empty: the entry
      # would read "/include" and abort the whole install.
      # The dependency's headers are then taken from the consumer's own
      # copy, exactly what the local package means.
      if(IS_DIRECTORY "${_gtopt_dep_inc}")
        install(DIRECTORY "${_gtopt_dep_inc}/"
                DESTINATION "${_gtopt_deps_dir}/daw-json-link")
      endif()
    endforeach()
    if(IS_DIRECTORY "${strong_type_SOURCE_DIR}/include")
      install(DIRECTORY "${strong_type_SOURCE_DIR}/include/"
              DESTINATION "${_gtopt_deps_dir}/strong_type")
    endif()
    unset(_gtopt_dep_inc)
    unset(_gtopt_deps_dir)
  endif()
endif()
