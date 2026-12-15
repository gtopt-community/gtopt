# Script mode (cmake -P): write <FILE>.build-id with the identity of the
# plugin FILE, in `sha256sum`-like "<hex>  <basename>" form: the ELF GNU
# build-id (readelf -n), or on macOS the Mach-O LC_UUID as 32 lowercase hex
# digits (otool -l).  Run POST_BUILD for every solver plugin
# (cmake_local/GtoptPlugin.cmake); read by SolverRegistry to verify the
# plugin before dlopen (read_file_build_id).
#
#   cmake -DREADELF=<readelf> -DFILE=<plugin.so> -P PluginBuildIdManifest.cmake
#   cmake -DOTOOL=<otool> -DFILE=<plugin.so> -P PluginBuildIdManifest.cmake

# Script mode (-P) starts with default (OLD) policies: set them.
cmake_minimum_required(VERSION 3.25)
if(NOT FILE OR (NOT READELF AND NOT OTOOL))
  message(FATAL_ERROR
    "PluginBuildIdManifest: FILE and READELF or OTOOL are required")
endif()
set(_out "${FILE}.build-id")
if(OTOOL)
  execute_process(
    COMMAND "${OTOOL}" -l "${FILE}"
    OUTPUT_VARIABLE _cmds
    ERROR_QUIET
    RESULT_VARIABLE _rc
  )
  set(_raw "")
  if(_cmds MATCHES "cmd LC_UUID\n[^\n]*\n[ \t]*uuid ([0-9A-Fa-f-]+)")
    string(REPLACE "-" "" _raw "${CMAKE_MATCH_1}")
  endif()
  set(_what "Mach-O LC_UUID")
else()
  execute_process(
    COMMAND "${READELF}" -n "${FILE}"
    OUTPUT_VARIABLE _notes
    ERROR_QUIET
    RESULT_VARIABLE _rc
  )
  set(_raw "")
  if(_notes MATCHES "Build ID:[ \t]*([0-9a-fA-F]+)")
    set(_raw "${CMAKE_MATCH_1}")
  endif()
  set(_what "GNU build-id")
endif()
if(NOT _rc EQUAL 0 OR _raw STREQUAL "")
  # No id (or no tool output): drop a stale manifest rather than leave
  # one that would make the registry refuse a perfectly good plugin.
  file(REMOVE "${_out}")
  message(WARNING "PluginBuildIdManifest: no ${_what} in ${FILE}")
  return()
endif()
string(TOLOWER "${_raw}" _id)
get_filename_component(_name "${FILE}" NAME)
file(WRITE "${_out}" "${_id}  ${_name}\n")
