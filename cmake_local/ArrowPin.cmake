#[=======================================================================[.rst:
ArrowPin
--------

Find Apache Arrow and Parquet at the pinned, audited major version and
refuse any other one.

The version comes from ``tools/dep_audit.lock`` (rows
``pkg-config:arrow`` / ``pkg-config:parquet``), the same table
``tools/check_dep_audit.py`` reads: there is no second copy of the
number.  Moving the pin means running the input-parser audit and
updating those rows (see the lock file header).

Commands
^^^^^^^^

``gtopt_lock_version(<row> <out_var>)``
  Set ``<out_var>`` to the audited version of lock row ``<row>``
  (e.g. ``pkg-config:arrow``).  Fatal error when the row is missing.

``gtopt_find_pinned_arrow()``
  ``find_package(Arrow <major>)`` / ``find_package(Parquet <major>)``
  with the lock's major, then runs ``check_dep_audit.py`` on the found
  versions (exact audited version).  On a mismatch the configure fails
  with the found and the required version, unless
  ``GTOPT_ALLOW_UNPINNED_ARROW`` is ON, which turns both checks into a
  warning.

Variables
^^^^^^^^^

``GTOPT_ALLOW_UNPINNED_ARROW`` (cache, default OFF)
  Build against an Arrow / Parquet that is not the audited version.
  Unsupported: the binary links an unaudited parser.

``GTOPT_DEP_AUDIT_LOCK`` (cache)
  The lock file (default ``<repo>/tools/dep_audit.lock``).

Set by ``gtopt_find_pinned_arrow()``: ``GTOPT_ARROW_PIN_VERSION``,
``GTOPT_ARROW_PIN_MAJOR`` and ``GTOPT_ARROW_REQUIRED_MAJOR`` (the major
the installed ``gtoptConfig.cmake`` asks for: the pin, or the found
major when the opt-out accepted another one).

#]=======================================================================]

include_guard(GLOBAL)

set(_GTOPT_ARROW_PIN_REPO "${CMAKE_CURRENT_LIST_DIR}/..")

if(CMAKE_SCRIPT_MODE_FILE)
  # cmake -P (test/check_arrow_pin.cmake): no cache, only the lock reader.
  if(NOT GTOPT_DEP_AUDIT_LOCK)
    set(GTOPT_DEP_AUDIT_LOCK "${_GTOPT_ARROW_PIN_REPO}/tools/dep_audit.lock")
  endif()
else()
  option(GTOPT_ALLOW_UNPINNED_ARROW
         "Build against an Arrow/Parquet other than the audited version in tools/dep_audit.lock (unsupported)"
         OFF)
  set(GTOPT_DEP_AUDIT_LOCK
      "${_GTOPT_ARROW_PIN_REPO}/tools/dep_audit.lock"
      CACHE FILEPATH "Audited dependency versions (tools/dep_audit.lock)")
endif()

function(gtopt_lock_version row out_var)
  if(NOT EXISTS "${GTOPT_DEP_AUDIT_LOCK}")
    message(FATAL_ERROR "dependency audit lock not found: "
                        "${GTOPT_DEP_AUDIT_LOCK}")
  endif()
  file(STRINGS "${GTOPT_DEP_AUDIT_LOCK}" _rows REGEX "^${row}[ \t]")
  list(LENGTH _rows _n)
  if(NOT _n EQUAL 1)
    message(FATAL_ERROR "expected one '${row}' row in "
                        "${GTOPT_DEP_AUDIT_LOCK}, found ${_n}")
  endif()
  string(REGEX MATCH "^${row}[ \t]+([0-9][0-9A-Za-z.]*)" _m "${_rows}")
  if(NOT CMAKE_MATCH_1)
    message(FATAL_ERROR "no version in the '${row}' row of "
                        "${GTOPT_DEP_AUDIT_LOCK}")
  endif()
  set(${out_var} "${CMAKE_MATCH_1}" PARENT_SCOPE)
endfunction()

# Report a pin violation: fatal by default, a warning under the opt-out.
# The arguments are concatenated into the message (ARGV<i>, not ARGV:
# a ';' inside an argument must survive).
function(_gtopt_arrow_pin_violation)
  set(text "")
  math(EXPR _last "${ARGC} - 1")
  foreach(_i RANGE ${_last})
    string(APPEND text "${ARGV${_i}}")
  endforeach()
  string(CONCAT _fix
    "  Install Arrow/Parquet ${GTOPT_ARROW_PIN_VERSION} (BUILDING.md, "
    "\"Arrow / Parquet\"; tools/setup_sandbox.sh installs it) and point "
    "CMAKE_PREFIX_PATH or Arrow_DIR/Parquet_DIR at it.  The pin lives in "
    "tools/dep_audit.lock; moving it requires the input-parser audit.")
  if(GTOPT_ALLOW_UNPINNED_ARROW)
    message(WARNING
      "**************** UNAUDITED ARROW/PARQUET ****************\n"
      "${text}\n"
      "GTOPT_ALLOW_UNPINNED_ARROW=ON: building anyway.  This build links "
      "an Arrow/Parquet that has not been audited for gtopt's external-"
      "input readers; do not ship or publish its results as a reference.\n"
      "${_fix}")
  else()
    message(FATAL_ERROR
      "${text}\n${_fix}\n"
      "  To build against it anyway (unsupported, unaudited), pass "
      "-DGTOPT_ALLOW_UNPINNED_ARROW=ON.")
  endif()
endfunction()

# Describe what find_package() rejected (<Pkg>_CONSIDERED_*).
function(_gtopt_considered pkg out_var)
  set(_text "")
  set(_versions ${${pkg}_CONSIDERED_VERSIONS})
  set(_i 0)
  foreach(_cfg IN LISTS ${pkg}_CONSIDERED_CONFIGS)
    list(GET _versions ${_i} _v)
    string(APPEND _text "\n    ${pkg} ${_v} at ${_cfg}")
    math(EXPR _i "${_i} + 1")
  endforeach()
  if(_text STREQUAL "")
    set(_text "\n    (no ${pkg} CMake package found at all)")
  endif()
  # A config of the right version that set <Pkg>_FOUND to FALSE (one of
  # its own dependencies is missing, e.g. uriparser / opentelemetry-cpp
  # dev files for Arrow 26) is listed above too: say why it was refused.
  if(${pkg}_NOT_FOUND_MESSAGE)
    string(APPEND _text "\n  ${pkg}'s config refused itself: "
                        "${${pkg}_NOT_FOUND_MESSAGE}")
  endif()
  set(${out_var} "${_text}" PARENT_SCOPE)
endfunction()

macro(gtopt_find_pinned_arrow)
  gtopt_lock_version("pkg-config:arrow" GTOPT_ARROW_PIN_VERSION)
  gtopt_lock_version("pkg-config:parquet" _gtopt_parquet_pin)
  if(NOT _gtopt_parquet_pin STREQUAL GTOPT_ARROW_PIN_VERSION)
    message(FATAL_ERROR
      "tools/dep_audit.lock: pkg-config:arrow (${GTOPT_ARROW_PIN_VERSION}) "
      "and pkg-config:parquet (${_gtopt_parquet_pin}) must be the same "
      "release")
  endif()
  string(REGEX MATCH "^[0-9]+" GTOPT_ARROW_PIN_MAJOR
               "${GTOPT_ARROW_PIN_VERSION}")
  set(GTOPT_ARROW_REQUIRED_MAJOR "${GTOPT_ARROW_PIN_MAJOR}")

  # Arrow's config version file is SameMajorVersion: asking for the major
  # skips other majors on the search path (e.g. a stray /usr/local copy)
  # and picks the pinned one when both are installed.
  foreach(_gtopt_pkg Arrow Parquet)
    find_package(${_gtopt_pkg} ${GTOPT_ARROW_PIN_MAJOR} QUIET)
    if(NOT ${_gtopt_pkg}_FOUND)
      _gtopt_considered(${_gtopt_pkg} _gtopt_seen)
      if(NOT GTOPT_ALLOW_UNPINNED_ARROW)
        _gtopt_arrow_pin_violation(
          "gtopt pins ${_gtopt_pkg} ${GTOPT_ARROW_PIN_MAJOR}.x (audited "
          "${GTOPT_ARROW_PIN_VERSION}, tools/dep_audit.lock), but no "
          "${_gtopt_pkg} ${GTOPT_ARROW_PIN_MAJOR} was found.  Found:"
          "${_gtopt_seen}")
      endif()
      find_package(${_gtopt_pkg} REQUIRED)
    endif()
  endforeach()

  message(STATUS "Arrow ${Arrow_VERSION} (${Arrow_DIR}), Parquet "
                 "${Parquet_VERSION} (${Parquet_DIR}); pinned "
                 "${GTOPT_ARROW_PIN_MAJOR}.x, audited "
                 "${GTOPT_ARROW_PIN_VERSION}")

  string(REGEX MATCH "^[0-9]+" _gtopt_found_major "${Arrow_VERSION}")
  if(NOT _gtopt_found_major STREQUAL GTOPT_ARROW_PIN_MAJOR)
    set(GTOPT_ARROW_REQUIRED_MAJOR "${_gtopt_found_major}")
    _gtopt_arrow_pin_violation(
      "gtopt pins Arrow/Parquet ${GTOPT_ARROW_PIN_MAJOR}.x (audited "
      "${GTOPT_ARROW_PIN_VERSION}), found Arrow ${Arrow_VERSION} at "
      "${Arrow_DIR}.")
  endif()

  # Exact audited version: the same check as the nightly / pre-commit,
  # fed with the versions CMake found (pkg-config may not know them).
  # stdlib-only script: any python3 does; find_program (not
  # find_package(Python3)) leaves the test-Python selection alone.
  find_program(GTOPT_DEP_AUDIT_PYTHON NAMES python3 python
               DOC "Python running tools/check_dep_audit.py at configure")
  if(GTOPT_DEP_AUDIT_PYTHON)
    execute_process(
      COMMAND "${GTOPT_DEP_AUDIT_PYTHON}"
              "${_GTOPT_ARROW_PIN_REPO}/tools/check_dep_audit.py"
              --lock "${GTOPT_DEP_AUDIT_LOCK}" --only arrow,parquet --require
              --installed "arrow=${Arrow_VERSION}"
              --installed "parquet=${Parquet_VERSION}"
      RESULT_VARIABLE _gtopt_audit_rc
      OUTPUT_VARIABLE _gtopt_audit_out
      ERROR_VARIABLE _gtopt_audit_err)
    if(NOT _gtopt_audit_rc EQUAL 0)
      string(STRIP "${_gtopt_audit_out}${_gtopt_audit_err}" _gtopt_audit_err)
      _gtopt_arrow_pin_violation(
        "tools/check_dep_audit.py (exit ${_gtopt_audit_rc}):\n"
        "${_gtopt_audit_err}")
    endif()
  else()
    message(WARNING "No Python 3 interpreter: tools/check_dep_audit.py "
                    "skipped; only the Arrow major was checked.")
    if(NOT Arrow_VERSION STREQUAL GTOPT_ARROW_PIN_VERSION)
      _gtopt_arrow_pin_violation(
        "Arrow ${Arrow_VERSION} found, audited version is "
        "${GTOPT_ARROW_PIN_VERSION} (tools/dep_audit.lock).")
    endif()
  endif()
endmacro()
