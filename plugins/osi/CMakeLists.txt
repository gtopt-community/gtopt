#[=======================================================================[.rst:
gtopt_solver_osi
----------------

MODULE library implementing the SolverBackend interface via COIN-OR OSI.
Provides CLP and CBC solver backends depending on available
COIN-OR packages.

#]=======================================================================]

include(GtoptPlugin)

# ---- Base plugin (Osi + CoinUtils) ----

gtopt_add_solver_plugin(
  NAME       gtopt_solver_osi
  SOURCES    osi_solver_backend.cpp osi_plugin.cpp
  INCLUDES   "${COIN_INCLUDE_DIRS}"
  LIBRARIES  "${COIN_OSI_LIBRARIES}"
)

# ---- ABI reference directory (real path, follows symlinks) ----

if(COIN_LIBRARY_DIR)
  get_filename_component(_coin_real_lib_dir "${COIN_LIBRARY_DIR}" REALPATH)
else()
  set(_coin_real_lib_dir "")
endif()

# ---- CLP support ----

find_package(OsiClp QUIET)
if(OSICLP_FOUND)
  find_package(Clp QUIET)

  gtopt_check_coin_abi(
    REFERENCE_DIR "${_coin_real_lib_dir}"
    LIBRARY       "${COIN_OSICLP_LIBRARY}"
    LABEL         "OsiClp"
    RESULT        _clp_abi_ok
  )

  if(_clp_abi_ok)
    target_link_libraries(gtopt_solver_osi PRIVATE
      ${COIN_OSICLP_LIBRARY} ${COIN_CLP_LIBRARIES}
    )
    target_compile_definitions(gtopt_solver_osi PRIVATE COIN_USE_CLP)
  else()
    message(STATUS "Solver plugin: CLP disabled (ABI mismatch)")
  endif()
endif()

# ---- CBC support ----

find_package(OsiCbc QUIET)
if(OSICBC_FOUND)
  find_package(Cbc QUIET)

  # Check both OsiCbc and Cbc libraries for ABI consistency.
  gtopt_check_coin_abi(
    REFERENCE_DIR "${_coin_real_lib_dir}"
    LIBRARY       "${COIN_OSICBC_LIBRARY}"
    LABEL         "OsiCbc"
    RESULT        _cbc_abi_ok
  )
  if(_cbc_abi_ok AND COIN_CBC_LIBRARY)
    gtopt_check_coin_abi(
      REFERENCE_DIR "${_coin_real_lib_dir}"
      LIBRARY       "${COIN_CBC_LIBRARY}"
      LABEL         "Cbc"
      RESULT        _cbc_abi_ok
    )
  endif()

  if(_cbc_abi_ok)
    target_link_libraries(gtopt_solver_osi PRIVATE
      ${COIN_OSICBC_LIBRARY} ${COIN_CBC_LIBRARIES}
    )
    target_compile_definitions(gtopt_solver_osi PRIVATE GTOPT_OSI_HAS_CBC)
  else()
    message(STATUS "Solver plugin: CBC disabled (ABI mismatch)")
  endif()
endif()

# ---- Sealed static build: the transitive COIN-OR archives ----
# The shared libCbc / libClp carry their dependencies as DT_NEEDED; the
# static archives do not (pkg-config --static --libs cbc osi-cbc osi-clp).
# COIN-OR's LAPACK is Fortran: libgfortran / libquadmath of the compiler.
if(GTOPT_STATIC_BUILD)
  set(_coin_static_libs)
  foreach(_lib CbcSolver Cgl ClpSolver Osi CoinUtils lapack blas bz2 z)
    find_library(GTOPT_COIN_STATIC_${_lib} NAMES lib${_lib}.a
                 PATH_SUFFIXES lapack blas)
    if(GTOPT_COIN_STATIC_${_lib})
      list(APPEND _coin_static_libs "${GTOPT_COIN_STATIC_${_lib}}")
    endif()
  endforeach()
  foreach(_rt gfortran quadmath)
    execute_process(
      COMMAND ${CMAKE_CXX_COMPILER} -print-file-name=lib${_rt}.a
      OUTPUT_VARIABLE _rt_path OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(IS_ABSOLUTE "${_rt_path}" AND EXISTS "${_rt_path}")
      list(APPEND _coin_static_libs "${_rt_path}")
    endif()
  endforeach()
  target_link_libraries(gtopt_solver_osi PRIVATE ${_coin_static_libs})
  message(STATUS "Solver backend osi: static COIN-OR link: ${_coin_static_libs}")
endif()
