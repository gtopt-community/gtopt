# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# The Arrow/Parquet pin (cmake_local/ArrowPin.cmake) is enforced at
# configure time.  Fake Arrow/Parquet CMake packages are written under
# WORK and a minimal project that calls gtopt_find_pinned_arrow() is
# configured against them, with every system search path switched off:
#
#   other major              -> configure error naming both versions
#   other major + opt-out    -> configure passes with the loud warning
#   pinned version           -> configure passes, no warning
#   pinned major, unaudited  -> configure error from check_dep_audit.py
#   other major listed first,
#   pinned one second        -> the pinned one is picked
#   pinned version whose own
#   config refuses itself    -> configure error quoting its reason
#
# The pinned version is read from tools/dep_audit.lock (no number here).
#
# Usage: cmake -DSOURCE_DIR=<repo> -DWORK=<dir>
#              [-DGENERATOR=<gen> -DMAKE_PROGRAM=<path>] [-DPYTHON=<python3>]
#              -P check_arrow_pin.cmake
#
# The inner configures switch the system search paths off (so the host's
# real Arrow is never found), so the build tool and the Python that runs
# tools/check_dep_audit.py are passed in explicitly.

if(NOT SOURCE_DIR OR NOT WORK)
  message(FATAL_ERROR "SOURCE_DIR and WORK must be set")
endif()

include("${SOURCE_DIR}/cmake_local/ArrowPin.cmake")
gtopt_lock_version("pkg-config:arrow" _pin)
string(REGEX MATCH "^[0-9]+" _major "${_pin}")
math(EXPR _other_major "${_major} - 1")
set(_other "${_other_major}.0.1")
set(_unaudited "${_major}.0.987")

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

# fake_package(<prefix> <version>): Arrow + Parquet config packages with
# a SameMajorVersion version file, like the real ones.
function(fake_package prefix version)
  string(REGEX MATCH "^[0-9]+" _maj "${version}")
  foreach(_pkg Arrow Parquet)
    set(_dir "${prefix}/lib/cmake/${_pkg}")
    file(MAKE_DIRECTORY "${_dir}")
    string(TOLOWER "${_pkg}" _lower)
    file(WRITE "${_dir}/${_pkg}Config.cmake"
      "if(NOT TARGET ${_pkg}::${_lower}_shared)\n"
      "  add_library(${_pkg}::${_lower}_shared INTERFACE IMPORTED)\n"
      "endif()\n")
    file(WRITE "${_dir}/${_pkg}ConfigVersion.cmake"
      "set(PACKAGE_VERSION \"${version}\")\n"
      "if(NOT PACKAGE_FIND_VERSION OR PACKAGE_FIND_VERSION_MAJOR STREQUAL \"${_maj}\")\n"
      "  set(PACKAGE_VERSION_COMPATIBLE TRUE)\n"
      "else()\n"
      "  set(PACKAGE_VERSION_COMPATIBLE FALSE)\n"
      "endif()\n"
      "if(PACKAGE_FIND_VERSION STREQUAL PACKAGE_VERSION)\n"
      "  set(PACKAGE_VERSION_EXACT TRUE)\n"
      "endif()\n")
  endforeach()
endfunction()

fake_package("${WORK}/arrow_other" "${_other}")
# Pinned version whose config refuses itself (a find_dependency() of
# the real Arrow config failed, e.g. uriparser missing for Arrow 26).
fake_package("${WORK}/arrow_broken" "${_pin}")
file(WRITE "${WORK}/arrow_broken/lib/cmake/Arrow/ArrowConfig.cmake"
  "set(Arrow_FOUND FALSE)\n"
  "set(Arrow_NOT_FOUND_MESSAGE \"dependency uriparserAlt could not be found.\")\n")
fake_package("${WORK}/arrow_pin" "${_pin}")
fake_package("${WORK}/arrow_unaudited" "${_unaudited}")

set(_proj "${WORK}/project")
file(MAKE_DIRECTORY "${_proj}")
file(WRITE "${_proj}/CMakeLists.txt"
  "cmake_minimum_required(VERSION 3.31)\n"
  "project(arrow_pin_check NONE)\n"
  "include(\"${SOURCE_DIR}/cmake_local/ArrowPin.cmake\")\n"
  "gtopt_find_pinned_arrow()\n"
  "message(STATUS \"PIN_RESULT arrow=\${Arrow_VERSION} \"\n"
  "  \"parquet=\${Parquet_VERSION} required=\${GTOPT_ARROW_REQUIRED_MAJOR}\")\n")

if(NOT GENERATOR OR NOT MAKE_PROGRAM)
  find_program(MAKE_PROGRAM NAMES ninja)
  set(GENERATOR Ninja)
  if(NOT MAKE_PROGRAM)
    find_program(MAKE_PROGRAM NAMES make gmake REQUIRED)
    set(GENERATOR "Unix Makefiles")
  endif()
endif()
if(NOT PYTHON)
  find_program(PYTHON NAMES python3 python REQUIRED)
endif()
set(_gen_args -G "${GENERATOR}" "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}"
              "-DGTOPT_DEP_AUDIT_PYTHON=${PYTHON}")

# configure(<name> <prefix-path> <out-rc> <out-text> [extra -D args...])
function(configure name prefixes out_rc out_text)
  set(_bin "${WORK}/build_${name}")
  file(REMOVE_RECURSE "${_bin}")
  execute_process(
    COMMAND ${CMAKE_COMMAND} -E env --unset=CMAKE_PREFIX_PATH
            --unset=Arrow_DIR --unset=Arrow_ROOT --unset=Parquet_DIR
            --unset=Parquet_ROOT
            ${CMAKE_COMMAND} ${_gen_args} -S "${_proj}" -B "${_bin}"
            "-DCMAKE_PREFIX_PATH=${prefixes}"
            -DCMAKE_FIND_USE_CMAKE_SYSTEM_PATH=OFF
            -DCMAKE_FIND_USE_SYSTEM_ENVIRONMENT_PATH=OFF
            -DCMAKE_FIND_USE_CMAKE_ENVIRONMENT_PATH=OFF
            -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
            -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF
            -DCMAKE_FIND_USE_INSTALL_PREFIX=OFF
            ${ARGN}
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
  # CMake wraps message() paragraphs: compare on collapsed whitespace.
  string(REGEX REPLACE "[ \t\r\n]+" " " _flat "${_out} ${_err}")
  set(${out_rc} "${_rc}" PARENT_SCOPE)
  set(${out_text} "${_flat}" PARENT_SCOPE)
endfunction()

set(_failures "")
# expect(<what> <if() condition...>): record <what> when it is false.
function(expect what)
  if(NOT (${ARGN}))
    set(_failures "${_failures}\n  ${_case}: ${what}" PARENT_SCOPE)
  endif()
endfunction()

# 1. other major -> error naming the found and the pinned version.
set(_case other_major)
configure(${_case} "${WORK}/arrow_other" _rc _text)
expect("configure passed" NOT _rc EQUAL 0)
string(FIND "${_text}" "gtopt pins Arrow ${_major}.x" _i1)
string(FIND "${_text}" "Arrow ${_other} at" _i2)
string(FIND "${_text}" "GTOPT_ALLOW_UNPINNED_ARROW=ON" _i3)
expect("no 'gtopt pins Arrow ${_major}.x' in the error" _i1 GREATER -1)
expect("found version ${_other} not named" _i2 GREATER -1)
expect("opt-out not named" _i3 GREATER -1)
set(_text_other "${_text}")

# 2. other major + opt-out -> passes with the loud warning.
set(_case other_major_opt_out)
configure(${_case} "${WORK}/arrow_other" _rc _text
          -DGTOPT_ALLOW_UNPINNED_ARROW=ON)
expect("configure failed" _rc EQUAL 0)
string(FIND "${_text}" "UNAUDITED ARROW/PARQUET" _i1)
string(FIND "${_text}" "PIN_RESULT arrow=${_other} parquet=${_other} required=${_other_major}" _i2)
expect("no loud warning" _i1 GREATER -1)
expect("other version not used / config major not ${_other_major}" _i2 GREATER -1)
set(_text_opt_out "${_text}")

# 3. pinned version -> passes quietly.
set(_case pinned)
configure(${_case} "${WORK}/arrow_pin" _rc _text)
expect("configure failed" _rc EQUAL 0)
string(FIND "${_text}" "UNAUDITED" _i1)
string(FIND "${_text}" "PIN_RESULT arrow=${_pin} parquet=${_pin} required=${_major}" _i2)
expect("warning on the pinned version" _i1 EQUAL -1)
expect("pinned version not used" _i2 GREATER -1)
set(_text_pinned "${_text}")

# 4. pinned major, unaudited release -> check_dep_audit.py refuses it.
set(_case unaudited)
configure(${_case} "${WORK}/arrow_unaudited" _rc _text)
expect("configure passed" NOT _rc EQUAL 0)
string(FIND "${_text}" "arrow ${_pin} → ${_unaudited} (installed) not audited" _i1)
expect("no check_dep_audit message" _i1 GREATER -1)
set(_text_unaudited "${_text}")

# 5. other major first on the path, pinned second -> pinned is picked.
set(_case both)
configure(${_case} "${WORK}/arrow_other;${WORK}/arrow_pin" _rc _text)
expect("configure failed" _rc EQUAL 0)
string(FIND "${_text}" "PIN_RESULT arrow=${_pin}" _i1)
expect("pinned version not picked" _i1 GREATER -1)

# 6. pinned version, config refuses itself -> its reason is shown.
set(_case broken_dependency)
configure(${_case} "${WORK}/arrow_broken" _rc _text_broken)
expect("configure passed" NOT _rc EQUAL 0)
string(FIND "${_text_broken}" "Arrow's config refused itself: dependency uriparserAlt" _i1)
expect("config's own NOT_FOUND_MESSAGE not shown" _i1 GREATER -1)

if(_failures)
  message(FATAL_ERROR "Arrow pin check failed:${_failures}\n"
    "--- other_major ---\n${_text_other}\n"
    "--- other_major_opt_out ---\n${_text_opt_out}\n"
    "--- pinned ---\n${_text_pinned}\n"
    "--- unaudited ---\n${_text_unaudited}\n--- both ---\n${_text}\n"
    "--- broken_dependency ---\n${_text_broken}")
endif()
message(STATUS "Arrow pin check: all 6 cases pass (pin ${_pin})")
