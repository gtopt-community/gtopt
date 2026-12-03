# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#[=======================================================================[.rst:
WriteInstallManifest
--------------------

Install step (``install(SCRIPT)``) or script mode (``cmake -P``): write
``<datadir>/gtopt/install-manifest.json``, an in-toto Statement v1 with a
SLSA provenance v1 predicate listing the SHA-256 of the installed gtopt
binary and solver plugins, plus ``install-SHA256SUMS`` (GNU coreutils
text, paths relative to the install prefix).  When a release key is given
(``GTOPT_INSTALL_SIGN_KEY``, cache variable or environment at install
time) both files are signed with ``minisign -S`` (``.minisig`` next to
them).  Format: docs/design/certification-spec.md, section 4.3.

Variables (all optional except ``GTOPT_IM_PREFIX`` in script mode):

``GTOPT_IM_PREFIX``     install prefix (default ``$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}``)
``GTOPT_IM_BINDIR``     ``bin``
``GTOPT_IM_DATADIR``    ``share``
``GTOPT_IM_PLUGINDIR``  ``lib/gtopt/plugins``
``GTOPT_IM_VERSION``    version string recorded in the predicate
``GTOPT_IM_READELF``    readelf, for the binary's GNU build-id
``GTOPT_INSTALL_SIGN_KEY``  unencrypted minisign secret key
``GTOPT_IM_TIMESTAMP``  fixed ``finishedOn`` (tests); default: now (UTC),
                         or ``$SOURCE_DATE_EPOCH`` when set (reproducible)
``GTOPT_IM_EXTRA_FILES``  more installed files (relative to the prefix)
                         listed as subjects, e.g. the sealed build's SBOM

Build provenance (SLSA ``resolvedDependencies`` and
``internalParameters.build``; all optional):

``GTOPT_IM_SOURCE_DIR``  gtopt source tree: its digest (sums text of
                         ``GTOPT_IM_SOURCE_ROOTS``) and, in a git
                         checkout, commit / tree / describe / dirty flag
``GTOPT_IM_SOURCE_URI``  ``git+https://github.com/gtopt-community/gtopt``
``GTOPT_IM_GIT``         git executable (default: found on ``PATH``)
``GTOPT_IM_PROVENANCE_FILE``  ``gtopt-provenance.cmake`` of the configure
                         (sets ``GTOPT_IM_DEPS``; Provenance.cmake)
``GTOPT_IM_DEPS``        ``name|version|commit`` list
``GTOPT_IM_COMPILER``    e.g. ``GNU 15.1.0``
``GTOPT_IM_BUILD_TYPE``  ``CMAKE_BUILD_TYPE``
``GTOPT_IM_CXX_FLAGS``   ``CMAKE_CXX_FLAGS`` + the build type's flags
``GTOPT_IM_SYSTEM``      e.g. ``Linux-x86_64``
#]=======================================================================]

if(NOT DEFINED GTOPT_IM_PREFIX)
  set(GTOPT_IM_PREFIX "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}")
endif()
foreach(_v BINDIR:bin DATADIR:share PLUGINDIR:lib/gtopt/plugins)
  string(REPLACE ":" ";" _kv "${_v}")
  list(GET _kv 0 _k)
  list(GET _kv 1 _d)
  if(NOT DEFINED GTOPT_IM_${_k} OR GTOPT_IM_${_k} STREQUAL "")
    set(GTOPT_IM_${_k} "${_d}")
  endif()
endforeach()
if(NOT DEFINED GTOPT_IM_VERSION)
  set(GTOPT_IM_VERSION "")
endif()
if(NOT DEFINED GTOPT_INSTALL_SIGN_KEY OR GTOPT_INSTALL_SIGN_KEY STREQUAL "")
  set(GTOPT_INSTALL_SIGN_KEY "$ENV{GTOPT_INSTALL_SIGN_KEY}")
endif()

set(_spec "https://github.com/gtopt-community/gtopt/blob/master/docs/design/certification-spec.md")
foreach(_v SOURCE_DIR GIT PROVENANCE_FILE COMPILER BUILD_TYPE CXX_FLAGS SYSTEM)
  if(NOT DEFINED GTOPT_IM_${_v})
    set(GTOPT_IM_${_v} "")
  endif()
endforeach()
if(NOT DEFINED GTOPT_IM_SOURCE_URI OR GTOPT_IM_SOURCE_URI STREQUAL "")
  set(GTOPT_IM_SOURCE_URI "git+https://github.com/gtopt-community/gtopt")
endif()
if(NOT DEFINED GTOPT_IM_SOURCE_ROOTS)
  set(GTOPT_IM_SOURCE_ROOTS
      CMakeLists.txt all cmake cmake_local include plugins source standalone)
endif()
if(NOT DEFINED GTOPT_IM_DEPS)
  set(GTOPT_IM_DEPS "")
  if(NOT GTOPT_IM_PROVENANCE_FILE STREQUAL ""
     AND EXISTS "${GTOPT_IM_PROVENANCE_FILE}")
    include("${GTOPT_IM_PROVENANCE_FILE}")
  endif()
endif()

# JSON string literal of a value (quotes, backslashes, control characters).
function(_im_json out value)
  string(REPLACE "\\" "\\\\" value "${value}")
  string(REPLACE "\"" "\\\"" value "${value}")
  string(REPLACE "\n" "\\n" value "${value}")
  string(REPLACE "\t" "\\t" value "${value}")
  string(REPLACE "\r" "\\r" value "${value}")
  set(${out} "\"${value}\"" PARENT_SCOPE)
endfunction()
set(_prefix "${GTOPT_IM_PREFIX}")
set(_outdir "${_prefix}/${GTOPT_IM_DATADIR}/gtopt")

# ---- Files: the binary and every solver plugin ----
set(_rels "")
foreach(_exe gtopt gtopt.exe)
  if(EXISTS "${_prefix}/${GTOPT_IM_BINDIR}/${_exe}")
    list(APPEND _rels "${GTOPT_IM_BINDIR}/${_exe}")
    set(_binary_rel "${GTOPT_IM_BINDIR}/${_exe}")
  endif()
endforeach()
if(NOT DEFINED _binary_rel)
  message(STATUS "gtopt install manifest: no ${GTOPT_IM_BINDIR}/gtopt, skipped")
  return()
endif()
file(GLOB _plugins RELATIVE "${_prefix}"
     "${_prefix}/${GTOPT_IM_PLUGINDIR}/libgtopt_*.so"
     "${_prefix}/${GTOPT_IM_PLUGINDIR}/libgtopt_*.dylib"
     "${_prefix}/${GTOPT_IM_PLUGINDIR}/gtopt_*.dll")
list(APPEND _rels ${_plugins})
# Extra installed files covered by the manifest (sealed build: the SBOM).
if(DEFINED GTOPT_IM_EXTRA_FILES)
  foreach(_extra IN LISTS GTOPT_IM_EXTRA_FILES)
    if(EXISTS "${_prefix}/${_extra}")
      list(APPEND _rels "${_extra}")
    endif()
  endforeach()
endif()
list(SORT _rels COMPARE STRING)  # byte order for ASCII names

# ---- Subjects, sums text, build-ids ----
set(_subjects "")
set(_sums "")
set(_ids "")
set(_needs "")
foreach(_rel IN LISTS _rels)
  if(NOT _rel MATCHES "^[A-Za-z0-9._/+-]+$")
    message(WARNING "gtopt install manifest: ${_rel} left out (unsafe name)")
    continue()
  endif()
  file(SHA256 "${_prefix}/${_rel}" _sha)
  string(APPEND _sums "${_sha}  ${_rel}\n")
  if(NOT _subjects STREQUAL "")
    string(APPEND _subjects ",\n")
  endif()
  string(APPEND _subjects
         "    {\"name\": \"${_rel}\", \"digest\": {\"sha256\": \"${_sha}\"}}")
  set(_bid "")
  if(EXISTS "${_prefix}/${_rel}.build-id")
    file(READ "${_prefix}/${_rel}.build-id" _bid)
  elseif(GTOPT_IM_READELF)
    execute_process(COMMAND "${GTOPT_IM_READELF}" -n "${_prefix}/${_rel}"
                    OUTPUT_VARIABLE _notes ERROR_QUIET RESULT_VARIABLE _rc)
    if(_rc EQUAL 0 AND _notes MATCHES "Build ID: ([0-9a-f]+)")
      set(_bid "${CMAKE_MATCH_1}")
    endif()
  endif()
  string(STRIP "${_bid}" _bid)
  if(GTOPT_IM_READELF)
    execute_process(COMMAND "${GTOPT_IM_READELF}" -d "${_prefix}/${_rel}"
                    OUTPUT_VARIABLE _dyn ERROR_QUIET RESULT_VARIABLE _rc)
    if(_rc EQUAL 0)
      string(REGEX MATCHALL "Shared library: \\[[^]]+\\]" _libs "${_dyn}")
      set(_needed "")
      foreach(_l IN LISTS _libs)
        string(REGEX REPLACE "Shared library: \\[([^]]+)\\]" "\\1" _l "${_l}")
        _im_json(_lj "${_l}")
        list(APPEND _needed "${_lj}")
      endforeach()
      if(_needed)
        list(JOIN _needed ", " _needed)
        if(NOT _needs STREQUAL "")
          string(APPEND _needs ",\n")
        endif()
        string(APPEND _needs "            \"${_rel}\": [${_needed}]")
      endif()
    endif()
  endif()
  if(NOT _bid STREQUAL "")
    if(NOT _ids STREQUAL "")
      string(APPEND _ids ",\n")
    endif()
    string(APPEND _ids "          \"${_rel}\": \"${_bid}\"")
  endif()
endforeach()

# Relative path from the manifest's directory back to the prefix.
file(RELATIVE_PATH _back "/p/${GTOPT_IM_DATADIR}/gtopt" "/p")
if(DEFINED GTOPT_IM_TIMESTAMP)
  set(_now "${GTOPT_IM_TIMESTAMP}")
else()
  string(TIMESTAMP _now "%Y-%m-%dT%H:%M:%SZ" UTC)
endif()
string(REPLACE "\"" "\\\"" _version "${GTOPT_IM_VERSION}")

# ---- Build provenance ----
# The gtopt source: digest of the source tree (SHA-256 of the sums text,
# section 2.1, of every file under GTOPT_IM_SOURCE_ROOTS) and, in a git
# checkout, commit + tree + describe + dirty flag (+ the SHA-256 of
# `git diff HEAD --binary` when dirty).
set(_deps_json "")
if(NOT GTOPT_IM_SOURCE_DIR STREQUAL "" AND IS_DIRECTORY "${GTOPT_IM_SOURCE_DIR}")
  set(_src "${GTOPT_IM_SOURCE_DIR}")
  set(_tree_files "")
  set(_roots_json "")
  foreach(_root IN LISTS GTOPT_IM_SOURCE_ROOTS)
    if(IS_DIRECTORY "${_src}/${_root}")
      file(GLOB_RECURSE _f LIST_DIRECTORIES false RELATIVE "${_src}"
           "${_src}/${_root}/*")
      list(APPEND _tree_files ${_f})
    elseif(EXISTS "${_src}/${_root}")
      list(APPEND _tree_files "${_root}")
    else()
      continue()
    endif()
    _im_json(_rj "${_root}")
    list(APPEND _roots_json "${_rj}")
  endforeach()
  list(SORT _tree_files COMPARE STRING)
  set(_tree_sums "")
  foreach(_f IN LISTS _tree_files)
    if(IS_SYMLINK "${_src}/${_f}" OR _f MATCHES "[\n\\\\]")
      continue()  # `find -type f` skips symlinks; unsafe names never match
    endif()
    file(SHA256 "${_src}/${_f}" _fsha)
    string(APPEND _tree_sums "${_fsha}  ${_f}\n")
  endforeach()
  string(SHA256 _tree_sha "${_tree_sums}")
  list(JOIN _roots_json ", " _roots_json)

  set(_git_digest "")
  set(_git_notes "")
  set(_git "${GTOPT_IM_GIT}")
  if(_git STREQUAL "")
    find_program(_gtopt_im_git_exe git)
    if(_gtopt_im_git_exe)
      set(_git "${_gtopt_im_git_exe}")
    endif()
  endif()
  if(NOT _git STREQUAL "" AND EXISTS "${_src}/.git")
    execute_process(COMMAND "${_git}" -C "${_src}" rev-parse HEAD "HEAD^{tree}"
                    OUTPUT_VARIABLE _ids_out ERROR_QUIET RESULT_VARIABLE _rc
                    OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(_rc EQUAL 0 AND _ids_out MATCHES "^([0-9a-f]+)\n([0-9a-f]+)$")
      set(_commit "${CMAKE_MATCH_1}")
      set(_tree "${CMAKE_MATCH_2}")
      execute_process(COMMAND "${_git}" -C "${_src}" describe --always
                              --dirty --tags --abbrev=12
                      OUTPUT_VARIABLE _describe ERROR_QUIET
                      OUTPUT_STRIP_TRAILING_WHITESPACE)
      execute_process(COMMAND "${_git}" -C "${_src}" status --porcelain
                              --untracked-files=no
                      OUTPUT_VARIABLE _status ERROR_QUIET)
      set(_dirty false)
      set(_diff_sha "")
      if(NOT _status STREQUAL "")
        set(_dirty true)
        set(_diff_file "${_outdir}/.install-source.diff")
        file(MAKE_DIRECTORY "${_outdir}")
        execute_process(COMMAND "${_git}" -C "${_src}" diff HEAD --binary
                        OUTPUT_FILE "${_diff_file}" ERROR_QUIET)
        file(SHA256 "${_diff_file}" _diff_sha)
        file(REMOVE "${_diff_file}")
      endif()
      _im_json(_describe_j "${_describe}")
      set(_git_digest ", \"gitCommit\": \"${_commit}\", \"gitTree\": \"${_tree}\"")
      set(_git_notes ", \"git_describe\": ${_describe_j}, \"git_dirty\": ${_dirty}, \"git_diff_sha256\": \"${_diff_sha}\"")
    endif()
  endif()
  _im_json(_uri_j "${GTOPT_IM_SOURCE_URI}")
  string(APPEND _deps_json
    "        {\"name\": \"gtopt-source\", \"uri\": ${_uri_j}, "
    "\"digest\": {\"sha256\": \"${_tree_sha}\"${_git_digest}}, "
    "\"annotations\": {\"source_digest\": \"gtopt-source-tree-v1\", "
    "\"source_roots\": [${_roots_json}]${_git_notes}}}")
endif()

# Dependencies recorded at configure time (name|version|commit).
foreach(_d IN LISTS GTOPT_IM_DEPS)
  if(NOT _d MATCHES "^([A-Za-z0-9._+-]+)\\|([^|]*)\\|([0-9a-f]*)$")
    continue()
  endif()
  set(_dn "${CMAKE_MATCH_1}")
  set(_dv "${CMAKE_MATCH_2}")
  set(_dc "${CMAKE_MATCH_3}")
  set(_digest "")
  if(NOT _dc STREQUAL "")
    set(_digest ", \"digest\": {\"gitCommit\": \"${_dc}\"}")
  endif()
  _im_json(_dvj "${_dv}")
  # purl: pkg:generic/<name>@<version> (percent-encoded version).
  set(_purl "pkg:generic/${_dn}")
  if(NOT _dv STREQUAL "")
    string(REPLACE "%" "%25" _dvu "${_dv}")
    string(REPLACE " " "%20" _dvu "${_dvu}")
    string(REPLACE "@" "%40" _dvu "${_dvu}")
    string(APPEND _purl "@${_dvu}")
  endif()
  _im_json(_purl "${_purl}")
  if(NOT _deps_json STREQUAL "")
    string(APPEND _deps_json ",\n")
  endif()
  string(APPEND _deps_json
    "        {\"name\": \"${_dn}\", \"uri\": ${_purl}${_digest}, "
    "\"annotations\": {\"version\": ${_dvj}}}")
endforeach()
if(NOT _deps_json STREQUAL "")
  set(_deps_json "\n${_deps_json}\n      ")
endif()

foreach(_v COMPILER BUILD_TYPE CXX_FLAGS SYSTEM)
  _im_json(_b_${_v} "${GTOPT_IM_${_v}}")
endforeach()
_im_json(_cmake_v "${CMAKE_VERSION}")

set(_doc "{
  \"_type\": \"https://in-toto.io/Statement/v1\",
  \"subject\": [
${_subjects}
  ],
  \"predicateType\": \"https://slsa.dev/provenance/v1\",
  \"predicate\": {
    \"buildDefinition\": {
      \"buildType\": \"${_spec}#install-v1\",
      \"externalParameters\": {\"version\": \"${_version}\"},
      \"internalParameters\": {
        \"format\": \"gtopt-install-manifest\",
        \"format_version\": 1,
        \"prefix_relpath\": \"${_back}\",
        \"binary\": \"${_binary_rel}\",
        \"sums_file\": \"install-SHA256SUMS\",
        \"build_ids\": {
${_ids}
        },
        \"build\": {
          \"compiler\": ${_b_COMPILER},
          \"build_type\": ${_b_BUILD_TYPE},
          \"cxx_flags\": ${_b_CXX_FLAGS},
          \"system\": ${_b_SYSTEM},
          \"needed\": {
${_needs}
          }
        }
      },
      \"resolvedDependencies\": [${_deps_json}]
    },
    \"runDetails\": {
      \"builder\": {\"id\": \"${_spec}#cmake-install\", \"version\": {\"cmake\": ${_cmake_v}}},
      \"metadata\": {\"finishedOn\": \"${_now}\"}
    }
  }
}
")

file(MAKE_DIRECTORY "${_outdir}")
file(WRITE "${_outdir}/install-manifest.json" "${_doc}")
file(WRITE "${_outdir}/install-SHA256SUMS" "${_sums}")
file(REMOVE "${_outdir}/install-manifest.json.minisig"
            "${_outdir}/install-SHA256SUMS.minisig")
message(STATUS "gtopt install manifest: ${_outdir}/install-manifest.json")

if(NOT GTOPT_INSTALL_SIGN_KEY STREQUAL "")
  find_program(_minisign minisign)
  if(NOT _minisign)
    message(FATAL_ERROR
      "GTOPT_INSTALL_SIGN_KEY is set but minisign is not installed: install "
      "minisign (https://jedisct1.github.io/minisign/) or unset the key")
  endif()
  foreach(_f install-manifest.json install-SHA256SUMS)
    execute_process(
      COMMAND "${_minisign}" -S -s "${GTOPT_INSTALL_SIGN_KEY}"
              -m "${_outdir}/${_f}" -t "file:${_f}"
      RESULT_VARIABLE _rc ERROR_VARIABLE _err OUTPUT_QUIET)
    if(NOT _rc EQUAL 0)
      message(FATAL_ERROR "minisign could not sign ${_f}: ${_err}")
    endif()
  endforeach()
  message(STATUS "gtopt install manifest: signed with ${GTOPT_INSTALL_SIGN_KEY}")
endif()
