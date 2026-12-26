#[=======================================================================[.rst:
FindHiGHS
---------

Find the HiGHS LP/MIP solver.

Imported variables
^^^^^^^^^^^^^^^^^^

``HIGHS_FOUND``
  True if HiGHS was found.

``HIGHS_INCLUDE_DIRS``
  Include directories.

``HIGHS_LIBRARIES``
  Libraries to link against.

Cache variables
^^^^^^^^^^^^^^^

``HIGHS_ROOT_DIR``
  The HiGHS installation prefix, searched FIRST and alone
  (``NO_DEFAULT_PATH``, so a HiGHS in ``CMAKE_PREFIX_PATH`` never wins);
  the general search runs only when it holds no HiGHS.  Headers and
  library must come from one install (else FATAL_ERROR).  Defaults to
  ``$ENV{HIGHS_ROOT_DIR}``, else ``HiGHS_ROOT`` (variable or environment),
  else (``GTOPT_HIGHS_DSE``) the newest
  ``$HOME/opt/highs-<GTOPT_HIGHS_PIN_VERSION>-dse.<N>`` with HiPO, else
  ``$HOME/opt/highs-<GTOPT_HIGHS_PIN_VERSION>-hipo`` or
  ``$HOME/opt/highs-<GTOPT_HIGHS_PIN_VERSION>`` when it exists, else
  ``/opt/highs``.  ``plugins/CMakeLists.txt`` checks that the HiGHS found
  has HiPO (``GTOPT_HIGHS_REQUIRE_HIPO``).

``GTOPT_HIGHS_PIN_VERSION``
  The HiGHS release the goldens are generated with (CI builds exactly this
  one, ``.github/actions/install-highs``).  ``plugins/CMakeLists.txt``
  warns when another version is found: HiGHS may return another optimal
  vertex, so dual and cost goldens of degenerate cases can differ.

``GTOPT_HIGHS_DSE``
  Prefer the gtopt HiGHS DSE fork (public, MIT:
  https://github.com/gtopt-community/HiGHS-dse, branch
  ``gtopt/dse-carryover-<pin>``) over upstream HiGHS.  Tags:

  - ``gtopt-<pin>-dse.1``: carry-over of dual steepest-edge weights when
    rows are added (runtime option, default off in the library);
  - ``gtopt-<pin>-dse.2``: the same carry-over, default off, when an
    identical basis is set;
  - ``gtopt-<pin>-dse.3``: forwards the MIP user interrupt to the inner LP
    solves (a MIP stops promptly on a callback interrupt);
  - ``gtopt-<pin>-dse.4``: adaptive HiPO engine (``hipo_engine``), crossover
    from a stalled interior point, the user's scaling inside the MIP;
  - ``gtopt-<pin>-dse.5``: crossover straight from HiPO's point when it
    ends close to optimal, bounded exact dual steepest-edge weights;
  - ``gtopt-<pin>-dse.6``: primal simplex clean-up after an imprecise
    crossover;
  - ``gtopt-<pin>-dse.7``: the dual simplex no longer stalls on infeasible
    LPs with very large rays; the clean-up after postsolve does not perturb
    bounds; HiPO claims infeasibility only with a proof;
  - ``gtopt-<pin>-dse.8``: gtopt-lu 0.4.0 and the fix of a wrong MIP optimum
    with ``simplex_lu_backend = gtlu_basis``; the LU can be switched between
    solves; fixes of upstream HiGHS after 1.16.1;
  - ``gtopt-<pin>-dse.9``: no crash when a thread that ran HiGHS ends.

  Default ON.  When ON and ``HIGHS_ROOT_DIR`` is not given, the default
  prefix is the NEWEST ``$HOME/opt/highs-<GTOPT_HIGHS_PIN_VERSION>-dse.<N>``
  built with HiPO (``tools/build_highs_hipo.sh --fork pinned``, or
  ``scripts/install-highs-dse.sh``); with none installed the upstream
  ``-hipo`` / plain prefixes below are used, so hosts without the fork
  (CI) are unaffected.  ``OFF`` never picks a fork prefix.  The fork
  reports the same version as the pin, so the plugin version check passes
  unchanged.  ``GTOPT_HIGHS_IS_DSE`` (internal) is TRUE when the HiGHS
  found is the fork (its ``HighsOptions.h`` has the carry-over options).

#]=======================================================================]

include_guard(GLOBAL)

set(GTOPT_HIGHS_PIN_VERSION
    "1.16.1"
    CACHE STRING "HiGHS release the goldens are generated with"
)

option(GTOPT_HIGHS_DSE
       "Prefer the gtopt HiGHS DSE fork (gtopt-community/HiGHS-dse) when installed"
       ON
)

# Newest ~/opt/highs-<pin>-dse.<N> built with HiPO (HConfig.h
# `#define HIPO` and lib/libhighs_extras.so; empty when none):
# dse.8 wins over dse.7 over dse.6 over dse.5 (natural sort, so dse.10 > dse.9).
set(_highs_dse_default "")
if(GTOPT_HIGHS_DSE)
  file(GLOB _highs_dse_candidates LIST_DIRECTORIES true
       "$ENV{HOME}/opt/highs-${GTOPT_HIGHS_PIN_VERSION}-dse.*")
  list(SORT _highs_dse_candidates COMPARE NATURAL ORDER DESCENDING)
  foreach(_c IN LISTS _highs_dse_candidates)
    if(EXISTS "${_c}/include/highs/HConfig.h")
      file(STRINGS "${_c}/include/highs/HConfig.h" _c_hipo
           REGEX "^#define HIPO$")
      if(_c_hipo AND EXISTS "${_c}/lib/libhighs_extras.so")
        set(_highs_dse_default "${_c}")
        break()
      endif()
    endif()
  endforeach()
endif()

if(DEFINED ENV{HIGHS_ROOT_DIR})
  set(_highs_root_default "$ENV{HIGHS_ROOT_DIR}")
elseif(HiGHS_ROOT)
  set(_highs_root_default "${HiGHS_ROOT}")
elseif(DEFINED ENV{HiGHS_ROOT})
  set(_highs_root_default "$ENV{HiGHS_ROOT}")
elseif(_highs_dse_default)
  set(_highs_root_default "${_highs_dse_default}")
elseif(EXISTS "$ENV{HOME}/opt/highs-${GTOPT_HIGHS_PIN_VERSION}-hipo/include")
  # The HiPO build tools/setup_sandbox.sh makes next to an older
  # ~/opt/highs-<pin> built without HiPO (gtopt 1.4.0 requires HiPO).
  set(_highs_root_default "$ENV{HOME}/opt/highs-${GTOPT_HIGHS_PIN_VERSION}-hipo")
elseif(EXISTS "$ENV{HOME}/opt/highs-${GTOPT_HIGHS_PIN_VERSION}/include")
  set(_highs_root_default "$ENV{HOME}/opt/highs-${GTOPT_HIGHS_PIN_VERSION}")
else()
  set(_highs_root_default "/opt/highs")
endif()

set(HIGHS_ROOT_DIR
    "${_highs_root_default}"
    CACHE PATH "HiGHS installation prefix"
)

# find_path / find_library never search again once their cache entry is
# set.  Re-search when the cached hit is gone (a HiGHS prefix removed
# after an upgrade: the build then failed at link time with "libhighs.so
# ... missing" and, with no HConfig.h to read, the pin check in
# plugins/CMakeLists.txt was skipped) or when HIGHS_ROOT_DIR changed
# since the cached paths were found.  (An explicit -DHIGHS_LIBRARY /
# -DHIGHS_INCLUDE_DIR that exists is kept on the first configure.)
if(DEFINED _GTOPT_HIGHS_FOUND_ROOT
   AND NOT _GTOPT_HIGHS_FOUND_ROOT STREQUAL HIGHS_ROOT_DIR)
  unset(HIGHS_INCLUDE_DIR CACHE)
  unset(HIGHS_LIBRARY CACHE)
endif()
if(HIGHS_INCLUDE_DIR AND NOT EXISTS "${HIGHS_INCLUDE_DIR}/Highs.h")
  unset(HIGHS_INCLUDE_DIR CACHE)
endif()
if(HIGHS_LIBRARY AND NOT EXISTS "${HIGHS_LIBRARY}")
  unset(HIGHS_LIBRARY CACHE)
endif()
set(_GTOPT_HIGHS_FOUND_ROOT
    "${HIGHS_ROOT_DIR}"
    CACHE INTERNAL "HIGHS_ROOT_DIR the cached HiGHS paths were found with"
)

# Install root of a HiGHS include dir / library: <root>/include[/highs],
# <root>/lib[64][/<multiarch triplet>].
function(_gtopt_highs_root_of path kind out)
  # Resolve symlinks FIRST (a ~/.local/lib/libhighs.so -> libhighs.so.1
  # -> <prefix>/lib/libhighs.so.1 chain, a symlinked ~/opt), then strip
  # include/ or lib/: the root is the real install the file lives in.
  file(REAL_PATH "${path}" _real)
  if(kind STREQUAL "include")
    string(REGEX REPLACE "/include(/highs)?/?$" "" _r "${_real}")
  else()
    get_filename_component(_r "${_real}" DIRECTORY)
    string(REGEX REPLACE "/lib(64)?(/[a-z0-9_]+-[a-z0-9_]+-[a-z0-9_]+)?/?$" ""
                         _r "${_r}")
  endif()
  get_filename_component(_r "${_r}" REALPATH)
  set(${out} "${_r}" PARENT_SCOPE)
endfunction()

# HIGHS_ROOT_DIR first, and ONLY there (NO_DEFAULT_PATH): CMake searches
# CMAKE_PREFIX_PATH before HINTS, so a HiGHS in e.g. ~/.local could
# otherwise give the library while HIGHS_ROOT_DIR gave the headers.
if(HIGHS_ROOT_DIR AND EXISTS "${HIGHS_ROOT_DIR}")
  find_path(
    HIGHS_INCLUDE_DIR Highs.h
    PATHS ${HIGHS_ROOT_DIR}/include/highs ${HIGHS_ROOT_DIR}/include
    NO_DEFAULT_PATH
  )
  find_library(
    HIGHS_LIBRARY
    NAMES highs
    PATHS ${HIGHS_ROOT_DIR}/lib ${HIGHS_ROOT_DIR}/lib64
    NO_DEFAULT_PATH
  )
endif()

# Fallback: the general search (HIGHS_ROOT_DIR without a HiGHS, or unset).
find_path(
  HIGHS_INCLUDE_DIR Highs.h
  HINTS ${HIGHS_ROOT_DIR}/include/highs ${HIGHS_ROOT_DIR}/include
  PATH_SUFFIXES highs
  PATHS ENV C_INCLUDE_PATH ENV C_PLUS_INCLUDE_PATH ENV INCLUDE_PATH
        /usr/local/include/highs /usr/include/highs
)

find_library(
  HIGHS_LIBRARY
  NAMES highs
  HINTS ${HIGHS_ROOT_DIR}/lib ${HIGHS_ROOT_DIR}/lib64
  PATHS ENV LIBRARY_PATH ENV LD_LIBRARY_PATH
        /usr/local/lib /usr/lib
)

# Headers and library must come from ONE HiGHS install: a mix compiles
# against one HConfig.h (version, HiPO) and loads another libhighs.
if(HIGHS_INCLUDE_DIR AND HIGHS_LIBRARY)
  _gtopt_highs_root_of("${HIGHS_INCLUDE_DIR}" include _hi_root)
  _gtopt_highs_root_of("${HIGHS_LIBRARY}" lib _hl_root)
  if(NOT _hi_root STREQUAL _hl_root)
    message(FATAL_ERROR
      "HiGHS headers and library come from different installs:\n"
      "  HIGHS_INCLUDE_DIR = ${HIGHS_INCLUDE_DIR} (root ${_hi_root})\n"
      "  HIGHS_LIBRARY     = ${HIGHS_LIBRARY} (root ${_hl_root})\n"
      "Point -DHIGHS_ROOT_DIR at ONE HiGHS prefix holding both "
      "include/highs and lib/libhighs (HIGHS_ROOT_DIR=${HIGHS_ROOT_DIR}), "
      "or set HIGHS_INCLUDE_DIR and HIGHS_LIBRARY to the same install.  "
      "Cached HIGHS_* from an older configure? Re-run with "
      "-DHIGHS_ROOT_DIR=<prefix> or delete the HIGHS_* entries from "
      "CMakeCache.txt.")
  endif()
endif()

if(HIGHS_INCLUDE_DIR AND EXISTS "${HIGHS_INCLUDE_DIR}/HConfig.h")
  file(STRINGS "${HIGHS_INCLUDE_DIR}/HConfig.h" _highs_ver
       REGEX "#define HIGHS_VERSION_(MAJOR|MINOR|PATCH) ")
  foreach(_part MAJOR MINOR PATCH)
    string(REGEX REPLACE ".*HIGHS_VERSION_${_part} ([0-9]+).*" "\\1"
           _highs_${_part} "${_highs_ver}")
  endforeach()
  set(HIGHS_VERSION "${_highs_MAJOR}.${_highs_MINOR}.${_highs_PATCH}")
endif()

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(
  HiGHS
  REQUIRED_VARS HIGHS_LIBRARY HIGHS_INCLUDE_DIR
  VERSION_VAR HIGHS_VERSION
)

# The fork is recognised by its headers, not by the prefix name: its
# HighsOptions.h declares the DSE carry-over options.
set(GTOPT_HIGHS_IS_DSE FALSE)
if(HIGHS_INCLUDE_DIR
   AND EXISTS "${HIGHS_INCLUDE_DIR}/lp_data/HighsOptions.h")
  file(STRINGS "${HIGHS_INCLUDE_DIR}/lp_data/HighsOptions.h" _highs_dse_opt
       REGEX "carry_over_dse_weights_when_adding_rows")
  if(_highs_dse_opt)
    set(GTOPT_HIGHS_IS_DSE TRUE)
  endif()
endif()

if(HIGHS_FOUND)
  set(HIGHS_INCLUDE_DIRS ${HIGHS_INCLUDE_DIR})
  set(HIGHS_LIBRARIES ${HIGHS_LIBRARY})
  # A static HiGHS with HiPO linked in (tools/build_sealed_deps.sh:
  # -DHIPO=ON -DBUILD_SHARED_EXTRAS_LIB=OFF) needs its extras archive
  # (HiPO, METIS, AMD) and the OpenBLAS archive after libhighs.a.
  if(HIGHS_LIBRARY MATCHES "\\.a$" AND EXISTS "${HIGHS_INCLUDE_DIR}/HConfig.h")
    file(STRINGS "${HIGHS_INCLUDE_DIR}/HConfig.h" _highs_static_hipo
         REGEX "^#define HIPO$")
    file(STRINGS "${HIGHS_INCLUDE_DIR}/HConfig.h" _highs_static_shared_extras
         REGEX "^#define HIGHS_SHARED_EXTRAS_LIBRARY$")
    get_filename_component(_highs_static_dir "${HIGHS_LIBRARY}" DIRECTORY)
    if(_highs_static_hipo AND NOT _highs_static_shared_extras)
      foreach(_a libhighs_extras.a libopenblas.a)
        if(EXISTS "${_highs_static_dir}/${_a}")
          list(APPEND HIGHS_LIBRARIES "${_highs_static_dir}/${_a}")
        else()
          message(WARNING "static HiGHS with HiPO at ${_highs_static_dir}: "
                          "${_a} missing (link will fail)")
        endif()
      endforeach()
    endif()
  endif()
endif()

mark_as_advanced(HIGHS_INCLUDE_DIR HIGHS_LIBRARY)
