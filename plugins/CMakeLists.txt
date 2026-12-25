#[=======================================================================[.rst:
Plugins
-------

Build solver backend plugins for gtopt.  Each plugin is a MODULE library
(dlopen-loaded at runtime) that implements the SolverBackend interface.

Plugins are discovered at runtime by SolverRegistry, which scans for
``libgtopt_solver_*.so`` files in standard paths:

  1. ``$GTOPT_PLUGIN_DIR``
  2. ``<exe>/../lib/gtopt/plugins/``
  3. ``<exe>/plugins/``
  4. ``/usr/local/lib/gtopt/plugins/``

#]=======================================================================]

# ---- OSI plugin (CLP / CBC) ----
# Always attempt to build if COIN-OR is available (it was found by the
# parent project's Solver.cmake).

if(COIN_FOUND)
  message(STATUS "Solver plugin: OSI enabled (COIN-OR at ${COIN_ROOT_DIR})")
  add_subdirectory(osi)
else()
  message(STATUS "Solver plugin: OSI skipped (COIN-OR not found)")
endif()

# ---- CPLEX plugin (direct C Callable Library, no OSI) ----

find_package(CPLEX QUIET)
if(CPLEX_FOUND)
  message(STATUS "Solver plugin: CPLEX enabled (${CPLEX_VERSION} at ${CPLEX_INCLUDE_DIR})")
  add_subdirectory(cplex)
else()
  message(STATUS "Solver plugin: CPLEX skipped (CPLEX not found; set CPLEX_ROOT_DIR)")
endif()

# ---- HiGHS plugin ----
option(GTOPT_HIGHS_ALLOW_UNPINNED
       "Build the HiGHS plugin against a HiGHS other than GTOPT_HIGHS_PIN_VERSION"
       OFF)
# HiPO (HiGHS's parallel interior point) is a dependency since gtopt 1.4.0:
# `algorithm: barrier` with HiGHS must run HiPO, not the serial IPX.  A
# HiGHS without HiPO is a configure WARNING; with GTOPT_HIGHS_REQUIRE_HIPO
# (default ON for Release builds: the release workflow and install.sh) it
# is a FATAL_ERROR.
if(CMAKE_BUILD_TYPE STREQUAL "Release")
  set(_gtopt_highs_require_hipo_default ON)
else()
  set(_gtopt_highs_require_hipo_default OFF)
endif()
option(GTOPT_HIGHS_REQUIRE_HIPO
       "Fail the configure when the HiGHS found has no HiPO (-DHIPO=ON)"
       ${_gtopt_highs_require_hipo_default})
# Look for the header and library directly first (FindHiGHS.cmake).  The
# Debian/Ubuntu libhighs-dev package ships a CMake config and a highs.pc
# with wrong paths (prefix "/", "/usr/usr/include"), and the config even
# aborts the configure when the separate `highs` binary package is
# missing, so the config and pkg-config are only fallbacks.

find_package(HiGHS MODULE QUIET)
if(NOT HIGHS_FOUND)
  find_package(highs CONFIG QUIET)
endif()
if(NOT highs_FOUND AND NOT HIGHS_FOUND)
  find_package(PkgConfig QUIET)
  if(PKG_CONFIG_FOUND)
    pkg_check_modules(HIGHS QUIET IMPORTED_TARGET "highs >= 1.5")
    if(HIGHS_FOUND AND TARGET PkgConfig::HIGHS)
      set(HIGHS_LIBRARIES PkgConfig::HIGHS)
    endif()
  endif()
endif()

# ---- MindOpt plugin (Alibaba DAMO Academy) ----

find_package(MindOpt QUIET)
if(MINDOPT_FOUND)
  message(STATUS "Solver plugin: MindOpt enabled (${MINDOPT_INCLUDE_DIR})")
  add_subdirectory(mindopt)
else()
  message(STATUS "Solver plugin: MindOpt skipped (MindOpt not found; set MINDOPT_HOME or MINDOPT_ROOT_DIR)")
endif()

# ---- Gurobi plugin ----

find_package(Gurobi QUIET)
if(GUROBI_FOUND)
  message(STATUS "Solver plugin: Gurobi enabled (${GUROBI_INCLUDE_DIR})")
  add_subdirectory(gurobi)
else()
  message(STATUS "Solver plugin: Gurobi skipped (Gurobi not found; set GUROBI_HOME or GUROBI_ROOT_DIR)")
endif()

# ---- cuOpt plugin (NVIDIA GPU solver; stable C API only) ----
# Gated like the other optional solvers.  FindCuOpt auto-detects the pip
# wheels via `python -c "import libcuopt_mathopt"` (cuOpt >= 26.10, where
# the C API and headers moved to the `libcuopt_mathopt-cu12/-cu13` wheel)
# and `import libcuopt` (<= 26.08 layout), or honours CUOPT_HOME /
# CUOPT_ROOT_DIR / -D_CUOPT_PYTHON=<venv python>.  Disable with
# -DGTOPT_DISABLE_CUOPT=ON.
#
# Minimum 26.10: 26.10 renumbered the method enum (primal_simplex = 4,
# UNSET 4 -> 5), so the plugin is built and validated against the 26.10
# C API only; it also fixes cuDSS concurrency bugs and strengthens
# fixed-charge MIP presolve:
#   pip install --user "libcuopt-cu13>=26.10"     # or libcuopt-cu12
#
# A miss is a WARNING (not a quiet STATUS) when cuOpt was asked for
# explicitly (-DGTOPT_DISABLE_CUOPT=OFF, CUOPT_HOME, CUOPT_ROOT_DIR) or an
# NVIDIA GPU is present, so a GPU box never silently builds without it.

find_package(CuOpt 26.10 QUIET)
if(CUOPT_FOUND)
  if(CUOPT_VERSION)
    message(STATUS "Solver plugin: cuOpt enabled (${CUOPT_VERSION_FULL}: ${CUOPT_LIBRARY})")
  else()
    message(STATUS "Solver plugin: cuOpt enabled (${CUOPT_LIBRARY})")
  endif()
  add_subdirectory(cuopt)
elseif(NOT GTOPT_DISABLE_CUOPT)
  set(_cuopt_wanted "")
  if(DEFINED GTOPT_DISABLE_CUOPT)
    set(_cuopt_wanted "requested with -DGTOPT_DISABLE_CUOPT=OFF")
  elseif(DEFINED ENV{CUOPT_HOME} OR CUOPT_ROOT_DIR OR DEFINED ENV{CUOPT_ROOT_DIR})
    set(_cuopt_wanted "requested via CUOPT_HOME/CUOPT_ROOT_DIR")
  elseif(EXISTS "/proc/driver/nvidia/version")
    set(_cuopt_wanted "an NVIDIA GPU is present")
  endif()
  if(CUOPT_VERSION AND CUOPT_INCLUDE_DIR AND CUOPT_LIBRARY)
    set(_cuopt_why "found ${CUOPT_VERSION_FULL}, but >= 26.10 is required; upgrade libcuopt-cu12/-cu13")
  else()
    set(_cuopt_why "cuOpt not found: ${CUOPT_DIAGNOSTIC}. pip install libcuopt-cu12 (or -cu13; >= 26.10 also pulls libcuopt_mathopt), set CUOPT_HOME, or pass -D_CUOPT_PYTHON=<python that imports it>")
  endif()
  if(_cuopt_wanted)
    message(WARNING "Solver plugin: cuOpt skipped although ${_cuopt_wanted} -- ${_cuopt_why}.  Silence with -DGTOPT_DISABLE_CUOPT=ON.")
  else()
    message(STATUS "Solver plugin: cuOpt skipped (${_cuopt_why})")
  endif()
else()
  message(STATUS "Solver plugin: cuOpt disabled (GTOPT_DISABLE_CUOPT=ON)")
endif()

# ---- SCIP plugin (open-source CIP/MIP solver; Apache-2.0 since v9) ----
# Prefer SCIP's own CMake config (the `libscip` imported target); fall back to
# the bundled FindSCIP.cmake module when the config is unavailable or fails
# (its find_dependency(GMP/MPFR) needs dev headers we don't require to link
# libscip.so).  Disable explicitly with -DGTOPT_DISABLE_SCIP=ON.

if(NOT GTOPT_DISABLE_SCIP)
  find_package(SCIP CONFIG QUIET)
  if(SCIP_FOUND AND NOT SCIP_LIBRARIES AND TARGET libscip)
    set(SCIP_LIBRARIES libscip)
  endif()
  if(NOT SCIP_FOUND)
    find_package(SCIP MODULE QUIET)
  endif()
endif()
if(SCIP_FOUND)
  if(SCIP_VERSION)
    message(STATUS "Solver plugin: SCIP enabled (${SCIP_VERSION})")
  else()
    message(STATUS "Solver plugin: SCIP enabled")
  endif()
  add_subdirectory(scip)
else()
  message(STATUS "Solver plugin: SCIP skipped (SCIP not found; set SCIP_ROOT_DIR or -DGTOPT_DISABLE_SCIP=ON to silence)")
endif()

# ---- Ipopt NLP plugin (libgtopt_nlp_ipopt.so; AC-OPF `ac_opf_solver = ipopt`) ----
# Optional.  Ipopt (EPL-2.0) is linked dynamically into the plugin only.
# Found by pkg-config `ipopt` (Ubuntu coinor-libipopt-dev, or a prefix in
# IPOPT_ROOT_DIR / PKG_CONFIG_PATH).  Disable with -DGTOPT_DISABLE_IPOPT=ON.

option(GTOPT_DISABLE_IPOPT "Do not build the Ipopt NLP plugin" OFF)
if(NOT GTOPT_DISABLE_IPOPT)
  find_package(PkgConfig QUIET)
  if(PKG_CONFIG_FOUND)
    if(IPOPT_ROOT_DIR OR DEFINED ENV{IPOPT_ROOT_DIR})
      set(_ipopt_root "${IPOPT_ROOT_DIR}")
      if(NOT _ipopt_root)
        set(_ipopt_root "$ENV{IPOPT_ROOT_DIR}")
      endif()
      set(ENV{PKG_CONFIG_PATH} "${_ipopt_root}/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
    endif()
    pkg_check_modules(IPOPT QUIET IMPORTED_TARGET "ipopt >= 3.14")
  endif()
endif()
if(GTOPT_STATIC_BUILD)
  message(STATUS "NLP plugin: Ipopt skipped (sealed build loads no module)")
elseif(IPOPT_FOUND AND TARGET PkgConfig::IPOPT)
  set(IPOPT_LINK_LIBRARIES PkgConfig::IPOPT)
  message(STATUS "NLP plugin: Ipopt enabled (${IPOPT_VERSION} at ${IPOPT_PREFIX})")
  add_subdirectory(ipopt)
else()
  message(STATUS "NLP plugin: Ipopt skipped (pkg-config ipopt >= 3.14 not found; install coinor-libipopt-dev or set IPOPT_ROOT_DIR)")
endif()

if(highs_FOUND OR HIGHS_FOUND)
  # Config-mode sets the highs::highs imported target.
  # Legacy Find-module mode sets HIGHS_INCLUDE_DIRS / HIGHS_LIBRARIES.
  if(TARGET highs::highs AND NOT HIGHS_LIBRARIES)
    get_target_property(_highs_inc highs::highs INTERFACE_INCLUDE_DIRECTORIES)
    set(HIGHS_INCLUDE_DIRS "${_highs_inc}" CACHE STRING "HiGHS include dirs")
    set(HIGHS_LIBRARIES highs::highs CACHE STRING "HiGHS libraries")
    set(HIGHS_FOUND TRUE)
  endif()
  if(NOT HIGHS_VERSION AND highs_VERSION)
    set(HIGHS_VERSION "${highs_VERSION}")
  endif()
  if(HIGHS_VERSION AND GTOPT_HIGHS_PIN_VERSION
     AND NOT HIGHS_VERSION VERSION_EQUAL GTOPT_HIGHS_PIN_VERSION)
    string(CONCAT _highs_pin_msg
        "HiGHS ${HIGHS_VERSION} found, but gtopt pins HiGHS "
        "${GTOPT_HIGHS_PIN_VERSION} (the version CI builds and the goldens "
        "are generated with: another HiGHS can end on another optimal vertex "
        "and fail dual/cost comparisons).  Point -DHIGHS_ROOT_DIR (or "
        "$HIGHS_ROOT_DIR) at a HiGHS ${GTOPT_HIGHS_PIN_VERSION} prefix, e.g. "
        "~/opt/highs-${GTOPT_HIGHS_PIN_VERSION}, or pass "
        "-DGTOPT_HIGHS_ALLOW_UNPINNED=ON to build against it anyway.")
    if(GTOPT_HIGHS_ALLOW_UNPINNED)
      message(WARNING "${_highs_pin_msg}")
    else()
      message(FATAL_ERROR "${_highs_pin_msg}")
    endif()
  endif()
  # HiPO: HConfig.h says `#define HIPO`, and a shared-extras build also
  # needs libhighs_extras.so next to libhighs (HiGHS dlopen()s it from
  # there; a HiGHS built without HiPO ships only a stub of it).
  set(GTOPT_HIGHS_HAS_HIPO OFF)
  set(_highs_hipo_why "")
  set(_highs_hconfig "")
  foreach(_d IN LISTS HIGHS_INCLUDE_DIRS)
    if(NOT _highs_hconfig)
      foreach(_c "${_d}/HConfig.h" "${_d}/highs/HConfig.h")
        if(NOT _highs_hconfig AND EXISTS "${_c}")
          set(_highs_hconfig "${_c}")
        endif()
      endforeach()
    endif()
  endforeach()
  if(NOT _highs_hconfig)
    set(_highs_hipo_why "no HConfig.h in ${HIGHS_INCLUDE_DIRS}")
  else()
    file(STRINGS "${_highs_hconfig}" _highs_hipo_def REGEX "^#define HIPO$")
    file(STRINGS "${_highs_hconfig}" _highs_shared_extras
         REGEX "^#define HIGHS_SHARED_EXTRAS_LIBRARY$")
    if(NOT _highs_hipo_def)
      set(_highs_hipo_why "${_highs_hconfig} has no '#define HIPO'")
    elseif(_highs_shared_extras AND HIGHS_LIBRARY)
      get_filename_component(_highs_libdir "${HIGHS_LIBRARY}" DIRECTORY)
      if(EXISTS "${_highs_libdir}/libhighs_extras.so"
         OR EXISTS "${_highs_libdir}/libhighs_extras.dylib"
         OR EXISTS "${_highs_libdir}/highs_extras.dll")
        set(GTOPT_HIGHS_HAS_HIPO ON)
        # A shared libopenblas.so.0 next to libhighs (a HiGHS built before
        # tools/build_highs_hipo.sh kept OpenBLAS private to
        # libhighs_extras.so) shares its soname with the distro OpenBLAS:
        # once HiPO is loaded, the CLP/CBC plugin fails (liblapack.so.3:
        # undefined symbol: sgetrs_N_parallel).
        file(GLOB _highs_shared_openblas "${_highs_libdir}/libopenblas.so*")
        if(_highs_shared_openblas)
          message(WARNING
              "HiGHS at ${_highs_libdir} ships a shared libopenblas.so "
              "(HiPO's BLAS): it clashes with the system OpenBLAS (the "
              "CLP/CBC plugin can fail to load after HiGHS).  Rebuild it "
              "with `bash tools/build_highs_hipo.sh --fork pinned --prefix "
              "<new prefix>`, which links OpenBLAS privately into "
              "libhighs_extras.so.")
        endif()
      else()
        set(_highs_hipo_why "no libhighs_extras next to ${HIGHS_LIBRARY}")
      endif()
    else()
      set(GTOPT_HIGHS_HAS_HIPO ON)
    endif()
  endif()
  if(GTOPT_HIGHS_HAS_HIPO)
    set(_highs_hipo_tag " with HiPO")
  else()
    set(_highs_hipo_tag " WITHOUT HiPO (barrier = serial IPX)")
    string(CONCAT _highs_hipo_msg
        "HiGHS at ${HIGHS_INCLUDE_DIRS} was built WITHOUT HiPO "
        "(${_highs_hipo_why}).  gtopt requires HiPO since 1.4.0: without it "
        "every `algorithm: barrier` HiGHS solve runs the serial IPX.  Build "
        "the pinned HiGHS with -DHIPO=ON -DBUILD_OPENBLAS=ON (BUILDING.md, "
        "`bash tools/setup_sandbox.sh` does it into ~/opt/highs-"
        "${GTOPT_HIGHS_PIN_VERSION}-hipo) and point -DHIGHS_ROOT_DIR at it.")
    if(GTOPT_HIGHS_REQUIRE_HIPO)
      message(FATAL_ERROR "${_highs_hipo_msg}  (GTOPT_HIGHS_REQUIRE_HIPO=ON; "
                          "-DGTOPT_HIGHS_REQUIRE_HIPO=OFF builds anyway.)")
    else()
      message(WARNING "${_highs_hipo_msg}")
    endif()
  endif()
  if(HIGHS_VERSION)
    message(STATUS "Solver plugin: HiGHS enabled (${HIGHS_VERSION})${_highs_hipo_tag}")
  else()
    message(STATUS "Solver plugin: HiGHS enabled${_highs_hipo_tag}")
  endif()
  if(GTOPT_HIGHS_IS_DSE)
    message(STATUS "Solver plugin: HiGHS DSE fork (gtopt-community/HiGHS-dse) "
                   "${HIGHS_LIBRARY}")
  endif()
  add_subdirectory(highs)
else()
  message(STATUS "Solver plugin: HiGHS skipped (HiGHS not found; set CMAKE_PREFIX_PATH)")
endif()

# ---- Sparse LU backends (libgtopt_sparse_lu_*.so, see sparse_lu.hpp) ----
# Not in a sealed build: it loads no module (builtin / Eigen LU only).
if(NOT GTOPT_STATIC_BUILD)
  add_subdirectory(sparse_lu)
endif()

# ---- Build provenance: solver libraries the plugins link ----
gtopt_provenance_dependency(highs VERSION_VARS HIGHS_VERSION highs_VERSION)
gtopt_provenance_dependency(cplex VERSION_VARS CPLEX_VERSION)
gtopt_provenance_dependency(cuopt VERSION_VARS CUOPT_VERSION_FULL CUOPT_VERSION)
gtopt_provenance_dependency(scip VERSION_VARS SCIP_VERSION)

# ---- Sealed static build: the table of built-in solver backends ----
if(GTOPT_STATIC_BUILD)
  gtopt_finalize_builtin_solvers()
endif()
