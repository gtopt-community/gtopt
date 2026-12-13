# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
# A consumer of an INSTALLED gtopt: find_package(gtopt) only, no source
# tree.  Configured and built by run_install_consumer.cmake (ctest
# gtopt.install_consumer) against a temporary install prefix.
cmake_minimum_required(VERSION 3.25)
project(gtopt_install_consumer LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(gtopt REQUIRED)

add_executable(core_consumer core_consumer.cpp)
target_link_libraries(core_consumer PRIVATE gtopt::gtopt_core)

add_executable(full_consumer full_consumer.cpp)
target_link_libraries(full_consumer PRIVATE gtopt::gtopt)
