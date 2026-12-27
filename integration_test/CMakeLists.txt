cmake_minimum_required(VERSION 3.31.6)

# LANGUAGES NONE — defer the C++ compiler probe.  In external-binary mode
# (the common case) this sub-project compiles nothing, so requiring a working
# clang/gcc at configure time would be pure friction.  enable_language(CXX)
# is called below only if we fall through to the self-contained fallback.
project(gtoptIntegrationTest LANGUAGES NONE)

# ---- Shared cmake module path ----
list(APPEND CMAKE_MODULE_PATH
     "${CMAKE_CURRENT_LIST_DIR}/../cmake_local"
     "${CMAKE_CURRENT_LIST_DIR}/../cmake"
)

# ---- Label policy ----
# `slow` marks a test that takes MORE THAN 60 s on a dev host; the fast
# gate (`ctest -LE "slow|diag|heavy|perf|solver_matrix"`) skips it.  A
# test of seconds is never `slow`: the corpus runs (`solver_corpus`,
# `solver_corpus_matrix_fast`), the fuzz replays (`fuzz`), the plugin
# matrix (`solver_plugins`) and the other topic labels all belong to the
# fast gate.  When a long test guards something the fast gate must see,
# add a reduced variant (a smaller network, fewer days / blocks / runs)
# without `slow` next to it (reserve_market_ieee57 for
# slow_reserve_market_ieee118*, three of the 18 sddp_hydro_3phase_fs_*
# runs).  Measure before labelling (Testing/Temporary/CTestCostData.txt).

# ---- Build defaults (language-agnostic) ----
include(BuildTypeDefault)

# ---- Options ----
option(ENABLE_TEST_COVERAGE "Enable test coverage instrumentation" OFF)

# Absolute path to a prebuilt gtopt binary.  When non-empty, the gtopt
# library and standalone sources are NOT compiled in this build tree — the
# CTest cases invoke the external binary directly.  If left empty the
# resolver below tries $ENV{GTOPT_BIN} and the conventional
# ../build/standalone/gtopt location before falling back to a local build.
set(GTOPT_BINARY "" CACHE FILEPATH
    "Absolute path to a prebuilt gtopt binary (auto-detected if empty)")

# ---- Resolve the gtopt binary to drive the tests ----
# Precedence (first hit wins):
#   1. GTOPT_BINARY explicitly set via -D or cache.
#   2. Target 'gtoptStandalone' already defined (e.g. when included from
#      all/CMakeLists.txt alongside standalone/).
#   3. Auto-detection: $ENV{GTOPT_BIN}, then ../build/standalone/gtopt
#      relative to this directory.
#   4. Self-contained fallback: compile the standalone sources into this
#      build tree so the sub-project remains usable from a fresh checkout.
#
# GTOPT_EXECUTABLE_FILE is consumed by add_e2e_case()/add_sddp_case() and
# resolves to either a generator expression ($<TARGET_FILE:...>) or a
# literal absolute path, transparently substituted into add_test() commands.
set(_gtopt_mode "")

if(GTOPT_BINARY)
  if(NOT EXISTS "${GTOPT_BINARY}")
    message(FATAL_ERROR
      "GTOPT_BINARY is set but does not exist: ${GTOPT_BINARY}")
  endif()
  set(GTOPT_EXECUTABLE_FILE "${GTOPT_BINARY}")
  set(_gtopt_mode "explicit")
elseif(TARGET gtoptStandalone)
  set(GTOPT_EXECUTABLE_TARGET gtoptStandalone)
  set(GTOPT_EXECUTABLE_FILE "$<TARGET_FILE:${GTOPT_EXECUTABLE_TARGET}>")
  set(_gtopt_mode "in-tree target")
else()
  # Auto-detection.
  set(_gtopt_candidates "")
  if(DEFINED ENV{GTOPT_BIN})
    list(APPEND _gtopt_candidates "$ENV{GTOPT_BIN}")
  endif()
  list(APPEND _gtopt_candidates
       "${CMAKE_CURRENT_LIST_DIR}/../build/standalone/gtopt")

  foreach(_c IN LISTS _gtopt_candidates)
    if(EXISTS "${_c}" AND NOT IS_DIRECTORY "${_c}")
      get_filename_component(GTOPT_BINARY "${_c}" REALPATH)
      set(GTOPT_EXECUTABLE_FILE "${GTOPT_BINARY}")
      set(_gtopt_mode "auto-detected")
      break()
    endif()
  endforeach()
  unset(_gtopt_candidates)
endif()

if(_gtopt_mode STREQUAL "explicit")
  message(STATUS
    "Integration tests: using explicit GTOPT_BINARY=${GTOPT_BINARY}")
elseif(_gtopt_mode STREQUAL "in-tree target")
  message(STATUS
    "Integration tests: reusing in-tree gtoptStandalone target "
    "(no recompilation)")
elseif(_gtopt_mode STREQUAL "auto-detected")
  message(STATUS
    "Integration tests: auto-detected prebuilt gtopt at ${GTOPT_BINARY} "
    "(pass -DGTOPT_BINARY=/other/path to override, or remove the file to "
    "force a local build)")
else()
  # Self-contained fallback — compile everything here.
  message(STATUS
    "Integration tests: no prebuilt gtopt found — compiling the binary "
    "in this build tree")

  enable_language(CXX)
  include(CxxStandard)
  include(Ccache)
  include(FastLinker)
  include(CompilerCheck)
  include("${CMAKE_CURRENT_LIST_DIR}/../cmake/tools.cmake")

  option(CPM_USE_LOCAL_PACKAGES "Try find_package first" ON)
  include("${CMAKE_CURRENT_LIST_DIR}/../cmake/CPM.cmake")
  if(NOT TARGET gtopt::gtopt)
    CPMAddPackage(NAME gtopt SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/..")
  endif()

  include(ClangFormat)

  file(GLOB sources CONFIGURE_DEPENDS
       "${CMAKE_CURRENT_LIST_DIR}/../standalone/source/[a-zA-Z]*.cpp"
  )
  add_executable(${PROJECT_NAME} ${sources})
  set_target_properties(${PROJECT_NAME} PROPERTIES OUTPUT_NAME "gtopt")

  target_link_libraries(
    ${PROJECT_NAME}
    gtopt::gtopt
  )

  set(GTOPT_EXECUTABLE_TARGET ${PROJECT_NAME})
  set(GTOPT_EXECUTABLE_FILE "$<TARGET_FILE:${GTOPT_EXECUTABLE_TARGET}>")

  include(Coverage)
  if(ENABLE_TEST_COVERAGE)
    target_enable_coverage(${PROJECT_NAME})
    if(TARGET gtopt)
      target_enable_coverage(gtopt PRIVATE)
    endif()
    if(TARGET gtopt_core)
      target_enable_coverage(gtopt_core PRIVATE)
    endif()
  endif()
endif()

unset(_gtopt_mode)

# ---- Ensure solver plugins are rebuilt before running tests ----
# Only meaningful when we have an in-tree target to hang dependencies on.
# In external/auto-detected mode the plugins live next to GTOPT_BINARY and
# are managed by the build that produced it.
if(DEFINED GTOPT_EXECUTABLE_TARGET)
  include(GtoptPlugin)
  gtopt_require_solver_plugins(${GTOPT_EXECUTABLE_TARGET})
endif()

# ---- Testing ----
enable_testing()
include(TestParallelism)
include(TestPrivateTmpdir)
include(TestHermeticPython)
include(TestSanitizerEnv)
include(TestThreadCap)

set(CASES_DIR "${CMAKE_CURRENT_LIST_DIR}/../cases")
set(CMAKE_SCRIPTS_DIR "${CMAKE_CURRENT_LIST_DIR}/cmake")

# Locate the Python validator (`tools/validate_solution.py`) plus a
# Python interpreter to drive it.  Both are consumed by
# `add_e2e_case()` for the `e2e_<case>_validate_solution` test step.
set(VALIDATE_SOLUTION_PY
    "${CMAKE_CURRENT_LIST_DIR}/../tools/validate_solution.py")
if(NOT EXISTS "${VALIDATE_SOLUTION_PY}")
  message(FATAL_ERROR
    "tools/validate_solution.py not found at: ${VALIDATE_SOLUTION_PY}")
endif()
# The validators import pandas / pyarrow / numpy: pick an interpreter that
# has them (venv first) instead of whichever python3 is first on PATH.
include(${CMAKE_SCRIPTS_DIR}/SelectTestPython.cmake)
gtopt_select_test_python()
find_package(Python3 REQUIRED COMPONENTS Interpreter)

include(${CMAKE_SCRIPTS_DIR}/add_e2e_case.cmake)
include(${CMAKE_SCRIPTS_DIR}/add_sddp_case.cmake)
include(${CMAKE_SCRIPTS_DIR}/add_expected_values_case.cmake)

# ---- Pandapower detection ----
# Locate gtopt_compare (installed binary, source tree, or any Python with
# pandapower) for running pandapower comparison tests.
include(${CMAKE_SCRIPTS_DIR}/FindPandapower.cmake)
include(${CMAKE_SCRIPTS_DIR}/add_pandapower_comparison.cmake)

# ---- Options ----
option(GTOPT_SLOW_TESTS "Register slow integration tests (case_2y)" OFF)
# N-1 transmission expansion cases (tep_n1_*): off until N-1 in expansion
# exists (roadmap Phase 3); also gates their --lp-only case tests.  The
# N-1 MVP rejects expansion candidates with contingency_mode, so with ON
# the 12 tests of the *_n1 variants (e2e_n1_{garver_fixed_n1,
# garver_redisp_n1,garver_redisp_n1_corrective,sc_n1}_{solve,check} and
# case_lp_only_tep_n1_*_{garver_fixed_n1,garver_redisp_n1,
# garver_redisp_n1_corrective,sc_n1}) fail by design until Phase 3.
option(GTOPT_N1_TEP_TESTS
  "Register the N-1 transmission-expansion cases (tep_n1_*). They need N-1 in expansion (roadmap Phase 3): until it lands the binary rejects expansion candidates with contingency_mode and the 12 *_n1 tests (e2e_n1_*_solve/check, case_lp_only_tep_n1_*) fail by design. Leave OFF" OFF)

# ---- Committed cases still build with the current gtopt ----
# One `gtopt --lp-only` test per planning JSON under cases/ and
# scripts/cases/ (label `cases`), so a case left in a stale schema fails
# CI instead of rotting.  Regenerate a failing case with its converter
# (see the case README / <tool>_state.json) rather than hand-editing it.
include(${CMAKE_SCRIPTS_DIR}/add_case_lp_only.cmake)
add_case_lp_only_tests(case_lp_only "${CASES_DIR}")
add_case_lp_only_tests(script_case_lp_only
  "${CMAKE_CURRENT_LIST_DIR}/../scripts/cases")

# ---- LP fingerprint goldens (level 1) ----
# One `fingerprint_golden_<case>` test per case of
# integration_test/fingerprints/cases.json: `gtopt --lp-only` and the
# structural fingerprint of every (scene, phase) against the committed
# golden.  Regenerate after an intended formulation change with
#   python tools/fingerprint_goldens.py update [CASE ...]
# The level-2 (value digest) check runs in the nightly full run.
set(_fp_root "${CMAKE_CURRENT_LIST_DIR}/fingerprints")
file(READ "${_fp_root}/cases.json" _fp_spec)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${_fp_root}/cases.json")
string(JSON _fp_cases GET "${_fp_spec}" cases)
string(JSON _fp_n LENGTH "${_fp_cases}")
math(EXPR _fp_last "${_fp_n} - 1")
foreach(_i RANGE ${_fp_last})
  string(JSON _fp_name MEMBER "${_fp_cases}" ${_i})
  add_test(
    NAME fingerprint_golden_${_fp_name}
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_LIST_DIR}/../tools/fingerprint_goldens.py"
            check ${_fp_name} --level 1 --gtopt "${GTOPT_EXECUTABLE_FILE}")
  set_tests_properties(fingerprint_golden_${_fp_name} PROPERTIES
    LABELS "fingerprint;integration" TIMEOUT 600)
  set_property(TEST fingerprint_golden_${_fp_name} APPEND PROPERTY
    ENVIRONMENT "PYTHONPATH=${CMAKE_CURRENT_LIST_DIR}/../scripts")
endforeach()

# Large study cases (gtopt_case_2y*, cen_long_term_1y, the CEN PLP/PCP
# sources, ...) are not shipped with gtopt; they live in the case
# repository gtopt-cases (<country>/<application>/<case>/).  Point
# GTOPT_CASES_DIR (CMake cache variable, or environment variable at
# configure time) at a checkout of it -- tools/get_cases.sh clones it at
# the commit pinned in tools/cases.lock.  Tests whose case is missing are
# not registered.
set(GTOPT_CASES_DIR "$ENV{GTOPT_CASES_DIR}" CACHE PATH
    "Checkout of the gtopt-cases case repository; empty = skip")

# gtopt_find_external_case(<out_var> <relpath>)
#   Sets <out_var> to ${GTOPT_CASES_DIR}/<relpath> when it exists.  For
#   checkouts where GTOPT_CASES_DIR points at an application folder
#   (e.g. <repo>/chile/medium_long_term) the last path component is also
#   tried directly below it.  Empty when not found.
function(gtopt_find_external_case out_var relpath)
  set(_found "")
  if(GTOPT_CASES_DIR)
    get_filename_component(_leaf "${relpath}" NAME)
    foreach(_c "${GTOPT_CASES_DIR}/${relpath}" "${GTOPT_CASES_DIR}/${_leaf}")
      if(IS_DIRECTORY "${_c}")
        set(_found "${_c}")
        break()
      endif()
    endforeach()
  endif()
  set(${out_var} "${_found}" PARENT_SCOPE)
endfunction()

# ---- Small-case solver corpus (test/fixtures/solver_corpus) ----
# Every corpus case with the default solver ($GTOPT_TEST_SOLVERS, else
# $GTOPT_SOLVER, else gtopt's priority default) through the real binary
# and its solver plugin.  A recorded known failure is XFAIL; a fixed one
# is XPASS and fails the test until its meta.json is updated.  cuOpt runs
# only on GPU hosts; MPS cases (solved by the solvers' own CLIs) need
# --native and are skipped here.  Full case x solver matrix:
#   gtopt_check_solvers --corpus --solver all  (docs/solver-corpus.md)
add_test(NAME solver_corpus
  COMMAND ${Python3_EXECUTABLE} -m gtopt_check_solvers
    --gtopt-bin "${GTOPT_EXECUTABLE_FILE}"
    --corpus "${CMAKE_CURRENT_LIST_DIR}/../test/fixtures/solver_corpus"
    --no-color
  WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/../scripts")
set_tests_properties(solver_corpus PROPERTIES
  LABELS "solver_corpus;integration" TIMEOUT 1800)
set_property(TEST solver_corpus APPEND PROPERTY
  ENVIRONMENT "PYTHONPATH=${CMAKE_CURRENT_LIST_DIR}/../scripts")

# The tiny corpus cases on EVERY available solver plugin (`--solver all`),
# through the real binary: the fast gate's plugin matrix.  Only cases that
# solve in well under a second per run (gtopt LP/MIP cases of 9 to 125
# columns x 24-96 blocks).  The interrupt-latency MIP
# (highs_mip_interrupt_inner_lp: a 30k-iteration root LP stopped at 8 s)
# and the external MPS ones (cuopt_mip_*: 100k rows, a known cuOpt hang)
# stay in `solver_corpus` and the nightly matrix.  --kill-after caps a run
# that hangs (outcome `stall`, a failure); --stall-seconds only flags a
# slow one.  Estimate: 5 cases x the host's solvers (6 on a dev host,
# clp skips the 3 MIPs) = 27 runs x 0.3-0.6 s, about 10-20 s.
add_test(NAME solver_corpus_matrix_fast
  COMMAND ${Python3_EXECUTABLE} -m gtopt_check_solvers
    --gtopt-bin "${GTOPT_EXECUTABLE_FILE}"
    --corpus "${CMAKE_CURRENT_LIST_DIR}/../test/fixtures/solver_corpus"
    --solver all
    --case cuopt_barrier_interior_ieee_9b
    --case cuopt_barrier_interior_ieee_14b
    --case mip_ieee_24b_tep
    --case mip_uc_small
    --case mip_uc_daily_breaks
    --stall-seconds 10
    --kill-after 60
    --no-color
  WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/../scripts")
set_tests_properties(solver_corpus_matrix_fast PROPERTIES
  LABELS "solver_corpus;solver_plugins;integration" TIMEOUT 600)
set_property(TEST solver_corpus_matrix_fast APPEND PROPERTY
  ENVIRONMENT "PYTHONPATH=${CMAKE_CURRENT_LIST_DIR}/../scripts")

# ---- CLI: --version ----
# `gtopt --version` prints the version, then the git revision it was built
# from unless the build is exactly the release tag: "1.1.0" or
# "1.2.0-dev (v1.1.0-23-g0123456789ab)".  The formatting rules themselves
# are unit-tested in test/source/test_build_info.cpp.  A second line gives
# the effective solver-plugin check mode and its source, e.g.
# "plugin check: error (compiled default)", a third the effective
# security-check profile (full | light; never the install-marker path),
# e.g. "security checks: light (auto: no install marker;
# --security-checks full to force)", a fourth the default kappa mode,
# e.g. "kappa mode: exact (from $GTOPT_KAPPA_MODE; compiled default:
# auto=off)", and a fifth the built-in defaults file, e.g.
# "defaults file: <prefix>/share/gtopt/gtopt-defaults.conf (schema 1,
# sha256 <hex>, verified)".  Then the "LP solver libraries:" block: one
# line per solver of the open-source plugins it opens unprobed (highs, and
# clp / cbc of the OSI plugin; never a commercial one), each with the
# library's own description, and a closing hint to `gtopt --solvers`
# (#1120).  Plugin-load logs never reach stdout ("unknown" must
# not appear anywhere, stderr included).
add_test(NAME cli_version COMMAND ${GTOPT_EXECUTABLE_FILE} --version)
set_tests_properties(
  cli_version
  PROPERTIES
    PASS_REGULAR_EXPRESSION
    "^[0-9]+\\.[0-9]+\\.[0-9]+(-[0-9A-Za-z.]+)?( \\([^)]+\\))?\nplugin check: (error|warning) \\([^)]+\\)\nsecurity checks: (full|light) \\([^)\n]+\\)\nkappa mode: (off|estimate|exact) \\([^)]+\\)\ndefaults file: [^\n]+ \\(schema [0-9]+, sha256 [0-9a-f]+, (verified|NOT verified)\\)\nLP solver libraries:\n(  (highs|clp|cbc) +[^\n]+\n)+  \\(run `gtopt --solvers` for all solver libraries\\)\n$"
    FAIL_REGULAR_EXPRESSION "unknown"
)

# ---- Signals and graceful stop (gtopt/signal_manager.hpp) ----
# Each scenario fork/execs the real binary on a small case (HiGHS) and
# sends it signals: SIGTERM save-and-stop with hot-start-loadable cuts,
# SIGINT twice, Ctrl-Z / SIGCONT, SIGUSR1 checkpoint, a closed stdout
# pipe, SIGTERM during a MIP and `--signal-handling os`.
foreach(_sig_scn sddp_sigterm sigint_twice tstp_cont usr1_checkpoint
                 pipe_head mip_sigterm os_mode)
  add_test(NAME signals_${_sig_scn}
    COMMAND ${Python3_EXECUTABLE}
      "${CMAKE_CURRENT_SOURCE_DIR}/signals/signal_e2e.py"
      --gtopt "${GTOPT_EXECUTABLE_FILE}" --cases "${CASES_DIR}"
      --work "${CMAKE_CURRENT_BINARY_DIR}/signals_output/${_sig_scn}"
      --scenario ${_sig_scn})
  set_tests_properties(signals_${_sig_scn} PROPERTIES
    LABELS "signals;integration" TIMEOUT 600 SKIP_RETURN_CODE 77)
endforeach()

# ---- CLI front end: info commands, exit codes, output formats ----
# Each test runs the real binary through integration_test/cmake/
# run_cli_case.cmake in a fresh work directory (cwd) and checks the exit
# code, stdout/stderr and the files left behind.  The in-process
# counterpart (same code paths, captured streams) is
# test/source/test_gtopt_cli.cpp.
set(RUN_CLI_CASE "${CMAKE_SCRIPTS_DIR}/run_cli_case.cmake")

function(add_cli_test name)
  cmake_parse_arguments(A "" "EXIT;STDOUT;STDERR;NOT_STDOUT;LOG;NOT_LOG;INPUT_NAME;INPUT_CONTENT"
                        "ARGS;FILES;NO_FILES" ${ARGN})
  if(NOT DEFINED A_EXIT)
    set(A_EXIT 0)
  endif()
  list(JOIN A_ARGS "|" _args)
  list(JOIN A_FILES "|" _files)
  list(JOIN A_NO_FILES "|" _no_files)
  set(_defs
    "-DGTOPT_BINARY=${GTOPT_EXECUTABLE_FILE}"
    "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/cli_output/${name}"
    "-DCLI_ARGS=${_args}"
    "-DEXPECT_EXIT=${A_EXIT}")
  if(_files)
    list(APPEND _defs "-DEXPECT_FILES=${_files}")
  endif()
  if(_no_files)
    list(APPEND _defs "-DEXPECT_NO_FILES=${_no_files}")
  endif()
  foreach(_kv STDOUT:STDOUT_REGEX STDERR:STDERR_REGEX
              NOT_STDOUT:NOT_STDOUT_REGEX LOG:LOG_REGEX
              NOT_LOG:NOT_LOG_REGEX INPUT_NAME:INPUT_NAME
              INPUT_CONTENT:INPUT_CONTENT)
    string(REPLACE ":" ";" _kv "${_kv}")
    list(GET _kv 0 _k)
    list(GET _kv 1 _var)
    if(DEFINED A_${_k})
      list(APPEND _defs "-D${_var}=${A_${_k}}")
    endif()
  endforeach()
  add_test(NAME cli_${name}
           COMMAND ${CMAKE_COMMAND} ${_defs} -P "${RUN_CLI_CASE}")
  set_tests_properties(cli_${name} PROPERTIES LABELS "cli;e2e" TIMEOUT 300)
endfunction()

set(_ieee4 "${CASES_DIR}/ieee_4b_ori/ieee_4b_ori.json")

# Informational sub-commands (no planning file).
add_cli_test(help ARGS --help STDOUT "--lp-only.*Examples.*Outputs")
add_cli_test(unknown_flag ARGS --definitely-not-a-flag EXIT 2
             STDOUT "^ERROR: ")
add_cli_test(bad_typed_value ARGS --threads abc EXIT 2
             STDOUT "^ERROR: invalid value 'abc' for option '--threads'")
add_cli_test(list_dialects ARGS --list-dialects
             STDOUT "^# canonical.*# [0-9]+ rows [(]")
add_cli_test(list_dialects_unknown ARGS --list-dialects no_such_dialect
             EXIT 1 STDERR "unknown dialect 'no_such_dialect'")
add_cli_test(json_schema ARGS --json-schema STDOUT "\"properties\"")
add_cli_test(json_schema_unknown ARGS --json-schema no_such_schema EXIT 1)
add_cli_test(solvers ARGS --solvers STDOUT "Available LP solvers:")
add_cli_test(check_solvers_unknown ARGS --check-solvers no_such_solver
             EXIT 1 STDERR "solver 'no_such_solver' not available")

# Input errors map to exit code 2.
add_cli_test(missing_file ARGS does_not_exist.json --quiet EXIT 2)
add_cli_test(invalid_json ARGS broken.json --quiet EXIT 2
             INPUT_NAME broken.json INPUT_CONTENT "{ \"system\": { \"bus_array\": ")

# Real runs on ieee_4b_ori.
add_cli_test(ieee4_lp_only
             ARGS "${_ieee4}" --lp-only --quiet --output-directory out
             FILES out/gtopt_state.json out/README.md)
add_cli_test(ieee4_csv
             ARGS "${_ieee4}" --quiet --output-directory out
                  --output-format csv --output-compression uncompressed
                  --json-file merged.json
             FILES out/solution.csv out/Generator/generation_sol*.csv
                   out/Bus/balance_dual*.csv merged.json)
add_cli_test(ieee4_parquet_stats
             ARGS "${_ieee4}" --quiet --output-directory out
                  --output-format parquet --stats
             FILES out/solution.csv out/Generator/generation_sol*.parquet)
add_cli_test(ieee4_single_bus
             ARGS "${_ieee4}" --quiet --output-directory out
                  --set model_options.use_single_bus=true
                  --output-format csv
             FILES out/solution.csv)
# No --quiet and stdout is a pipe: logs are redirected to
# <output>/logs/gtopt_N.log (the non-interactive branch of the CLI).
add_cli_test(ieee4_log_file
             ARGS "${_ieee4}" --output-directory out
                  --trace-log "@WORK_DIR@/trace.log"
             NOT_STDOUT "starting gtopt"
             FILES out/logs/gtopt_*.log trace*.log out/solution.csv)

# ---- Load-time bound-consistency check ----
# bound_check_4b carries an out-of-service unit with a PLP-style pmin
# schedule (g_thermal_1) and a must-run unit whose pmin exceeds its
# capacity (uc_g_thermal_2).  Strict (default): both named, exit 2,
# no LP built.  Warn: reported, the LP is built (--lp-only).
set(_bc4b "${CMAKE_CURRENT_LIST_DIR}/cases/bound_check_4b/bound_check_4b.json")
# Errors go to stderr; the pre-solve snapshot (gtopt_state.json, written
# right before the LP build) must not exist after a strict rejection.
add_cli_test(bound_check_4b_strict
             ARGS "${_bc4b}" --lp-only --output-directory out
             EXIT 2
             STDERR "Bound check: Generator 'g_thermal_1' [(]uid 3[)]: Generator.pmin > Generator.pmax.*Bound check: Commitment 'uc_g_thermal_2' [(]uid 2[)]: Commitment.pmin > effective Generator pmax.*bound check failed with"
             NO_FILES out/gtopt_state.json)
add_cli_test(bound_check_4b_warn
             ARGS "${_bc4b}" --lp-only --output-directory out
                  --set sanity_options.bound_check=warn
             FILES out/gtopt_state.json)
add_cli_test(bound_check_4b_off
             ARGS "${_bc4b}" --lp-only --output-directory out
                  --set sanity_options.bound_check=off
             FILES out/gtopt_state.json)

# ---- Scene exchangeability from the input (#1006) ----
# exch_input_3s: three scenes with different inflows, the same three
# backward apertures in every phase -> one exchange group, one_phi
# accepted, and the cut oracle (cut_audit_oracle = full) finds no invalid
# shared cut.  exch_input_3s_bad: scene 3's stage-3 inflow changed in a
# deshielo (hydro_dependent) phase, where the apertures keep each scene's
# own inflow -> two groups; one_phi is kept as requested (owner decision,
# #1006: an approximation, PLP-like) with a validation warning naming the
# field, the scenes and the phase.
set(_exch3 "${CMAKE_CURRENT_LIST_DIR}/cases/exch_input_3s")
add_cli_test(exch_input_3s_one_phi
             ARGS "${_exch3}/exch_input_3s.json" --output-directory out
             LOG "Exchangeability [(]input[)]: 3 scene[(]s[)] in 1 group.*the input check found the scenes exchangeable.*SDDP cut oracle [[]i[0-9]+[]]: [1-9][0-9]* row[(]s[)] checked, 0 violation"
             NOT_LOG "SDDP cut oracle [[]i[0-9]+[]]: [0-9]+ row[(]s[)] checked, [1-9][0-9]* violation"
             FILES out/solution.csv)
add_cli_test(exch_input_3s_bad
             ARGS "${_exch3}/exch_input_3s_bad.json" --lp-only
                  --output-directory out
             LOG "[[]warning[]] Validation: cut_sharing_mode = one_phi: the scenes are not all exchangeable [(]2 groups.*one_phi is kept as requested.*scene 3 vs scene 1 [(]group 0[)]: phase 3: phase 3 stage 3 block 3 [(]deshielo.*Flow 'inflow' [(]uid 1[)][.]discharge [[]inline[]] = 9 vs 5"
             FILES out/gtopt_state.json)
# Same bad case under exchangeable: accepted, two groups.
add_cli_test(exch_input_3s_bad_exchangeable
             ARGS "${_exch3}/exch_input_3s_bad.json" --lp-only
                  --output-directory out
                  --set sddp_options.cut_sharing_mode=exchangeable
             LOG "Exchangeability [(]input[)]: 3 scene[(]s[)] in 2 group[(]s[)] [[]0 0 1[]]"
             FILES out/gtopt_state.json)

# ---- Unchargeable battery close ----
# BAT starts with eini 50 MWh, a standing loss and pmax_charge = 0 in
# stage 1: the default efin == eini close is infeasible.  Strict bound
# check: named, exit 2, no LP.  auto_relax_unchargeable_close or an
# explicit Battery.cycle_close = le: solves.
set(_cc1b "${CMAKE_CURRENT_LIST_DIR}/cases/cycle_close_1b")
add_cli_test(cycle_close_1b_strict
             ARGS "${_cc1b}/cycle_close_1b.json" --output-directory out
             EXIT 2
             STDERR "Bound check: Battery 'BAT' [(]uid 1[)]: storage_close efin == eini infeasible at stage 1.*Battery.eini 50"
             NO_FILES out/gtopt_state.json)
add_cli_test(cycle_close_1b_auto
             ARGS "${_cc1b}/cycle_close_1b.json" --output-directory out
                  --set model_options.auto_relax_unchargeable_close=true
             FILES out/solution.csv)
add_cli_test(cycle_close_1b_le
             ARGS "${_cc1b}/cycle_close_1b_le.json" --output-directory out
             FILES out/solution.csv)

# One inversion injected into an existing case (ieee_9b, g2 pmin above
# its pmax): rejected at load time; the clean case passes.
add_test(NAME bound_check_inject_ieee_9b
         COMMAND ${CMAKE_COMMAND}
                 -DGTOPT_BINARY=${GTOPT_EXECUTABLE_FILE}
                 -DCASE_JSON=${CASES_DIR}/ieee_9b/ieee_9b.json
                 -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/bound_check_inject_ieee_9b
                 -DGEN_INDEX=1 -DPMIN=350 -DEXPECT_NAME=g2
                 -P ${CMAKE_SCRIPTS_DIR}/run_bound_check_inject.cmake)
set_tests_properties(bound_check_inject_ieee_9b
                     PROPERTIES LABELS "integration;e2e" TIMEOUT 300)

# ---- Register e2e test cases ----
# To add a new case, place it under cases/<name>/ with a system JSON file and
# an output/ directory containing the expected CSV results, then add a line:
#   add_e2e_case(<name> <system_json>)
# To also compare against pandapower, add:
#   add_pandapower_comparison(<name>)

add_e2e_case(c0 system_c0.json)
add_e2e_case(c1 system_c1.json)
add_e2e_case(ieee_9b ieee_9b.json)
add_e2e_case(ieee_14b ieee_14b.json BOTH_LP_MODES)
add_e2e_case(ieee_9b_ori ieee_9b_ori.json)
add_e2e_case(ieee_14b_ori ieee_14b_ori.json)
add_e2e_case(ieee_4b_ori ieee_4b_ori.json)
add_e2e_case(pst_3bus pst_3bus.json)
add_e2e_case(tie_double_4b tie_double_4b.json)
add_e2e_case(s1b s1b.json)
add_e2e_case(s1b_fail_segments s1b_fail_segments.json)
add_e2e_case(bat_4b bat_4b.json BOTH_LP_MODES)
add_e2e_case(ieee30b ieee30b.json)
add_e2e_case(ieee_57b ieee_57b.json)
add_e2e_case(bat_4b_24 bat_4b_24.json BOTH_LP_MODES)
# bat_4b_24 with the opt-in battery throughput cost battery_cost_eps =
# 0.1 $/MWh on charge and discharge (default 0, off).
add_e2e_case(bat_4b_24_eps bat_4b_24_eps.json BOTH_LP_MODES)
# bat_4b_24 with model_options.battery_flow_mode = single: same objective
# and LMPs as the split model (non-negative prices, exact relaxation).
add_e2e_case(bat_4b_24_single bat_4b_24_single.json
  BOTH_LP_MODES CASE_DIR "${CASES_DIR}/bat_4b_24/single")
# Single-flow battery (battery_flow_mode, Al Taha & Bitar 2024): both modes
# at positive prices (same optimum) and with three negative-price blocks
# (single spills 9 MWh/block, split burns via simultaneity).  See
# cases/bat_single_flow/README.md.
add_e2e_case(bat_single_flow bat_single_flow.json)
add_e2e_case(bat_single_flow_split bat_single_flow_split.json
  CASE_DIR "${CASES_DIR}/bat_single_flow/split")
add_e2e_case(bat_single_flow_neg bat_single_flow_neg.json
  CASE_DIR "${CASES_DIR}/bat_single_flow/negative")
add_e2e_case(bat_single_flow_neg_split bat_single_flow_neg_split.json
  CASE_DIR "${CASES_DIR}/bat_single_flow/negative_split")
# battery_spill_check = error turns the negative-price spill into a failed
# run whose message names the battery and the option.
add_cli_test(bat_single_flow_spill_error
             ARGS "${CASES_DIR}/bat_single_flow/negative/bat_single_flow_neg.json"
                  --output-directory out
                  --set model_options.battery_spill_check=error
             EXIT 3
             STDERR "Battery 'bess' [(]uid 1[)]: single-flow relaxation spills energy in 3 block[(]s[)].*battery_spill_check = error")
# Large tier: IEEE 118 + 10 BESS over 168 h (cases/bat_single_flow_118,
# generated by make_case.py).  split and single must reach the same
# objective (positive prices) with no spill; the LP size reduction is
# printed.  Two LPs, about 15 s: fast gate (not `slow`).
add_test(NAME e2e_bat_single_flow_118_split_vs_single
  COMMAND ${CMAKE_COMMAND}
    -DGTOPT_BINARY=${GTOPT_EXECUTABLE_FILE}
    -DINPUT_FILE=${CASES_DIR}/bat_single_flow_118/bat_single_flow_118.json
    -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/test_output/bat_single_flow_118
    -DREL_TOL=1e-7
    -DPYTHON=${Python3_EXECUTABLE}
    -P ${CMAKE_SCRIPTS_DIR}/compare_battery_flow_modes.cmake)
set_tests_properties(e2e_bat_single_flow_118_split_vs_single PROPERTIES
  LABELS "battery;integration" TIMEOUT 1800)
add_e2e_case(exp_gen_4b exp_gen_4b.json)
add_e2e_case(exp_bat_4b exp_bat_4b.json)
add_e2e_case(exp_bat_4b_24 exp_bat_4b_24.json)
# Per-candidate private rate (overnight_capcost + wacc): the 7 % large
# block beats the 9 % small modules.  See cases/invest_wacc_2c/README.md.
add_e2e_case(invest_wacc_2c invest_wacc_2c.json)
# DataCenter load shifting into free solar and cheap gas hours (firm
# share + daily energy window).  See cases/datacenter_shift_1b/README.md.
add_e2e_case(datacenter_shift_1b datacenter_shift_1b.json)
# LinDistFlow distribution feeder (squared voltages, reactive flows).
add_e2e_case(ldf_tiny ldf_tiny.json)
# LinDistFlow Phase 3: reconfiguration, replacement alternatives, capacitors.
add_e2e_case(ldf_vad3 ldf_vad3.json)
# Sistema Mediano de Aysén reconstructed from public data
# (cases/aysen_sea/README.md).  The DC-equivalent variant (23 buses, AC
# check of every block) solves in under a second; the mixed DC /
# LinDistFlow variant (2 891 buses, 22 blocks) takes about 4 minutes
# with HiGHS, so it is registered with GTOPT_SLOW_TESTS only.
add_e2e_case(aysen_sea_dc aysen_sea_dc.json
             CASE_DIR "${CASES_DIR}/aysen_sea/dc_equiv")
if(GTOPT_SLOW_TESTS)
  add_e2e_case(aysen_sea aysen_sea.json.zst LABELS "slow;lindistflow")
  # The solve is not time-limited (no timeouts on compute): TIMEOUT 0
  # lifts CTest's default limit.
  if(TEST e2e_aysen_sea_solve)
    set_tests_properties(e2e_aysen_sea_solve PROPERTIES TIMEOUT 0)
  endif()
endif()
# Baran & Wu 33-bus loss-minimum reconfiguration (MATPOWER case33bw,
# BSD-3-Clause): the MIP opens the published switches 7, 9, 14, 32, 37.
# See cases/ldf_recon33bw/README.md.
add_e2e_case(ldf_recon33bw ldf_recon33bw.json)
# LinDistFlow brought to the AC point by the in-process SLP
# (ldf_ac_check = slp).  See cases/ldf_ac_slp/README.md.
add_e2e_case(ldf_ac_slp ldf_ac_slp.json)
# Reduced IEEE European LV Test Feeder (IEEE DataPort 0d2n-j565, CC BY
# 4.0), phase-decoupled LinDistFlow at minutes 1, 566 and 1440; the
# OpenDSS reference is in the case dir.  See cases/eulv116_ldf/README.md.
add_e2e_case(eulv116_ldf eulv116_ldf.json)
# The same feeder under the coupled three-phase LinDistFlow
# (ldf_phase_model = coupled, internal #1158): max |dV| against the
# committed OpenDSS reference <= 2e-3 p.u.  See
# cases/eulv116_ldf3ph/README.md.
add_test(NAME eulv116_ldf3ph_vs_opendss
  COMMAND ${Python3_EXECUTABLE}
    "${CASES_DIR}/eulv116_ldf3ph/check_opendss.py"
    --gtopt "${GTOPT_EXECUTABLE_FILE}" --tol 0.002)
set_tests_properties(eulv116_ldf3ph_vs_opendss PROPERTIES
  LABELS "integration;lindistflow" TIMEOUT 600)
# TSO-DSO flexibility sweep, Baran & Wu 33-bus with the 24 h PV / load of
# IEEE DataPort bphb-a466 (CC BY 4.0): the max-export direction.  See
# cases/flex33bw/README.md.
add_e2e_case(flex33bw flex33bw.json)
# Integrated T&D expansion, 36-node system of Munoz-Delgado et al. (IEEE
# TSG 2021), reduced to 12 operating conditions: mixed DC/LinDistFlow,
# disjunctive candidate KVL, feeder replacements, radiality, budget.
# See cases/itdep36_c1/README.md.
add_e2e_case(itdep36_c1 itdep36_c1.json)
# Whole-system AC check of the mixed DC + LinDistFlow model
# (ac_check_lindistflow = system, #797): one AC power flow of the
# Garver transmission (100 kV, DC zone) and both 10 kV LinDistFlow systems
# per block, the slack at the transmission reference n1.  Without it no
# AC check covers the case (ldf_ac_check finds no reference voltage).
# 11 of the 12 blocks converge; block 3 has no AC solution at the lossless
# LP dispatch (Newton collapses at n6, 0.68 p.u., from every cold start)
# and is reported AC-infeasible.
add_test(
  NAME e2e_itdep36_c1_ac_system
  COMMAND ${CMAKE_COMMAND}
    -DGTOPT_BINARY=${GTOPT_EXECUTABLE_FILE}
    -DINPUT_FILE=${CASES_DIR}/itdep36_c1/itdep36_c1.json
    -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/test_output/itdep36_c1_ac_system
    "-DEXTRA_ARGS=--set|model_options.ac_check=report|--set|model_options.ac_check_lindistflow=system|--set|model_options.ac_check_blocks=all"
    "-DPATTERN=AC check (report): 11/12 block(s) converged"
    -P ${CMAKE_SCRIPTS_DIR}/check_log_contains.cmake
)
set_tests_properties(e2e_itdep36_c1_ac_system PROPERTIES
  TIMEOUT 300
  LABELS "e2e")
# DC Kirchhoff expansion (Garver 6-bus, two stages) checked by an AC power
# flow on every block (model_options.ac_check = report).  See
# cases/ac_check_garver/README.md.
add_e2e_case(ac_check_garver ac_check_garver.json)
# The same network with fixed lines rated by smax (MVA): overloads are
# against ratings, and one block has no AC solution (reported
# AC-infeasible).  See cases/ac_check_garver_smax/README.md.
add_e2e_case(ac_check_garver_smax ac_check_garver_smax.json)
# The same plan derated with soft voltage rows: deficits invest in
# switched reactive support (ac_check_reactive_invest) and every block
# ends in the 0.95-1.05 band.  See cases/ac_check_garver_qinv/README.md.
add_e2e_case(ac_check_garver_qinv ac_check_garver_qinv.json)
# One reserve zone with active, reactive and fault-level (SCR) requirements
# served by a generator, a capacitor bank, a condenser candidate and a
# grid-forming battery (no AC check).  See cases/reserve_ac_support/README.md.
add_e2e_case(reserve_ac_support reserve_ac_support.json)
# Reactive requirement calibrated from the AC check (ac_check_calibrate =
# voltage): Garver with switched banks and a condenser candidate, the
# Rahmani & Rashidinejad 2009 Test-2 plan, and a stressed IEEE 118 with
# zonal requirements.  See each case's README.md.
add_e2e_case(ac_check_garver_calibrate ac_check_garver_calibrate.json)
add_e2e_case(ac_reactive_garver_rr2009 ac_reactive_garver_rr2009.json)
add_e2e_case(ac_check_ieee118_calibrate ac_check_ieee118_calibrate.json)
# Fixed O&M of an expansion candidate charged with its annuity: the
# price pays annuity + fixed O&M.  See cases/invest_fom_1c/README.md.
add_e2e_case(invest_fom_1c invest_fom_1c.json)
# Social CVaR planner (model_options.risk_measure = cvar): three load
# scenarios; risk aversion buys more peaker capacity.  LP and MIP.  See
# cases/invest_cvar_1b/README.md.
# LNG tank with contracted + integer spot cargoes and an annual cap (a
# MIP: HiGHS / CPLEX); hand solution in cases/lng_spot_1b/README.md.
# The split of the gas burn between stages 2 and 3 is degenerate, so only
# the prices, duals, cargoes and vent are compared.
add_e2e_case(lng_spot_1b lng_spot_1b.json)
# LNG cargo landing at the stage start (delivery_mode: arrival) with the
# hard room bound.  Tank-fed plants cost only their non-fuel VOM (the gas
# is paid on the ship): the gas is used first (lng_room_2s: burnt in
# stage 1 although it is worth more in stage 2); what the plants cannot
# take goes out by the terminal's surplus_mode (hard / reroute / flare),
# never by a penalty.  Hand solutions in
# cases/lng_room_2s/README.md (toy) and cases/lng_bog_room_2w/README.md
# (160 000 m3 terminal, BOG 0.1 %/day, heel, 150 000 m3 cargo, burn
# route only).
add_e2e_case(lng_room_2s lng_room_2s.json)
add_e2e_case(lng_bog_room_2w lng_bog_room_2w.json)
# Cargo reroute (surplus_mode: reroute): the cargo the plants cannot use
# is sold for its net-back (diversion_value, required; a revenue, never a
# negative price): lng_diversion_2s (toy) and lng_bog_divert_2w
# (terminal).  Hand solutions in the READMEs.
add_e2e_case(lng_diversion_2s lng_diversion_2s.json)
add_e2e_case(lng_bog_divert_2w lng_bog_divert_2w.json)
# The same terminal with the gas-side flare (surplus_mode: flare, at the
# terminal GasNode): the flare binds at its BOG / upset capacity
# (12 km3/h) and the burn takes the rest; bus price 0 USD/MWh
# (curtailed renewables), never negative.
add_e2e_case(lng_bog_flare_2w lng_bog_flare_2w.json)
# The gas-side flare (surplus_mode: flare at the terminal GasNode; O&M
# cost only, CO2/CH4 reported, not priced) takes the gas a 30 MW plant
# cannot burn before the ship; hand solution in
# cases/lng_flare_2s/README.md.
add_e2e_case(lng_flare_2s lng_flare_2s.json)
# LNG tank attached to a gas network (LngTerminal.gas_node): the
# send-out is a GasNode injection that drains the tank; the network use
# makes the ship room, nothing is flared.  Hand solution in
# cases/lng_gasnode_2n/README.md.
add_e2e_case(lng_gasnode_2n lng_gasnode_2n.json)
# Gas-backed up reserve of an LNG-fed unit (reserve_sustain_hours): the
# reserve price rises to the peaker bid once the tank is empty.  See
# cases/lng_reserve_1b/README.md.
add_e2e_case(lng_reserve_1b lng_reserve_1b.json)
# Two LNG-fed units on their own heat-rate curves (no-load fuel +
# segments, use_generator_fuel_curve): the less efficient unit is
# part-loaded to hold the reserve (a MIP).  See
# cases/lng_heat_curve_2u/README.md.
add_e2e_case(lng_heat_curve_2u lng_heat_curve_2u.json)
add_e2e_case(invest_cvar_1b invest_cvar_lp.json)
add_e2e_case(invest_cvar_1b_mip invest_cvar_mip.json
  CASE_DIR "${CASES_DIR}/invest_cvar_1b/mip")
# Battery at a negative price, store shorter than the block (Prat et al.
# 2025, Corollary 2): the LP charges and discharges at once (flagged by
# battery_simultaneity_check -> Battery/simultaneous*_sol), the energy
# envelope, the MIP commitment and the single mode binary reach the
# exclusive optimum.  Closed forms in cases/bat_negative_price/README.md.
add_e2e_case(bat_negative_price bat_negative_price.json)
add_e2e_case(bat_negative_price_env bat_negative_price_env.json
  CASE_DIR "${CASES_DIR}/bat_negative_price/energy_envelope")
add_e2e_case(bat_negative_price_mip bat_negative_price_mip.json
  CASE_DIR "${CASES_DIR}/bat_negative_price/mip")
# Same exclusive optimum with ONE mode binary per block (Battery.mode_binary).
add_e2e_case(bat_negative_price_mode bat_negative_price_mode.json
  CASE_DIR "${CASES_DIR}/bat_negative_price/mode_binary")

# Plant-level ramp (Plant.ramp_up / ramp_down on the member sum) and a
# battery charged only by its co-located PV (Battery.charge_source);
# hand optimum 6700 $ in cases/plant_ramp/README.md.
add_e2e_case(plant_ramp plant_ramp.json)

# Decoupled ``Line.loss_envelope`` (rating 100 MW, tmax 1000 MW) with
# demand forcing flow to 0.5x / 3x / 8x the envelope on a
# tangent_signed_flow line and a bidirectional line.  Pins that the
# envelope never caps the flow (no demand failure) and that losses past
# it stay quadratic (R*f^2/V^2 within the 2.8 % overflow-ladder error).
# See cases/line_loss_envelope/README.md.
add_e2e_case(line_loss_envelope line_loss_envelope.json)

# KVL triangle whose congested line drives an idle bus to a negative
# price (-30 $/MWh, all-positive costs).  The lossy line at that bus has
# a decoupled loss envelope with 10x headroom; a loss_thermal_cost above
# the incentive keeps its loss physical instead of burning up to
# R*tmax^2/V^2.  See
# cases/line_loss_overflow_sink/README.md.
add_e2e_case(line_loss_overflow_sink line_loss_overflow_sink.json)

# line_thermal_limit_mode on MATPOWER/pandapower case9 (line 5-6 limited
# to 80 %, tangent_signed_flow losses): `flow` lets the sending-end power
# exceed the rating by half the loss, `sending` holds it at the rating
# (the pandapower AC-OPF current limit), `full` sits below it.  See
# cases/ieee9b_line_limit/README.md.
foreach(_mode flow sending full)
  add_e2e_case(ieee9b_line_limit_${_mode} ieee9b_line_limit.json
    CASE_DIR "${CASES_DIR}/ieee9b_line_limit/${_mode}")
endforeach()

# tangent_signed_flow lower-bound rows on the same case9 network (line
# 5-6 congested, K = 8): tangent placements midpoint / rating / minimax
# and the secant / centered PWLs (line_losses_pwl).  See
# cases/ieee9b_tsf_lower_bound/README.md.
foreach(_variant midpoint rating minimax secant centered)
  add_e2e_case(ieee9b_tsf_lower_bound_${_variant} ieee9b_tsf_lower_bound.json
    CASE_DIR "${CASES_DIR}/ieee9b_tsf_lower_bound/${_variant}")
endforeach()

# Large tier of line_losses_pwl: loss level and LMP accuracy of the
# secant / centered PWLs (K = 8) on the rated MATPOWER IEEE 118 / 300
# against an AC-OPF reference (public literature data, see
# cases/line_loss_accuracy_ieee/README.md).  Two single-block LPs per
# case, seconds: fast gate (not `slow`).
foreach(_case case118 case300)
  add_test(NAME line_loss_accuracy_${_case}
    COMMAND ${Python3_EXECUTABLE}
      "${CMAKE_CURRENT_SOURCE_DIR}/cases/line_loss_accuracy_ieee/check_loss_accuracy.py"
      --gtopt "${GTOPT_EXECUTABLE_FILE}" --case ${_case})
  set_tests_properties(line_loss_accuracy_${_case} PROPERTIES
    LABELS "integration;line_losses" TIMEOUT 600)
endforeach()

# Two-bus congested lossy line: the line limit dual, the LMP split into
# loss and congestion parts, and the transmission tolls (Chilean
# ingreso tarifario / peaje, FTR congestion rent) under a lossless model
# and `flow` / `sending` / `full`.  See cases/line_limit_tolls/README.md.
foreach(_mode lossless flow sending full)
  add_e2e_case(line_limit_tolls_${_mode} line_limit_tolls.json
    CASE_DIR "${CASES_DIR}/line_limit_tolls/${_mode}")
endforeach()

# Nonanticipative global DecisionVariable (an LNG cargo decided before the
# hydrology is known): two hydrology scenes merged into one extensive-form
# LP, per-scenario reservoir state, output split back per scene.
add_e2e_case(dv_nonanticipative dv_nonanticipative.json)

# CEN SSCC reserve models (formulation §5.9 / §5.17): max-of-planes CPF
# requirement with the exogenous (default) and the PLEXOS-compat
# endogenous load term (zero vs negative curtailment-hour prices),
# contingency + inertia + commitment-dependent inertia credit, and
# CPF/CSF/CTF with shared headroom, cold CTF and a two-sided BESS.
# Golden values agree across HiGHS, CLP and CBC.
add_e2e_case(reserve_cpf_planes reserve_cpf_planes.json)
add_e2e_case(reserve_cpf_planes_endogenous
             reserve_cpf_planes_endogenous.json)
add_e2e_case(reserve_cpf_contingency_inertia
             reserve_cpf_contingency_inertia.json)
add_e2e_case(reserve_sscc_full reserve_sscc_full.json)
# Multi-bus, 2-day chronological case with relaxed commitment: CPF
# (dynamic planes + inertia + contingency), CSF (eq sense), CTF (cold
# offline offer), an InertiaZone with a commitment credit and a BESS
# with capped CPF and CSF provisions.
add_e2e_case(reserve_sscc_multiday reserve_sscc_multiday.json)
# The same case with the Commitment operation wear adders
# (startup_wear_cost, wear_hour_cost, wear_load_cost < 0 on coal).
add_e2e_case(reserve_sscc_wear reserve_sscc_wear.json)
# Configuration commitment (Commitment.members): one CCGT with a diesel
# and an LNG variant, ONE integer status; the unit changes fuel while on
# without a start-up (cases/uc_configuration/README.md).
add_e2e_case(uc_configuration uc_configuration.json)
# Reserve market (ReserveMarket): a synthetic 4-bus day with a BESS and
# an offer book, cleared under both bidder-priority rules, each with and
# without the stage-2 pay-as-bid settlement (cases/rm_4b_hard/README.md).
add_e2e_case(rm_4b_hard rm_4b_hard.json LABELS "reserve_market")
add_e2e_case(rm_4b_hard_nosettle rm_4b_hard_nosettle.json
             LABELS "reserve_market")
add_e2e_case(rm_4b_cap rm_4b_cap.json LABELS "reserve_market")
add_e2e_case(rm_4b_cap_nosettle rm_4b_cap_nosettle.json
             LABELS "reserve_market")
# The same four cases with the book, its offers and an operator delta
# sealed (encrypted) to a throw-away operator key: public outputs equal
# the goldens, sentinel prices appear in no plaintext file or log, the
# sealed audit decrypts (docs/security/encrypted-inputs.md).
foreach(_rm rm_4b_hard rm_4b_hard_nosettle rm_4b_cap rm_4b_cap_nosettle)
  add_test(NAME e2e_${_rm}_sealed
    COMMAND ${Python3_EXECUTABLE}
      "${CMAKE_CURRENT_LIST_DIR}/../tools/check_sealed_reserve_market.py"
      --gtopt "${GTOPT_EXECUTABLE_FILE}"
      --case-json "${CMAKE_CURRENT_LIST_DIR}/../cases/${_rm}/${_rm}.json"
      --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/sealed")
  set_tests_properties(e2e_${_rm}_sealed PROPERTIES
    LABELS "reserve_market;sealed" TIMEOUT 600 SKIP_RETURN_CODE 77)
endforeach()
# Reduced tier: the same synthetic market layer and checks on IEEE 57
# (7 units, 3 commitments).  It is still a MIP whose bound HiGHS proves
# slowly (the optimum is found early; the time goes to the bound), so
# the tier runs on CPLEX (GTOPT_SOLVER pinned; skip 77 without the plugin):
# one day in the fast gate, two days with a per-day book `slow`.
add_test(NAME reserve_market_ieee57
  COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_LIST_DIR}/../tools/check_reserve_market_ieee118.py"
    --gtopt "${GTOPT_EXECUTABLE_FILE}"
    --base "${CMAKE_CURRENT_LIST_DIR}/../cases/ieee_57b/ieee_57b.json"
    --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/reserve_market_ieee57")
set_tests_properties(reserve_market_ieee57 PROPERTIES
  LABELS "reserve_market;integration" TIMEOUT 600 SKIP_RETURN_CODE 77
  ENVIRONMENT "GTOPT_SOLVER=cplex")
add_test(NAME slow_reserve_market_ieee57_days
  COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_LIST_DIR}/../tools/check_reserve_market_ieee118.py"
    --gtopt "${GTOPT_EXECUTABLE_FILE}"
    --base "${CMAKE_CURRENT_LIST_DIR}/../cases/ieee_57b/ieee_57b.json"
    --days 2
    --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/reserve_market_ieee57_days")
set_tests_properties(slow_reserve_market_ieee57_days PROPERTIES
  LABELS "slow;reserve_market;integration" TIMEOUT 1200 SKIP_RETURN_CODE 77
  ENVIRONMENT "GTOPT_SOLVER=cplex")
# Large tier: a synthetic reserve-market day on IEEE 118 (24 h, CEN rule
# profile, both clearing rules, settlement on).  MIP: CPLEX only; the
# script skips (77) without the CPLEX plugin or when GTOPT_SOLVER names
# another solver (GTOPT_LARGE_MIP_ANY_SOLVER=1 forces it).
add_test(NAME slow_reserve_market_ieee118
  COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_LIST_DIR}/../tools/check_reserve_market_ieee118.py"
    --gtopt "${GTOPT_EXECUTABLE_FILE}"
    --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/reserve_market_ieee118")
set_tests_properties(slow_reserve_market_ieee118 PROPERTIES
  LABELS "slow;reserve_market" TIMEOUT 3600 SKIP_RETURN_CODE 77)
# The same on three days with a different (day-scoped) book per day.
add_test(NAME slow_reserve_market_ieee118_days
  COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_LIST_DIR}/../tools/check_reserve_market_ieee118.py"
    --gtopt "${GTOPT_EXECUTABLE_FILE}" --days 3
    --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/reserve_market_ieee118_days")
set_tests_properties(slow_reserve_market_ieee118_days PROPERTIES
  LABELS "slow;reserve_market" TIMEOUT 3600 SKIP_RETURN_CODE 77)

# The same market day with the book sealed (encrypted) to an operator key.
add_test(NAME slow_reserve_market_ieee118_sealed
  COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_LIST_DIR}/../tools/check_sealed_reserve_market.py"
    --gtopt "${GTOPT_EXECUTABLE_FILE}" --ieee118
    --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/reserve_market_ieee118_sealed")
set_tests_properties(slow_reserve_market_ieee118_sealed PROPERTIES
  LABELS "slow;reserve_market;sealed" TIMEOUT 3600 SKIP_RETURN_CODE 77)
# The same checks on a PCP day of the case repository that carries a
# ReserveMarket book (registered only when it exists).
gtopt_find_external_case(_pcp_rmkt
  "chile/daily_scheduling/pcp_reserve_market_day")
if(_pcp_rmkt)
  add_test(NAME slow_reserve_market_pcp_day
    COMMAND ${Python3_EXECUTABLE}
      "${CMAKE_CURRENT_LIST_DIR}/../tools/check_reserve_market_ieee118.py"
      --gtopt "${GTOPT_EXECUTABLE_FILE}"
      --case-dir "${_pcp_rmkt}/case"
      --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/reserve_market_pcp")
  set_tests_properties(slow_reserve_market_pcp_day PROPERTIES
    LABELS "slow;reserve_market" TIMEOUT 3600 RUN_SERIAL TRUE
    SKIP_RETURN_CODE 77)
endif()
# The extended reserve model under SDDP (3 phases; reservoir + BESS SoC
# states) and a 2-level cascade with per-level reserve_shortage_cost.
# Goldens pin the converged objective / bounds and the reserve prices.
add_sddp_case(reserve_sddp_hydro_off reserve_sddp_hydro.json
  CASE_DIR reserve_sddp_hydro MAX_ITERATIONS 200 LOW_MEMORY off
  GOLDEN golden.json)
add_sddp_case(reserve_sddp_hydro_compress reserve_sddp_hydro.json
  CASE_DIR reserve_sddp_hydro MAX_ITERATIONS 200 LOW_MEMORY compress
  GOLDEN golden.json)
# #1077 "fase A": the exact box-dominance filter must leave the
# converged lower bound IDENTICAL (same golden pins lower_bound with
# abs 1e-3) while deleting dominated optimality cuts on the way.
add_sddp_case(reserve_sddp_hydro_dominance reserve_sddp_hydro.json
  CASE_DIR reserve_sddp_hydro MAX_ITERATIONS 200 LOW_MEMORY off
  EXTRA_SET "sddp_options.cut_filter_mode=dominance"
  GOLDEN golden.json)
# Same check with the sweep actually exercised: the plain case converges
# at iteration 6 — long before any cell crosses the default sweep
# threshold — so this variant forces 120 iterations (min_iterations) and
# lowers the threshold/interval; the filter must still leave the golden
# lower bound untouched while its per-sweep metrics land in the log.
add_sddp_case(reserve_sddp_hydro_dominance_sweep reserve_sddp_hydro.json
  CASE_DIR reserve_sddp_hydro MAX_ITERATIONS 200 LOW_MEMORY off
  EXTRA_SET "sddp_options.cut_filter_mode=dominance"
            "sddp_options.min_iterations=120"
            "sddp_options.cut_filter_interval=5"
            "sddp_options.cut_filter_min_cell_cuts=20"
  GOLDEN golden.json)
# Same sweep under LowMemoryMode::compress: the deletions must round-trip
# through the compressed-LP replay bookkeeping (`record_cut_deletion`),
# issue #1077 §3.7 risk 5.
add_sddp_case(reserve_sddp_hydro_compress_dominance_sweep
  reserve_sddp_hydro.json
  CASE_DIR reserve_sddp_hydro MAX_ITERATIONS 200 LOW_MEMORY compress
  EXTRA_SET "sddp_options.cut_filter_mode=dominance"
            "sddp_options.min_iterations=120"
            "sddp_options.cut_filter_interval=5"
            "sddp_options.cut_filter_min_cell_cuts=20"
  GOLDEN golden.json)
add_sddp_case(reserve_sddp_hydro_compress_dominance reserve_sddp_hydro.json
  CASE_DIR reserve_sddp_hydro MAX_ITERATIONS 200 LOW_MEMORY compress
  EXTRA_SET "sddp_options.cut_filter_mode=dominance"
  GOLDEN golden.json)
add_sddp_case(reserve_cascade_hydro reserve_cascade_hydro.json
  CASE_DIR reserve_cascade_hydro MAX_ITERATIONS 200
  GOLDEN golden.json)
# Benchmark: MATPOWER t_case30_userfcns (BSD-3) DC OPF with two
# overlapping fixed reserve zones and two interface-flow limits.  The
# reference (t_opf_userfcns.m) is R = [25 15 0 0 16.9 3.1], zone prices
# 2 / 3.5, reserve cost 179.05; see test_reserve_bench_matpower_case30.cpp.
add_e2e_case(matpower_case30_reserves matpower_case30_reserves.json)

# Hydro / thermal benchmarks derived from SDDP.jl reference examples
# (MIT-licensed, https://github.com/odow/SDDP.jl).  These cover the
# Reservoir / Waterway / Turbine / Junction cascade that the IEEE
# cases above do not exercise (those are network/dispatch-only).  The
# `test_hydro_thermal_benchmark.cpp` unit tests cover the same
# fixtures via in-code and inline-JSON construction; the e2e cases
# here cover the disk-loaded JSON + golden-CSV comparison path.
add_e2e_case(hydro_valley_sddpjl system_hydro_valley_sddpjl.json)
add_e2e_case(fast_hydro_thermal system_fast_hydro_thermal.json)
add_e2e_case(hydro_thermal_sddpjl system_hydro_thermal_sddpjl.json)

# Reservoir water value under spill (cases/reservoir_water_value/README.md):
# a full, spilling reservoir has water value 0 with a free exit and
# -cost/fcr when every exit is priced (spillway_cost, Junction.drain_cost,
# Waterway.fcost) or when stored volume is priced (ecost).  Values are
# derived by hand in expected.json and asserted with an explicit
# tolerance; the *_sddp variants check that SDDP (3 phases) reproduces the
# monolithic objective and the negative water values through its cuts.
foreach(_rwv spill_free spill_cost spill_cost_free_exit drain_cost
             waterway_fcost ecost spill_cost_sddp ecost_sddp)
  add_expected_values_case(rwv_${_rwv} ${_rwv}.json
    CASE_DIR reservoir_water_value LABELS "hydro")
endforeach()

# Waterway travel time (cases/water_travel_time/README.md): lag (integer
# and fractional tau), linear-reservoir buffer and the global switch off,
# hand-solved arrivals, transit volume and objective.  travel_periodic_*:
# the delay wrapped in periodic typical periods, SDDP == monolithic ==
# the chronological repetition (73500 USD), option off = instantaneous.
foreach(_wtt travel_off travel_lag travel_lag_frac travel_buffer
             travel_lag_sddp travel_buffer_sddp travel_turbine travel_spill
             travel_spill_sddp travel_periodic_sddp travel_periodic_mono
             travel_periodic_chrono travel_periodic_off)
  add_expected_values_case(wtt_${_wtt} ${_wtt}.json
    CASE_DIR water_travel_time LABELS "hydro")
endforeach()
# Hydro outflow ramp / daily band (cases/hydro_flow_ramp/README.md):
# Turbine.flow_ramp hard, soft, from initial_flow, option off, daily band.
foreach(_hfr ramp_none ramp_hard ramp_off ramp_soft ramp_initial band_hard)
  add_expected_values_case(flow_ramp_${_hfr} ${_hfr}.json
    CASE_DIR hydro_flow_ramp LABELS "hydro")
endforeach()
# Commitment.reserve_ramp_minutes (cases/uc_reserve_ramp/README.md): the
# hourly ramp and the reserve share the ramp of the delivery time.
foreach(_urr reserve_ramp_off reserve_ramp_tau5)
  add_expected_values_case(uc_${_urr} ${_urr}.json
    CASE_DIR uc_reserve_ramp LABELS "uc;reserves")
endforeach()
# Minimum up time by start type (cases/uc_min_up_by_type/README.md).
foreach(_umt hot_start cold_start online_cold)
  add_expected_values_case(uc_min_up_${_umt} ${_umt}.json
    CASE_DIR uc_min_up_by_type LABELS "uc")
endforeach()
# Machine shared by two combined-cycle configurations, Commitment.status_sum
# (cases/uc_machine_status/README.md).
foreach(_ums switch restart max_starts exclusive)
  add_expected_values_case(uc_machine_${_ums} ${_ums}.json
    CASE_DIR uc_machine_status LABELS "uc")
endforeach()
# ReserveProvision.output_min / output_max: reserve only inside an output
# range (cases/uc_reserve_output_range/README.md).
foreach(_uor output_range_off output_range_on output_range_load_blocks)
  add_expected_values_case(uc_reserve_${_uor} ${_uor}.json
    CASE_DIR uc_reserve_output_range LABELS "uc;reserves")
endforeach()
# Literature: Orero & Irving (1998) 4-reservoir cascade with 2/3/4 h
# delays (cases/water_travel_orero/README.md); objective vs an independent
# LP of the paper's lagged balance (tools/water_travel_orero.py).
foreach(_wto orero_lag orero_lag_q0 orero_nodelay orero_outlet orero_outlet_q0
             orero_periodic orero_periodic_outlet)
  add_expected_values_case(${_wto} ${_wto}.json
    CASE_DIR water_travel_orero LABELS "hydro")
endforeach()

# Cascade hydro + pumped storage + wind/PV, 24 h (IEEE DataPort ywev-jn88;
# cases/hydro_pumped_wpv_24h/README.md): minimum residual-load peak-valley
# via stage-scope DecisionVariables, unit forbidden (vibration) zones as
# binary DecisionVariables + UserConstraints.  Objectives from the
# independent scipy/HiGHS model reference_lp.py; fz_d4_* hand-solved.
# fz_d4_3h_native[_off]: the same zones as Commitment.prohibited_zones
# (same optimum as the recipe; _off = use_prohibited_zones false = LP);
# hp_full_fz_native: every unit zone of hp_full_fz in the native form.
foreach(_hp hp_full hp_full_nopump hp_lack hp_full_fz fz_d4_3h fz_d4_3h_lp
        hp_full_fz_native fz_d4_3h_native fz_d4_3h_native_off)
  add_expected_values_case(hpwpv_${_hp} ${_hp}.json
    CASE_DIR hydro_pumped_wpv_24h LABELS "hydro")
endforeach()

# LNG tube trailers in a power-gas distribution restoration (IEEE DataPort
# zda8-j670; cases/lng_trailer_pgds33_spot/README.md): 33-bus feeder, 20-node
# gas network, LNG stations with trailer cargoes as spot slots + a fleet
# budget (mobile routing simplified), repairs as active schedules.
# Objective and island sheddings from the independent reference_lp.py.
add_expected_values_case(lng_trailer_pgds33_spot lng_trailer_pgds33_spot.json
  CASE_DIR lng_trailer_pgds33_spot LABELS "gas")

# Regulation pond of a run-of-river plant (cases/regulation_pond/README.md):
# Turbine.regulation_volume as a daily-cycle storage with
# model_options.regulation_ponds = cyclic, hand-solved.
foreach(_rp pond_off pond_cyclic pond_below_threshold pond_cyclic_sddp)
  add_expected_values_case(rp_${_rp} ${_rp}.json
    CASE_DIR regulation_pond LABELS "hydro")
endforeach()
# Inflow-linked environmental flow (cases/hydro_thermal_eflow/README.md):
# SDDP.jl Hydro_thermal (finite 3-stage) with a river minimum release —
# none, Tennant fixed (soft), Waterway.fmin_rule clamp(0.8·Q, 0, 26/15)
# and Richter 0.8·Q.  Objectives from the independent extensive-form LP
# reference_lp.py (scipy/HiGHS).  eflow_fixed.json (hard Tennant floor) is
# infeasible in the dry hydrology by design and is not registered.
foreach(_ef none fixed_soft rule richter)
  add_expected_values_case(eflow_${_ef} eflow_${_ef}.json
    CASE_DIR hydro_thermal_eflow EXPECTED expected_values.json
    LABELS "hydro")
endforeach()
# SDDP variants: 3 scenes (first-stage inflow 0 / 3 / 10) + apertures
# {0, 3, 10} on every phase = the 3x3x3 hazard-decision tree, with
# fmin_rule re-evaluated per aperture.  cut_sharing none: the lower bound
# after 30 iterations (min_iterations = 30, no early stationary stop) is
# pinned to the tree value of reference_lp.py
# (golden_sddp_<v>.json, abs 1e-5); the upper bound is the scenes'
# own-path cost and is not compared.
foreach(_ef none fixed_soft rule richter)
  add_sddp_case(eflow_${_ef} eflow_${_ef}_sddp.json
    CASE_DIR hydro_thermal_eflow MAX_ITERATIONS 30
    GOLDEN golden_sddp_${_ef}.json
    LABELS "hydro")
endforeach()
# Brazilian hydro test systems (IEEE DataPort 8pp1-dq41, almeida2gtopt;
# cases/bra_hydro_sse2/README.md, cases/bra_hydro_ssp4/README.md): fixed-head
# two-stage SDDP (month 1, then months 2-12 per historical year).  LB = UB
# pinned to the independent extensive-form LP of reference_nlp.py --head
# fixed: SSE2 511.5697592 USD/yr, SSP4 195511.6467328 USD/yr.
foreach(_bra sse2 ssp4)
  add_sddp_case(bra_hydro_${_bra}_lp bra_hydro_${_bra}_lp_sddp.json
    CASE_DIR bra_hydro_${_bra} MAX_ITERATIONS 30 GOLDEN golden_sddp.json
    LABELS "hydro")
endforeach()
# emin ramp from eini (cases/emin_ramp_hydro_thermal/README.md): SDDP.jl
# Hydro_thermal (finite 3-stage) with the reservoir starting below emin
# under strict_storage_emin.  Without a ramp the LP is infeasible; with
# Reservoir.emin_ramp = from_eini (modes rate / inflow) the objective
# equals the independent reference LP (reference_lp.py), monolithic and
# SDDP with apertures.
foreach(_er rate inflow rate_sddp inflow_sddp)
  add_expected_values_case(emin_ramp_${_er} ${_er}.json
    CASE_DIR emin_ramp_hydro_thermal LABELS "hydro")
endforeach()
if(DEFINED GTOPT_EXECUTABLE_FILE
   AND EXISTS "${CASES_DIR}/emin_ramp_hydro_thermal/noramp.json")
  add_test(
    NAME e2e_emin_ramp_noramp_infeasible
    COMMAND ${CMAKE_COMMAND}
      -DGTOPT_BINARY=${GTOPT_EXECUTABLE_FILE}
      -DINPUT_FILE=${CASES_DIR}/emin_ramp_hydro_thermal/noramp.json
      -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/test_output/emin_ramp_noramp
      -DWORKING_DIR=${CASES_DIR}/emin_ramp_hydro_thermal
      -P ${CMAKE_SCRIPTS_DIR}/run_gtopt.cmake
    WORKING_DIRECTORY "${CASES_DIR}/emin_ramp_hydro_thermal")
  set_tests_properties(e2e_emin_ramp_noramp_infeasible
    PROPERTIES WILL_FAIL TRUE LABELS "hydro")
endif()
# Chilean regulated-price studies, small cases (HiGHS goldens; the large
# cases live in the case repository):
# - vad_synth31: `opendss2gtopt --study vad` (LP) on a synthetic 31-bus
#   feeder; built fractions and annuities of the reconductoring
#   candidates, substation energy, loss-price structure.
# - vad_atd1_f1: one synthetic área-típica feeder of
#   `opendss2gtopt-atd` (public CNE / SEC VAD 2020-2024 data), the MIP
#   on the LP shortlist; objective within the MIP gap, voltage band and
#   served energy.
# - pncp_sic2006_2m: the CNE OSE2000 database of the PNCP Oct-2006 (SIC)
#   through `ose2gtopt`, two months; objective and the bar-to-bar price
#   structure (balance_dual ratios to Polpaico 220).
# See each case's README.md.
add_expected_values_case(vad_synth31 vad_synth31.json
  CASE_DIR vad_synth31 LABELS "lindistflow")
add_expected_values_case(vad_atd1_f1 vad_atd1_f1.json
  CASE_DIR vad_atd1_f1 LABELS "lindistflow")
add_expected_values_case(pncp_sic2006_2m pncp_sic2006_2m.json
  CASE_DIR pncp_sic2006_2m LABELS "hydro")

# VolumeRight ecost once per stage (cases/volume_right_ecost/README.md):
# `ecost_mode = per_stage` (default) charges the stage-end stock once,
# PLP's FVol * EconInvernCosto (genpdmaule.f:529); `per_block` keeps the
# legacy charge on every block.
foreach(_vre per_stage per_block default)
  add_expected_values_case(vre_${_vre} ${_vre}.json
    CASE_DIR volume_right_ecost LABELS "hydro")
endforeach()

# PowerModels.jl case5_asym (cases/pm_case5_asym/README.md), branch angle
# limits widened to +-30 deg: lossless gtopt equals PowerModels'
# DCPPowerModel objective (rtol 1e-6) and piecewise losses (8 segments)
# with line_thermal_limit_mode = sending and the DCPLL loss side per branch
# approach DCPLLPowerModel (objective within the README tolerance).
# References: tools/powermodels_goldens/case5_asym_wide30.json.
foreach(_pm case5_asym_dc case5_asym_dcpll_sending)
  add_expected_values_case(pm_${_pm} ${_pm}.json
    CASE_DIR pm_case5_asym LABELS "line_losses")
endforeach()

# OSeMOSYS UTOPIA (cases/osemosys_utopia/README.md): the multi-carrier
# long-term expansion test model of OSeMOSYS_GNU_MathProg (Apache-2.0),
# converted by scripts/osemosys2gtopt.  The objective must equal the
# upstream 29446.86269 M$ (tests/test_gnu_mathprog.py) and the key
# activities / capacities the glpsol reference solution (reference/).
add_expected_values_case(osemosys_utopia osemosys_utopia.json
  CASE_DIR osemosys_utopia LABELS "carriers")

# OperatingMap stage 1 (internal #1147) on the vsk7 data-center case
# (cases/datacenter_planning_vsk7/README.md): `modes` reproduces the
# 8-mode `_map8` LP; `indexed` reads the real 1000-point ADS map through
# a PAMPL `table` and must equal `_map_indexed_ref` (per-block ratios
# computed by make_case.py) and `_map_indexed_pampl` (interp()).
foreach(_vsk map_modes8 map_indexed map_indexed_pampl map_indexed_ref)
  add_expected_values_case(vsk7_${_vsk} datacenter_planning_vsk7_${_vsk}.json
    CASE_DIR datacenter_planning_vsk7 LABELS "carriers")
endforeach()

# N-1 security-constrained dispatch (formulation §5.6 quater):
# literature cases and synthetic
# cases of the Chilean NTSyCS, checked against the independent reference
# of tools/n1_reference.py (numpy PTDF / angle copies + HiGHS; goldens
# written by tools/n1_cases.py).  Skipped (exit 77, tools/n1_gate.py)
# until the binary has model_options.contingency_mode.  n1_rts24 and
# tep_n1_binato register only after `python tools/n1_cases.py --fetch`
# wrote their JSON (source data not redistributed).
include(${CMAKE_SCRIPTS_DIR}/add_n1_cases.cmake)
foreach(_n1 n1_textbook n1_ieee14 n1_rts24 ntsycs_ste_15min
            ntsycs_erst_list ntsycs_double_circuit ntsycs_radial_island
            ntsycs_sd_replacement ntsycs_hard_soft)
  add_n1_case(${_n1})
endforeach()
# The skipped islanding contingency of radial_listed_skip is warned in
# the run log (contingency_islanding = skip).
if(TEST e2e_n1_radial_listed_skip_solve)
  add_test(
    NAME e2e_n1_radial_listed_skip_island_warning
    COMMAND ${Python3_EXECUTABLE}
      "${CMAKE_CURRENT_LIST_DIR}/../tools/n1_gate.py"
      --gtopt "${GTOPT_EXECUTABLE_FILE}" --
      ${CMAKE_COMMAND}
      -DGTOPT_BINARY=${GTOPT_EXECUTABLE_FILE}
      -DINPUT_FILE=${CASES_DIR}/ntsycs_radial_island/radial_listed_skip.json
      -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/test_output/n1_radial_listed_skip_log
      "-DPATTERN=splits an island"
      -P ${CMAKE_SCRIPTS_DIR}/check_log_contains.cmake
  )
  set_tests_properties(e2e_n1_radial_listed_skip_island_warning PROPERTIES
    SKIP_RETURN_CODE 77
    TIMEOUT 300
    LABELS "n1")
endif()
# N-1 transmission expansion (Phase 3 of the roadmap): GTOPT_N1_TEP_TESTS.
if(GTOPT_N1_TEP_TESTS)
  foreach(_n1 tep_n1_garver tep_n1_second_circuit tep_n1_binato)
    add_n1_case(${_n1} LABELS "expansion")
  endforeach()
endif()

# PSR SDDP multi-system fixtures, converted to gtopt JSON by
# `scripts/sddp2gtopt/` (multi-system support landed 2026-05-16).
# Each case dir holds the converter's output as a vendored
# snapshot; if the converter changes shape, re-run and update.
add_e2e_case(psri_case2_via_sddp2gtopt system_psri_case2_via_sddp2gtopt.json)
add_e2e_case(psri_case3_via_sddp2gtopt system_psri_case3_via_sddp2gtopt.json)

# ``Generator.initial_generation`` feeding ``generation_prev`` at h1: the
# CEN PCP PANGUEramp pattern (pmin 80, ramp 60, initial 80), which is
# infeasible with the legacy cold-start ``gen_prev = 0``.  The golden pins
# PANGUE_U1 = 140 / 200 / 200 / 150 (both ramp rows bind) and obj 6450.
# See cases/generation_prev_initial/README.md.
add_e2e_case(generation_prev_initial generation_prev_initial.json)

# Periodic typical days (model_options.periodic_storage,
# prev_stage_link = "period", LineCommitment.cycle = "stage"): two typical
# days standing for 30 / 31 days; state storages move by n x the daily
# change, the 2 h battery closes per day, the line state and the coal
# ramp rows wrap around the day.  See cases/periodic_typical_days/README.md.
add_e2e_case(periodic_typical_days periodic_typical_days.json BOTH_LP_MODES)

# Post-MIP pricing modes (model_options.pricing_mode) on one 2-bus UC toy:
# a slow unit (min up/down 4 h, no-load 300 $/h) and a fast-start peaker
# (pmin 40, start-up 1000 $).  Same MIP dispatch (100/80 + 40/0, obj 5400)
# in every mode; only the prices change: fixed (10, 10) — the peaker's pmin
# dual pushes the price below its cost; fast_start (60, 10) — the peaker's
# average cost at pmax (50 + 1000/100) sets block 1; relaxed (60, 12.5) —
# the slow unit's no-load also becomes divisible.  pricing.csv records the
# applied mode.  See cases/uc_pricing_fixed/README.md.
add_e2e_case(uc_pricing_fixed uc_pricing_fixed.json)
add_e2e_case(uc_pricing_relaxed uc_pricing_relaxed.json)
add_e2e_case(uc_pricing_fast_start uc_pricing_fast_start.json)

# Start-up tiers across a stage boundary (commitment_cross_stage,
# internal #1214): a 3 h outage at the end of stage 1 and a restart in
# stage 2 is a hot start (100 $), exactly as the same 9 hours in one stage
# (objective 2980).  See cases/uc_cross_stage_tiers/README.md.
add_e2e_case(uc_cross_stage_tiers uc_cross_stage_tiers.json)

# EmissionZone.cap_window: a 50 t CO2 budget per window of two
# stages, carried by the cumulative-emissions state (EmissionZone/cumulative)
# and bound at each window's last stage; objective 3000 $.  See
# cases/emission_cap_window/README.md.
add_e2e_case(emission_cap_window emission_cap_window.json)

# objective_mode = "emissions" with a priced reference zone and unserved
# demand in tCO2-eq: objective 2 tCO2-eq, the water
# value is the carbon value of water.  See
# cases/emission_objective_hydro/README.md.
add_e2e_case(emission_objective_hydro emission_objective_hydro.json BOTH_LP_MODES)

# A turbine production factor given as an OperatingMap table (design
# stage 6, internal #1148): parity with ReservoirProductionFactor on the
# same curve (taylor + iterative) and the reported ratio against the curve
# at the reported volume.  SDDP, three
# phases; the `slow_` tier repeats the week to 12 phases.  See
# cases/hydro_head_map/README.md.
add_test(NAME e2e_hydro_head_map
  COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_LIST_DIR}/../tools/check_hydro_head_map.py"
    --gtopt "${GTOPT_EXECUTABLE_FILE}"
    --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/hydro_head_map")
set_tests_properties(e2e_hydro_head_map PROPERTIES
  LABELS "operating_map;integration" TIMEOUT 600)
add_test(NAME slow_hydro_head_map_12phases
  COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_LIST_DIR}/../tools/check_hydro_head_map.py"
    --gtopt "${GTOPT_EXECUTABLE_FILE}" --phases 12
    --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/hydro_head_map_12")
set_tests_properties(slow_hydro_head_map_12phases PROPERTIES
  LABELS "slow;operating_map;integration" TIMEOUT 1800)

# Pricing modes on published non-convex pricing examples (parameters typed
# in from the papers; see cases/uc_pricing_lit_*/README.md and
# test/source/test_pricing_literature.cpp):
#   scarf : Scarf's example as adapted by Hogan & Ring (2003), demand 61 —
#           fixed = O'Neill et al. IP price 3, relaxed = minimum-uplift
#           (convex-hull) price 101/16 = 6.3125.
#   hb1   : Hua & Baldick (2017) Ex. 1 — LMP 50, CHP 12, CHPq 52 (fast_start
#           with only unit 1 fast-start).
#   hb2   : Hua & Baldick (2017) Ex. 2, ramp-coupled 3 h — LMP 60; gtopt's
#           relaxed hour-3 price 820/13 = 63.08 lies below the published
#           convex-hull price 65.6 (expected: the LP relaxation of a
#           ramp-constrained unit is not its convex hull).
#   pjm1  : PJM (2017) fast-start pricing Ex. 1, 3-bus — restricted
#           67.5 / 50 / 32.5, integer relaxation 117 / 76 / 35.
add_e2e_case(uc_pricing_lit_scarf_fixed uc_pricing_lit_scarf_fixed.json)
add_e2e_case(uc_pricing_lit_scarf_relaxed uc_pricing_lit_scarf_relaxed.json)
add_e2e_case(uc_pricing_lit_hb1_fixed uc_pricing_lit_hb1_fixed.json)
add_e2e_case(uc_pricing_lit_hb1_relaxed uc_pricing_lit_hb1_relaxed.json)
add_e2e_case(uc_pricing_lit_hb1_fast_start uc_pricing_lit_hb1_fast_start.json)
add_e2e_case(uc_pricing_lit_hb2_fixed uc_pricing_lit_hb2_fixed.json)
add_e2e_case(uc_pricing_lit_hb2_relaxed uc_pricing_lit_hb2_relaxed.json)
add_e2e_case(uc_pricing_lit_pjm1_fixed uc_pricing_lit_pjm1_fixed.json)
add_e2e_case(uc_pricing_lit_pjm1_fast_start uc_pricing_lit_pjm1_fast_start.json)

# Power-based unit commitment (boundary powers, trapezoid energies,
# start-up / shut-down trajectories); see cases/uc_power_based/README.md.
add_e2e_case(uc_power_based uc_power_based.json)
# Published power-based reference: Philipsen et al., Applied Energy 2019,
# Scenario 2 (Tables 3, 4, 8, 9; optimum 12 570); see the case README.
add_e2e_case(uc_power_based_philipsen2019 uc_power_based_philipsen2019.json)
# Daily (non-uniform) commitment grid `commitment_breaks` on a periodic
# Chebyshev typical week from Wednesday 12:00; see
# cases/uc_daily_breaks/README.md.
add_e2e_case(uc_daily_breaks uc_daily_breaks.json)
# Per-mode battery commitment: explicit charge / discharge Commitments
# (`battery` + `mode`) with their own start costs and minimum up times;
# see cases/uc_battery_modes/README.md.
add_e2e_case(uc_battery_modes uc_battery_modes.json)

# IEEE 24-bus Reliability Test System converted from pandapower's
# `case24_ieee_rts` via `pp2gtopt`.  Exercises gtopt's demand-fail
# accounting path: pp's case ships under-sized generation (1509 MW
# capacity vs 2850 MW load), so gtopt's LP routes the 1341 MW
# shortfall through `Demand.fail` at `demand_fail_cost = 1000`.  The
# analytical `obj_value = 1 368 194.16` is the sum of dispatched
# generation cost (27 194.16) and demand-fail penalty (1 341 000).
# See cases/ieee_24b_rts/README.md for the full breakdown.
add_e2e_case(ieee_24b_rts ieee_24b_rts.json)

# Polish 3375-bus transmission grid (MATPOWER `case3375wp`, BSD).
# Largest network in the e2e suite — solves a ~3375-bus DC OPF.  Acts as a publicly-available substitute for
# the Chinese provincial 3266-bus dataset (IEEE DataPort, paywalled
# — see cases/cn_3266b/README.md).  No exact `obj_value` golden:
# heterogeneous linear costs + KVL constraints make the optimum
# only computable by solving the LP, so this case is registered
# with an empty `output/` (solve + validate_solution only, no
# compare_solution).  See cases/case3375wp/README.md.
add_e2e_case(case3375wp case3375wp.json.zst)

# ---- Gas network (GasNode / GasPipe / GasCompressor / GasTurbine) ----
# Small native gas cases with goldens from an independent scipy LP / NLP
# (see each case README): the gasnet2gtopt tiny variants, the GasModels.jl
# case-6 loop (tangent LP vs the published exact optimum), the Hu & Ryan
# 6-bus/7-node coupled system and the 0 -> 2000 -> 4000 m elevation chain.
foreach(_gas_case IN ITEMS gas_mini3 gas_cmp_off gas_cmp_fixed gas_cmp_sald
        gas_lp_steady gas_lp_pack gas_plant_none gas_plant_hard
        gas_plant_booster gas_plant_booster_gas gas_plant_derate
        gas_plant_derate_booster gas_saldarriaga_fig2_2 gas_gaslib11_radial
        gas_belgian_a1_radial gas_case6 gas_hu_ryan_6b7n gas_elevation_chain
        gas_case6_meshed)
  add_e2e_case(${_gas_case} ${_gas_case}.json)
endforeach()

# De Wolf & Smeers (2000) Belgian network (data via GAMS / MINLPLib
# `gastrans`): the cost case reaches the published optimum 89.08584;
# the fixed-supply case reproduces the flows / pressures of Bakhouya &
# De Wolf (Tables 2-4).  See cases/gas_dewolf_belgium*/README.md.  The
# LNG variant (cases/gas_dewolf_belgium_lng) waits for
# LngTerminal.gas_node.
#
# Liu, Wang, Zeng & Zgheib (2023) IEGS-6-7 coupled power-gas system,
# published point A1 (Table V, 7099.6 $).  See
# cases/gas_liu_iegs_6b7n/README.md.
foreach(_gas_case IN ITEMS gas_dewolf_belgium gas_dewolf_belgium_fixed
        gas_liu_iegs_6b7n)
  add_e2e_case(${_gas_case} ${_gas_case}.json)
endforeach()

# gas_lp_pack cut into four one-hour stages: the line pack is carried
# from stage to stage, so the objective equals gas_lp_pack's (271755.08 $).
# See cases/gas_lp_pack_stages/README.md.
add_e2e_case(gas_lp_pack_stages gas_lp_pack_stages.json)
# Two-way capacity-only pipes (GasPipe.bidirectional, #1157):
# a line fed in the middle, pipes declared against the flow; hand value
# 9 000 USD.  See cases/gas_pipe_bidirectional/README.md.
add_e2e_case(gas_pipe_bidirectional gas_pipe_bidirectional.json)
# ---- Diesel carrier (DieselNode / Tank / Route / Supply / Demand / link) --
# Hand-checked chain (cases/diesel_chain/README.md): obj 14 680.
add_e2e_case(diesel_chain diesel_chain.json)
# Hand-checked chain (cases/coal_chain/README.md): grades, ship arrivals,
# dual-fuel unit; obj 253 342.
add_e2e_case(coal_chain coal_chain.json)
# Corrective N-1 with an interruptible Option C load and a 15-minute
# window (cases/corrective_demand_option_c/README.md): obj 1290,
# pe = [10, 16].
add_e2e_case(corrective_demand_option_c corrective_demand_option_c.json)
# Coal grade with an SO2-only table, CO2 from the link fuel, CO2 cap
# (cases/coal_partial_emissions/README.md): obj 1260.
add_e2e_case(coal_partial_emissions coal_partial_emissions.json)
# Integrated power-gas distribution with LNG tube-trailer logistics
# (cases/lng_trailer_pgds33/README.md): 33-bus IEEE feeder + gas network
# from the IEEE DataPort dataset zda8-j670 (Li et al., TSG 2022); the
# trailers are modelled as fixed LNG tanks per node (declared
# simplification — gtopt has no mobile-storage routing yet).  Small
# (single-scene monolithic, ~0.4 s solve); obj 267 753.74.
add_e2e_case(lng_trailer_pgds33 lng_trailer_pgds33.json)

# Hand-checked chain (cases/fuel_oil_chain/README.md): the FuelOil
# carrier (refinery supply, tanker route, heated tank, burner);
# obj 9896.
add_e2e_case(fuel_oil_chain fuel_oil_chain.json)
# Thermal-use fuels (cases/thermal_fuels_heat/README.md): three household
# heat nodes, firewood / pellet / kerosene / LPG / heat pumps, TIMES
# elastic heat demand; merit order checked by hand.
add_e2e_case(thermal_fuels_heat thermal_fuels_heat.json)
# ---- IEEE DataPort cases (internal #1136) --------------------------------
# Iberian 217-bus PowerWorld base case (pwxlsx2gtopt, powerworld point):
# DC power flow reproduces the PowerWorld angles to 0.006 deg and flows to
# 0.02 MW (cases/iberian_217b_pf/README.md).
add_e2e_case(iberian_217b_pf iberian_217b_pf.json)
# Iberian 217-bus DC-OPF, tscopf profile: 3 613 946.36 EUR/h, flat LMP
# 131.1 EUR/MWh (cases/iberian_217b/README.md).
add_e2e_case(iberian_217b iberian_217b.json)
# Energy + reserve day-ahead dispatch (ercsv2gtopt), 10 % up / down
# reserve: 3-bus 348 000 $/day (up 75, down 50 $/MW-h); IEEE-300-derived
# 12 965 559.15 $/day (cases/er_*_reserve/README.md).
add_e2e_case(er_3b_reserve er_3b_reserve.json)
add_e2e_case(er_ieee300_reserve er_ieee300_reserve.json)
# 300-bus energy + reserve pricing (sc3002gtopt, IEEE DataPort
# 10.21227/fcqy-6y53 + MATPOWER case300): 822 parallel arcs, 69 units,
# N-1 largest-generator ReserveZone; HiGHS 4 098 272.92 $ in ~0.05 s
# (cases/fcqy300_reserve/README.md compares against the workbook).
add_e2e_case(fcqy300_reserve fcqy300_reserve.json)
# Lossy CCUC from PDF tables (ccucpdf2gtopt, IEEE DataPort 10.21227/1pp0-9032):
# RTS 24-bus (32 units, 38 lines, PWL losses K=4, N-1 reserves);
# HiGHS 836 057.19 $ (1 % gap, ~11 s); IEEE 118-bus is slow (below).
add_e2e_case(ccuc_losses_rts ccuc_losses_rts24.json LABELS "uc;losses")
# Same RTS data as an LP with 3 x 800 MW at -20 USD/MWh (09-18 h): the
# recommended signed-flow loss model still shows fictitious losses
# (line 31: 367.39 vs 197.60 MWh physical); HiGHS = CPLEX, < 1 s.
add_expected_values_case(ccuc_losses_rts_negative_price
  ccuc_losses_rts_negative_price.json
  CASE_DIR ccuc_losses_rts_negative_price LABELS "losses")
# Same case with model_options.lossless = true: every line loss and every
# unserved load must be zero.
add_expected_values_case(ccuc_losses_rts_negative_price_lossless
  ccuc_losses_rts_negative_price.json
  CASE_DIR ccuc_losses_rts_negative_price
  KEY ccuc_losses_rts_negative_price_lossless
  EXTRA_ARGS "--set|model_options.lossless=true"
  LABELS "losses")
# Islanded AI data-center microgrid frequency reserve (dcfreq2gtopt,
# IEEE DataPort 10.21227/sfpe-q376): 6-bus 13.8-kV feeder, 4 x 25 MW
# LM2500 UC with convex PWL heat rate, GFM BESS native deliverability,
# inertia-dependent swing FFR planes + N-1 energy; ERA5 Abilene summer
# (78 220.45 $) and Calgary winter (81 625.27 $) in ~4-5 s with HiGHS.
add_e2e_case(dc_freq_reserve_abilene dc_freq_reserve_abilene.json BOTH_LP_MODES
             LABELS "uc;reserves;frequency")
add_e2e_case(dc_freq_reserve_calgary dc_freq_reserve_calgary.json BOTH_LP_MODES
             LABELS "uc;reserves;frequency")
# Slow MIPs checked via expected.json (objective within tolerance +
# zero-shortage bounds; near-tie plans/vertices vary with solver and
# deterministic_parallel, so no CSV golden is pinned):
# - pbcep_ieee118 / pbcep_nl2040 (pbcep2gtopt, 10.21227/rekw-2362):
#   expansion + UC + DC-Kirchhoff at mip_gap = 0.01 (tight-gap CPLEX
#   references 9 627 528.87 $ and 68 439 382.51 $).
# - ccuc_losses_ieee118 (ccucpdf2gtopt, 10.21227/1pp0-9032): PWL
#   losses + N-1 UC at mip_gap = 0.0001 (CPLEX ~16 s; HiGHS does not
#   close the dual bound within 300 s).  All JSONs also get case_lp_only.
if(GTOPT_SLOW_TESTS)
  add_expected_values_case(pbcep_ieee118 pbcep_ieee118.json
    CASE_DIR pbcep_ieee118 LABELS "slow")
  add_expected_values_case(pbcep_nl2040 pbcep_nl2040.json
    CASE_DIR pbcep_nl2040 LABELS "slow")
  add_expected_values_case(ccuc_losses_ieee118 ccuc_losses_ieee118.json
    CASE_DIR ccuc_losses_ieee118 LABELS "slow")
endif()

# Central-Chile Renca 22.7 bar cases (booster off / on): their gas network
# lives in the external case repository (chile/gas_network/
# central_chile_renca, see its README), so they are registered only when
# GTOPT_CASES_DIR has it.
gtopt_find_external_case(_gas_renca "chile/gas_network/central_chile_renca")
if(_gas_renca)
  foreach(_gas_case IN ITEMS gas_cc_renca227_bstoff gas_cc_renca227_bston)
    add_e2e_case(${_gas_case} ${_gas_case}.json
      CASE_DIR "${_gas_renca}/case/${_gas_case}")
  endforeach()
else()
  message(STATUS "gas_cc_renca227_*: chile/gas_network/central_chile_renca "
                 "not found under GTOPT_CASES_DIR='${GTOPT_CASES_DIR}' -- "
                 "not registered")
endif()

# Tier-3 gas integration (scripts/gasnet2gtopt/tests/test_gtopt_integration.py):
# central-Chile Renca minimum-pressure sensitivities x Quillota compressor x
# booster x derate and multi-day line pack, native elements vs the
# prototype's DecisionVariable/UserConstraint form solved by the same
# binary; tiny + literature cases vs the scipy expected values; benchmark
# cases (case-6, Hu-Ryan 6b7n/24b20n, Ratha 24el-12ng) radial and SLP.
# The central-Chile and Peru/Camisea networks live in the external case
# repository (chile/gas_network/central_chile_renca,
# peru/gas_network/camisea); their groups are registered only when
# GTOPT_CASES_DIR has them.
execute_process(
  COMMAND ${Python3_EXECUTABLE} -c "import pytest, xdist"
  RESULT_VARIABLE _gas_pytest_rc OUTPUT_QUIET ERROR_QUIET)
if(_gas_pytest_rc EQUAL 0)
  set(_gas_scripts "${CMAKE_CURRENT_LIST_DIR}/../scripts")
  set(_gas_groups tiny_native literature benchmark)
  if(_gas_renca)
    list(APPEND _gas_groups central_chile_renca multi_day_linepack)
  endif()
  gtopt_find_external_case(_gas_camisea "peru/gas_network/camisea")
  if(_gas_camisea)
    list(APPEND _gas_groups peru_camisea)
  else()
    message(STATUS "gas_integration_peru_camisea: peru/gas_network/camisea "
                   "not found under GTOPT_CASES_DIR='${GTOPT_CASES_DIR}' -- "
                   "not registered")
  endif()
  foreach(_gas_group IN LISTS _gas_groups)
    add_test(NAME gas_integration_${_gas_group}
      COMMAND ${CMAKE_COMMAND} -E env
        "GTOPT_BIN=${GTOPT_EXECUTABLE_FILE}"
        "GTOPT_CASES_DIR=${GTOPT_CASES_DIR}"
        ${Python3_EXECUTABLE} -m pytest -q -p no:cacheprovider -n 0
        -m integration -k ${_gas_group}
        gasnet2gtopt/tests/test_gtopt_integration.py
      WORKING_DIRECTORY "${_gas_scripts}")
    set_tests_properties(gas_integration_${_gas_group} PROPERTIES
      LABELS "gas;integration" TIMEOUT 1800)
  endforeach()
  # 13-day KP-43 rupture on Peru / Camisea (312 blocks): slow tier.
  if(GTOPT_SLOW_TESTS AND _gas_camisea)
    add_test(NAME gas_integration_peru_kp43
      COMMAND ${CMAKE_COMMAND} -E env
        "GTOPT_BIN=${GTOPT_EXECUTABLE_FILE}"
        "GTOPT_CASES_DIR=${GTOPT_CASES_DIR}"
        ${Python3_EXECUTABLE} -m pytest -q -p no:cacheprovider -n 0
        -m "integration and slow" -k peru_kp43
        gasnet2gtopt/tests/test_gtopt_integration.py
      WORKING_DIRECTORY "${_gas_scripts}")
    set_tests_properties(gas_integration_peru_kp43 PROPERTIES
      LABELS "gas;integration;slow" TIMEOUT 3600)
  endif()

  # ---- Sealed deployment (docs/security/sealed-install.md) ----
  # A sealed static build drives its gtopt from a real sealed Python
  # install (uv, hash lock, signed manifest; the locked wheels are
  # downloaded unless GTOPT_SEALED_WHEELHOUSE names an offline directory):
  # plp2gtopt + run_gtopt on IEEE 9-bus, tamper -> refusal; the IEEE
  # 118-bus run is the slow tier.
  if(GTOPT_STATIC_BUILD)
    set(GTOPT_SEALED_E2E_PYTHON "${Python3_EXECUTABLE}" CACHE FILEPATH
        "Interpreter of the sealed Python install in the sealed e2e tests")
    set(_sealed_e2e_env
        "GTOPT_BIN=${GTOPT_EXECUTABLE_FILE}" "GTOPT_SEALED_E2E=1"
        "GTOPT_SEALED_E2E_PYTHON=${GTOPT_SEALED_E2E_PYTHON}")
    add_test(NAME sealed_python_e2e
      COMMAND ${CMAKE_COMMAND} -E env ${_sealed_e2e_env}
        ${Python3_EXECUTABLE} -m pytest -q -p no:cacheprovider -n 0
        -m wheel -k "not ieee_118b" gtopt_sealed/tests/test_e2e_sealed.py
      WORKING_DIRECTORY "${_gas_scripts}")
    set_tests_properties(sealed_python_e2e PROPERTIES
      LABELS "sealed;integration" TIMEOUT 1800)
    if(GTOPT_SLOW_TESTS)
      add_test(NAME sealed_python_e2e_ieee118
        COMMAND ${CMAKE_COMMAND} -E env ${_sealed_e2e_env}
          "GTOPT_SEALED_E2E_LARGE=1"
          ${Python3_EXECUTABLE} -m pytest -q -p no:cacheprovider -n 0
          -m wheel gtopt_sealed/tests/test_e2e_sealed.py
        WORKING_DIRECTORY "${_gas_scripts}")
      set_tests_properties(sealed_python_e2e_ieee118 PROPERTIES
        LABELS "sealed;integration;slow" TIMEOUT 3600)
    endif()
  endif()
endif()

# ---- SDDP test cases ----
# To add a new SDDP case, place it under cases/<name>/ with a system JSON file
# that has method="sddp", then add a line:
#   add_sddp_case(<name> <system_json>
#                 [MAX_ITERATIONS <n>]
#                 [LOW_MEMORY <off|compress|rebuild>])
#
# The small sddp_hydro_3phase fixture (1 reservoir, 2 generators, 3 phases)
# is the regression harness for SDDP — every listed case solves with the
# external gtopt binary in parquet output mode and is then validated by
# `tools/validate_sddp_output.py`, which reads the hive-partitioned
# parquet shards and asserts tolerance-bounded physical invariants
# (reservoir efin bounds, generation ≥ 0, demand shortage ≥ 0, optimal
# cells have finite obj_value).
#
# Grid: {MAX_ITERATIONS ∈ {0, 3, 50}} × {LOW_MEMORY ∈ {off, compress, rebuild}}
# — 0 exercises pure sim-pass from loaded cuts, 3 is a quick training
# sanity check, 50 lets SDDP converge so the final UB ≈ LB.  Each
# low_memory variant exercises a different backend-lifecycle path
# (off keeps backends live, compress release + replay from snapshot,
# rebuild re-flattens from collections).

# Per-iteration goldens live next to the case:
#
#   cases/sddp_hydro_3phase/golden_iter0.json   — pure sim pass, no training;
#     hydro runs flat out, reservoir drained; objective_value = 104 700.
#   cases/sddp_hydro_3phase/golden_iter3.json   — this small fixture is
#     easy enough that SDDP converges within 3 iterations, so iter=3
#     goldens match the iter=50 converged state (323 100).
#   cases/sddp_hydro_3phase/golden_iter50.json  — fully converged
#     reference, UB=LB=323 100.
#
# Every case (iter=0 / iter=3 / iter=50, off / compress / rebuild) pins
# its objective_value, per-phase obj_values, and 5 element samples
# (Reservoir/efin_sol, Generator/generation_sol, Bus/balance_dual) so
# a numerical drift in any low_memory mode surfaces immediately.

# max_iter=0 (pure sim pass) across all three low-memory modes.
add_sddp_case(sddp_hydro_3phase_iter0_off sddp_hydro_3phase.json
  CASE_DIR sddp_hydro_3phase MAX_ITERATIONS 0 LOW_MEMORY off
  ALLOWED_EXIT_CODES "0;1"
  GOLDEN golden_iter0.json)
add_sddp_case(sddp_hydro_3phase_iter0_compress sddp_hydro_3phase.json
  CASE_DIR sddp_hydro_3phase MAX_ITERATIONS 0 LOW_MEMORY compress
  ALLOWED_EXIT_CODES "0;1"
  GOLDEN golden_iter0.json)
add_sddp_case(sddp_hydro_3phase_iter0_rebuild sddp_hydro_3phase.json
  CASE_DIR sddp_hydro_3phase MAX_ITERATIONS 0 LOW_MEMORY rebuild
  ALLOWED_EXIT_CODES "0;1"
  GOLDEN golden_iter0.json)

# Quick training sanity check (iter=3) — off-mode only; iter=50 covers
# compress + rebuild below.
add_sddp_case(sddp_hydro_3phase_iter3 sddp_hydro_3phase.json
  CASE_DIR sddp_hydro_3phase MAX_ITERATIONS 3
  GOLDEN golden_iter3.json)

# PLP re-forward handling of infeasible backward apertures
# (aperture_infeasibility = feasibility_cut_reforward): the dry aperture of
# phase 3 is infeasible at the first trial state; the case solves and the
# run log carries the per-iteration PLP fasedual counter line.
add_sddp_case(sddp_aperture_reforward sddp_aperture_reforward.json
  CASE_DIR sddp_aperture_reforward MAX_ITERATIONS 3)
add_test(
  NAME e2e_sddp_aperture_reforward_log
  COMMAND ${CMAKE_COMMAND}
    -DGTOPT_BINARY=${GTOPT_EXECUTABLE_FILE}
    -DINPUT_FILE=${CASES_DIR}/sddp_aperture_reforward/sddp_aperture_reforward.json
    -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/test_output/sddp_aperture_reforward_log
    "-DPATTERN=aperture infeasibility (PLP fasedual)"
    -P ${CMAKE_SCRIPTS_DIR}/check_log_contains.cmake
)
set_tests_properties(e2e_sddp_aperture_reforward_log PROPERTIES
  TIMEOUT 300
  LABELS "sddp")

# No state variables (sddp_options.stateless_mode = auto, default): the
# training is skipped and each phase is solved once; LB = UB = 279 000 USD,
# gap 0, converged.  The log carries the single-pass line.
add_sddp_case(sddp_nostate_3phase sddp_nostate_3phase.json
  CASE_DIR sddp_nostate_3phase MAX_ITERATIONS 20
  GOLDEN golden.json)
add_test(
  NAME e2e_sddp_nostate_3phase_log
  COMMAND ${CMAKE_COMMAND}
    -DGTOPT_BINARY=${GTOPT_EXECUTABLE_FILE}
    -DINPUT_FILE=${CASES_DIR}/sddp_nostate_3phase/sddp_nostate_3phase.json
    -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/test_output/sddp_nostate_3phase_log
    "-DPATTERN=solved once in simulation mode (training skipped)"
    -P ${CMAKE_SCRIPTS_DIR}/check_log_contains.cmake
)
set_tests_properties(e2e_sddp_nostate_3phase_log PROPERTIES
  TIMEOUT 300
  LABELS "sddp")

# Battery end-of-phase SoC face (charge vs curtail at zero cost): with the
# default options (the training forward crosses over when a simulation
# follows) LB = UB = sim UB = 20,803.99 USD; the end SoC sits on the face.  With battery_cost_eps = 0.1 USD/MWh
# the face collapses to the single optimal end SoC s* = 115 MWh.
add_sddp_case(sddp_bess_degeneracy sddp_bess_degeneracy.json
  CASE_DIR sddp_bess_degeneracy MAX_ITERATIONS 40
  GOLDEN golden.json)
add_sddp_case(sddp_bess_degeneracy_eps sddp_bess_degeneracy.json
  CASE_DIR sddp_bess_degeneracy MAX_ITERATIONS 40
  EXTRA_SET "model_options.battery_cost_eps=0.1"
  GOLDEN golden_eps.json)

# A scene with probability 0 under multicut prices its future-cost columns
# 0: the converged LB = UB = 323 100 of sddp_hydro_3phase (the probable
# scene).  With the old 1/N price the p = 0 scene lifted the LB over the UB.
add_sddp_case(sddp_zero_prob_multicut sddp_zero_prob_multicut.json
  MAX_ITERATIONS 50 LB_LE_UB
  GOLDEN golden_iter50.json)

# forward_sampling_mode x cut_sharing_mode x backward_resolve_target on
# sddp_hydro_3phase: every combination converges to the same optimum
# (LB = UB = 323 100, golden_iter50.json) and never reports LB > UB.
# 18 runs (36 tests): the full matrix is labelled `slow` (out of the fast
# gate, #1214); three runs that together take every value of every option
# once (persistent/none/true, resampled/one_phi/false,
# apertures/multicut/true) stay in the fast gate, seconds each like the
# unlabelled sddp_hydro_3phase_iter50_* runs below.
set(_fs_fast_combos
    "persistent_none_true" "resampled_one_phi_false" "apertures_multicut_true")
foreach(_fs IN ITEMS persistent resampled apertures)
  foreach(_cs IN ITEMS none one_phi multicut)
    foreach(_rt IN ITEMS true false)
      set(_fs_labels slow)
      if("${_fs}_${_cs}_${_rt}" IN_LIST _fs_fast_combos)
        set(_fs_labels sddp_matrix_fast)
      endif()
      add_sddp_case(sddp_hydro_3phase_fs_${_fs}_${_cs}_rt_${_rt}
        sddp_hydro_3phase.json
        CASE_DIR sddp_hydro_3phase MAX_ITERATIONS 50 LB_LE_UB
        EXTRA_SET "sddp_options.forward_sampling_mode=${_fs}"
                  "sddp_options.cut_sharing_mode=${_cs}"
                  "sddp_options.backward_resolve_target=${_rt}"
        LABELS ${_fs_labels}
        GOLDEN golden_iter50.json)
    endforeach()
  endforeach()
endforeach()

# Converged runs (iter=50) across all three low-memory modes.
add_sddp_case(sddp_hydro_3phase_iter50_off sddp_hydro_3phase.json
  CASE_DIR sddp_hydro_3phase MAX_ITERATIONS 50 LOW_MEMORY off
  GOLDEN golden_iter50.json)
add_sddp_case(sddp_hydro_3phase_iter50_compress sddp_hydro_3phase.json
  CASE_DIR sddp_hydro_3phase MAX_ITERATIONS 50 LOW_MEMORY compress
  GOLDEN golden_iter50.json)
add_sddp_case(sddp_hydro_3phase_iter50_rebuild sddp_hydro_3phase.json
  CASE_DIR sddp_hydro_3phase MAX_ITERATIONS 50 LOW_MEMORY rebuild
  GOLDEN golden_iter50.json)

# ---- Cut hot-start round-trip ----
# End-to-end guard for the cut-I/O + α-free pipeline:
#
#   save:  run SDDP iter=50 to convergence.  The default SDDP options
#          populate `cuts_output_file = <output_dir>/cuts/sddp_cuts.csv`
#          and save the converged cut set there at run end (see
#          `source/planning_method.cpp` + `source/sddp_iteration.cpp`).
#          No extra `--set` needed on the save side.
#   load:  run SDDP iter=0 (pure sim pass, no training) on the same
#          system, with `sddp_options.cuts_input_file=<save-side csv>`
#          and `sddp_options.recovery_mode=cuts`.  The loader must
#            (a) consume α pre-registered by
#                `register_alpha_variables` on every phase,
#            (b) call `free_alpha(…)` per installed cut to release the
#                `lowb = uppb = 0` bootstrap pin, and
#            (c) install cuts with a unique `IterationContext` per row
#                so the metadata-based dup detector in
#                `LinearInterface::add_row` doesn't fire.
#   validate: the sim pass must reproduce the converged objective
#             (UB = 323 100) — golden_iter50.json is shared with the
#             direct iter=50 run above.
#
# The load test CTest-DEPENDS on the save test so the shared Parquet
# cuts file exists before the load step runs.
set(_hotstart_cuts
    "${CMAKE_CURRENT_BINARY_DIR}/test_output/sddp_hydro_3phase_hotstart_save_sddp/cuts/sddp_cuts.parquet")

add_sddp_case(sddp_hydro_3phase_hotstart_save sddp_hydro_3phase.json
  CASE_DIR sddp_hydro_3phase MAX_ITERATIONS 50
  GOLDEN golden_iter50.json)

add_sddp_case(sddp_hydro_3phase_hotstart_load sddp_hydro_3phase.json
  CASE_DIR sddp_hydro_3phase MAX_ITERATIONS 0
  RECOVER
  EXTRA_SET
    "sddp_options.cuts_input_file=${_hotstart_cuts}"
    "sddp_options.recovery_mode=cuts"
  GOLDEN golden_iter50_hotstart.json)

# The load run reads the Parquet cuts file produced by the save run — enforce
# ordering via CTest dependency on the save-side validate step
# (which in turn depends on save-side solve).  Without this, a
# parallel ctest run could launch both tests concurrently and the
# load step would see an empty/missing cuts file.
set_tests_properties(e2e_sddp_hydro_3phase_hotstart_load_sddp_solve
  PROPERTIES DEPENDS e2e_sddp_hydro_3phase_hotstart_save_sddp_validate)

if(GTOPT_SLOW_TESTS)
  # The 2-year SEN cases come from the external case repository.
  gtopt_find_external_case(_case_2y "chile/medium_long_term/gtopt_case_2y")
  if(_case_2y)
    add_sddp_case(gtopt_case_2y gtopt_case_2y.json
      CASE_DIR "${_case_2y}"
      MAX_ITERATIONS 1 TIMEOUT 600 LABELS slow)
  else()
    message(STATUS "GTOPT_SLOW_TESTS: gtopt_case_2y not found under "
                   "GTOPT_CASES_DIR='${GTOPT_CASES_DIR}' -- not registered")
  endif()
  # Equilibration invariance on a medium case WITH external boundary cuts
  # (the small analytic cases live in test_sddp_cut_exactness.cpp): the
  # same SDDP iterations under none / row_max / ruiz must report the same
  # LB and UB.  The boundary_cuts.csv of gtopt_case_2y is the PLP planos
  # FCF, i.e. foreign cuts.  Measured (2 iterations): iteration-0 LB
  # bit-identical; UB spread 2.1e-4 (iter 0) and
  # LB spread 3.6e-4 (iter 1) relative — different but equally optimal
  # forward trajectories in degenerate phases, so the bound is 1e-3.
  if(_case_2y)
    set(_eq_dirs "")
    foreach(_eq none row_max ruiz)
      add_sddp_case(gtopt_case_2y_eq_${_eq} gtopt_case_2y.json
        CASE_DIR "${_case_2y}"
        MAX_ITERATIONS 2 TIMEOUT 1800 LABELS slow
        EXTRA_SET "lp_matrix_options.equilibration_method=${_eq}")
      list(APPEND _eq_dirs
        "${CMAKE_CURRENT_BINARY_DIR}/test_output/gtopt_case_2y_eq_${_eq}_sddp")
    endforeach()
    string(REPLACE ";" "\\;" _eq_dirs_arg "${_eq_dirs}")
    add_test(NAME e2e_gtopt_case_2y_equilibration_invariance
      COMMAND ${CMAKE_COMMAND} -DOUTPUT_DIRS=${_eq_dirs_arg} -DREL_TOL=1e-3
        -P ${CMAKE_SCRIPTS_DIR}/compare_sddp_bounds.cmake)
    set_tests_properties(e2e_gtopt_case_2y_equilibration_invariance
      PROPERTIES LABELS "sddp;slow"
      DEPENDS "e2e_gtopt_case_2y_eq_none_sddp_solve;e2e_gtopt_case_2y_eq_row_max_sddp_solve;e2e_gtopt_case_2y_eq_ruiz_sddp_solve")
  endif()
  gtopt_find_external_case(_case_2y_fs
    "chile/medium_long_term/gtopt_case_2y_fs")
  if(_case_2y_fs)
    add_sddp_case(gtopt_case_2y_fs gtopt_case_2y_fs.json
      CASE_DIR "${_case_2y_fs}"
      MAX_ITERATIONS 0 ALLOWED_EXIT_CODES "0;1" LABELS slow)
  else()
    message(STATUS "GTOPT_SLOW_TESTS: gtopt_case_2y_fs not found under "
                   "GTOPT_CASES_DIR='${GTOPT_CASES_DIR}' -- not registered")
  endif()
  # PCP 2026-11-07, day 1, exogenous native reserves: Polpaico mean CMg
  # >= 0 and CPF@10s within 5 MW of PLEXOS.  How to build the case:
  # integration_test/README_pcp_reserve_day1.md.
  gtopt_find_external_case(_pcp1107_d1
    "chile/daily_scheduling/pcp_2026-11-07_d1_exo")
  if(_pcp1107_d1)
    add_test(NAME slow_pcp_2026_11_07_d1_exo
      COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_CURRENT_LIST_DIR}/../tools/check_pcp_reserve_day1.py"
        --gtopt "${GTOPT_EXECUTABLE_FILE}"
        --case-dir "${_pcp1107_d1}/case"
        --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/pcp_2026_11_07_d1_exo")
    set_tests_properties(slow_pcp_2026_11_07_d1_exo PROPERTIES
      LABELS slow TIMEOUT 3600 RUN_SERIAL TRUE)
  else()
    message(STATUS "GTOPT_SLOW_TESTS: pcp_2026-11-07_d1_exo not found under "
                   "GTOPT_CASES_DIR='${GTOPT_CASES_DIR}' -- not registered")
  endif()
  # PCP 2026-11-09 day 1, integer commitments: no unit with
  # Commitment.prohibited_zones (CEN: ANTUCO_U1/U2, PANGUE_U1/U2, from
  # the PLEXOS Rough Running Point / Range) is dispatched inside a zone.
  # The checker converts the private bundle with plexos2gtopt itself.
  gtopt_find_external_case(_pcp1109
    "chile/daily_scheduling/pcp_2026-11-09")
  if(_pcp1109 AND EXISTS "${_pcp1109}/source/DATOS20261109.zip.xz")
    add_test(NAME slow_pcp_2026_11_09_prohibited_zones
      COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_CURRENT_LIST_DIR}/../tools/check_pcp_prohibited_zones.py"
        --gtopt "${GTOPT_EXECUTABLE_FILE}"
        --bundle "${_pcp1109}/source/DATOS20261109.zip.xz"
        --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/pcp_2026_11_09_pz")
    set_tests_properties(slow_pcp_2026_11_09_prohibited_zones PROPERTIES
      LABELS slow TIMEOUT 7200 RUN_SERIAL TRUE)
  else()
    message(STATUS "GTOPT_SLOW_TESTS: pcp_2026-11-09 bundle not found under "
                   "GTOPT_CASES_DIR='${GTOPT_CASES_DIR}' -- not registered")
  endif()
  # RTS-GMLC day 200 (public, downloaded on first run into
  # ~/.cache/gtopt/rts_gmlc): rtsgmlc2gtopt --timeseries --reserves
  # --inertia, then every reserve product and the 20 000 MWs inertia
  # requirement must be covered in every hour.
  add_test(NAME slow_rts_gmlc_reserves_inertia
    COMMAND ${Python3_EXECUTABLE}
      "${CMAKE_CURRENT_LIST_DIR}/../tools/check_rts_gmlc_reserves.py"
      --gtopt "${GTOPT_EXECUTABLE_FILE}"
      --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/rts_gmlc_reserves")
  set_tests_properties(slow_rts_gmlc_reserves_inertia PROPERTIES
    LABELS slow TIMEOUT 1800 RUN_SERIAL TRUE)
  # Muñoz-Delgado et al. 2021 integrated T&D expansion, full 36-node
  # case (420 operating conditions; public data downloaded on first run
  # into the user cache): without and with DG, the objective must be
  # within 0.01 % of Table II and the plan must match Fig. 1.  CPLEX when
  # available (gap 0 in ~2 + ~5 min on 4 threads), else HiGHS.  The small
  # tier is the e2e case itdep36_c1.
  add_test(NAME slow_itdep36_td_expansion
    COMMAND ${Python3_EXECUTABLE}
      "${CMAKE_CURRENT_LIST_DIR}/../tools/check_itdep36.py"
      --gtopt "${GTOPT_EXECUTABLE_FILE}"
      --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/itdep36_td_expansion")
  set_tests_properties(slow_itdep36_td_expansion PROPERTIES
    LABELS slow TIMEOUT 7200 RUN_SERIAL TRUE)
  # LRC-SCUC (Tuo & Li, TPWRS 2023; rpglab/LRC_SCUC, CC BY 4.0, data
  # downloaded at a pinned commit into ~/.cache/gtopt/lrc_scuc): the
  # T-SCUC (N-1 reserve) and ERC-SCUC (+ RoCoF user constraints) MIPs
  # must reproduce the repository models' optimum.
  foreach(_lrc_variant T ERC)
    add_test(NAME slow_lrc_scuc_${_lrc_variant}
      COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_CURRENT_LIST_DIR}/../tools/lrc_scuc_benchmark.py"
        --variant ${_lrc_variant}
        --gtopt "${GTOPT_EXECUTABLE_FILE}"
        --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/lrc_scuc")
    set_tests_properties(slow_lrc_scuc_${_lrc_variant} PROPERTIES
      LABELS slow TIMEOUT 3600 RUN_SERIAL TRUE)
  endforeach()
  # Optimal power shutoff (Rhodes, Ntaimo, Roald, TPWRS 2021): the
  # PowerModelsWildfire.jl test networks (MIT-style / PGLib CC BY 4.0,
  # downloaded at a pinned commit into ~/.cache/gtopt/psps_ops) solved
  # with LineCommitment.status_cost must reproduce the reference
  # implementation's published OPS optima (risk, served load, shutoffs).
  add_test(NAME slow_psps_ops
    COMMAND ${Python3_EXECUTABLE}
      "${CMAKE_CURRENT_LIST_DIR}/../tools/psps_ops_benchmark.py"
      --case all
      --gtopt "${GTOPT_EXECUTABLE_FILE}"
      --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/psps_ops")
  set_tests_properties(slow_psps_ops PROPERTIES
    LABELS slow TIMEOUT 1800 RUN_SERIAL TRUE)
  # Line.scenario_in_service equivalence: per-scenario outages must equal
  # the deterministic runs without the lines (Garver, IEEE 24, RTS-GMLC
  # in both Kirchhoff modes; ldf_tiny under LinDistFlow), a fixed
  # stochastic expansion must recover the stochastic objective, and a
  # zero rating must differ from the opening.
  add_test(NAME slow_outage_equivalence
    COMMAND ${Python3_EXECUTABLE}
      "${CMAKE_CURRENT_LIST_DIR}/../tools/outage_equivalence.py"
      --case all
      --gtopt "${GTOPT_EXECUTABLE_FILE}"
      --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/outage_equivalence")
  set_tests_properties(slow_outage_equivalence PROPERTIES
    LABELS slow TIMEOUT 1800 RUN_SERIAL TRUE)
endif()

# ---- LP-scaling invariance smoke (tools/check_equilibration_invariance.sh) --
# Runs sddp_hydro_3phase for 3 SDDP iterations under equilibration
# none / row_max / ruiz × scale_objective 1 / 1000 and checks that LB, UB,
# the first-phase objective and the first-iteration cuts (physical a, β)
# coincide.  Skips (77) without pyarrow; the solver is gtopt's auto-detect.
add_test(
  NAME tool_check_equilibration_invariance
  COMMAND bash "${CMAKE_CURRENT_LIST_DIR}/../tools/check_equilibration_invariance.sh"
    --gtopt "${GTOPT_EXECUTABLE_FILE}"
    --iterations 3 --scale-objective 1,1000
    --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/eq_invariance"
    "${CASES_DIR}/sddp_hydro_3phase/sddp_hydro_3phase.json"
)
set_tests_properties(tool_check_equilibration_invariance PROPERTIES
  ENVIRONMENT "PYTHON=${Python3_EXECUTABLE}"
  TIMEOUT 300
  SKIP_RETURN_CODE 77
  LABELS "sddp;tools"
)

# ---- LP conditioning (kappa) on a real, badly conditioned case ----
# Off by default: each variant builds and solves a ~42k x 57k LP of the
# CEN 1-year case.  The case is not committed (it lives in the case
# repository at chile/medium_long_term/cen_long_term_1y), so set
# GTOPT_CASES_DIR or point GTOPT_NUMERICS_CASES_DIR at a directory holding
# cen_long_term_1y/; the tests skip (exit 77) when it or the CPLEX/HiGHS
# plugin is missing.  Run with
#   cmake ... -DGTOPT_BUILD_INTEGRATION_TESTS=ON -DGTOPT_NUMERICS_TESTS=ON
#   ctest -L numerics
option(GTOPT_NUMERICS_TESTS
       "Register heavy LP-conditioning (kappa) tests on large cases" OFF)
# Default: the medium/long-term folder of the external case repository
# (GTOPT_CASES_DIR) when it is set, else the in-tree cases/ directory.
set(_numerics_default "${CASES_DIR}")
if(GTOPT_CASES_DIR)
  gtopt_find_external_case(_cen1y "chile/medium_long_term/cen_long_term_1y")
  if(_cen1y)
    get_filename_component(_numerics_default "${_cen1y}" DIRECTORY)
  endif()
endif()
set(GTOPT_NUMERICS_CASES_DIR "${_numerics_default}" CACHE PATH
    "Directory holding the large cases used by the numerics tests")

if(GTOPT_NUMERICS_TESTS)
  set(CHECK_CONDITIONING_PY
      "${CMAKE_CURRENT_LIST_DIR}/../tools/check_case_conditioning.py")
  include(${CMAKE_SCRIPTS_DIR}/add_conditioning_case.cmake)

  # cen_long_term_1y, monolithic, tangent_signed_flow losses + Kirchhoff,
  # 339 buses.  Raw matrix range 10.8 decades (loss rows up to 1e5, theta
  # rows down to 1.6e-6), 5.9 decades after the case's ruiz equilibration.
  # Only phase 1 (April, 10 blocks) is solved (PHASES 1 deactivates the
  # other phases and their stages).  It matches phase 1 of the 12-phase
  # run (kappa within 1e-6, objective within 3e-8), and it is the only
  # phase whose objective is solver-independent: later phases inherit the
  # end state of a degenerate earlier optimum (HiGHS and CPLEX differ by
  # 5e-3 in phase 3 of the full run), so (d) would not hold for HiGHS on
  # the full horizon.
  #
  # Measured kappa (this test, phase 1 | max over the 12-phase run):
  #   cplex_case        case options               9.9e7  | 1.68e9
  #   highs_case        case options               2.9e8  | 1.63e9
  #   highs_eqnone      equilibration_method=none  3.2e16 | 9.8e16
  #   cplex_aggressive  solver scaling=aggressive  2.2e5  | 4.7e6
  # kappa(highs_eqnone) / kappa(highs_case) = 1.1e8.
  # Objective: 1.5540931657e8 in every variant (rel. diff <= 3e-14).
  set(_cen1y_common
      CASE_DIR "${GTOPT_NUMERICS_CASES_DIR}/cen_long_term_1y"
      CASE_JSON cen_long_term_1y.json
      PHASES 1
      LABELS "numerics;heavy")
  # The thresholds below were measured with the kappa ESTIMATE; pin it
  # (overrides the suite-wide GTOPT_KAPPA_MODE=exact — exact kappa on a
  # 42k-row LP would cost far more than the solve).
  set(_cen1y_set method=monolithic solver_options.threads=4
                 solver_options.kappa_mode=estimate)

  add_conditioning_variant(numerics_cen_1y cplex_case ${_cen1y_common}
    SOLVER cplex SET ${_cen1y_set})
  add_conditioning_variant(numerics_cen_1y highs_case ${_cen1y_common}
    SOLVER highs SET ${_cen1y_set})
  add_conditioning_variant(numerics_cen_1y highs_eqnone ${_cen1y_common}
    SOLVER highs
    SET ${_cen1y_set} lp_matrix_options.equilibration_method=none)
  add_conditioning_variant(numerics_cen_1y cplex_aggressive ${_cen1y_common}
    SOLVER cplex SET ${_cen1y_set} solver_options.scaling=aggressive)

  add_conditioning_check(numerics_cen_1y
    VARIANTS cplex_case highs_case highs_eqnone cplex_aggressive
    LABELS "numerics;heavy"
    ARGS
      # (a) badly conditioned with the case's own options (9.9e7 measured)
      --kappa-above cplex_case:1e7
      # (b) dropping gtopt equilibration costs >= 1e2 in kappa (1.1e8 measured)
      --kappa-ratio-at-least highs_eqnone:highs_case:100
      # (c) CPLEX aggressive scaling brings it under 1e7 (2.2e5 measured)
      --kappa-below cplex_aggressive:1e7
      # (d) same optimum in every variant
      --objective-reference cplex_case
      --objective-reltol 1e-5)
endif()

# ---- Numerical-stability monitor (e2e) ----
# `gtopt_check_output --numerics` solves a case, dumps its LPs (--lp-only
# --lp-file) and checks, against the committed baselines in
# numerics/numerical_stability_baselines.json (per case and solver, log10
# tolerances): the largest per-cell kappa (GTOPT_KAPPA_MODE=exact), kappa
# growth over SDDP iterations, the matrix / objective / RHS / bound ranges,
# tiny/huge matrix entries, the cut-coefficient range, every cell optimal
# and no numerical warnings in the log.  To refresh the baselines on
# purpose see docs/numerical-stability.md (--update-baselines).
# Small cases: ~5 s each, in the default set (label "numstab").  A solver
# whose plugin is missing skips (exit 77).
set(NUMSTAB_BASELINES
    "${CMAKE_CURRENT_LIST_DIR}/numerics/numerical_stability_baselines.json")
function(add_numstab_case name solver case_json)
  cmake_parse_arguments(ARG "" "PHASES;TIMEOUT" "SET;LABELS" ${ARGN})
  if(NOT DEFINED ARG_PHASES)
    set(ARG_PHASES 0)
  endif()
  if(NOT DEFINED ARG_TIMEOUT)
    set(ARG_TIMEOUT 300)
  endif()
  if(NOT DEFINED ARG_LABELS)
    set(ARG_LABELS "numstab")
  endif()
  set(_set_args "")
  foreach(_kv IN LISTS ARG_SET)
    list(APPEND _set_args --set "${_kv}")
  endforeach()
  add_test(NAME numstab_${name}_${solver}
    COMMAND ${Python3_EXECUTABLE} -m gtopt_check_output --numerics
      --case ${name} --solver ${solver}
      --baselines "${NUMSTAB_BASELINES}"
      --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/numstab/${name}_${solver}"
      --gtopt "${GTOPT_EXECUTABLE_FILE}"
      --case-json "${case_json}"
      --phases ${ARG_PHASES}
      --top 5
      ${_set_args}
    WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/../scripts")
  set_tests_properties(numstab_${name}_${solver} PROPERTIES
    ENVIRONMENT "GTOPT_KAPPA_MODE=exact"
    TIMEOUT ${ARG_TIMEOUT}
    SKIP_RETURN_CODE 77
    LABELS "${ARG_LABELS}")
endfunction()

foreach(_solver highs cplex)
  # Monolithic DC OPF with Kirchhoff and binding line limits.
  add_numstab_case(ieee_14b ${_solver} "${CASES_DIR}/ieee_14b/ieee_14b.json")
  # SDDP, 8 iterations: kappa growth from the cuts, cut-coefficient range.
  add_numstab_case(sddp_hydro_3phase ${_solver}
    "${CASES_DIR}/sddp_hydro_3phase/sddp_hydro_3phase.json"
    SET sddp_options.max_iterations=8)
  # Piecewise line losses.
  add_numstab_case(line_loss_envelope ${_solver}
    "${CASES_DIR}/line_loss_envelope/line_loss_envelope.json")
endforeach()

# Large LP: the CEN 2-year case (PLP conversion; Kirchhoff, piecewise_direct
# line losses, 245 buses), first phase only, monolithic.  Only with
# GTOPT_NUMERICS_TESTS=ON and the case repository (GTOPT_CASES_DIR).
if(GTOPT_NUMERICS_TESTS)
  gtopt_find_external_case(_cen2y "chile/medium_long_term/gtopt_case_2y")
  if(_cen2y)
    foreach(_solver highs cplex)
      add_numstab_case(cen_2y_phase1 ${_solver}
        "${_cen2y}/gtopt_case_2y.json"
        PHASES 1
        SET method=monolithic
        TIMEOUT 3600
        LABELS "numerics;heavy;numstab")
    endforeach()
  else()
    message(STATUS "numstab_cen_2y_phase1: chile/medium_long_term/"
                   "gtopt_case_2y not found under GTOPT_CASES_DIR -- "
                   "not registered")
  endif()
endif()

# ---- Pandapower comparison tests ----
add_pandapower_comparison(s1b)
add_pandapower_comparison(ieee_4b_ori)
add_pandapower_comparison(ieee30b)
add_pandapower_comparison(ieee_57b)
add_pandapower_comparison(bat_4b_24)

# ---- Target: generate pandapower network JSON files ----
# Run 'cmake --build . --target generate-pandapower-nets' to save a
# pandapower_net.json file into each case directory.  Requires gtopt_compare
# and pandapower to be installed or available in the source tree.
if(COMPARE_PANDAPOWER_PROGRAM OR (COMPARE_PANDAPOWER_PYTHON AND COMPARE_PANDAPOWER_SCRIPTS_DIR))
  foreach(_pp_case s1b ieee_4b_ori ieee30b ieee_57b)
    if(COMPARE_PANDAPOWER_PROGRAM)
      list(APPEND _generate_pandapower_commands
        COMMAND "${COMPARE_PANDAPOWER_PROGRAM}"
          --case "${_pp_case}"
          --save-pandapower-file "${CASES_DIR}/${_pp_case}/pandapower_net.json"
      )
    else()
      list(APPEND _generate_pandapower_commands
        COMMAND ${CMAKE_COMMAND} -E env
          "PYTHONPATH=${COMPARE_PANDAPOWER_SCRIPTS_DIR}"
          "${COMPARE_PANDAPOWER_PYTHON}" -m gtopt_compare
            --case "${_pp_case}"
            --save-pandapower-file "${CASES_DIR}/${_pp_case}/pandapower_net.json"
      )
    endif()
  endforeach()

  add_custom_target(generate-pandapower-nets
    ${_generate_pandapower_commands}
    COMMENT "Generating pandapower network JSON files in cases/ directories"
    VERBATIM
  )
endif()

# ---- Verification runs request the exact kappa ----
# Release builds default to kappa_mode=off (GTOPT_KAPPA_MODE_DEFAULT=auto);
# every test registered in this directory runs with GTOPT_KAPPA_MODE=exact
# instead, so the e2e / integration outputs carry the exact condition
# number whatever the build type.  A test that pins its own
# solver_options.kappa_mode (the numerics variants above) still wins.
# Golden comparisons ignore the kappa / max_kappa columns
# (tools/gtopt_compare_csv.py), so they stay stable.
get_property(_gtopt_it_tests DIRECTORY PROPERTY TESTS)
foreach(_t IN LISTS _gtopt_it_tests)
  set_property(TEST "${_t}" APPEND PROPERTY ENVIRONMENT "GTOPT_KAPPA_MODE=exact")
endforeach()

# Single-flow batteries on the 2-year SEN case (external, gated on
# GTOPT_CASES_DIR only): global battery_flow_mode = single with a
# per-battery split override on the batteries that use split-only
# features (source_generator, ...); one SDDP iteration.  Gate: the
# phase-1 forward opex of each scene (same state, no cuts) within 1e-6,
# and no priced spill (zero-price spills are degenerate).  The totals of
# a 1-iteration SDDP follow path-dependent trajectories (alternative
# optima at zero prices) and are only printed.
# tools/check_battery_single_flow.py.
gtopt_find_external_case(_bat_sf_2y "chile/medium_long_term/gtopt_case_2y")
if(_bat_sf_2y)
  add_test(NAME ext_battery_single_flow_case_2y
    COMMAND ${Python3_EXECUTABLE}
      "${CMAKE_CURRENT_LIST_DIR}/../tools/check_battery_single_flow.py"
      --gtopt "${GTOPT_EXECUTABLE_FILE}"
      --case-json "${_bat_sf_2y}/gtopt_case_2y.json"
      --work-dir "${CMAKE_CURRENT_BINARY_DIR}/test_output/battery_single_flow_2y"
      --compare first-phase --rel-tol 1e-6
      --extra=--set --extra=sddp_options.max_iterations=1)
  set_tests_properties(ext_battery_single_flow_case_2y PROPERTIES
    LABELS "battery;slow" TIMEOUT 7200 RUN_SERIAL TRUE)
endif()

# ---- A check runs its solve (keep this block last) ----
# Every DEPENDS of this directory means "reads the output of" (a _check /
# _validate / _compare of its _solve, a hot-start load of the save run).
# DEPENDS only orders tests that are both selected: `ctest
# --rerun-failed`, `-R <check>` or a label split that keeps the check but
# not its solve ran the check against a missing or STALE output dir --
# the tanda 22 "master" re-run of e2e_wtt_travel_*_sddp_check reported
# "solution.csv: missing" for that reason alone.  Each dependency is now
# also a fixture (FIXTURES_SETUP named after it), so ctest adds the solve
# to any selection holding the check, and a failed solve marks the check
# "Not Run" instead of checking a stale output.  Ordering is unchanged.
get_property(_gtopt_fx_tests DIRECTORY PROPERTY TESTS)
foreach(_t IN LISTS _gtopt_fx_tests)
  get_test_property("${_t}" DEPENDS _deps)
  if(NOT _deps)
    continue()
  endif()
  foreach(_d IN LISTS _deps)
    if(NOT TEST "${_d}")
      continue()
    endif()
    set_property(TEST "${_d}" APPEND PROPERTY FIXTURES_SETUP "fx_${_d}")
    set_property(TEST "${_t}" APPEND PROPERTY FIXTURES_REQUIRED "fx_${_d}")
  endforeach()
endforeach()
# Regression: selecting only a check pulls in its solve.
add_test(NAME e2e_check_selects_its_solve
  COMMAND ${CMAKE_CTEST_COMMAND} --show-only=json-v1
          -R "^e2e_wtt_travel_lag_sddp_check$"
  WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(e2e_check_selects_its_solve PROPERTIES
  PASS_REGULAR_EXPRESSION "\"name\" *: *\"e2e_wtt_travel_lag_sddp_solve\""
  TIMEOUT 120)

# A build without Arrow has neither Parquet input nor Parquet output: the
# cases with Parquet tables and the runs that ask for Parquet output
# (add_sddp_case; the sealed rm_4b_hard feeds a Parquet table) are disabled
# there, with every test that reads their output.
if(NOT GTOPT_USE_ARROW)
  get_property(_off GLOBAL PROPERTY GTOPT_PARQUET_TESTS)
  foreach(_t IN LISTS _gtopt_fx_tests)
    if(_t MATCHES
       "^(case_lp_only|script_case_lp_only_json|e2e)_(c0|c1|aysen_sea|aysen_sea_dc|pncp_sic2006_2m)_"
       OR _t MATCHES "^(fingerprint_golden_c0|cli_ieee4_parquet_stats|tool_check_equilibration_invariance|e2e_rm_4b_hard.*_sealed)$")
      list(APPEND _off "${_t}")
    endif()
  endforeach()
  set(_n_before -1)
  list(LENGTH _off _n_off)
  while(NOT _n_off EQUAL _n_before)
    set(_n_before ${_n_off})
    foreach(_t IN LISTS _gtopt_fx_tests)
      get_test_property("${_t}" DEPENDS _deps)
      foreach(_d IN LISTS _deps)
        if("${_d}" IN_LIST _off)
          list(APPEND _off "${_t}")
          break()
        endif()
      endforeach()
    endforeach()
    list(REMOVE_DUPLICATES _off)
    list(LENGTH _off _n_off)
  endwhile()
  foreach(_t IN LISTS _off)
    if(TEST "${_t}")
      set_tests_properties("${_t}" PROPERTIES DISABLED TRUE)
    endif()
  endforeach()
  message(STATUS "GTOPT_USE_ARROW=OFF: ${_n_off} integration tests that need "
                 "Parquet are disabled")
endif()
