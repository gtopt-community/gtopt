# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# cmake_local/GitRevision.cmake names the build revision (gtopt --version,
# the plugin build tag) after release tags only.  A scratch repository
# under WORK gets an annotated release tag and, on a later commit, an
# annotated non-release tag (like the backup/<date>/<branch> tags the
# dev checkouts carry):
#
#   v1.0.0 on commit 1, backup/... on commit 2  -> "v1.0.0-1-g<hash>"
#   no v* tag at all                            -> the bare hash
#   uncommitted change                          -> "...-dirty"
#
# Usage: cmake -DSOURCE_DIR=<repo> -DWORK=<dir> -P check_git_revision.cmake

if(NOT SOURCE_DIR OR NOT WORK)
  message(FATAL_ERROR "SOURCE_DIR and WORK must be set")
endif()

find_package(Git REQUIRED)

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}/repo")
set(_repo "${WORK}/repo")

# git(<args>...): run git in the scratch repo with a fixed identity.
function(git)
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" -c user.name=gtopt-test
            -c user.email=gtopt-test@example.invalid -c commit.gpgsign=false
            -c tag.gpgsign=false ${ARGN}
    WORKING_DIRECTORY "${_repo}"
    RESULT_VARIABLE _rc
    OUTPUT_QUIET
    ERROR_VARIABLE _err
  )
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "git ${ARGN} failed: ${_err}")
  endif()
endfunction()

# revision(<out_var>): run GitRevision.cmake and read the macro back.
function(revision out_var)
  set(_out "${WORK}/git_revision.hpp")
  file(REMOVE "${_out}")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" "-DSOURCE_DIR=${_repo}"
            "-DTEMPLATE=${SOURCE_DIR}/include/gtopt/git_revision.hpp.in"
            "-DOUTPUT=${_out}" -DBUILD_TREE_ID=test -P
            "${SOURCE_DIR}/cmake_local/GitRevision.cmake"
    RESULT_VARIABLE _rc
    ERROR_VARIABLE _err
  )
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "GitRevision.cmake failed: ${_err}")
  endif()
  file(STRINGS "${_out}" _line REGEX "#define GTOPT_GIT_REVISION \"")
  string(REGEX MATCH "\"([^\"]*)\"" _m "${_line}")
  set(${out_var} "${CMAKE_MATCH_1}" PARENT_SCOPE)
endfunction()

function(expect_match value regex what)
  if(NOT value MATCHES "${regex}")
    message(FATAL_ERROR "${what}: got '${value}', expected /${regex}/")
  endif()
  message(STATUS "ok: ${what}: ${value}")
endfunction()

git(init -q)
file(WRITE "${_repo}/a.txt" "1\n")
git(add a.txt)
git(commit -q -m one)

revision(_rev)
expect_match("${_rev}" "^[0-9a-f]+$" "no tag -> bare hash")

git(tag -a v1.0.0 -m release)
file(WRITE "${_repo}/a.txt" "2\n")
git(commit -q -a -m two)
git(tag -a backup/2026-12-01/feat/some-branch -m backup)

revision(_rev)
expect_match("${_rev}" "^v1\\.0\\.0-1-g[0-9a-f]+$"
             "release tag wins over a newer non-release tag")

file(WRITE "${_repo}/a.txt" "3\n")
revision(_rev)
expect_match("${_rev}" "^v1\\.0\\.0-1-g[0-9a-f]+-dirty$" "dirty tree")

file(REMOVE_RECURSE "${WORK}")
