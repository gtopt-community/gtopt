# TEST ONLY (ctest gtopt.plugin_trust): the opt-in plugin trust controls
# (--plugin-trust strict, --plugin-allowlist; docs/security.md).
#
#   cmake -DGTOPT=<gtopt> -DPLUGIN=<libgtopt_solver_highs.so>
#         -DCASE=<case.json> -DWORK=<scratch dir> -P check_plugin_trust.cmake
#
# Layout: <WORK>/bin/gtopt (hard link) and a copy of the HiGHS plugin (plus
# its build-id manifest) in <WORK>/lib/gtopt/plugins, the directory strict
# mode pins to (<exe>/../lib/gtopt/plugins).
#
#  1. strict: $GTOPT_PLUGIN_DIR is ignored, the pinned plugin loads.
#  2. strict: a group-writable plugin directory is refused.
#  3. an allow-list without the plugin's hash refuses it (any trust mode).
#  4. an allow-list with the hash loads it; a solve records the plugin
#     hash in solver_status.json.

cmake_minimum_required(VERSION 3.25)
foreach(_v GTOPT PLUGIN CASE WORK)
  if(NOT ${_v})
    message(FATAL_ERROR "check_plugin_trust: ${_v} is required")
  endif()
endforeach()

file(REMOVE_RECURSE "${WORK}")
set(_pdir "${WORK}/lib/gtopt/plugins")
file(MAKE_DIRECTORY "${WORK}/bin" "${_pdir}")
file(CREATE_LINK "${GTOPT}" "${WORK}/bin/gtopt" COPY_ON_ERROR)
set(GTOPT "${WORK}/bin/gtopt")
get_filename_component(_plugin_name "${PLUGIN}" NAME)
file(COPY "${PLUGIN}" DESTINATION "${_pdir}"
     FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ
                      GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
if(EXISTS "${PLUGIN}.build-id")
  file(COPY "${PLUGIN}.build-id" DESTINATION "${_pdir}"
       FILE_PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
endif()
# The solver library the plugin needs, when it sits next to the plugin:
# CI ships the pinned libhighs.so.1 in build/plugins (the plugin's RUNPATH
# starts with $ORIGIN, and the test shards have no HiGHS prefix), so the
# copied plugin only loads with a copy of it beside it.
get_filename_component(_build_plugin_dir "${PLUGIN}" DIRECTORY)
file(GLOB _sibling_libs "${_build_plugin_dir}/lib*.so*")
list(FILTER _sibling_libs EXCLUDE REGEX "/libgtopt_[^/]*$")
foreach(_lib IN LISTS _sibling_libs)
  get_filename_component(_lib_name "${_lib}" NAME)
  file(COPY_FILE "${_lib}" "${_pdir}/${_lib_name}")
  file(CHMOD "${_pdir}/${_lib_name}" PERMISSIONS OWNER_READ OWNER_WRITE
             OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
endforeach()
file(SHA256 "${_pdir}/${_plugin_name}" _sha)
foreach(_d "${WORK}/lib" "${WORK}/lib/gtopt" "${_pdir}")
  file(CHMOD "${_d}" DIRECTORY_PERMISSIONS OWNER_READ OWNER_WRITE
             OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
endforeach()

function(run_gtopt _out_var _rc_var)
  execute_process(
    COMMAND ${CMAKE_COMMAND} -E env --unset=GTOPT_PLUGIN_TRUST
            --unset=GTOPT_PLUGIN_ALLOWLIST GTOPT_SECURITY_CHECKS=full ${ARGN}
    WORKING_DIRECTORY "${WORK}"
    OUTPUT_VARIABLE _o ERROR_VARIABLE _e RESULT_VARIABLE _rc)
  set(${_out_var} "${_o}${_e}" PARENT_SCOPE)
  set(${_rc_var} "${_rc}" PARENT_SCOPE)
endfunction()

function(expect _text _what)
  if(NOT _out MATCHES "${_what}")
    message(FATAL_ERROR "check_plugin_trust: ${_text}: expected '${_what}' "
                        "in the output:\n${_out}")
  endif()
endfunction()

# 1. strict pins the directory; $GTOPT_PLUGIN_DIR is ignored.
run_gtopt(_out _rc "GTOPT_PLUGIN_DIR=${_build_plugin_dir}" "${GTOPT}"
          --plugin-trust strict --solvers)
expect("strict" "ignoring \\$GTOPT_PLUGIN_DIR")
expect("strict" "pinned to")
expect("strict" "sha256     ${_sha}")
string(FIND "${_out}" "${_build_plugin_dir}/${_plugin_name}" _hit)
if(NOT _hit EQUAL -1)
  message(FATAL_ERROR "check_plugin_trust: strict loaded a plugin from "
                      "$GTOPT_PLUGIN_DIR:\n${_out}")
endif()

# 2. strict refuses a group-writable plugin directory.
file(CHMOD "${_pdir}" DIRECTORY_PERMISSIONS OWNER_READ OWNER_WRITE
           OWNER_EXECUTE GROUP_READ GROUP_WRITE GROUP_EXECUTE WORLD_READ
           WORLD_EXECUTE)
run_gtopt(_out _rc "${GTOPT}" --plugin-trust strict --solvers)
expect("strict group-writable" "writable by its group")
file(CHMOD "${_pdir}" DIRECTORY_PERMISSIONS OWNER_READ OWNER_WRITE
           OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)

# 3. an allow-list without the hash refuses the plugin.
string(REPEAT "0" 64 _zero)
file(WRITE "${WORK}/deny.sha256" "# no gtopt plugin\n${_zero}  other.so\n")
run_gtopt(_out _rc "${GTOPT}" --plugin-allowlist "${WORK}/deny.sha256"
          --solvers)
expect("allow-list without the hash" "NOT ALLOW-LISTED|not in the plugin allow-list")

# 4. with the hash: loads, and a solve records it in solver_status.json.
file(WRITE "${WORK}/allow.sha256" "${_sha}  ${_plugin_name}\n")
get_filename_component(_case_name "${CASE}" NAME)
file(COPY "${CASE}" DESTINATION "${WORK}")
run_gtopt(_out _rc "${GTOPT}" --plugin-allowlist "${WORK}/allow.sha256"
          --solver highs "${WORK}/${_case_name}" --output-directory
          "${WORK}/out")
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "check_plugin_trust: allow-listed solve failed "
                      "(rc ${_rc}):\n${_out}")
endif()
file(READ "${WORK}/out/solver_status.json" _status)
if(NOT _status MATCHES "\"sha256\": \"${_sha}\"")
  message(FATAL_ERROR "check_plugin_trust: solver_status.json does not "
                      "record the plugin hash:\n${_status}")
endif()
message(STATUS "check_plugin_trust: ok")

# 5. security_checks light (the build-tree default): the plugin is loaded
#    without its full-file hash, and the output never claims one.
execute_process(
  COMMAND ${CMAKE_COMMAND} -E env --unset=GTOPT_PLUGIN_TRUST
          --unset=GTOPT_PLUGIN_ALLOWLIST --unset=GTOPT_SECURITY_CHECKS
          "GTOPT_PLUGIN_DIR=${_build_plugin_dir}" "${GTOPT}" --solvers
          --security-checks light
  WORKING_DIRECTORY "${WORK}"
  OUTPUT_VARIABLE _o ERROR_VARIABLE _e RESULT_VARIABLE _rc)
set(_out "${_o}${_e}")
expect("light" "security checks: light")
expect("light" "not computed \\(security checks light\\)")
string(FIND "${_out}" "sha256     ${_sha}" _hit)
if(NOT _hit EQUAL -1)
  message(FATAL_ERROR "check_plugin_trust: --security-checks light still "
                      "hashed the plugin:\n${_out}")
endif()
message(STATUS "check_plugin_trust: light ok")
