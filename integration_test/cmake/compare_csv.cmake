cmake_minimum_required(VERSION 3.14)

# compare_csv.cmake - Compare two CSV files via the Python gtopt_compare_csv tool
#
# Usage:
#   cmake -DACTUAL_FILE=<path> -DEXPECTED_FILE=<path>
#         [-DCASE_DIR=<path> -DCSV_REL_PATH=<rel>]
#         [-DTOLERANCE=<tol>] -P compare_csv.cmake
#
# Golden resolution (CASE_DIR and CSV_REL_PATH given, GTOPT_SOLVER set):
#
#   * output_<solver>/<csv> exists         -> compared with --strict.
#   * the case has an output_<solver>/ dir but not this <csv>
#                                          -> FAILURE, unless the
#     (case, solver, csv) is listed in integration_test/golden_fallback.txt;
#     a listed file falls back to output/<csv> (non-strict).  This used to
#     fall back silently, which hid stale per-solver goldens for weeks.
#   * the case has no output_<solver>/ dir -> output/<csv>, non-strict
#     (the case declares no solver-specific goldens).
#
# Without GTOPT_SOLVER the solver the run actually used (gtopt's
# auto-detection, recorded as "solver": "<name>/<version>" in
# <output>/solver_status.json) selects output_<solver>/ the same way;
# when that cannot be read the generic output/<csv> is used (non-strict).
# Non-strict mode tolerates degenerate LP primal differences.  The chosen
# golden and mode are always printed.
#
# Compressed goldens: a committed CSV >= 4 KiB is stored as <csv>.zst
# (docs/input-data.md, "Compressed CSV files").  Every golden path above
# (output_<solver>/<csv>, output/<csv>, EXPECTED_FILE) resolves to
# <path>.gz / <path>.zst when only that variant exists; CSV_REL_PATH and
# golden_fallback.txt / golden_ties.txt keep naming the logical <csv>.
# tools/gtopt_compare_csv.py decompresses it.

# _gtopt_golden_variant(<path> <out_var>): <path>, or its compressed
# variant when only that one exists (plain wins, like gtopt's readers).
function(_gtopt_golden_variant path out_var)
  set(_resolved "${path}")
  if(NOT EXISTS "${path}")
    foreach(_ext .gz .zst)
      if(EXISTS "${path}${_ext}")
        set(_resolved "${path}${_ext}")
        break()
      endif()
    endforeach()
  endif()
  set(${out_var} "${_resolved}" PARENT_SCOPE)
endfunction()

if(NOT DEFINED TOLERANCE)
  set(TOLERANCE "1e-6")
endif()

if(NOT EXISTS "${ACTUAL_FILE}" AND DEFINED CSV_REL_PATH)
  # The solve step skipped the case (MIP on an LP-only solver, see
  # run_gtopt.cmake): skip the compare too (SKIP_RETURN_CODE 77).
  string(LENGTH "${ACTUAL_FILE}" _alen)
  string(LENGTH "${CSV_REL_PATH}" _rlen)
  math(EXPR _olen "${_alen} - ${_rlen}")
  if(_olen GREATER 0)
    string(SUBSTRING "${ACTUAL_FILE}" 0 ${_olen} _skip_dir)
    if(EXISTS "${_skip_dir}/e2e_skipped_lp_only.txt")
      message(STATUS "SKIPPED: the solve step skipped this case "
                     "(MIP on an LP-only solver)")
      cmake_language(EXIT 77)
    endif()
  endif()
endif()

if(NOT EXISTS "${ACTUAL_FILE}"
   AND ACTUAL_FILE MATCHES "^(.*_s[0-9]+)_p[0-9]+\\.csv$")
  # A golden named per (scene, phase) (`<field>_s<S>_p<P>.csv`, written
  # under `output_partition = per_phase`) against a run that wrote the
  # per_scene shard `<field>_s<S>.csv` (the default): compare with that
  # shard.  gtopt_compare_csv keys rows by (scenario, stage, block, uid)
  # and ignores its extra `phase` column; every such golden in the tree
  # is a single-phase (`_p0`) monolithic cell, so the shard holds the
  # same rows.
  set(_scene_shard "${CMAKE_MATCH_1}.csv")
  if(EXISTS "${_scene_shard}")
    message(STATUS "per_scene output: comparing ${_scene_shard}")
    set(ACTUAL_FILE "${_scene_shard}")
  endif()
endif()
if(NOT EXISTS "${ACTUAL_FILE}")
  message(FATAL_ERROR "Actual file does not exist: ${ACTUAL_FILE}")
endif()

# Resolve the golden file (see the header for the rules).
set(_expected "${EXPECTED_FILE}")
set(_strict "")
set(_why "generic golden (GTOPT_SOLVER unset)")

set(_solver "")
if(DEFINED ENV{GTOPT_SOLVER})
  set(_solver "$ENV{GTOPT_SOLVER}")
elseif(DEFINED CSV_REL_PATH)
  # The auto-detected solver of this run: <output>/solver_status.json
  string(LENGTH "${ACTUAL_FILE}" _alen)
  string(LENGTH "${CSV_REL_PATH}" _rlen)
  math(EXPR _olen "${_alen} - ${_rlen}")
  if(_olen GREATER 0)
    string(SUBSTRING "${ACTUAL_FILE}" 0 ${_olen} _out_dir)
    set(_status "${_out_dir}/solver_status.json")
    if(EXISTS "${_status}")
      file(READ "${_status}" _status_json)
      string(JSON _used ERROR_VARIABLE _jerr GET "${_status_json}" solver)
      if(NOT _jerr AND _used)
        string(REGEX REPLACE "/.*$" "" _solver "${_used}")
      endif()
    endif()
  endif()
endif()

if(_solver AND DEFINED CASE_DIR AND DEFINED CSV_REL_PATH)
  get_filename_component(_case "${CASE_DIR}" NAME)
  set(_solver_dir "${CASE_DIR}/output_${_solver}")
  _gtopt_golden_variant("${_solver_dir}/${CSV_REL_PATH}" _solver_expected)
  if(EXISTS "${_solver_expected}")
    set(_expected "${_solver_expected}")
    set(_strict "--strict")
    set(_why "solver golden output_${_solver}/")
  elseif(IS_DIRECTORY "${_solver_dir}")
    # Explicit opt-out list: "<case> <solver> <csv|*>  # reason" per line.
    get_filename_component(_list_dir "${CMAKE_CURRENT_LIST_FILE}" DIRECTORY)
    set(_fallback_list "${_list_dir}/../golden_fallback.txt")
    set(_allowed FALSE)
    if(EXISTS "${_fallback_list}")
      file(STRINGS "${_fallback_list}" _lines ENCODING UTF-8)
      foreach(_line IN LISTS _lines)
        string(REGEX REPLACE "#.*" "" _line "${_line}")
        string(STRIP "${_line}" _line)
        if(_line STREQUAL "")
          continue()
        endif()
        string(REGEX REPLACE "[ \t]+" ";" _f "${_line}")
        list(LENGTH _f _n)
        if(NOT _n EQUAL 3)
          message(FATAL_ERROR
            "golden_fallback.txt: malformed line '${_line}' "
            "(want '<case> <solver> <csv|*>')")
        endif()
        list(GET _f 0 _fc)
        list(GET _f 1 _fs)
        list(GET _f 2 _ff)
        if(_fc STREQUAL _case AND _fs STREQUAL _solver
           AND (_ff STREQUAL "*" OR _ff STREQUAL CSV_REL_PATH))
          set(_allowed TRUE)
          break()
        endif()
      endforeach()
    endif()
    if(NOT _allowed)
      message(FATAL_ERROR
        "Missing solver golden ${_solver_expected}: case '${_case}' has "
        "output_${_solver}/ but no ${CSV_REL_PATH} in it.  Regenerate the "
        "golden with GTOPT_SOLVER=${_solver}, or list "
        "'${_case} ${_solver} ${CSV_REL_PATH}' in "
        "integration_test/golden_fallback.txt with a reason.")
    endif()
    set(_why "listed fallback to output/ (golden_fallback.txt)")
  else()
    set(_why "generic golden (case has no output_${_solver}/)")
  endif()
endif()

_gtopt_golden_variant("${_expected}" _expected)
if(NOT EXISTS "${_expected}")
  message(FATAL_ERROR "Expected file does not exist: ${_expected}")
endif()

if(_strict)
  set(_mode "strict")
else()
  set(_mode "non-strict")
endif()
message(STATUS "golden: ${_expected} [${_mode}; ${_why}]")

# Locate the Python comparison tool relative to this script
get_filename_component(_this_dir "${CMAKE_CURRENT_LIST_FILE}" DIRECTORY)
get_filename_component(_repo_root "${_this_dir}/../../" ABSOLUTE)
set(_compare_tool "${_repo_root}/tools/gtopt_compare_csv.py")

if(NOT EXISTS "${_compare_tool}")
  message(FATAL_ERROR "Comparison tool not found: ${_compare_tool}")
endif()

find_program(_python NAMES python3 python)
if(NOT _python)
  message(FATAL_ERROR "Python interpreter not found")
endif()

# Tie groups (integration_test/golden_ties.txt): equal-cost elements
# compared as one sum, for every solver and golden kind.
set(_tie_args)
if(DEFINED CASE_DIR AND DEFINED CSV_REL_PATH)
  get_filename_component(_tie_case "${CASE_DIR}" NAME)
  set(_ties_list "${_this_dir}/../golden_ties.txt")
  if(EXISTS "${_ties_list}")
    file(STRINGS "${_ties_list}" _tlines ENCODING UTF-8)
    foreach(_tline IN LISTS _tlines)
      string(REGEX REPLACE "#.*" "" _tline "${_tline}")
      string(STRIP "${_tline}" _tline)
      if(_tline STREQUAL "")
        continue()
      endif()
      string(REGEX REPLACE "[ \t]+" ";" _tf "${_tline}")
      list(LENGTH _tf _tn)
      if(NOT _tn EQUAL 3)
        message(FATAL_ERROR
          "golden_ties.txt: malformed line '${_tline}' "
          "(want '<case> <csv> <uid,uid,...>')")
      endif()
      list(GET _tf 0 _tc)
      list(GET _tf 1 _tcsv)
      list(GET _tf 2 _tuids)
      if(_tc STREQUAL _tie_case AND _tcsv STREQUAL CSV_REL_PATH)
        list(APPEND _tie_args --tie-group "${_tuids}")
        message(STATUS "tie group: uids ${_tuids} compared as one sum")
      endif()
    endforeach()
  endif()
endif()

# Degenerate duals (integration_test/golden_abs_tolerance.txt): an
# absolute band of known width on top of TOLERANCE, for every solver and
# golden kind (never the objective).
set(_abs_args)
if(DEFINED CASE_DIR AND DEFINED CSV_REL_PATH)
  get_filename_component(_abs_case "${CASE_DIR}" NAME)
  set(_abs_list "${_this_dir}/../golden_abs_tolerance.txt")
  if(EXISTS "${_abs_list}")
    file(STRINGS "${_abs_list}" _alines ENCODING UTF-8)
    foreach(_aline IN LISTS _alines)
      string(REGEX REPLACE "#.*" "" _aline "${_aline}")
      string(STRIP "${_aline}" _aline)
      if(_aline STREQUAL "")
        continue()
      endif()
      string(REGEX REPLACE "[ \t]+" ";" _af "${_aline}")
      list(LENGTH _af _an)
      if(NOT _an EQUAL 3)
        message(FATAL_ERROR
          "golden_abs_tolerance.txt: malformed line '${_aline}' "
          "(want '<case> <csv> <abs tolerance>')")
      endif()
      list(GET _af 0 _ac)
      list(GET _af 1 _acsv)
      list(GET _af 2 _atol)
      if(_ac STREQUAL _abs_case AND _acsv STREQUAL CSV_REL_PATH)
        set(_abs_args --abs-tolerance "${_atol}")
        message(STATUS "degenerate dual: absolute tolerance ${_atol}")
      endif()
    endforeach()
  endif()
endif()

execute_process(
  COMMAND "${_python}" "${_compare_tool}"
    "${ACTUAL_FILE}" "${_expected}"
    --tolerance "${TOLERANCE}"
    ${_strict}
    ${_tie_args}
    ${_abs_args}
  RESULT_VARIABLE _rc
  OUTPUT_VARIABLE _stdout
  ERROR_VARIABLE _stderr
)

if(_stdout)
  message(STATUS "${_stdout}")
endif()

if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "${_stderr}")
endif()
