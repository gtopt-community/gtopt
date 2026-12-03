# compare_battery_flow_modes.cmake -- run one case under
# model_options.battery_flow_mode = split and = single, check that both
# reach the same objective (exact relaxation at non-negative prices),
# that the single run reports no energy spill, and report the LP size
# reduction.
#
#   cmake -DGTOPT_BINARY=<gtopt> -DINPUT_FILE=<case.json>
#         -DOUTPUT_DIR=<dir> [-DREL_TOL=1e-7] [-DEXTRA_ARGS=a|b]
#         -P compare_battery_flow_modes.cmake

if(NOT DEFINED REL_TOL)
  set(REL_TOL "1e-7")
endif()
string(REPLACE "|" ";" _extra "${EXTRA_ARGS}")

function(_run_mode mode out_obj out_cols out_rows out_log)
  set(_dir "${OUTPUT_DIR}/${mode}")
  file(REMOVE_RECURSE "${_dir}")
  file(MAKE_DIRECTORY "${_dir}")
  execute_process(
    COMMAND "${GTOPT_BINARY}" "${INPUT_FILE}" --output-directory "${_dir}"
            --set "model_options.battery_flow_mode=${mode}" ${_extra}
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
  set(_log "${_out}${_err}")
  # Off a terminal the info log (LP size, warnings) goes to logs/*.log.
  file(GLOB _logs "${_dir}/logs/*.log")
  foreach(_f IN LISTS _logs)
    file(READ "${_f}" _txt)
    string(APPEND _log "${_txt}")
  endforeach()
  file(WRITE "${_dir}/gtopt.log" "${_log}")
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "gtopt (${mode}) failed rc=${_rc}:\n${_log}")
  endif()
  file(STRINGS "${_dir}/solution.csv" _lines)
  list(GET _lines 1 _row)
  string(REPLACE "," ";" _row "${_row}")
  list(GET _row 4 _obj)
  string(REGEX MATCH "LP variables *: *([0-9]+)" _m "${_log}")
  set(_cols "${CMAKE_MATCH_1}")
  string(REGEX MATCH "LP constraints *: *([0-9]+)" _m "${_log}")
  set(_rows "${CMAKE_MATCH_1}")
  set(${out_obj} "${_obj}" PARENT_SCOPE)
  set(${out_cols} "${_cols}" PARENT_SCOPE)
  set(${out_rows} "${_rows}" PARENT_SCOPE)
  set(${out_log} "${_log}" PARENT_SCOPE)
endfunction()

_run_mode(split obj_split cols_split rows_split log_split)
_run_mode(single obj_single cols_single rows_single log_single)

message(STATUS "split : obj ${obj_split}, ${cols_split} cols, ${rows_split} rows")
message(STATUS "single: obj ${obj_single}, ${cols_single} cols, ${rows_single} rows")
if(cols_split AND cols_single AND rows_split AND rows_single)
  math(EXPR dcols "${cols_split} - ${cols_single}")
  math(EXPR drows "${rows_split} - ${rows_single}")
  message(STATUS "single removes ${dcols} cols and ${drows} rows")
  if(NOT cols_single LESS cols_split)
    message(FATAL_ERROR "single has no fewer columns than split")
  endif()
endif()

# Relative objective difference (CMake has no floating point).
if(DEFINED PYTHON)
  set(_PY "${PYTHON}")
else()
  find_program(_PY NAMES python3 python)
endif()
if(NOT _PY)
  message(FATAL_ERROR "python3 needed to compare objectives")
endif()
execute_process(
  COMMAND "${_PY}" -c
    "import sys; a,b,t=map(float,sys.argv[1:4]); d=abs(a-b)/max(1.0,abs(a)); print(f'{d:.3e}'); sys.exit(0 if d<=t else 1)"
    "${obj_split}" "${obj_single}" "${REL_TOL}"
  RESULT_VARIABLE _cmp
  OUTPUT_VARIABLE _rel
  OUTPUT_STRIP_TRAILING_WHITESPACE)
message(STATUS "relative objective difference ${_rel} (tol ${REL_TOL})")
if(NOT _cmp EQUAL 0)
  message(FATAL_ERROR
    "objective mismatch: split ${obj_split} vs single ${obj_single}")
endif()

if(log_single MATCHES "single-flow relaxation spills energy")
  message(FATAL_ERROR "single run reported an energy spill:\n${log_single}")
endif()
