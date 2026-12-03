# Script mode (cmake -P): install-layout test of the built-in option
# defaults file.  Copies the gtopt executable ${EXE} into a
# scratch prefix <work>/prefix/bin and checks that it reads its defaults
# ONLY from <prefix>/share/gtopt/gtopt-defaults.conf:
#   1. no installed file  -> fatal (exit 2) naming that path, even with a
#      decoy share/gtopt/gtopt-defaults.conf in the current directory;
#   2. installed 0644 copy of ${DEFAULTS} -> loaded, source "install",
#      hash verified;
#   3. installed copy edited -> refused (SHA-256 mismatch, exit 2);
#   4. installed copy world-writable -> refused (exit 2).
# Inputs: EXE, DEFAULTS, BUILD_ROOT.
foreach(var EXE DEFAULTS BUILD_ROOT)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "CheckDefaultsInstall: ${var} not set")
  endif()
endforeach()

if(DEFINED ENV{TMPDIR} AND NOT "$ENV{TMPDIR}" STREQUAL "")
  set(_base "$ENV{TMPDIR}")
else()
  set(_base "/tmp")
endif()
string(RANDOM LENGTH 8 _rand)
set(WORK "${_base}/gtopt-defaults-install-${_rand}")
file(REAL_PATH "${BUILD_ROOT}" _root)
file(REAL_PATH "${_base}" _base_real)
string(FIND "${_base_real}/" "${_root}/" _inside)
if(_inside EQUAL 0)
  # The build-tree fallback would apply inside the build dir.
  set(WORK "/tmp/gtopt-defaults-install-${_rand}")
endif()

set(PREFIX "${WORK}/prefix")
set(SHARE "${PREFIX}/share/gtopt")
set(INSTALLED "${SHARE}/gtopt-defaults.conf")
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${PREFIX}/bin" "${WORK}/cwd/share/gtopt")
file(COPY "${EXE}" DESTINATION "${PREFIX}/bin")
get_filename_component(_exe_name "${EXE}" NAME)
set(GTOPT "${PREFIX}/bin/${_exe_name}")
# Decoy in the working directory: must never be read.
file(COPY "${DEFAULTS}" DESTINATION "${WORK}/cwd/share/gtopt")
file(COPY "${DEFAULTS}" DESTINATION "${WORK}/cwd")

function(run_gtopt out_rc out_text)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env --unset=GTOPT_TEST_DEFAULTS_FILE
            --unset=GTOPT_TEST_DEFAULTS_ALLOW_MISMATCH "${GTOPT}"
            --show-defaults
    WORKING_DIRECTORY "${WORK}/cwd"
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
  set(${out_rc} "${_rc}" PARENT_SCOPE)
  set(${out_text} "${_out}${_err}" PARENT_SCOPE)
endfunction()

# expect("<if() condition>" ...): the condition is evaluated as code (a
# quoted "rc EQUAL 2" passed to if() would be a single string, never true).
function(expect cond what text)
  cmake_language(EVAL CODE "
    if(${cond})
      set(_ok TRUE)
    else()
      set(_ok FALSE)
    endif()")
  if(NOT _ok)
    message(FATAL_ERROR "CheckDefaultsInstall: ${what}\n--- output ---\n${text}")
  endif()
endfunction()

# 1. Nothing installed.
run_gtopt(rc text)
string(FIND "${text}" "${INSTALLED}" _pos)
expect("rc EQUAL 2" "missing file must exit 2 (got ${rc})" "${text}")
expect("NOT _pos EQUAL -1" "error must name ${INSTALLED}" "${text}")

# 2. Installed copy.
file(MAKE_DIRECTORY "${SHARE}")
file(COPY "${DEFAULTS}" DESTINATION "${SHARE}"
     FILE_PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
run_gtopt(rc text)
expect("rc EQUAL 0" "installed file must load (got ${rc})" "${text}")
string(FIND "${text}" "# file:           ${INSTALLED}" _pos_file)
string(FIND "${text}" "# source:         install" _pos_src)
string(FIND "${text}" "# hash verified:  yes" _pos_hash)
expect("NOT _pos_file EQUAL -1" "must report ${INSTALLED}" "${text}")
expect("NOT _pos_src EQUAL -1" "must report source install" "${text}")
expect("NOT _pos_hash EQUAL -1" "must verify the hash" "${text}")

# 3. Edited after the build.
file(APPEND "${INSTALLED}" "# edited\n")
run_gtopt(rc text)
string(FIND "${text}" "SHA-256" _pos)
expect("rc EQUAL 2" "edited file must exit 2 (got ${rc})" "${text}")
expect("NOT _pos EQUAL -1" "edited file must report the hash mismatch" "${text}")

# 4. World-writable.
file(REMOVE "${INSTALLED}")
file(COPY "${DEFAULTS}" DESTINATION "${SHARE}"
     FILE_PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ WORLD_WRITE)
run_gtopt(rc text)
string(FIND "${text}" "writable by others" _pos)
expect("rc EQUAL 2" "world-writable file must exit 2 (got ${rc})" "${text}")
expect("NOT _pos EQUAL -1" "must refuse the world-writable file" "${text}")

file(REMOVE_RECURSE "${WORK}")
message(STATUS "CheckDefaultsInstall: OK")
