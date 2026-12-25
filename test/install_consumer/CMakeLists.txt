# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
# A consumer of an INSTALLED gtopt: find_package(gtopt) only, no source
# tree.  Configured and built by run_install_consumer.cmake (ctest
# gtopt.install_consumer) against a temporary install prefix.
cmake_minimum_required(VERSION 3.25)
project(gtopt_install_consumer LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(gtopt REQUIRED)

# gtopt-lu links Threads::Threads PUBLIC (its shared thread pool): the
# imported gtopt-lu::gtlu must carry it, or a consumer on a libc that
# keeps pthread apart fails to link libgtlu.a
if(NOT TARGET gtopt-lu::gtlu)
  message(FATAL_ERROR "install consumer: gtopt-lu::gtlu not defined")
endif()
get_target_property(_gtlu_links gtopt-lu::gtlu INTERFACE_LINK_LIBRARIES)
if(NOT "Threads::Threads" IN_LIST _gtlu_links)
  message(FATAL_ERROR "install consumer: gtopt-lu::gtlu does not link "
                      "Threads::Threads (INTERFACE_LINK_LIBRARIES "
                      "'${_gtlu_links}')")
endif()
if(NOT TARGET Threads::Threads)
  message(FATAL_ERROR "install consumer: gtoptConfig.cmake did not "
                      "find_dependency(Threads)")
endif()

add_executable(core_consumer core_consumer.cpp)
target_link_libraries(core_consumer PRIVATE gtopt::gtopt_core)

add_executable(full_consumer full_consumer.cpp)
target_link_libraries(full_consumer PRIVATE gtopt::gtopt)
