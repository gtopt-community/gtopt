# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# CpmCacheGuard.cmake -- set aside half-populated CPM source-cache entries.
#
# CPM serialises fetches into ${CPM_SOURCE_CACHE}/<name>/ with
# file(LOCK <name>/cmake.lock) (cross-host safe on the shared NFS home),
# but it treats a cache directory as populated as soon as it EXISTS.  A
# configure that dies (killed, Ctrl-C, ssh drop) between FetchContent's
# `git clone --no-checkout` and its `git checkout <tag>` leaves a clone
# with HEAD on the default branch and an EMPTY index; every later
# configure, on every host, then warns "Cache for <name> ... is dirty" and
# adds an empty source tree (gtopt-lu: "target gtopt-lu::gtlu not found").
#
# gtopt_cpm_cache_guard(<name>...) runs before the CPMAddPackage calls.
# For each named package it takes CPM's own lock (so it waits for a fetch
# in progress, on any host, instead of judging a half-written clone) and
# looks at every git entry of that package in the cache.  An entry that
# never got a checkout -- no HEAD commit, or an empty index -- is renamed
# to <entry>.incomplete-<timestamp> (kept, never deleted), so CPM fetches
# it again at the pinned commit.  Entries with any checked-out file are
# never touched: CPM's own "is dirty" warning stays the signal for local
# modifications.
#
# Opt out with -DGTOPT_CPM_CACHE_GUARD=OFF.

include_guard(GLOBAL)

option(GTOPT_CPM_CACHE_GUARD
       "Set aside CPM source-cache entries left without a checkout by an interrupted fetch"
       ON)

# True in <out> when the git clone <dir> never got a checkout.
function(_gtopt_cpm_entry_incomplete dir out)
  set(${out} FALSE PARENT_SCOPE)
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" -C "${dir}" rev-parse --verify --quiet
            "HEAD^{commit}"
    RESULT_VARIABLE head_rc
    OUTPUT_QUIET ERROR_QUIET)
  if(NOT head_rc EQUAL 0)
    set(${out} TRUE PARENT_SCOPE)
    return()
  endif()
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" -C "${dir}" ls-files
    RESULT_VARIABLE ls_rc
    OUTPUT_VARIABLE tracked
    ERROR_QUIET)
  if(ls_rc EQUAL 0 AND tracked STREQUAL "")
    set(${out} TRUE PARENT_SCOPE)
  endif()
endfunction()

# gtopt_cpm_cache_guard(<name> [<name>...]): <name> is the CPMAddPackage
# NAME (CPM lowercases it for the cache directory).
function(gtopt_cpm_cache_guard)
  if(NOT GTOPT_CPM_CACHE_GUARD OR NOT CPM_SOURCE_CACHE)
    return()
  endif()
  find_package(Git QUIET)
  if(NOT GIT_FOUND)
    return()
  endif()

  foreach(name IN LISTS ARGN)
    string(TOLOWER "${name}" lower)
    set(root "${CPM_SOURCE_CACHE}/${lower}")
    if(NOT IS_DIRECTORY "${root}")
      continue()
    endif()

    # CPM's lock: wait for any fetch in progress (any host) to finish.
    file(LOCK "${root}/cmake.lock" RESULT_VARIABLE lock_rc)
    if(NOT lock_rc EQUAL 0)
      message(WARNING "CPM cache guard: cannot lock ${root}/cmake.lock "
                      "(${lock_rc}); ${name} not checked")
      continue()
    endif()

    file(GLOB entries LIST_DIRECTORIES true "${root}/*")
    foreach(dir IN LISTS entries)
      if(NOT IS_DIRECTORY "${dir}" OR NOT EXISTS "${dir}/.git"
         OR dir MATCHES "\\.incomplete-[0-9]+$")
        continue()  # not a git checkout (URL archive) or already set aside
      endif()
      _gtopt_cpm_entry_incomplete("${dir}" incomplete)
      if(incomplete)
        get_filename_component(leaf "${dir}" NAME)
        string(TIMESTAMP stamp "%Y%m%d%H%M%S")
        file(RENAME "${dir}" "${dir}.incomplete-${stamp}")
        message(WARNING
          "CPM cache: ${name} entry ${leaf} was never checked out "
          "(interrupted fetch); moved aside to ${leaf}.incomplete-${stamp} "
          "so CPM fetches it again")
      endif()
    endforeach()

    file(LOCK "${root}/cmake.lock" RELEASE)
  endforeach()
endfunction()
