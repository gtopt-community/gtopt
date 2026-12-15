cmake_minimum_required(VERSION 3.31.6)

project(gtoptStandalone LANGUAGES CXX)

# ---- Shared cmake module path ----
list(APPEND CMAKE_MODULE_PATH
     "${CMAKE_CURRENT_LIST_DIR}/../cmake_local"
     "${CMAKE_CURRENT_LIST_DIR}/../cmake"
)

# ---- Build defaults ----
include(DefaultInstallPrefix)
include(BuildTypeDefault)
include(CxxStandard)
include(FastLinker)
include(Ccache)

# ---- Options ----
option(ENABLE_TEST_COVERAGE "Enable coverage instrumentation for the gtopt binary" OFF)

# ---- Compiler checks and tools ----
include(CompilerCheck)
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/tools.cmake")
include(Hardening)
include(SealedBuild)

# ---- Dependencies ----
option(CPM_USE_LOCAL_PACKAGES "Try find_package first" ON)
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/CPM.cmake")

if(NOT TARGET gtopt::gtopt)
  CPMAddPackage(NAME gtopt SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/..")
endif()

include(ClangFormat)

# ---- Executable ----
file(GLOB sources CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/source/[a-zA-Z]*.cpp"
)

add_executable(${PROJECT_NAME} ${sources})
set_target_properties(${PROJECT_NAME} PROPERTIES OUTPUT_NAME "gtopt")
# NOTE: the install RPATH (incl. `$ORIGIN/../lib` so bin/gtopt resolves the
# shipped libspdlog.so.1.17 in <prefix>/lib, plus the non-system Arrow/Parquet
# … directories) is set by configure_install_rpath() below — do NOT set
# INSTALL_RPATH here, it would be overwritten.

target_link_libraries(
  ${PROJECT_NAME}
  gtopt::gtopt
)

# ---- Sealed build (GTOPT_SEALED / GTOPT_STATIC_BUILD, cmake_local/SealedBuild) ----
# The built-in solver backends (whole archive: their table is installed by
# a static initialiser) and a static link.
if(GTOPT_STATIC_BUILD)
  include(GtoptPlugin)
  gtopt_require_solver_plugins(${PROJECT_NAME})
  gtopt_sealed_link_executable(${PROJECT_NAME})
elseif(GTOPT_SEALED)
  # Default sealed variant: dynamic build, verified plugins; link-time
  # marker only (cmake_local/SealedBuild.cmake).
  gtopt_sealed_mark_executable(${PROJECT_NAME})
endif()

# ---- jemalloc (optional) ----
# Replace glibc malloc with jemalloc on multi-threaded SDDP runs.  IMPORTANT:
# simply *linking* jemalloc is not enough — with its stock defaults
# (background_thread:false, dirty_decay_ms:10000) peak RSS stays at glibc-like
# levels.  The win comes from `background_thread:true`, which
# main.cpp bakes into the binary via the `malloc_conf` symbol (guarded by the
# GTOPT_HAVE_JEMALLOC define set below): a dedicated purge thread returns pages
# to the OS off the hot path, substantially lowering peak RSS on large SDDP
# runs.  Narenas/percpu/decay tuning added
# nothing.  Override at runtime with the MALLOC_CONF env var.
# Opt-in via -DGTOPT_USE_JEMALLOC=ON (default ON when jemalloc is found).
# macOS: OFF by default.  jemalloc's Mach-O build keeps the je_ prefix
# (so main.cpp's malloc_conf is never read) and takes over malloc as the
# default malloc zone, a setup gtopt has not been measured with; the
# system allocator (libmalloc) is used.  -DGTOPT_USE_JEMALLOC=ON links it.
if(APPLE)
  set(_gtopt_jemalloc_default OFF)
else()
  set(_gtopt_jemalloc_default ON)
endif()
option(GTOPT_USE_JEMALLOC "Link jemalloc as the malloc replacement"
       ${_gtopt_jemalloc_default})
if(GTOPT_USE_JEMALLOC)
  # Prefer the `-dev` package (libjemalloc.so symlink).  Fall back to the
  # runtime SONAME `libjemalloc.so.2` so that systems which only ship the
  # runtime (e.g. distroless containers, or boxes where libjemalloc-dev
  # was not installed) still get the benefit.
  if(GTOPT_STATIC_BUILD)
    # Position-independent archive (static-pie / PIE executable).
    find_library(JEMALLOC_LIB NAMES jemalloc_pic jemalloc)
  else()
    find_library(JEMALLOC_LIB NAMES jemalloc jemalloc.so.2 libjemalloc.so.2)
  endif()
  if(JEMALLOC_LIB)
    target_link_libraries(${PROJECT_NAME} ${JEMALLOC_LIB})
    # Enables the `malloc_conf = "background_thread:true"` symbol in main.cpp.
    target_compile_definitions(${PROJECT_NAME} PRIVATE GTOPT_HAVE_JEMALLOC=1)
    message(STATUS "gtopt: linking jemalloc: ${JEMALLOC_LIB} "
                   "(malloc_conf=background_thread:true)")
  else()
    message(WARNING
      "gtopt: jemalloc not found (install libjemalloc-dev); "
      "falling back to glibc malloc — expect ~2x higher peak RSS on "
      "multi-threaded SDDP runs due to per-thread arena fragmentation")
  endif()
endif()

# ---- Dynamic exports: whitelist only ----
# Nothing but these may sit in gtopt's .dynsym (ExecutableExports.cmake):
#  - malloc_conf: libjemalloc.so defines its own (empty) malloc_conf and
#    reads it through the GOT, so it sees main.cpp's
#    "background_thread:true" only while the executable exports it;
#  - gtopt_sealed_marker: the sealed link defines and exports it
#    (SealedBuild.cmake; read by sealed_mode.cpp).
include(ExecutableExports)
set(_gtopt_exe_exports "")
if(JEMALLOC_LIB)
  list(APPEND _gtopt_exe_exports malloc_conf)
endif()
if(GTOPT_SEALED OR GTOPT_STATIC_BUILD)
  list(APPEND _gtopt_exe_exports gtopt_sealed_marker)
endif()
gtopt_limit_executable_exports(${PROJECT_NAME} EXPORTS ${_gtopt_exe_exports})

# ---- --malloc-thp launcher switch (ctest; `--version` only, cheap) ----
# The switch re-executes the binary with thp:always in front of
# $MALLOC_CONF (gtopt/malloc_tuning.hpp).  `MALLOC_CONF=thp:never` makes
# the second process report what jemalloc took, which proves the exec,
# the marker (no exec loop) and that the user's own entry wins.
if(JEMALLOC_LIB AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(_thp_exe "$<TARGET_FILE:${PROJECT_NAME}>")
  set(_thp_never ${CMAKE_COMMAND} -E env MALLOC_CONF=thp:never)
  set(_thp_report "malloc-thp has no effect: jemalloc reports thp=never")
  add_test(NAME gtopt_malloc_thp_flag COMMAND ${_thp_exe} --malloc-thp
                                              --version)
  set_tests_properties(
    gtopt_malloc_thp_flag PROPERTIES FAIL_REGULAR_EXPRESSION
                                     "malloc-thp ignored|jemalloc reports")
  add_test(NAME gtopt_malloc_thp_user_conf_wins
           COMMAND ${_thp_never} ${_thp_exe} --malloc-thp --version)
  add_test(NAME gtopt_malloc_thp_env
           COMMAND ${_thp_never} GTOPT_MALLOC_THP=1 ${_thp_exe} --version)
  set_tests_properties(
    gtopt_malloc_thp_user_conf_wins gtopt_malloc_thp_env
    PROPERTIES PASS_REGULAR_EXPRESSION "${_thp_report}")
  # Off (the default, and `=off` over the env switch): no exec, no report.
  add_test(NAME gtopt_malloc_thp_default_off COMMAND ${_thp_never} ${_thp_exe}
                                                     --version)
  add_test(NAME gtopt_malloc_thp_flag_off
           COMMAND ${_thp_never} GTOPT_MALLOC_THP=1 ${_thp_exe}
                   --malloc-thp=off --version)
  set_tests_properties(
    gtopt_malloc_thp_default_off gtopt_malloc_thp_flag_off
    PROPERTIES FAIL_REGULAR_EXPRESSION "malloc-thp")
endif()

# ---- Coverage ----
include(Coverage)
if(ENABLE_TEST_COVERAGE)
  target_enable_coverage(${PROJECT_NAME})
endif()

# ---- RPATH for installed binary ----
include(InstallRpath)
configure_install_rpath(${PROJECT_NAME} gtopt)

# ---- Install ----
# Not install(TARGETS): see gtopt_install_with_rpath() in InstallRpath.cmake.
gtopt_install_with_rpath(${PROJECT_NAME} bin)

# ---- Installed RUNPATH completeness (ctest) ----
# test/check_install_runpath.cmake: copies bin/gtopt and every plugin into
# a scratch prefix with their INSTALL_RPATH (as gtopt_install_with_rpath()
# does) and requires ldd to resolve every library, to the same file as the
# build tree, with LD_LIBRARY_PATH unset.  Catches a non-system Arrow /
# Parquet missing from the installed RUNPATH ("libparquet.so.2600: cannot
# open shared object file").
if(CMAKE_READELF AND NOT APPLE AND NOT WIN32 AND NOT GTOPT_STATIC_BUILD)
  set(_rp_plugins "")
  set(_rp_rpaths "")
  foreach(_rp_t IN ITEMS gtopt_solver_osi gtopt_solver_cplex gtopt_solver_highs
                         gtopt_solver_mindopt gtopt_solver_gurobi
                         gtopt_solver_scip gtopt_solver_cuopt gtopt_nlp_ipopt
                         gtopt_sparse_lu_klu gtopt_sparse_lu_superlu)
    if(TARGET ${_rp_t})
      get_target_property(_rp_type ${_rp_t} TYPE)
      if(_rp_type STREQUAL "MODULE_LIBRARY")
        list(APPEND _rp_plugins "$<TARGET_FILE:${_rp_t}>")
        list(APPEND _rp_rpaths
             "$<JOIN:$<TARGET_PROPERTY:${_rp_t},INSTALL_RPATH>,:>")
      endif()
    endif()
  endforeach()
  list(JOIN _rp_plugins "|" _rp_plugins)
  list(JOIN _rp_rpaths "|" _rp_rpaths)
  add_test(
    NAME gtopt.install_runpath
    COMMAND
      ${CMAKE_COMMAND} "-DEXE=$<TARGET_FILE:${PROJECT_NAME}>"
      "-DEXE_RPATH=$<JOIN:$<TARGET_PROPERTY:${PROJECT_NAME},INSTALL_RPATH>,:>"
      "-DPLUGINS=${_rp_plugins}" "-DPLUGIN_RPATHS=${_rp_rpaths}"
      "-DBUILD_ROOT=${CMAKE_BINARY_DIR}"
      "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/install_runpath_run"
      -P "${CMAKE_CURRENT_LIST_DIR}/../test/check_install_runpath.cmake")
  set_tests_properties(gtopt.install_runpath PROPERTIES TIMEOUT 120)
endif()

# ---- ELF security check (ctest) ----
# Inspects the built binary and solver plugins with readelf: RUNPATH (no
# empty entry, no $ORIGIN/../.. on the executable), PIE, RELRO,
# BIND_NOW, non-executable stack, stack protector and (optimised builds)
# FORTIFY.  See cmake_local/CheckElfSecurity.cmake.
if(CMAKE_READELF AND NOT APPLE AND NOT WIN32)
  set(_elf_plugins "")
  foreach(plugin IN ITEMS osi cplex highs mindopt gurobi scip cuopt)
    if(TARGET gtopt_solver_${plugin} AND NOT GTOPT_STATIC_BUILD)
      list(APPEND _elf_plugins "$<TARGET_FILE:gtopt_solver_${plugin}>")
    endif()
  endforeach()
  list(JOIN _elf_plugins "|" _elf_plugins)
  set(_elf_optimized "$<CONFIG:Release,RelWithDebInfo,MinSizeRel>")
  if(USE_SANITIZER MATCHES "Address|Memory")
    set(_elf_optimized 0)
  endif()
  add_test(
    NAME gtopt_elf_security
    COMMAND
      ${CMAKE_COMMAND} "-DREADELF=${CMAKE_READELF}"
      "-DEXE=$<TARGET_FILE:${PROJECT_NAME}>" "-DPLUGINS=${_elf_plugins}"
      "-DHARDENING=${GTOPT_HARDENING}" "-DOPTIMIZED=${_elf_optimized}" -P
      "${CMAKE_CURRENT_LIST_DIR}/../cmake_local/CheckElfSecurity.cmake")
endif()

# ---- Sealed build licence gate (ctest; script mode, cheap) ----
# The CMake gate that refuses proprietary solver backends in a sealed
# static build (cmake_local/SealedLicenceGate.cmake): registered in every
# build, it runs nothing but `cmake -P`.
set(_gate "${CMAKE_CURRENT_LIST_DIR}/../cmake_local/SealedLicenceGate.cmake")
foreach(_case IN ITEMS
        "open|highs,osi|OFF|sealed licence gate: OK"
        "proprietary_refused|highs,cplex|OFF|proprietary"
        "proprietary_refused_gurobi|gurobi|OFF|proprietary"
        "publish_refuses_proprietary|highs,mindopt|ON|proprietary"
        "publish_refuses_scip|scip|ON|published"
        "site_may_build_scip|scip|OFF|sealed licence gate: OK"
        "unsupported_cuopt|cuopt|OFF|GPU"
        "empty||OFF|-DGTOPT_SEALED=ON")
  string(REPLACE "|" ";" _f "${_case}")
  list(GET _f 0 _name)
  list(GET _f 1 _solvers)
  list(GET _f 2 _publish)
  list(GET _f 3 _expect)
  add_test(
    NAME gtopt_sealed_licence_gate_${_name}
    COMMAND ${CMAKE_COMMAND} "-DSOLVERS=${_solvers}" "-DPUBLISH=${_publish}"
            -P "${_gate}")
  set_tests_properties(gtopt_sealed_licence_gate_${_name}
                       PROPERTIES PASS_REGULAR_EXPRESSION "${_expect}")
  if(NOT _expect MATCHES "gate: OK")
    set_tests_properties(gtopt_sealed_licence_gate_${_name}
                         PROPERTIES FAIL_REGULAR_EXPRESSION "gate: OK")
  endif()
endforeach()

# ---- Sealed binary checks (ctest, sealed builds only) ----
# No dynamic loader / no DT_NEEDED beyond glibc, no RPATH and, in a build
# marked for publication, no proprietary solver library linked in.
if(GTOPT_STATIC_BUILD AND CMAKE_READELF)
  add_test(
    NAME gtopt_sealed_binary
    COMMAND
      ${CMAKE_COMMAND} "-DEXE=$<TARGET_FILE:${PROJECT_NAME}>"
      "-DREADELF=${CMAKE_READELF}" "-DSTATIC_LIBC=${GTOPT_STATIC_LIBC}"
      "-DPUBLISH=${GTOPT_SEALED_PUBLISH}" -P
      "${CMAKE_CURRENT_LIST_DIR}/../cmake_local/CheckSealedBinary.cmake")
  # The built-in backends answer --solvers; no plugin is searched.
  add_test(NAME gtopt_sealed_solvers
           COMMAND $<TARGET_FILE:${PROJECT_NAME}> --solvers)
  list(JOIN GTOPT_SEALED_SOLVERS "|" _sealed_re)
  string(REPLACE "osi" "clp" _sealed_re "${_sealed_re}")
  set_tests_properties(gtopt_sealed_solvers PROPERTIES
                       PASS_REGULAR_EXPRESSION "(${_sealed_re})"
                       FAIL_REGULAR_EXPRESSION "libgtopt_solver_")
  # An external plugin is never looked at, whatever $GTOPT_PLUGIN_DIR
  # says (the directory holds a would-be plugin file).
  set(_sealed_plugin_dir "${CMAKE_CURRENT_BINARY_DIR}/sealed_plugin_dir")
  file(WRITE "${_sealed_plugin_dir}/libgtopt_solver_planted.so"
       "not a plugin: a sealed build must never open this file\n")
  add_test(NAME gtopt_sealed_refuses_plugin_dir
           COMMAND $<TARGET_FILE:${PROJECT_NAME}> --solvers)
  set_tests_properties(gtopt_sealed_refuses_plugin_dir PROPERTIES
                       ENVIRONMENT "GTOPT_PLUGIN_DIR=${_sealed_plugin_dir}"
                       PASS_REGULAR_EXPRESSION "(${_sealed_re})"
                       FAIL_REGULAR_EXPRESSION "planted|Loaded solver plugin")
endif()

# Every sealed build (GTOPT_SEALED or static): the binary reports sealed
# mode, and a plugin planted through $GTOPT_PLUGIN_DIR outside the
# install is never opened (from the build tree there is no install
# manifest, so no plugin loads at all; tools/check_sealed_build.sh tests
# an installed sealed gtopt).
if(GTOPT_SEALED OR GTOPT_STATIC_BUILD)
  set(_sealed_mode_dir "${CMAKE_CURRENT_BINARY_DIR}/sealed_mode_plugin_dir")
  file(WRITE "${_sealed_mode_dir}/libgtopt_solver_planted.so"
       "not a plugin: a sealed build must never open this file\n")
  add_test(NAME gtopt_sealed_mode_reported
           COMMAND $<TARGET_FILE:${PROJECT_NAME}> --solvers)
  set_tests_properties(gtopt_sealed_mode_reported PROPERTIES
                       ENVIRONMENT "GTOPT_PLUGIN_DIR=${_sealed_mode_dir}"
                       PASS_REGULAR_EXPRESSION "Sealed gtopt: plugins load only"
                       FAIL_REGULAR_EXPRESSION "planted|Loaded solver plugin")
endif()

# ---- Defaults-file install layout (ctest) ----
# The binary must read its built-in option defaults only from
# <prefix>/share/gtopt/gtopt-defaults.conf (never the cwd), verify the
# hash and refuse an edited or world-writable copy.
if(DEFINED GTOPT_DEFAULTS_BUILD_FILE AND NOT WIN32)
  add_test(
    NAME gtopt_defaults_install_layout
    COMMAND
      ${CMAKE_COMMAND} "-DEXE=$<TARGET_FILE:${PROJECT_NAME}>"
      "-DDEFAULTS=${GTOPT_DEFAULTS_BUILD_FILE}"
      "-DBUILD_ROOT=${GTOPT_DEFAULTS_BUILD_ROOT}" -P
      "${CMAKE_CURRENT_LIST_DIR}/../cmake_local/CheckDefaultsInstall.cmake")
endif()

# ---- Plugin build dependency ----
# Ensure solver plugins are built alongside the standalone binary so that
# the binary can discover them at runtime (in the build tree or after install).
# (A sealed build has no plugins: its backends are linked in.)
if(NOT GTOPT_STATIC_BUILD)
  foreach(plugin IN ITEMS osi cplex highs)
    if(TARGET gtopt_solver_${plugin})
      add_dependencies(${PROJECT_NAME} gtopt_solver_${plugin})
    endif()
  endforeach()
endif()

# ---- Install manifest ----
# Runs after the binary and the solver plugins are installed (install
# rules run in add_subdirectory order, CMP0082): writes
# <datadir>/gtopt/install-manifest.json + install-SHA256SUMS, signed with
# minisign when GTOPT_INSTALL_SIGN_KEY is set.
include(GNUInstallDirs)
# Build provenance: source tree, compiler, flags, dependencies.
get_filename_component(_gtopt_im_src "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
string(TOUPPER "${CMAKE_BUILD_TYPE}" _gtopt_im_bt)
string(STRIP "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${_gtopt_im_bt}}"
       _gtopt_im_flags)
install(CODE "
  set(GTOPT_IM_SOURCE_DIR [==[${_gtopt_im_src}]==])
  set(GTOPT_IM_PROVENANCE_FILE [==[${GTOPT_PROVENANCE_FILE}]==])
  set(GTOPT_IM_COMPILER [==[${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}]==])
  set(GTOPT_IM_BUILD_TYPE [==[${CMAKE_BUILD_TYPE}]==])
  set(GTOPT_IM_CXX_FLAGS [==[${_gtopt_im_flags}]==])
  set(GTOPT_IM_SYSTEM [==[${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}]==])
")
install(CODE "
  set(GTOPT_IM_BINDIR \"bin\")
  set(GTOPT_IM_DATADIR \"${CMAKE_INSTALL_DATADIR}\")
  set(GTOPT_IM_PLUGINDIR \"lib/gtopt/plugins\")
  set(GTOPT_IM_VERSION \"${GTOPT_INSTALL_MANIFEST_VERSION}\")
  set(GTOPT_IM_READELF \"${CMAKE_READELF}\")
  set(GTOPT_INSTALL_SIGN_KEY \"${GTOPT_INSTALL_SIGN_KEY}\")
")
# Sealed build: shared libraries a plugin needs that the install must
# carry and hash (a bundled solver library such as libhighs.so.1; at a
# site, the licensed vendor library).  Installed next to the plugins and
# listed in the install manifest, so a sealed gtopt verifies them and
# loads them before the plugin (include/gtopt/sealed_loader.hpp).
set(GTOPT_SEALED_EXTRA_LIBS "" CACHE STRING
    "Sealed install: shared libraries installed to lib/gtopt/plugins and hashed into the install manifest")
# install(CODE) / install(SCRIPT) run in cmake_install.cmake WITHOUT the
# project's policies (no cmake_minimum_required there): no IN_LIST
# (CMP0057), if(TEST), PATH_EQUAL, ... in them -- list(FIND) instead.
# tools/check_install_code_policies.py enforces it.
install(CODE "set(GTOPT_IM_EXTRA_FILES \"\")")
# The shared spdlog bin/gtopt and every plugin load (DT_NEEDED
# libspdlog.so.<soname>; RUNPATH $ORIGIN/../lib): only that file, under
# its soname, listed in the install manifest.  spdlog's own install rules
# are off (SPDLOG_INSTALL, top-level CMakeLists.txt) unless this is a
# development install.
if(TARGET spdlog)
  get_target_property(_spdlog_type spdlog TYPE)
  if(_spdlog_type STREQUAL "SHARED_LIBRARY")
    install(FILES "$<TARGET_FILE:spdlog>" DESTINATION lib
            RENAME "$<TARGET_SONAME_FILE_NAME:spdlog>"
            PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
    install(CODE "list(FIND GTOPT_IM_EXTRA_FILES \"lib/$<TARGET_SONAME_FILE_NAME:spdlog>\" _gtopt_im_i)
if(_gtopt_im_i EQUAL -1)
  list(APPEND GTOPT_IM_EXTRA_FILES \"lib/$<TARGET_SONAME_FILE_NAME:spdlog>\")
endif()")
  endif()
  unset(_spdlog_type)
endif()
# Name each library by its soname (the DT_NEEDED a plugin asks for, e.g.
# /opt/highs/lib/libhighs.so.1): the resolved file is installed under it.
foreach(_lib IN LISTS GTOPT_SEALED_EXTRA_LIBS)
  get_filename_component(_name "${_lib}" NAME)
  file(REAL_PATH "${_lib}" _real)
  install(FILES "${_real}" DESTINATION lib/gtopt/plugins RENAME "${_name}"
          PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
  install(CODE "list(APPEND GTOPT_IM_EXTRA_FILES \"lib/gtopt/plugins/${_name}\")")
endforeach()
# Sealed build: further files already placed in the install prefix (e.g.
# a lib/libspdlog.so.1.15 the executable finds through $ORIGIN/../lib),
# prefix-relative, hashed into the install manifest
# (tools/package_sealed_release.sh).
set(GTOPT_SEALED_MANIFEST_FILES "" CACHE STRING
    "Sealed install: prefix-relative files placed in the prefix beforehand and hashed into the install manifest")
foreach(_rel IN LISTS GTOPT_SEALED_MANIFEST_FILES)
  install(CODE "list(FIND GTOPT_IM_EXTRA_FILES \"${_rel}\" _gtopt_im_i)
if(_gtopt_im_i EQUAL -1)
  list(APPEND GTOPT_IM_EXTRA_FILES \"${_rel}\")
endif()")
endforeach()
# Sealed build: the CycloneDX SBOM of the static binary (what is linked
# in, with licences) is installed first and listed in the manifest, so the
# signed manifest covers it; `finishedOn` = SOURCE_DATE_EPOCH.  A
# dynamic sealed build (GTOPT_SEALED) installs one too.
if(GTOPT_STATIC_BUILD OR GTOPT_SEALED)
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    install(CODE "
      execute_process(
        COMMAND [==[${Python3_EXECUTABLE}]==] -I
                [==[${_gtopt_im_src}/tools/generate_sbom.py]==]
                --build-dir [==[${CMAKE_BINARY_DIR}]==]
                -o \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_DATADIR}/gtopt/gtopt.cdx.json\"
        RESULT_VARIABLE _sbom_rc)
      if(NOT _sbom_rc EQUAL 0)
        message(FATAL_ERROR \"tools/generate_sbom.py failed (\${_sbom_rc})\")
      endif()
      list(APPEND GTOPT_IM_EXTRA_FILES \"${CMAKE_INSTALL_DATADIR}/gtopt/gtopt.cdx.json\")
    ")
  else()
    message(WARNING "gtopt: no Python 3, the sealed install carries no SBOM")
  endif()
  if(DEFINED GTOPT_SOURCE_DATE_EPOCH)
    install(CODE "set(ENV{SOURCE_DATE_EPOCH} \"${GTOPT_SOURCE_DATE_EPOCH}\")")
  endif()
endif()
install(SCRIPT "${CMAKE_CURRENT_LIST_DIR}/../cmake_local/WriteInstallManifest.cmake")
