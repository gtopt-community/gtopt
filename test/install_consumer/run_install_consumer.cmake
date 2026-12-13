# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
# ctest gtopt.install_consumer: install the gtopt library project of the
# build tree to a temporary prefix, then configure, build and run the
# consumer of this directory with find_package(gtopt) against it.
#
#   cmake -DGTOPT_BUILD_DIR=<gtopt project build dir>
#         -DCONSUMER_SOURCE_DIR=<this dir> -DWORK_DIR=<scratch>
#         -DCXX=<compiler> -DGENERATOR=<generator>
#         [-DMAKE_PROGRAM=<path>] [-DPREFIX_PATH=<extra CMAKE_PREFIX_PATH>]
#         -P run_install_consumer.cmake
#
# MAKE_PROGRAM: the build tree's CMAKE_MAKE_PROGRAM, so the consumer
# finds the generator's tool even when it is not on the PATH of the
# ctest run (e.g. ninja in ~/.local/bin, run from a non-login shell).
foreach(_v IN ITEMS GTOPT_BUILD_DIR CONSUMER_SOURCE_DIR WORK_DIR CXX GENERATOR)
  if(NOT DEFINED ${_v})
    message(FATAL_ERROR "run_install_consumer: ${_v} is required")
  endif()
endforeach()

file(REMOVE_RECURSE "${WORK_DIR}")
set(_prefix "${WORK_DIR}/prefix")
set(_build "${WORK_DIR}/build")

function(_step)
  execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc
                  OUTPUT_VARIABLE out ERROR_VARIABLE err)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "install consumer: '${ARGN}' failed (${rc})\n"
                        "${out}\n${err}")
  endif()
endfunction()

_step("${CMAKE_COMMAND}" --install "${GTOPT_BUILD_DIR}" --prefix "${_prefix}")
if(NOT EXISTS "${_prefix}/include/gtopt/kappa_mode_default.hpp")
  message(FATAL_ERROR "install consumer: generated headers not installed")
endif()
set(_pp "${_prefix}")
if(PREFIX_PATH)
  list(APPEND _pp ${PREFIX_PATH})
endif()
string(REPLACE ";" "\;" _pp_arg "${_pp}")
set(_make_arg)
if(MAKE_PROGRAM)
  set(_make_arg "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
endif()
_step("${CMAKE_COMMAND}" -S "${CONSUMER_SOURCE_DIR}" -B "${_build}"
      -G "${GENERATOR}" ${_make_arg} "-DCMAKE_CXX_COMPILER=${CXX}"
      "-DCMAKE_PREFIX_PATH=${_pp_arg}" -DCMAKE_BUILD_TYPE=Release
      "-DCMAKE_CXX_FLAGS=-O0"
      # offline and only the fresh prefix: no FetchContent / CPM, no
      # package registry entry pointing back at a build tree
      -DFETCHCONTENT_FULLY_DISCONNECTED=ON
      -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
      -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF)
file(STRINGS "${_build}/CMakeCache.txt" _gtopt_dir REGEX "^gtopt_DIR:")
if(NOT _gtopt_dir MATCHES "${_prefix}/")
  message(FATAL_ERROR
          "install consumer: gtopt found outside the prefix: ${_gtopt_dir}")
endif()
if(EXISTS "${_build}/_deps")
  message(FATAL_ERROR "install consumer: something was fetched (_deps/)")
endif()
_step("${CMAKE_COMMAND}" --build "${_build}")
_step("${_build}/core_consumer")
_step("${_build}/full_consumer")
message(STATUS "install consumer: OK (${_prefix})")
file(REMOVE_RECURSE "${WORK_DIR}")
