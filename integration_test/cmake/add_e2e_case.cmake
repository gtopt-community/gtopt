#[=======================================================================[.rst:
AddE2ECase
----------

Provides the ``add_e2e_case`` function for registering end-to-end
integration tests that exercise the gtopt executable against reference
case directories.

Each case directory (under ``CASES_DIR``) must contain:

* A system JSON input file.
* An ``output/`` subdirectory with the expected CSV results.  A case of
  this repository without it fails the configure unless it is listed
  (with a reason) in ``integration_test/e2e_no_golden.txt``.
* Optionally, ``output_<solver>/`` directories with solver-specific
  expected results for cases with degenerate LP solutions (where
  different solvers produce equally-valid but numerically different
  primal solutions).

The function creates the following CTest tests for every registered case:

1. **e2e_<case>_solve** – runs the gtopt binary on the input.
2. **e2e_<case>_validate_solution** – checks solution structure / status.
3. **e2e_<case>_compare_<csv>** – compares each expected CSV against actual
   output (one test per file).

When ``GTOPT_SOLVER`` is set (environment, read at test time) and a
matching ``output_<solver>/`` directory exists, it must hold a golden for
every CSV in ``output/`` (compared ``--strict``); a missing one fails the
compare test unless listed in ``integration_test/golden_fallback.txt``.
Cases without ``output_<solver>/`` compare against ``output/``
(non-strict).  See ``compare_csv.cmake``.

A MIP case run on an LP-only solver (``GTOPT_SOLVER=clp``) is reported
as **skipped**, not failed: gtopt refuses to relax the integers, and
``run_gtopt.cmake`` turns that refusal into exit code 77 plus a marker
that the validate / compare steps of the case honour.

Required variables (must be set before ``include(AddE2ECase)``):

``CASES_DIR``
  Path to the top-level cases directory.

``CMAKE_SCRIPTS_DIR``
  Path to the directory containing ``run_gtopt.cmake``,
  ``validate_solution.cmake`` and ``compare_csv.cmake``.

Example
^^^^^^^

.. code-block:: cmake

   set(CASES_DIR "${CMAKE_CURRENT_LIST_DIR}/../cases")
   set(CMAKE_SCRIPTS_DIR "${CMAKE_CURRENT_LIST_DIR}/cmake")
   include(AddE2ECase)
   add_e2e_case(c0 system_c0.json)

Pass ``CASE_DIR <dir>`` to read the case from ``<dir>`` instead of
``${CASES_DIR}/<case>`` (e.g. a case of the external case repository
found with ``gtopt_find_external_case``).

Pass ``BOTH_LP_MODES`` when the goldens hold reduced costs or duals of
columns that ``lp_reduction`` leaves out (a solar unit at night).  The
goldens are then checked with ``--no-lp-reduction``, and the tests
``e2e_<case>_reduced_*`` run the default (reduced) LP against the
objective and the ``*_sol`` files.

#]=======================================================================]

include_guard(GLOBAL)

# Sets @p out_var TRUE when @p case_name is listed in
# integration_test/e2e_no_golden.txt (allowed to have no output/ dir).
function(_gtopt_e2e_no_golden_allowed case_name out_var)
  set(_list "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../e2e_no_golden.txt")
  set(_found FALSE)
  if(EXISTS "${_list}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_list}")
    file(STRINGS "${_list}" _lines)
    foreach(_line IN LISTS _lines)
      string(REGEX REPLACE "#.*$" "" _line "${_line}")
      string(STRIP "${_line}" _line)
      if(_line STREQUAL case_name)
        set(_found TRUE)
        break()
      endif()
    endforeach()
  endif()
  set(${out_var} ${_found} PARENT_SCOPE)
endfunction()

function(add_e2e_case case_name system_json)
  cmake_parse_arguments(ARG "BOTH_LP_MODES" "CASE_DIR" "LABELS" ${ARGN})

  # Resolve the gtopt binary reference.  Prefer GTOPT_EXECUTABLE_FILE (may
  # be a genex like $<TARGET_FILE:gtoptStandalone> or a literal path);
  # fall back to GTOPT_EXECUTABLE_TARGET or ${PROJECT_NAME} for callers
  # that still rely on the old contract.
  if(NOT DEFINED GTOPT_EXECUTABLE_FILE)
    if(NOT DEFINED GTOPT_EXECUTABLE_TARGET)
      set(GTOPT_EXECUTABLE_TARGET "${PROJECT_NAME}")
    endif()
    set(GTOPT_EXECUTABLE_FILE "$<TARGET_FILE:${GTOPT_EXECUTABLE_TARGET}>")
  endif()
  if(ARG_CASE_DIR)
    set(case_dir "${ARG_CASE_DIR}")
  else()
    set(case_dir "${CASES_DIR}/${case_name}")
  endif()
  set(input_file "${case_dir}/${system_json}")
  set(expected_dir "${case_dir}/output")
  set(test_output "${CMAKE_CURRENT_BINARY_DIR}/test_output/${case_name}")

  if(NOT EXISTS "${input_file}")
    message(WARNING "Skipping e2e case '${case_name}': input file not found: ${input_file}")
    return()
  endif()

  if(NOT EXISTS "${expected_dir}")
    # A case of this repository without goldens never runs: fail unless
    # it is listed in integration_test/e2e_no_golden.txt (with a reason).
    # External cases (CASE_DIR) keep the warning.
    _gtopt_e2e_no_golden_allowed("${case_name}" _allowed)
    if(ARG_CASE_DIR OR _allowed)
      message(WARNING "Skipping e2e case '${case_name}': expected output dir not found: ${expected_dir}")
      return()
    endif()
    message(FATAL_ERROR
      "e2e case '${case_name}' has no expected output dir ${expected_dir}: "
      "generate its goldens, or list the case with a reason in "
      "integration_test/e2e_no_golden.txt")
  endif()

  set(lp_mode_args "")
  if(ARG_BOTH_LP_MODES)
    set(lp_mode_args "-DEXTRA_ARGS=--no-lp-reduction")
  endif()

  # Test 1: run gtopt on the case and produce output
  add_test(
    NAME e2e_${case_name}_solve
    COMMAND ${CMAKE_COMMAND}
      -DGTOPT_BINARY=${GTOPT_EXECUTABLE_FILE}
      -DINPUT_FILE=${input_file}
      -DOUTPUT_DIR=${test_output}
      -DWORKING_DIR=${case_dir}
      ${lp_mode_args}
      -P ${CMAKE_SCRIPTS_DIR}/run_gtopt.cmake
    WORKING_DIRECTORY "${case_dir}"
  )

  # Exit 77 = skipped: a MIP case on an LP-only solver (CLP) is skipped
  # by run_gtopt.cmake, and its validate / compare steps follow.
  set_tests_properties(e2e_${case_name}_solve PROPERTIES SKIP_RETURN_CODE 77)

  # Apply labels to solve test
  if(ARG_LABELS)
    set_tests_properties(e2e_${case_name}_solve PROPERTIES LABELS "${ARG_LABELS}")
  endif()

  # Test 2: validate the solution output structure and status.
  # Backed by `tools/validate_solution.py` — Python handles CSV
  # parsing, numeric checks, and quoted-field semantics correctly
  # (the prior `validate_solution.cmake` was lossy on obj_value=0
  # because CMake coerces "0" to false in boolean context).
  add_test(
    NAME e2e_${case_name}_validate_solution
    COMMAND ${Python3_EXECUTABLE}
      ${VALIDATE_SOLUTION_PY}
      --output-dir ${test_output}
      --expected-dir ${expected_dir}
  )
  set_tests_properties(e2e_${case_name}_validate_solution
    PROPERTIES DEPENDS e2e_${case_name}_solve SKIP_RETURN_CODE 77
  )
  if(ARG_LABELS)
    set_tests_properties(e2e_${case_name}_validate_solution
      PROPERTIES LABELS "${ARG_LABELS}")
  endif()

  # Test 3: compare each expected CSV file against actual output
  # Use solver-specific golden files when available
  # A golden >= 4 KiB is committed as <csv>.zst (docs/input-data.md):
  # its test keeps the logical <csv> name (compare_csv.cmake resolves it).
  file(GLOB_RECURSE expected_csvs
    RELATIVE "${expected_dir}"
    "${expected_dir}/*.csv"
    "${expected_dir}/*.csv.zst"
    "${expected_dir}/*.csv.gz"
  )
  list(TRANSFORM expected_csvs REPLACE "\\.csv\\.(zst|gz)$" ".csv")
  list(REMOVE_DUPLICATES expected_csvs)

  foreach(csv_file ${expected_csvs})
    string(REPLACE "/" "_" test_suffix "${csv_file}")
    string(REPLACE ".csv" "" test_suffix "${test_suffix}")
    add_test(
      NAME e2e_${case_name}_compare_${test_suffix}
      COMMAND ${CMAKE_COMMAND}
        -DACTUAL_FILE=${test_output}/${csv_file}
        -DEXPECTED_FILE=${expected_dir}/${csv_file}
        -DCASE_DIR=${case_dir}
        -DCSV_REL_PATH=${csv_file}
        -P ${CMAKE_SCRIPTS_DIR}/compare_csv.cmake
    )
    set_tests_properties(e2e_${case_name}_compare_${test_suffix}
      PROPERTIES DEPENDS e2e_${case_name}_solve SKIP_RETURN_CODE 77
    )
    if(ARG_LABELS)
      set_tests_properties(e2e_${case_name}_compare_${test_suffix}
        PROPERTIES LABELS "${ARG_LABELS}")
    endif()
  endforeach()

  if(NOT ARG_BOTH_LP_MODES)
    return()
  endif()

  # The default (reduced) LP: same objective and solution.
  set(reduced_output "${test_output}_reduced")
  add_test(
    NAME e2e_${case_name}_reduced_solve
    COMMAND ${CMAKE_COMMAND}
      -DGTOPT_BINARY=${GTOPT_EXECUTABLE_FILE}
      -DINPUT_FILE=${input_file}
      -DOUTPUT_DIR=${reduced_output}
      -DWORKING_DIR=${case_dir}
      -DEXTRA_ARGS=--lp-reduction
      -P ${CMAKE_SCRIPTS_DIR}/run_gtopt.cmake
    WORKING_DIRECTORY "${case_dir}"
  )
  set_tests_properties(e2e_${case_name}_reduced_solve
    PROPERTIES SKIP_RETURN_CODE 77 LABELS "${ARG_LABELS}")
  foreach(csv_file ${expected_csvs})
    if(NOT csv_file MATCHES "(^solution|_sol(_s[0-9]+)?)\\.csv$")
      continue()
    endif()
    string(REPLACE "/" "_" test_suffix "${csv_file}")
    string(REPLACE ".csv" "" test_suffix "${test_suffix}")
    add_test(
      NAME e2e_${case_name}_reduced_compare_${test_suffix}
      COMMAND ${CMAKE_COMMAND}
        -DACTUAL_FILE=${reduced_output}/${csv_file}
        -DEXPECTED_FILE=${expected_dir}/${csv_file}
        -DCASE_DIR=${case_dir}
        -DCSV_REL_PATH=${csv_file}
        -P ${CMAKE_SCRIPTS_DIR}/compare_csv.cmake
    )
    set_tests_properties(e2e_${case_name}_reduced_compare_${test_suffix}
      PROPERTIES DEPENDS e2e_${case_name}_reduced_solve SKIP_RETURN_CODE 77
                 LABELS "${ARG_LABELS}")
  endforeach()
endfunction()
