# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
# TEST ONLY (ctest gtopt.install_rpath_scan): configure_install_rpath()
# (cmake_local/InstallRpath.cmake) follows the TRANSITIVE link graph down
# to the IMPORTED shared libraries, whatever the host's Arrow is.
#
#   cmake -DCMAKE_LOCAL=<cmake_local dir> -DCXX=<C++ compiler>
#         -DWORK=<scratch dir> [-DGENERATOR=<generator>]
#         [-DMAKE_PROGRAM=<path>] -P check_install_rpath_scan.cmake
#
# MAKE_PROGRAM is the build tree's CMAKE_MAKE_PROGRAM: the mini project
# must not depend on the generator's tool being on the PATH of the ctest
# run.  Without it the test failed on a host whose ninja lives in
# ~/.local/bin when ctest ran from a non-login shell ("CMake was unable
# to find a build program corresponding to Ninja"), and passed alone.
#
# Configures (never builds) a mini project in <WORK> with the gtopt link
# shape: an executable -> STATIC gtopt -> STATIC gtopt_core -> PUBLIC
# Parquet::parquet_shared (whose INTERFACE_LINK_LIBRARIES name
# Arrow::arrow_shared), a pkg-config INTERFACE target with a plain path
# (PkgConfig::SODIUM) and a PRIVATE pkg-config dependency of gtopt_core
# (seen as $<LINK_ONLY:...>).  Every library is a fake file in a
# non-system directory under <WORK>.  Checks:
#
# * the executable's INSTALL_RPATH is $ORIGIN, $ORIGIN/../lib, then the
#   four non-system directories (before the fix: only the first two, the
#   regression of the libgtopt_core split);
# * a plugin linking gtopt::gtopt + a non-system solver library + a system
#   library gets $ORIGIN, the solver directory, the system directory,
# $ORIGIN/../.. in that order, and none of the host's
#   Arrow / Parquet / libsodium directories.

cmake_minimum_required(VERSION 3.25)
foreach(_v CMAKE_LOCAL CXX WORK)
  if(NOT ${_v})
    message(FATAL_ERROR "check_install_rpath_scan: ${_v} is required")
  endif()
endforeach()

file(REMOVE_RECURSE "${WORK}")
set(_src "${WORK}/src")
set(_fake "${WORK}/fake")
foreach(_l arrow parquet sodium priv solver)
  file(MAKE_DIRECTORY "${_fake}/${_l}/lib")
  file(WRITE "${_fake}/${_l}/lib/lib${_l}.so" "")
endforeach()
file(WRITE "${_src}/a.cpp" "int main() { return 0; }\n")

# A real library in a system directory, for the plugin order check.
set(_syslib "")
foreach(_c /usr/lib/x86_64-linux-gnu/libc.so.6
           /usr/lib/aarch64-linux-gnu/libc.so.6 /usr/lib64/libc.so.6
           /usr/lib/libc.so.6)
  if(EXISTS "${_c}")
    set(_syslib "${_c}")
    break()
  endif()
endforeach()

file(WRITE "${_src}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.25)
project(install_rpath_scan CXX)
list(APPEND CMAKE_MODULE_PATH "${CMAKE_LOCAL}")
include(InstallRpath)

add_library(Arrow::arrow_shared SHARED IMPORTED)
set_target_properties(Arrow::arrow_shared PROPERTIES
  IMPORTED_LOCATION "${FAKE}/arrow/lib/libarrow.so")
add_library(Parquet::parquet_shared SHARED IMPORTED)
set_target_properties(Parquet::parquet_shared PROPERTIES
  IMPORTED_CONFIGURATIONS RELEASE
  IMPORTED_LOCATION_RELEASE "${FAKE}/parquet/lib/libparquet.so"
  INTERFACE_LINK_LIBRARIES Arrow::arrow_shared)
add_library(PkgConfig::SODIUM INTERFACE IMPORTED)
set_target_properties(PkgConfig::SODIUM PROPERTIES
  INTERFACE_LINK_LIBRARIES "${FAKE}/sodium/lib/libsodium.so")
add_library(PkgConfig::PRIV INTERFACE IMPORTED)
set_target_properties(PkgConfig::PRIV PROPERTIES
  INTERFACE_LINK_LIBRARIES "${FAKE}/priv/lib/libpriv.so")

add_library(gtopt_core STATIC a.cpp)
add_library(gtopt::gtopt_core ALIAS gtopt_core)
target_link_libraries(gtopt_core PUBLIC Parquet::parquet_shared
                      PkgConfig::SODIUM PRIVATE PkgConfig::PRIV)
add_library(gtopt STATIC a.cpp)
add_library(gtopt::gtopt ALIAS gtopt)
target_link_libraries(gtopt PUBLIC gtopt_core)

add_executable(gtoptStandalone a.cpp)
target_link_libraries(gtoptStandalone PRIVATE gtopt)
configure_install_rpath(gtoptStandalone gtopt)

add_library(Solver::solver SHARED IMPORTED)
set_target_properties(Solver::solver PROPERTIES
  IMPORTED_LOCATION "${FAKE}/solver/lib/libsolver.so")
add_library(gtopt_solver_fake MODULE a.cpp)
target_link_libraries(gtopt_solver_fake PRIVATE gtopt::gtopt Solver::solver
                      ${SYSLIB})
configure_install_rpath(gtopt_solver_fake)

get_target_property(_exe gtoptStandalone INSTALL_RPATH)
get_target_property(_plug gtopt_solver_fake INSTALL_RPATH)
file(WRITE "${CMAKE_BINARY_DIR}/rpaths.cmake"
  "set(EXE_RPATH [[${_exe}]])\nset(PLUGIN_RPATH [[${_plug}]])\n")
]=])

set(_gen "")
if(GENERATOR)
  set(_gen -G "${GENERATOR}")
  if(MAKE_PROGRAM)
    list(APPEND _gen "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
  endif()
endif()
execute_process(
  COMMAND "${CMAKE_COMMAND}" -S "${_src}" -B "${WORK}/build" ${_gen}
          "-DCMAKE_CXX_COMPILER=${CXX}" "-DCMAKE_LOCAL=${CMAKE_LOCAL}"
          "-DFAKE=${_fake}" "-DSYSLIB=${_syslib}"
  RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "configure failed (${_rc}):\n${_out}\n${_err}")
endif()
include("${WORK}/build/rpaths.cmake")
message(STATUS "executable INSTALL_RPATH: ${EXE_RPATH}")
message(STATUS "plugin INSTALL_RPATH: ${PLUGIN_RPATH}")

set(_failures "")
# Executable: $ORIGIN, $ORIGIN/../lib, then every non-system directory.
list(GET EXE_RPATH 0 _e0)
list(GET EXE_RPATH 1 _e1)
if(NOT _e0 STREQUAL "$ORIGIN" OR NOT _e1 STREQUAL "$ORIGIN/../lib")
  list(APPEND _failures "executable must start with $ORIGIN:$ORIGIN/../lib")
endif()
if("$ORIGIN/../.." IN_LIST EXE_RPATH)
  list(APPEND _failures "executable must not search $ORIGIN/../..")
endif()
foreach(_l arrow parquet sodium priv)
  if(NOT "${_fake}/${_l}/lib" IN_LIST EXE_RPATH)
    list(APPEND _failures "executable: ${_l} directory missing")
  endif()
endforeach()
if("${_fake}/solver/lib" IN_LIST EXE_RPATH)
  list(APPEND _failures "executable: has the plugin's solver directory")
endif()

# Plugin: $ORIGIN, solver, system, $ORIGIN/../.. and nothing of the host.
set(_want "$ORIGIN" "${_fake}/solver/lib")
if(_syslib)
  get_filename_component(_sysdir "${_syslib}" DIRECTORY)
  list(APPEND _want "${_sysdir}")
endif()
list(APPEND _want "$ORIGIN/../..")
if(NOT PLUGIN_RPATH STREQUAL _want)
  list(APPEND _failures "plugin: want ${_want}")
endif()

if(_failures)
  list(JOIN _failures "\n  " _msg)
  message(FATAL_ERROR "configure_install_rpath:\n  ${_msg}")
endif()
message(STATUS "configure_install_rpath: transitive scan OK")
file(REMOVE_RECURSE "${WORK}")
