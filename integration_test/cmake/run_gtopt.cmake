cmake_minimum_required(VERSION 3.14)

# run_gtopt.cmake - Run the gtopt binary for integration testing
#
# Usage:
#   cmake -DGTOPT_BINARY=<path> -DINPUT_FILE=<path> -DOUTPUT_DIR=<path>
#         -DWORKING_DIR=<path> [-DEXTRA_ARGS=<a|b|...>] -P run_gtopt.cmake
#
# EXTRA_ARGS: more gtopt arguments, '|'-separated (e.g. --set options).
#
# Creates the output directory, runs the gtopt binary, and checks the exit code.
# Exits 77 (skipped) when the case is a MIP and the solver is LP-only.

# Marker of a skipped case (see the LP-only check below); compare_csv.cmake
# and tools/validate_solution.py look for the same name.
set(GTOPT_E2E_SKIP_MARKER "e2e_skipped_lp_only.txt")

if(NOT EXISTS "${GTOPT_BINARY}")
  message(FATAL_ERROR "gtopt binary does not exist: ${GTOPT_BINARY}")
endif()

if(NOT EXISTS "${INPUT_FILE}")
  message(FATAL_ERROR "Input file does not exist: ${INPUT_FILE}")
endif()

if(NOT EXISTS "${WORKING_DIR}")
  message(FATAL_ERROR "Working directory does not exist: ${WORKING_DIR}")
endif()

set(_extra "")
if(EXTRA_ARGS)
  string(REPLACE "|" ";" _extra "${EXTRA_ARGS}")
endif()

# Create a clean output directory
if(EXISTS "${OUTPUT_DIR}")
  file(REMOVE_RECURSE "${OUTPUT_DIR}")
endif()
file(MAKE_DIRECTORY "${OUTPUT_DIR}")

message(STATUS "Running gtopt: ${GTOPT_BINARY}")
message(STATUS "  Input:  ${INPUT_FILE}")
message(STATUS "  Output: ${OUTPUT_DIR}")
message(STATUS "  CWD:    ${WORKING_DIR}")

# --write-out all keeps the golden-fixture contract intact across the
# master change of the default `write_out` from `OutputFlags::all` to
# `solution | dual` (commit a3b026a93).  The e2e cases under cases/<case>/
# output/ ship `*_cost.csv` reduced-cost files that validate_solution.py
# (file-existence check) and compare_csv.cmake both consume.  Forcing
# `all` here is the minimal, integration-test-only change; the default
# for end users and unit tests remains `solution | dual`.
#
# `deterministic_parallel=true`: the goldens pin one optimal vertex, and
# on a degenerate LP a multi-threaded opportunistic solve (CPLEX's gtopt
# default) picks a load-dependent one — exp_bat_4b_24's load_cost /
# generation_cost reduced costs flipped in loaded `ctest -j20` runs.
# Deterministic mode makes the solve independent of machine load.
execute_process(
  COMMAND "${GTOPT_BINARY}"
    "${INPUT_FILE}"
    --output-directory "${OUTPUT_DIR}"
    --write-out all
    --set solver_options.deterministic_parallel=true
    ${_extra}
    --quiet
  WORKING_DIRECTORY "${WORKING_DIR}"
  RESULT_VARIABLE exit_code
  OUTPUT_VARIABLE stdout
  ERROR_VARIABLE stderr
)

if(NOT exit_code EQUAL 0)
  # `--quiet` turns every log level off, so a failed run left neither the
  # reason nor the LP-only refusal below in stdout / stderr.  Run it once
  # more with the log on (failures only; a refused MIP stops at load).
  # Only its log is used: the test fails on the first exit code, so a
  # flaky failure is not hidden by a passing second run.
  execute_process(
    COMMAND "${GTOPT_BINARY}"
      "${INPUT_FILE}"
      --output-directory "${OUTPUT_DIR}"
      --write-out all
      --set solver_options.deterministic_parallel=true
      ${_extra}
    WORKING_DIRECTORY "${WORKING_DIR}"
    RESULT_VARIABLE _diag_exit_code
    OUTPUT_VARIABLE stdout
    ERROR_VARIABLE stderr
  )
endif()

if(NOT exit_code EQUAL 0)
  # A MIP case on an LP-only solver (CLP): gtopt refuses to relax the
  # integers and says so (LinearInterface::load_flat).  That is not a
  # failure of the case -- skip it (exit 77, SKIP_RETURN_CODE of the
  # e2e tests) and leave a marker so the validate / compare steps of the
  # same case skip too instead of failing on the missing output.
  string(FIND "${stdout}${stderr}" "is LP-only but the problem has" _lp_only)
  if(NOT _lp_only EQUAL -1)
    file(WRITE "${OUTPUT_DIR}/${GTOPT_E2E_SKIP_MARKER}"
      "MIP case: the LP-only solver cannot solve it\n")
    message(STATUS
      "SKIPPED: MIP case on an LP-only solver (pick a MIP-capable "
      "solver, e.g. GTOPT_SOLVER=highs, to run it)")
    cmake_language(EXIT 77)
  endif()
  message(FATAL_ERROR
    "gtopt exited with code ${exit_code}\n"
    "stdout: ${stdout}\n"
    "stderr: ${stderr}")
endif()

message(STATUS "gtopt completed successfully (exit code: ${exit_code})")

# --- Reassemble hive-sharded CSVs into flat files for e2e comparison ---
# gtopt writes CSV shards per scene, `<field>_s<N>.csv` with a `phase`
# column (output_partition = per_scene, the default), or per (scene,
# phase), `<field>_s<N>_p<M>.csv` (per_phase).  The e2e golden fixtures
# and the compare_csv validator expect a single flat `<field>.csv`; the
# validator keys the rows on (scenario, stage, block, uid) by column name,
# so the extra `phase` column of the per_scene shards is ignored and the
# goldens serve both layouts.  Walk the output tree and synthesise the
# flat file by concatenating all shards of the same stem (one header, then
# the data rows of every shard in sorted order).
file(GLOB_RECURSE _shards RELATIVE "${OUTPUT_DIR}"
  "${OUTPUT_DIR}/*_s[0-9]*.csv"
  "${OUTPUT_DIR}/*_s[0-9]*.csv.gz"
  "${OUTPUT_DIR}/*_s[0-9]*.csv.zst"
)

set(_stems_seen "")
foreach(_rel ${_shards})
  # Only shard names: `_s<N>` or `_s<N>_p<M>` right before the extension.
  if(NOT _rel MATCHES "_s[0-9]+(_p[0-9]+)?\\.csv(\\.(gz|zst))?$")
    continue()
  endif()
  # Strip the shard suffix and compression extension to recover the
  # canonical field stem: "Bus/balance_dual_s0_p0.csv" and
  # "Bus/balance_dual_s0.csv" → "Bus/balance_dual.csv".
  string(REGEX REPLACE
    "_s[0-9]+(_p[0-9]+)?(\\.csv(\\.(gz|zst))?)$" "\\2"
    _flat "${_rel}")
  if(_flat IN_LIST _stems_seen)
    continue()
  endif()
  list(APPEND _stems_seen "${_flat}")

  # Only reassemble plain CSV for now — compressed variants are rarely
  # tested in golden fixtures.
  if(NOT _flat MATCHES "\\.csv$")
    continue()
  endif()

  # Collect every shard belonging to this stem.
  get_filename_component(_dir "${_rel}" DIRECTORY)
  get_filename_component(_stem "${_flat}" NAME_WE)
  file(GLOB _stem_shards
    "${OUTPUT_DIR}/${_dir}/${_stem}_s[0-9]*.csv")
  list(FILTER _stem_shards INCLUDE
    REGEX "/${_stem}_s[0-9]+(_p[0-9]+)?\\.csv$")
  list(SORT _stem_shards)

  set(_out "${OUTPUT_DIR}/${_flat}")
  set(_first TRUE)
  file(WRITE "${_out}" "")
  foreach(_shard ${_stem_shards})
    file(READ "${_shard}" _content)
    if(_first)
      file(APPEND "${_out}" "${_content}")
      set(_first FALSE)
    else()
      # Drop the header line of subsequent shards.  Not with
      # `string(REGEX REPLACE "^[^\n]*\n" ...)`: CMake re-anchors `^` after
      # each replacement, so that strips EVERY line and the flat file kept
      # only the first shard's rows (multi-phase SDDP outputs lost phases
      # 2..N).
      string(FIND "${_content}" "\n" _nl)
      if(_nl GREATER_EQUAL 0)
        math(EXPR _body_start "${_nl} + 1")
        string(SUBSTRING "${_content}" ${_body_start} -1 _content_body)
        file(APPEND "${_out}" "${_content_body}")
      endif()
    endif()
  endforeach()
endforeach()
