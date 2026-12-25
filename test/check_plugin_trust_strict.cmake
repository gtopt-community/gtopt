# TEST ONLY (ctest gtopt.plugin_trust_strict): under --plugin-trust strict
# every failed plugin check is a HARD error -- the run stops with exit code
# 2 and the "plugin trust 'strict' refused" message, never a skipped plugin
# or a fallback to another solver (docs/security.md).  Standard trust is
# unchanged.
#
#   cmake -DGTOPT=<gtopt> -DPLUGIN=<libgtopt_solver_highs.so>
#         -DCASE=<case.json> -DWORK=<scratch dir> [-DTEST_HOOKS=ON|OFF]
#         -P check_plugin_trust_strict.cmake
#
# Layout as check_plugin_trust.cmake: <WORK>/bin/gtopt (hard link) and a
# copy of the HiGHS plugin (plus its build-id manifest) in the pinned
# directory <WORK>/lib/gtopt/plugins.  Each failure kind, under strict:
#
#  1. group-writable plugin directory          (permissions)
#  2. group-writable plugin file               (permissions / ownership)
#  3. allow-list without the plugin's hash     (hash; fallback env ignored)
#  4. unreadable allow-list                    (allow-list)
#  5. build-id != manifest, --plugin-check=warning   (identity; no override)
#  6. no build-id manifest, GTOPT_PLUGIN_CHECK=warning (identity)
#  7. failed solver probe (GTOPT_TEST_FAIL_SOLVER_PROBE, test hooks only)
#  8. --solvers / --check-solvers exit 2 as well
# and, in standard trust, 5 still loads with a warning and 3 stays exit 3.

cmake_minimum_required(VERSION 3.25)
foreach(_v GTOPT PLUGIN CASE WORK)
  if(NOT ${_v})
    message(FATAL_ERROR "check_plugin_trust_strict: ${_v} is required")
  endif()
endforeach()

file(REMOVE_RECURSE "${WORK}")
set(_pdir "${WORK}/lib/gtopt/plugins")
file(MAKE_DIRECTORY "${WORK}/bin" "${_pdir}")
file(CREATE_LINK "${GTOPT}" "${WORK}/bin/gtopt" COPY_ON_ERROR)
set(GTOPT "${WORK}/bin/gtopt")
get_filename_component(_plugin_name "${PLUGIN}" NAME)
set(_plugin "${_pdir}/${_plugin_name}")
set(_file_perms OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
                WORLD_READ WORLD_EXECUTE)
set(_dir_perms ${_file_perms})
file(COPY "${PLUGIN}" DESTINATION "${_pdir}" FILE_PERMISSIONS ${_file_perms})
if(NOT EXISTS "${PLUGIN}.build-id")
  message(FATAL_ERROR "check_plugin_trust_strict: ${PLUGIN}.build-id missing")
endif()
file(READ "${PLUGIN}.build-id" _manifest)
# The solver library the plugin needs, when it sits next to the plugin:
# CI ships the pinned libhighs.so.1 in build/plugins (the plugin's RUNPATH
# starts with $ORIGIN, and the test shards have no HiGHS prefix), so the
# copied plugin only loads with a copy of it beside it.
get_filename_component(_plugin_src_dir "${PLUGIN}" DIRECTORY)
file(GLOB _sibling_libs "${_plugin_src_dir}/lib*.so*")
list(FILTER _sibling_libs EXCLUDE REGEX "/libgtopt_[^/]*$")
foreach(_lib IN LISTS _sibling_libs)
  get_filename_component(_lib_name "${_lib}" NAME)
  file(COPY_FILE "${_lib}" "${_pdir}/${_lib_name}")
  file(CHMOD "${_pdir}/${_lib_name}" PERMISSIONS OWNER_READ OWNER_WRITE
             OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
endforeach()
file(SHA256 "${_plugin}" _sha)
foreach(_d "${WORK}/lib" "${WORK}/lib/gtopt" "${_pdir}")
  file(CHMOD "${_d}" DIRECTORY_PERMISSIONS ${_dir_perms})
endforeach()
get_filename_component(_case_name "${CASE}" NAME)
file(COPY "${CASE}" DESTINATION "${WORK}")

function(restore_manifest)
  file(WRITE "${_plugin}.build-id" "${_manifest}")
  file(CHMOD "${_plugin}.build-id" PERMISSIONS OWNER_READ OWNER_WRITE
             GROUP_READ WORLD_READ)
endfunction()
restore_manifest()

# run_gtopt(<env...> -- <args...>): gtopt with a clean trust environment.
function(run_gtopt)
  set(_env)
  set(_args)
  set(_in_args OFF)
  foreach(_a IN LISTS ARGN)
    if(_a STREQUAL "--")
      set(_in_args ON)
    elseif(_in_args)
      list(APPEND _args "${_a}")
    else()
      list(APPEND _env "${_a}")
    endif()
  endforeach()
  execute_process(
    COMMAND ${CMAKE_COMMAND} -E env --unset=GTOPT_PLUGIN_TRUST
            --unset=GTOPT_PLUGIN_ALLOWLIST --unset=GTOPT_PLUGIN_CHECK
            --unset=GTOPT_PLUGIN_DIR --unset=GTOPT_SOLVER
            --unset=GTOPT_SOLVER_FALLBACK_ON_REFUSED GTOPT_SECURITY_CHECKS=full
            ${_env} "${GTOPT}"
            ${_args}
    WORKING_DIRECTORY "${WORK}"
    OUTPUT_VARIABLE _o ERROR_VARIABLE _e RESULT_VARIABLE _rc)
  set(_out "${_o}${_e}" PARENT_SCOPE)
  set(_rc "${_rc}" PARENT_SCOPE)
endfunction()

# expect_rc(<label> <rc> <regex>...): exit code and every pattern.
function(expect_rc _label _want)
  if(NOT _rc STREQUAL "${_want}")
    message(FATAL_ERROR "check_plugin_trust_strict: ${_label}: exit code "
                        "${_rc}, expected ${_want}:\n${_out}")
  endif()
  foreach(_re IN LISTS ARGN)
    if(NOT _out MATCHES "${_re}")
      message(FATAL_ERROR "check_plugin_trust_strict: ${_label}: expected "
                          "'${_re}' in the output:\n${_out}")
    endif()
  endforeach()
endfunction()

set(_strict_re "plugin trust 'strict' refused")
set(_solve -- --plugin-trust strict --solver highs "${WORK}/${_case_name}"
    --output-directory "${WORK}/out")

# 0. a clean strict install solves.
run_gtopt(${_solve})
expect_rc("strict, clean install" 0)

# 1. group-writable plugin directory.
file(CHMOD "${_pdir}" DIRECTORY_PERMISSIONS ${_dir_perms} GROUP_WRITE)
run_gtopt(${_solve})
expect_rc("group-writable directory" 2 "${_strict_re}" "writable by its group")
file(CHMOD "${_pdir}" DIRECTORY_PERMISSIONS ${_dir_perms})

# 2. group-writable plugin file.
file(CHMOD "${_plugin}" PERMISSIONS ${_file_perms} GROUP_WRITE)
run_gtopt(${_solve})
expect_rc("group-writable file" 2 "${_strict_re}" "writable by its group")
file(CHMOD "${_plugin}" PERMISSIONS ${_file_perms})

# 3. allow-list without the hash; the fallback switch does not help.
string(REPEAT "0" 64 _zero)
file(WRITE "${WORK}/deny.sha256" "${_zero}  other.so\n")
run_gtopt("GTOPT_SOLVER_FALLBACK_ON_REFUSED=1" "GTOPT_SOLVER=highs"
          ${_solve} --plugin-allowlist "${WORK}/deny.sha256")
expect_rc("allow-list without the hash" 2 "${_strict_re}"
          "NOT ALLOW-LISTED|not in the plugin allow-list")

# 4. unreadable allow-list.
# (via the environment: --plugin-allowlist checks that the file exists)
run_gtopt("GTOPT_PLUGIN_ALLOWLIST=${WORK}/no-such-list.sha256" ${_solve})
expect_rc("unreadable allow-list" 2 "${_strict_re}"
          "cannot read the plugin allow-list")

# 5. build-id does not match the manifest; --plugin-check=warning ignored.
string(REPEAT "ab" 20 _wrong_id)
file(WRITE "${_plugin}.build-id" "${_wrong_id}\n")
run_gtopt(${_solve} --plugin-check warning)
expect_rc("build-id mismatch" 2 "${_strict_re}" "does not match its manifest"
          "forced by plugin trust 'strict'")

# 6. no manifest at all; GTOPT_PLUGIN_CHECK=warning ignored.
file(REMOVE "${_plugin}.build-id")
run_gtopt("GTOPT_PLUGIN_CHECK=warning" ${_solve})
expect_rc("no manifest" 2 "${_strict_re}" "no build-id manifest")
restore_manifest()

# 7. failed solver probe (test hook, compiled out of Release builds).
if(TEST_HOOKS)
  run_gtopt("GTOPT_TEST_FAIL_SOLVER_PROBE=highs" ${_solve})
  # The reason reaches the user: both attempts (retry once) and why.
  # TSan builds probe in-process and say so in front of each reason.
  expect_rc("failed probe" 2 "${_strict_re}" "failed subprocess validation"
            "forced by GTOPT_TEST_FAIL_SOLVER_PROBE; retry: (in-process probe: )?probe failed")
else()
  message(STATUS "check_plugin_trust_strict: test hooks compiled out, "
                 "probe failure not exercised")
endif()

# 8. the informational commands fail too.
file(CHMOD "${_pdir}" DIRECTORY_PERMISSIONS ${_dir_perms} GROUP_WRITE)
run_gtopt(-- --plugin-trust strict --solvers)
expect_rc("--solvers" 2 "${_strict_re}")
run_gtopt(-- --plugin-trust strict --check-solvers highs)
expect_rc("--check-solvers" 2 "${_strict_re}")
file(CHMOD "${_pdir}" DIRECTORY_PERMISSIONS ${_dir_perms})

# Standard trust is unchanged.  The pinned dir is <exe>/../lib/gtopt/plugins,
# which standard mode also searches.
file(WRITE "${_plugin}.build-id" "${_wrong_id}\n")
run_gtopt(-- --plugin-check warning --solver highs "${WORK}/${_case_name}"
          --output-directory "${WORK}/out-standard")
expect_rc("standard, build-id mismatch with --plugin-check=warning" 0)
# A non-TTY run logs to <output>/logs: the warning is there.
file(GLOB _logs "${WORK}/out-standard/logs/*.log")
set(_out "")
foreach(_l IN LISTS _logs)
  file(READ "${_l}" _t)
  string(APPEND _out "${_t}")
endforeach()
expect_rc("standard, build-id mismatch warning in the log" 0
          "does not match its manifest")
restore_manifest()
run_gtopt(-- --plugin-allowlist "${WORK}/deny.sha256" --solver highs
          "${WORK}/${_case_name}" --output-directory "${WORK}/out-standard")
if(_rc EQUAL 0 OR _rc EQUAL 2 OR _out MATCHES "${_strict_re}")
  message(FATAL_ERROR "check_plugin_trust_strict: standard trust changed "
                      "(rc ${_rc}):\n${_out}")
endif()

message(STATUS "check_plugin_trust_strict: ok")
