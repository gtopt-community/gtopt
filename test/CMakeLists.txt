cmake_minimum_required(VERSION 3.31.6)

project(gtoptTests LANGUAGES CXX)

# ---- Shared cmake module path ----
list(APPEND CMAKE_MODULE_PATH
     "${CMAKE_CURRENT_LIST_DIR}/../cmake_local"
     "${CMAKE_CURRENT_LIST_DIR}/../cmake"
)

# ---- Ninja job pools (limit parallelism to avoid OOM) ----
include(ProcessorCount)
ProcessorCount(NPROC)
if(NPROC EQUAL 0)
  set(NPROC 4)
endif()
math(EXPR LINK_JOBS "(${NPROC} + 1) / 2")

set_property(GLOBAL PROPERTY JOB_POOLS
  compile=${NPROC}
  link=${LINK_JOBS}
)
set(CMAKE_JOB_POOL_COMPILE compile)
set(CMAKE_JOB_POOL_LINK    link)

# ---- Build defaults ----
include(BuildTypeDefault)
include(CxxStandard)
include(Ccache)
include(FastLinker)

# ---- Options ----
option(ENABLE_TEST_COVERAGE "Enable test coverage" OFF)
option(TEST_INSTALLED_VERSION "Test the version found by find_package" OFF)
# Cascade/SDDP test files are integration-style tests masquerading as unit
# tests: each TEST_CASE runs a full multi-stage planning solve and takes
# 2-26 s, totalling ~2 min wall in the unit-test binary.  Default ON to
# preserve the current behaviour; turn OFF for a sub-minute ctest sweep
# (the heavier suites still get exercised by the integration tests).
option(GTOPT_BUILD_HEAVY_UNIT_TESTS
       "Include cascade/SDDP integration-style unit tests" ON)

set(CPPCHECK_ARGS
    "--check-level=exhaustive" "--suppress=returnDanglingLifetime" "--suppress=internalAstError"
)

# ---- Compiler checks and tools ----
include(CompilerCheck)
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/tools.cmake")

# ---- Dependencies ----
option(CPM_USE_LOCAL_PACKAGES "Try find_package first" ON)
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/CPM.cmake")

if(TEST_INSTALLED_VERSION)
  find_package(gtopt REQUIRED)
elseif(NOT TARGET gtopt::gtopt)
  CPMAddPackage(NAME gtopt SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/..")
endif()

CPMAddPackage(
  NAME doctest
  GITHUB_REPOSITORY doctest/doctest
  VERSION 2.5.3
  GIT_TAG 2d0a9359a60c51affe2a9bebb1be1dca47868151 # v2.5.3
  DOWNLOAD_ONLY YES
)
add_library(doctest::doctest INTERFACE IMPORTED)
target_include_directories(doctest::doctest INTERFACE "${doctest_SOURCE_DIR}")
# Force __COUNTER__ for anonymous names: with unity builds, multiple .cpp files
# are batched into single TUs, so __LINE__ collisions occur when two files have
# TEST_CASE on the same line number.  Doctest 2.5 switched to __LINE__ for
# clang >= 22, but __COUNTER__ is required for unity builds.
# This also works with doctest 2.4 (which already defaults to __COUNTER__).
target_compile_definitions(doctest::doctest INTERFACE "DOCTEST_COUNTER=__COUNTER__")
message(STATUS "Using doctest ${CPM_PACKAGE_doctest_VERSION}")

# LLNL/units: TEST-ONLY independent oracle for share/gtopt/units_catalog.json
# (internal units-library evaluation).  Every catalog
# entry's explicit `llnl` expression must give the catalog factor and
# dimension.  Not linked into the library or the gtopt binary.  LLNL's
# top-level namespace `units` would be ambiguous with `gtopt::units`
# under `using namespace gtopt;`, so its only user,
# source/test_units_llnl_oracle.cpp, is kept out of the unity batches
# (UNITS_NAMESPACE renaming is broken in v0.13.1: hard-coded `units::`).
option(GTOPT_TEST_UNITS_ORACLE
       "Cross-check the unit catalog against LLNL/units in gtoptTests" ON)
if(GTOPT_TEST_UNITS_ORACLE)
  CPMAddPackage(
    NAME llnl_units
    GITHUB_REPOSITORY LLNL/units
    VERSION 0.13.1
    GIT_TAG 491c6e5a9f8d8725b82f32f3d5498a58c9544a13 # v0.13.1
    OPTIONS "UNITS_ENABLE_TESTS OFF"
            "UNITS_BUILD_STATIC_LIBRARY ON"
            "UNITS_BUILD_SHARED_LIBRARY OFF"
            "UNITS_BUILD_OBJECT_LIBRARY OFF"
            "UNITS_BUILD_CONVERTER_APP OFF"
            "UNITS_BUILD_WEBSERVER OFF"
            "UNITS_INSTALL OFF"
            "UNITS_CMAKE_PROJECT_NAME LLNLUNITS"
    SYSTEM YES
    EXCLUDE_FROM_ALL YES
  )
endif()

include(ClangFormat)

# ---- Test executable ----
file(GLOB sources CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/source/[a-zA-Z]*.cpp"
     "${CMAKE_CURRENT_SOURCE_DIR}/source/json/[a-zA-Z]*.cpp"
)
list(FILTER sources EXCLUDE REGEX "test_benchmark_")

# Windows (docs/design/windows-port.md, milestone M3): test files that
# exercise POSIX-only mechanisms (fork, posix_spawn, dlopen/ELF, rlimits,
# uid/umask, signals beyond the console events, the openat2 sandbox, the
# sealed loader) are not built on Windows yet.  Each is ported (or split
# into a portable and a POSIX part) as the feature it tests is ported.
if(WIN32)
  # test_atomic_file: posix_spawn, rlimits, O_TMPFILE, umask (the portable
  # part is in test_platform_windows_port.cpp); the credential, cut
  # audit/seal, install manifest and run-policy tests set POSIX modes
  # (chmod 0644 / 0755) that their checks then read; lp_debug_writer_path
  # runs fake "#!/bin/sh" compressors from a PATH it controls.
  set(GTOPT_TEST_POSIX_ONLY
      test_atomic_file
      test_case_credential
      test_case_credential_units
      test_cut_audit
      test_cut_audit_e2e
      test_cut_audit_parquet
      test_cut_audit_part2_e2e
      test_cut_seal
      test_cut_seal_file
      test_install_manifest
      test_logging_exit_flush
      test_logging_robust
      test_lp_debug_writer_path
      test_run_policy_case_keys
      test_check_lp_spawn
      test_confidential_mode
      test_fixedmilp_warmstart
      test_nlp_registry
      test_off_mode_collection_drop
      test_path_sandbox
      test_plugin_integrity
      test_plugin_trust
      test_process_util
      test_run_policy
      test_sealed_loader
      test_secure_file
      test_signal_manager
      test_signal_manager_solve
      test_solver_registry)
  foreach(_posix_only IN LISTS GTOPT_TEST_POSIX_ONLY)
    list(FILTER sources EXCLUDE REGEX "/${_posix_only}\\.cpp$")
  endforeach()
  list(LENGTH GTOPT_TEST_POSIX_ONLY _n_posix_only)
  message(STATUS "Windows: ${_n_posix_only} POSIX-only test files not built")
endif()

if(NOT GTOPT_USE_ARROW AND NOT DEFINED GTOPT_BUILD_HEAVY_UNIT_TESTS)
  # The cascade/SDDP test families build their fixtures through the
  # aperture/cascade helpers, which are Arrow-typed.
  # In a no-Arrow build default them off unless the user asked
  # explicitly; the OFF binary is validated on those paths by the
  # end-to-end cascade/SDDP case runs instead.
  set(GTOPT_BUILD_HEAVY_UNIT_TESTS OFF)
endif()
if(NOT GTOPT_BUILD_HEAVY_UNIT_TESTS)
  # Exclude the cascade/SDDP families entirely.  They are uniformly heavy
  # (every TEST_CASE runs a full planning solve), so file-level gating is
  # the right granularity.  Note: shared helper headers
  # (cascade_helpers.hpp, sddp_helpers.hpp, aperture_data_cache.hpp) are
  # header-only and not in the glob, so dropping the .cpp files is safe.
  list(FILTER sources EXCLUDE REGEX "test_cascade_")
  list(FILTER sources EXCLUDE REGEX "test_sddp_")
  # The forward-sampling cut oracle runs 24 SDDP solves of 8 iterations
  # (3 forward samplings x 4 cut sharings x 2 backward_resolve_target).
  list(FILTER sources EXCLUDE REGEX "test_cut_oracle_forward_sampling")
  message(STATUS
          "GTOPT_BUILD_HEAVY_UNIT_TESTS=OFF: dropping cascade/SDDP tests")
endif()

# Issue #1053: without Arrow the parquet/Arrow-fixture tests cannot
# compile at all (no arrow headers, no parquet writer for inputs).  Every
# test source that includes an Arrow/Parquet header WITHOUT a
# GTOPT_USE_ARROW guard must be listed here; the check below enforces it
# in every configuration, so a new Arrow fixture fails the (default)
# Arrow build at configure time instead of the OFF build at link time.
set(GTOPT_TEST_ARROW_ONLY
    test_ac_check_tie_merge
    test_ac_operating_point
    test_active_bool_json
    test_active_schedule_file
    test_agreement_rewards
    test_ampl_future_cost
    test_ampl_options
    test_ampl_reservoir_sddp
    test_ampl_state
    test_anonymous_staging
    test_aperture_cache_advanced
    test_aperture_order_wetness
    test_aperture_renorm_validity
    test_aperture_system
    test_array_index_lock
    test_array_index_traits
    test_arrow_input_guards
    test_arrow_input_hardening
    test_basis_reload_warmstart
    test_battery_commitment_opt_in
    test_battery_file_sched
    test_battery_simultaneity
    test_benders_cut_pi_convention
    test_bound_rule_volume_sum
    test_boundary_cuts_compressed_path
    test_boundary_cuts_parquet
    test_cascade_3level
    test_cascade_cut_inheritance
    test_cascade_forget
    test_cascade_identical_levels
    test_cascade_inherit_keys
    test_cascade_integration
    test_cascade_level_file_filter
    test_cascade_method
    test_cascade_output_parquet
    test_cascade_recover
    test_cascade_recover_hotstart
    test_cascade_reduced_levels
    test_cascade_stop_resume
    test_cascade_system_file_pampl
    test_cascade_transitions
    test_case_credential_units
    test_commitment_fixed_status_long
    test_commitment_startup_tier_boundary
    test_compressed_csv_readers
    test_compressed_json_input
    test_confidential_mode
    test_config_precedence_e2e
    test_coverage_gaps_sddp_cut_prune
    test_cplex_solve_iterations
    test_csv_table_writer
    test_cut_audit_e2e
    test_cut_audit_lp_paths
    test_cut_audit_parquet
    test_cut_audit_part2_e2e
    test_cut_oracle_aperture_drop
    test_cut_oracle_basic
    test_cut_oracle_cascade
    test_cut_oracle_hydro_thermal
    test_cut_oracle_matrix
    test_cut_oracle_matrix2
    test_cut_oracle_one_phi
    test_cut_oracle_option
    test_cut_oracle_persistence
    test_cut_oracle_turbine
    test_cut_seal
    test_cut_seal_file
    test_cut_splice_discount_last
    test_cut_splice_target_discount
    test_cut_transfer
    test_cut_unit_probability
    test_decision_variable_nonanticipative
    test_demand_fail_segments
    test_elastic_energy_pricing
    test_elastic_value_absolute_price
    test_emissions_objective_supply
    test_energy_equivalent_factor
    test_fcut_log
    test_feasibility_cut_transfer
    test_file_io
    test_fix_integers_sos2_duals
    test_fmin_rule_month_combine
    test_future_cost
    test_future_cost_alpha_output
    test_future_cost_single_source
    test_generator_gcost_scenario
    test_generator_profile_formulation
    test_hot_uncovered
    test_ieee9b_equilibration
    test_inflow_bound_rule
    test_input_traits
    test_irrigation_reset_cross_phase
    test_json_write_utf8
    test_kappa_mode
    test_line_overload_single_col
    test_line_phase_shifter
    test_line_thermal_limit
    test_long_index_build
    test_long_index_e2e
    test_long_index_shared
    test_long_input_index
    test_long_input_index_st
    test_long_input_pivot
    test_long_input_schedule
    test_low_memory_compress_cut_replay
    test_lowmem_cell_memory
    test_lowmem_pass_scale_sharing
    test_lowmem_sddp_cell_invariance
    test_lp_build_invariants
    test_lp_file_boundary_cuts
    test_lp_file_solve_e2e
    test_lp_label_sharing
    test_lp_label_style
    test_lp_mps_output
    test_lp_names_and_fingerprint
    test_lp_scales
    test_lp_size_elimination_shortcuts
    test_lp_size_zero_bound_skip
    test_memory_checksum_options
    test_memory_options
    test_missing_cuts_file
    test_monolithic_boundary_cuts
    test_off_mode_collection_drop
    test_output_cert
    test_output_context
    test_output_dense_integer
    test_output_encoding
    test_output_extract_identity
    test_output_long_form
    test_output_plan
    test_output_plan_max_cells
    test_output_scene_sink
    test_parquet
    test_path_sandbox
    test_period_hours_blocks
    test_planning_lp_paths
    test_point_sampling_extra
    test_quiet_default_warnings
    test_reserve_ac_support
    test_reserve_market
    test_reservoir_overflow_spill
    test_reservoir_seepage_hull
    test_reservoir_seepage_max_of_lines
    test_resident_storage
    test_resource_limits
    test_run_control
    test_run_manifest
    test_sddp_algorithm_switch
    test_sddp_alpha_floor
    test_sddp_alpha_floor_batch
    test_sddp_alpha_relax
    test_sddp_alpha_release
    test_sddp_aperture_cut_resolve
    test_sddp_aperture_dedup
    test_sddp_aperture_drops
    test_sddp_aperture_fcuts
    test_sddp_aperture_functions
    test_sddp_aperture_null_fcut
    test_sddp_aperture_partial_cut
    test_sddp_aperture_reforward
    test_sddp_aperture_relax
    test_sddp_aperture_solve_order
    test_sddp_aperture_wettest
    test_sddp_ar_inflow
    test_sddp_async
    test_sddp_backtrack_no_progress
    test_sddp_backward_coeff_consistency
    test_sddp_backward_resolve_target
    test_sddp_basis_cross
    test_sddp_benders_cut
    test_sddp_bound_stall
    test_sddp_boundary_cuts_clone_replay
    test_sddp_boundary_cuts_dual_readback
    test_sddp_boundary_cuts_low_memory_replay
    test_sddp_boundary_cuts_mean_shift
    test_sddp_boundary_cuts_phi_expectation
    test_sddp_boundary_cuts_reservoir_name_map
    test_sddp_boundary_cuts_round_trip
    test_sddp_boundary_cuts_solve_effect
    test_sddp_boundary_cuts_volume_right
    test_sddp_bounds_sanity
    test_sddp_capacity_cuts
    test_sddp_coverage
    test_sddp_cut_dedup
    test_sddp_cut_io
    test_sddp_cut_oracle
    test_sddp_cut_parquet
    test_sddp_cut_parquet_errors
    test_sddp_cut_parquet_orphans
    test_sddp_cut_sharing
    test_sddp_dependent_hydrology
    test_sddp_dual_shared_literature
    test_sddp_error_lp
    test_sddp_expansion_sharing
    test_sddp_failure_dump
    test_sddp_fcut_audit
    test_sddp_fcut_edge_duals
    test_sddp_fcut_tolerance_churn
    test_sddp_feasibility_cut_links
    test_sddp_forward_aperture_paths
    test_sddp_forward_crossover
    test_sddp_forward_fail_stop
    test_sddp_forward_infeas_rollback
    test_sddp_forward_infeas_rollback_scope
    test_sddp_forward_sampling
    test_sddp_forward_seed_usable
    test_sddp_forward_stop
    test_sddp_gap_convergence
    test_sddp_hot_start_load
    test_sddp_iteration_modes
    test_sddp_lb_overshoot_probe
    test_sddp_literature_benchmarks
    test_sddp_markov
    test_sddp_memory_saving_volume_rules
    test_sddp_method
    test_sddp_off_compress_parity
    test_sddp_per_cell_release
    test_sddp_planning_options
    test_sddp_run_determinism
    test_sddp_save_cuts_sideeffects
    test_sddp_setup_stop
    test_sddp_simple_commitment
    test_sddp_stateless
    test_sddp_strengthened_cuts
    test_sddp_update_lp
    test_signal_manager_solve
    test_solution_cache_storage
    test_state_reader_nonoptimal
    test_state_variable_loading
    test_storage_auto_scale
    test_storage_cycle_close
    test_storage_dual_sign
    test_storage_retirement
    test_table_file_writer
    test_uididx_traits
    test_update_context
    test_user_model
    test_user_storage_equivalence
    test_validate_planning_bounds
    test_warm_solver_params
    test_write_failure_cuts
    )
foreach(_src IN LISTS sources)
  get_filename_component(_stem "${_src}" NAME_WE)
  if(_stem IN_LIST GTOPT_TEST_ARROW_ONLY)
    continue()
  endif()
  file(STRINGS "${_src}" _arrow_inc REGEX "^#include <(arrow|parquet)/")
  if(_arrow_inc)
    file(STRINGS "${_src}" _arrow_guard REGEX "GTOPT_USE_ARROW")
    if(NOT _arrow_guard)
      message(FATAL_ERROR
              "${_stem}.cpp includes Arrow/Parquet headers without a "
              "GTOPT_USE_ARROW guard: add it to GTOPT_TEST_ARROW_ONLY "
              "(test/CMakeLists.txt) or guard the Arrow code")
    endif()
  endif()
endforeach()

if(NOT GTOPT_USE_ARROW)
  # The OFF build is validated by the dual-backend native CSV tests
  # (test_csv_native, test_csv_dialect_sniff), the gtopt_core link checks,
  # the fuzz_csv_native target and an end-to-end CSV case.  Porting these
  # fixtures to dual-backend CSV (so the OFF suite is complete) is
  # still pending.
  foreach(_arrow_only IN LISTS GTOPT_TEST_ARROW_ONLY)
    list(FILTER sources EXCLUDE REGEX "/${_arrow_only}\\.cpp$")
  endforeach()
  list(LENGTH GTOPT_TEST_ARROW_ONLY _n_arrow_only)
  message(STATUS
          "GTOPT_USE_ARROW=OFF: ${_n_arrow_only} Arrow-fixture test files "
          "not built")
endif()

# Move main.cpp to the front of the source list so that Ninja schedules
# its compilation before the unity batches.  It defines
# DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN (standalone TU) and benefits from
# starting first to reduce critical-path build time.
set(_priority_src "${CMAKE_CURRENT_SOURCE_DIR}/source/main.cpp")
list(REMOVE_ITEM sources "${_priority_src}")
list(PREPEND sources "${_priority_src}")

add_executable(${PROJECT_NAME} ${sources})
# The plugin-identity tests read the test executable's GNU build-id; most
# toolchains emit it by default, a self-built clang/lld does not.
if(NOT APPLE AND NOT WIN32)
  target_link_options(${PROJECT_NAME} PRIVATE "LINKER:--build-id=sha1")
endif()
# MinGW-w64 GCC + GNU ld: linking gtoptTests.exe ran the GitHub
# windows-2025 runner's ld out of memory.  Besides CIFast's -g0 there
# (cmake_local/BuildTypeDefault.cmake), GNU ld trades speed for memory and
# drops any debug info of other build types.  The native MSYS2 preset now
# links with lld (GTOPT_FAST_LINKER=ON, FastLinker.cmake), which needs
# far less memory and does not take these GNU-only options.
if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
   AND NOT (GTOPT_FAST_LINKER AND LLD_LINKER))
  target_link_options(${PROJECT_NAME} PRIVATE "LINKER:--no-keep-memory"
                      "LINKER:--reduce-memory-overheads" "LINKER:--strip-debug")
endif()

target_link_libraries(
  ${PROJECT_NAME}
  doctest::doctest
  gtopt::gtopt
)

# ---- Dynamic exports: none ----
# gtoptTests exports nothing (ExecutableExports.cmake): no std:: copy of
# its own may become the one a dlopen'd plugin binds to.
include(ExecutableExports)
gtopt_limit_executable_exports(${PROJECT_NAME})

# ---- Fake versioned-table plugins (test_plugin_loader.cpp) ----
# Plain C tables, no gtopt code; written next to gtoptTests in
# fake_plugins/, which the test finds from its own executable path.
if(NOT APPLE AND NOT WIN32)
  foreach(_fake ok badabi)
    add_library(gtopt_faketable_${_fake} MODULE
                "${CMAKE_CURRENT_SOURCE_DIR}/fake_plugin/fake_table_plugin.cpp")
    set_target_properties(gtopt_faketable_${_fake} PROPERTIES
      PREFIX "lib" OUTPUT_NAME "gtopt_faketable_${_fake}"
      LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake_plugins")
    add_dependencies(${PROJECT_NAME} gtopt_faketable_${_fake})
  endforeach()
  target_compile_definitions(gtopt_faketable_badabi PRIVATE FAKE_TABLE_ABI=8)
  # Fake stability oracle tables (test_oracle_plugin.cpp), same directory
  foreach(_fake fake fakebadabi faketrunc)
    add_library(gtopt_oracle_${_fake} MODULE
                "${CMAKE_CURRENT_SOURCE_DIR}/fake_plugin/fake_oracle_plugin.cpp")
    target_include_directories(gtopt_oracle_${_fake}
                               PRIVATE "${PROJECT_SOURCE_DIR}/../include")
    set_target_properties(gtopt_oracle_${_fake} PROPERTIES
      PREFIX "lib" OUTPUT_NAME "gtopt_oracle_${_fake}"
      LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake_plugins")
    add_dependencies(${PROJECT_NAME} gtopt_oracle_${_fake})
  endforeach()
  target_compile_definitions(gtopt_oracle_fakebadabi
                             PRIVATE "FAKE_ORACLE_ABI=(GTOPT_ORACLE_ABI+1)")
  # A table that names the right ABI but is smaller than the struct: the
  # struct_size gate (not the abi gate) must refuse it.
  target_compile_definitions(gtopt_oracle_faketrunc
                             PRIVATE "FAKE_ORACLE_STRUCT_SIZE=(sizeof(gtopt_oracle_ops)-sizeof(void*))")
endif()

# ---- Fake commercial solver plugin (test_gtopt_cli.cpp, #1120) ----
# Records being opened / asked for a backend: `gtopt --version` must
# never open it.  Its own directory, which no plugin search covers.
if(NOT APPLE AND NOT WIN32)
  add_library(gtopt_fake_commercial_solver MODULE
              "${CMAKE_CURRENT_SOURCE_DIR}/fake_plugin/fake_commercial_solver_plugin.cpp")
  set_target_properties(gtopt_fake_commercial_solver PROPERTIES
    PREFIX "lib" OUTPUT_NAME "gtopt_solver_cplex"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake_commercial_plugins")
  add_dependencies(${PROJECT_NAME} gtopt_fake_commercial_solver)
  target_compile_definitions(${PROJECT_NAME}
                             PRIVATE GTOPT_TEST_FAKE_COMMERCIAL_PLUGIN=1)
endif()

# ---- gtopt_core links alone ----
# A program that links ONLY gtopt::gtopt_core and touches every core
# piece: proves the core closure never reaches into libgtopt (the
# contract gtopt-stability relies on).  Built with the tests, run by ctest.
if(TARGET gtopt::gtopt_core)
  add_executable(gtoptCoreLinkCheck
                 "${CMAKE_CURRENT_SOURCE_DIR}/core_link/core_link_check.cpp")
  target_link_libraries(gtoptCoreLinkCheck PRIVATE gtopt::gtopt_core)
  add_dependencies(${PROJECT_NAME} gtoptCoreLinkCheck)
  add_test(NAME gtopt_core.link_check COMMAND gtoptCoreLinkCheck)
  set_tests_properties(gtopt_core.link_check PROPERTIES TIMEOUT 60)
  # acpf::Workspace: zero heap allocations after warm-up (counting
  # operator new of its own; core only).  Not under the sanitizers that
  # interpose the allocator (Address, Memory, Thread, Leak): their
  # runtime defines the global operator new / delete itself, so the
  # program's replacement is a duplicate symbol at link time, and the
  # count would include the runtime's own allocations anyway.
  if(USE_SANITIZER MATCHES "Address|Memory|Thread|Leak")
    message(STATUS "gtopt_core.acpf_zero_alloc skipped: USE_SANITIZER="
                   "'${USE_SANITIZER}' replaces the global operator new")
  else()
    add_executable(gtoptAcpfAllocCheck
                   "${CMAKE_CURRENT_SOURCE_DIR}/core_link/acpf_alloc_check.cpp")
    target_link_libraries(gtoptAcpfAllocCheck PRIVATE gtopt::gtopt_core)
    add_dependencies(${PROJECT_NAME} gtoptAcpfAllocCheck)
    add_test(NAME gtopt_core.acpf_zero_alloc COMMAND gtoptAcpfAllocCheck)
    set_tests_properties(gtopt_core.acpf_zero_alloc PROPERTIES TIMEOUT 60)
  endif()
endif()

# ---- An installed gtopt is usable ----
# Install the gtopt library project to a temporary prefix and build a
# consumer with find_package(gtopt) that links gtopt::gtopt_core and
# gtopt::gtopt (test/install_consumer).  Needs the library + headers
# install rules (-DGTOPT_INSTALL_LIBRARY=ON -DGTOPT_INSTALL_HEADERS=ON).
if(TARGET gtopt::gtopt_core AND GTOPT_INSTALL_LIBRARY AND GTOPT_INSTALL_HEADERS)
  add_test(
    NAME gtopt.install_consumer
    COMMAND
      "${CMAKE_COMMAND}" "-DGTOPT_BUILD_DIR=${gtopt_BINARY_DIR}"
      "-DCONSUMER_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/install_consumer"
      "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/install_consumer_work"
      "-DCXX=${CMAKE_CXX_COMPILER}" "-DGENERATOR=${CMAKE_GENERATOR}"
      "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
      "-DPREFIX_PATH=${CMAKE_PREFIX_PATH}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/install_consumer/run_install_consumer.cmake")
  set_tests_properties(gtopt.install_consumer PROPERTIES
    TIMEOUT 900 LABELS "slow" RUN_SERIAL TRUE)
endif()

# ---- Unity build ----
# main.cpp is treated the same as every other test file: it participates
# in unity batching.  Its DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN works because
# the list(PREPEND) above makes it the first file in the source list and
# therefore the first #include in its unity batch, so the macro is defined
# before <doctest/doctest.h> is first processed.
# -DGTOPT_TIDY_NON_UNITY=ON overrides this (one TU per test file, for the
# clang-tidy compile database; see cmake_local/UnityBuild.cmake).
set(GTOPT_UNITY_BUILD ON)
include(UnityBuild)
# GTOPT_TEST_UNITY_BATCH test files per unity batch (default 11, about
# 19 batches = 19 compile jobs on the ~200 test files).  Smaller batches
# rebuild less after a one-file edit or a hub-header touch, larger ones
# parse the shared headers fewer times in a full build.  Per UNITY_GROUP:
#   source/      (~163 files) → ceil(163/11) = 15 batches
#   source/json/ (~ 39 files) → ceil( 39/11) =  4 batches
set(GTOPT_TEST_UNITY_BATCH 11 CACHE STRING
    "Test files per gtoptTests unity batch (default 11)")
if(NOT GTOPT_TEST_UNITY_BATCH MATCHES "^[1-9][0-9]*$")
  message(FATAL_ERROR
          "GTOPT_TEST_UNITY_BATCH must be a positive integer, "
          "got '${GTOPT_TEST_UNITY_BATCH}'")
endif()
target_enable_unity_build(${PROJECT_NAME} BATCH_SIZE ${GTOPT_TEST_UNITY_BATCH})

# ---- Optimisation of the test executable under AddressSanitizer ----
# The nightly ASan + UBSan build uses -O1.  Clang's optimiser then needs
# more than an hour for some unity batches of test code (InstCombine on
# the instrumented CHECK expressions).  Compile the test code itself at
# -O0 there; the library keeps the build type's level.
if(USE_SANITIZER MATCHES "[Aa]ddress")
  target_compile_options(${PROJECT_NAME} PRIVATE "$<$<COMPILE_LANGUAGE:CXX,C>:-O0>")
endif()

# ---- Debug info of the test executable ----
# GTOPT_TEST_DEBUG_INFO applies to gtoptTests only (the library keeps the
# build type's flags, -g1 in CIFast):
#   g1 -- the build type's debug flags, unchanged
#   gz -- the same debug info, zstd-compressed in the objects and in the
#         linked binary (-gz=zstd at compile and link); gdb/addr2line still
#         give file:line.  Falls back to g1 when the toolchain lacks it.
#   g0 -- no debug info (-g0): smallest, but backtraces lose file:line
set(GTOPT_TEST_DEBUG_INFO "g1" CACHE STRING
    "Debug info of gtoptTests: g1 (build type), gz (zstd-compressed), g0")
set_property(CACHE GTOPT_TEST_DEBUG_INFO PROPERTY STRINGS g1 gz g0)
if(GTOPT_TEST_DEBUG_INFO STREQUAL "g0")
  target_compile_options(${PROJECT_NAME} PRIVATE "$<$<COMPILE_LANGUAGE:CXX,C>:-g0>")
elseif(GTOPT_TEST_DEBUG_INFO STREQUAL "gz")
  if(MSVC OR APPLE)
    message(STATUS "GTOPT_TEST_DEBUG_INFO=gz: not supported here, using g1")
  else()
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_FLAGS "-g1 -gz=zstd")
    set(CMAKE_REQUIRED_LINK_OPTIONS "-gz=zstd")
    check_cxx_source_compiles("int main() { return 0; }" GTOPT_HAVE_GZ_ZSTD)
    unset(CMAKE_REQUIRED_FLAGS)
    unset(CMAKE_REQUIRED_LINK_OPTIONS)
    if(GTOPT_HAVE_GZ_ZSTD)
      target_compile_options(${PROJECT_NAME}
                             PRIVATE "$<$<COMPILE_LANGUAGE:CXX,C>:-gz=zstd>")
      target_link_options(${PROJECT_NAME} PRIVATE "-gz=zstd")
    else()
      message(STATUS "GTOPT_TEST_DEBUG_INFO=gz: toolchain lacks -gz=zstd, "
                     "using g1")
    endif()
  endif()
elseif(NOT GTOPT_TEST_DEBUG_INFO STREQUAL "g1")
  message(FATAL_ERROR "GTOPT_TEST_DEBUG_INFO must be g1, gz or g0, "
                      "got '${GTOPT_TEST_DEBUG_INFO}'")
endif()

# ---- Precompiled headers ----
include(PrecompiledHeaders)
target_gtopt_pch(${PROJECT_NAME})

if(NOT TEST_INSTALLED_VERSION)
  include(CompilerWarnings)
  target_set_warnings(${PROJECT_NAME})
  target_compile_definitions(
    ${PROJECT_NAME}
    PUBLIC "$<$<COMPILE_LANG_AND_ID:CXX,MSVC>:DOCTEST_CONFIG_USE_STD_HEADERS>"
  )
endif()

# In-tree paths for the tests: `share/gtopt` (shipped dialect
# dictionaries; the library itself never probes it), `cases/` (tests that
# build the canonical cases directly), `test/fixtures` (minisign test key
# and signatures made by the stock minisign tool, cut files, ...) and the
# checkout root (GTOPT_TEST_SOURCE_ROOT, private TMPDIR block below).
# GTOPT_TEST_RUNTIME_PATHS (default ON): the macros call
# gtopt::test::checkout_path() (test/source/test_paths.hpp), defined in a
# generated .cpp in the build dir, so no test compile line carries the
# absolute checkout path and ccache shares test objects across checkouts.
# OFF: string-literal compile definitions, as before.
option(GTOPT_TEST_RUNTIME_PATHS
       "Test in-tree paths from one generated .cpp (ccache reuse across checkouts)"
       ON)
if(GTOPT_TEST_RUNTIME_PATHS)
  cmake_path(SET _gtopt_test_root NORMALIZE "${CMAKE_CURRENT_SOURCE_DIR}/..")
  string(REGEX REPLACE "/$" "" _gtopt_test_root "${_gtopt_test_root}")
  set(_gtopt_test_paths_cpp "${CMAKE_CURRENT_BINARY_DIR}/gtopt_test_paths.cpp")
  file(CONFIGURE OUTPUT "${_gtopt_test_paths_cpp}" @ONLY CONTENT [=[
// generated by test/CMakeLists.txt (GTOPT_TEST_RUNTIME_PATHS)
#include <filesystem>
#include <string_view>

namespace gtopt::test
{
std::filesystem::path checkout_path(std::string_view rel)
{
  const std::filesystem::path root {"@_gtopt_test_root@"};
  return rel.empty() ? root : root / rel;
}
}  // namespace gtopt::test
]=])
  set_source_files_properties("${_gtopt_test_paths_cpp}"
                              PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
  target_sources(${PROJECT_NAME} PRIVATE "${_gtopt_test_paths_cpp}")
  target_compile_definitions(${PROJECT_NAME} PRIVATE GTOPT_TEST_RUNTIME_PATHS=1)
else()
  target_compile_definitions(
    ${PROJECT_NAME}
    PRIVATE GTOPT_TEST_SHARE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../share/gtopt"
            GTOPT_TEST_CASES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../cases"
            GTOPT_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
  )
endif()

if(GTOPT_TEST_UNITS_ORACLE AND TARGET llnlunits::units)
  target_link_libraries(${PROJECT_NAME} llnlunits::units)
  set_source_files_properties(
    "${CMAKE_CURRENT_SOURCE_DIR}/source/test_units_llnl_oracle.cpp"
    PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON
               COMPILE_DEFINITIONS "GTOPT_HAVE_LLNL_UNITS=1")
endif()

# The configured GTOPT_PLUGIN_CHECK_DEFAULT (cache option of the library),
# so test_plugin_integrity.cpp can check it reached the compiled code.
if(DEFINED GTOPT_PLUGIN_CHECK_DEFAULT)
  string(TOLOWER "${GTOPT_PLUGIN_CHECK_DEFAULT}" _gtopt_test_plugin_check)
  target_compile_definitions(
    ${PROJECT_NAME}
    PRIVATE GTOPT_TEST_PLUGIN_CHECK_DEFAULT="${_gtopt_test_plugin_check}"
  )
endif()

# The HiGHS pin baked into the HiGHS plugin (cmake_local/FindHiGHS.cmake),
# so test_solver_version_pin.cpp can check it reached the plugin.
if(GTOPT_HIGHS_PIN_VERSION)
  target_compile_definitions(
    ${PROJECT_NAME}
    PRIVATE GTOPT_TEST_HIGHS_PIN_VERSION="${GTOPT_HIGHS_PIN_VERSION}"
  )
endif()

# The plugin / shared-library suffixes CMake uses on this platform, so
# test_platform_layer.cpp checks platform::plugin_suffix and
# shared_library_suffix against them (macOS: .so modules, .dylib libraries).
target_compile_definitions(
  ${PROJECT_NAME}
  PRIVATE GTOPT_TEST_MODULE_SUFFIX="${CMAKE_SHARED_MODULE_SUFFIX}"
          GTOPT_TEST_SHARED_LIBRARY_SUFFIX="${CMAKE_SHARED_LIBRARY_SUFFIX}"
)

# ---- Ensure solver plugins are rebuilt before running tests ----
include(GtoptPlugin)
gtopt_require_solver_plugins(${PROJECT_NAME})

# ---- Test registration ----
enable_testing()
include(TestParallelism)
# Private TMPDIR per test (option GTOPT_TEST_PRIVATE_TMPDIR, default ON):
# the configure-time tests get TMPDIR=<root>/<name> from the module (root
# outside the source tree, one per build dir); the doctest-discovered ones
# get GTOPT_TEST_TMPDIR_BASE below and main.cpp makes a per-process
# directory under it (see main.cpp).
include(TestPrivateTmpdir)
include(TestHermeticPython)
include(TestSanitizerEnv)
# The walker of TestHermeticPython reaches every test: this one only prints
# its environment, which must carry the checkout's scripts/ on PYTHONPATH.
if(GTOPT_TEST_HERMETIC_PYTHON)
  get_filename_component(_hermetic_scripts
                         "${CMAKE_CURRENT_SOURCE_DIR}/../scripts" REALPATH)
  add_test(NAME gtopt.hermetic_python_pythonpath
           COMMAND ${CMAKE_COMMAND} -E environment)
  set_tests_properties(gtopt.hermetic_python_pythonpath PROPERTIES
    ENVIRONMENT "PYTHONPATH=/test/own/entry"
    PASS_REGULAR_EXPRESSION
      "PYTHONPATH=${_hermetic_scripts}:/test/own/entry")
endif()
set(_gtopt_doctest_env)
if(GTOPT_TEST_PRIVATE_TMPDIR)
  target_compile_definitions(${PROJECT_NAME} PRIVATE GTOPT_TEST_PRIVATE_TMPDIR=1)
  if(NOT GTOPT_TEST_RUNTIME_PATHS)
    target_compile_definitions(${PROJECT_NAME} PRIVATE
      "GTOPT_TEST_SOURCE_ROOT=\"${CMAKE_CURRENT_SOURCE_DIR}/..\"")
  endif()
  list(APPEND _gtopt_doctest_env
       "GTOPT_TEST_TMPDIR_BASE=${GTOPT_TEST_TMP_ROOT}/gtoptTests")
endif()
# Thread cap per test process (GTOPT_TEST_THREAD_CAP, default 2; 0 = no
# cap): GTOPT_TEST_THREADS bounds the work pools and the solvers' default
# thread count (cmake_local/TestThreadCap.cmake).
include(TestThreadCap)
if(GTOPT_TEST_THREAD_CAP GREATER 0)
  list(APPEND _gtopt_doctest_env "GTOPT_TEST_THREADS=${GTOPT_TEST_THREAD_CAP}")
endif()
# Sanitizer builds: dlopen of the Ipopt NLP plugin runs MPI_Init from
# libipopt's ELF initialiser, and Open MPI's memory patcher crashes under
# the ASan/TSan interceptors (SIGSEGV in opal_common_ucx_mca_register,
# nightly 2026-12-18: the AC-OPF cases, NlpRegistry, gtopt --solvers).
# The patcher only feeds Open MPI's registration-cache hooks.
if(USE_SANITIZER)
  list(APPEND _gtopt_doctest_env "OMPI_MCA_memory=^patcher")
endif()
include("${doctest_SOURCE_DIR}/scripts/cmake/doctest.cmake")
# TIMEOUT backstop: a wedged solver call (e.g. a NaN row making CPLEX
# iterate forever, as once observed on the
# elastic-mode fixture) becomes a bounded failure instead of holding the
# whole ctest run hostage.  3600 s clears the slowest legitimate SDDP
# integration tests (~2400 s under a fully loaded -j20 run) with margin.
# Discovery mode: GTOPT_DOCTEST_DISCOVERY = lazy (default: the test list
# is made by the first ctest after a relink, not after every link) |
# post_build | doctest (upstream script); cmake_local/DoctestDiscover.cmake.
# Labels: each doctest::test_suite("x") is the ctest label x (solver_matrix,
# diag, heavy, perf; `ctest -LE "slow|diag|heavy|perf|solver_matrix"`).
# Cost hints (GTOPT_TEST_COST_HINTS, default ON): COST from the measured
# CTestCostData.txt when it holds the test, else from test/test_costs.txt,
# so `ctest -jN` starts the longest cases first even in a fresh build dir.
option(GTOPT_TEST_COST_HINTS
       "Set ctest COST of gtoptTests cases from test/test_costs.txt" ON)
set(_gtopt_doctest_cost_args)
if(GTOPT_TEST_COST_HINTS)
  set(_gtopt_doctest_cost_args
      COST_FILE "${CMAKE_CURRENT_SOURCE_DIR}/test_costs.txt"
      COST_DATA "${CMAKE_BINARY_DIR}/Testing/Temporary/CTestCostData.txt")
endif()
include(DoctestDiscover)
gtopt_doctest_discover_tests(${PROJECT_NAME} ${_gtopt_doctest_cost_args}
                             PROPERTIES TIMEOUT 3600
                             ENVIRONMENT ${_gtopt_doctest_env})

# Guard: a ';' in a test-case name makes doctest_discover_tests register
# a filter that matches nothing, so ctest reports "Passed" without running
# the test.  Fail loudly instead (cheap: one --list-test-cases call).
add_test(
  NAME gtoptTests.test_names_no_semicolon
  COMMAND ${CMAKE_COMMAND} -DTEST_EXECUTABLE=$<TARGET_FILE:${PROJECT_NAME}>
          -P "${CMAKE_CURRENT_LIST_DIR}/check_test_names.cmake"
)
set_tests_properties(gtoptTests.test_names_no_semicolon PROPERTIES TIMEOUT 120)

# The lazy / post_build discovery registers one entry per test case even
# for names holding '[' / ']' / '\' / UTF-8 (an unbalanced '[' once merged
# 8130 test cases into one entry that ran none).  Fake executable (sh).
if(NOT WIN32)
  add_test(
    NAME cmake.doctest_discovery_names
    COMMAND ${CMAKE_COMMAND}
            "-DCMAKE_LOCAL=${CMAKE_CURRENT_SOURCE_DIR}/../cmake_local"
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/doctest_discovery_names"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_doctest_discovery_names.cmake"
  )
  set_tests_properties(cmake.doctest_discovery_names PROPERTIES TIMEOUT 120)
endif()

# Arrow/Parquet pin (cmake_local/ArrowPin.cmake, tools/dep_audit.lock):
# configure against fake Arrow packages -- another major fails, the
# opt-out only warns, the pinned version passes.  No build needed.  Not
# registered when this build itself opts out of the pin
# (GTOPT_ALLOW_UNPINNED_ARROW, e.g. the MSYS2 preset with the distro's
# Arrow): the dep audit then sees the unpinned host Arrow and fails.
# Nor without Arrow (GTOPT_USE_ARROW=OFF): there is no pin to check.
if(GTOPT_USE_ARROW AND NOT GTOPT_ALLOW_UNPINNED_ARROW)
  add_test(
    NAME cmake.arrow_pin
    COMMAND ${CMAKE_COMMAND} "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/.."
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/arrow_pin_check"
            "-DGENERATOR=${CMAKE_GENERATOR}"
            "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
            "-DPYTHON=${GTOPT_DEP_AUDIT_PYTHON}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_arrow_pin.cmake"
  )
  set_tests_properties(cmake.arrow_pin PROPERTIES TIMEOUT 300)
endif()

# cmake_local/FindHiGHS.cmake on fake prefixes: HIGHS_ROOT_DIR wins over
# CMAKE_PREFIX_PATH (headers AND library), the -hipo preference, the static
# HiPO archives, FATAL on a mixed install.  No build needed (seconds).
if(NOT WIN32)
  find_program(GTOPT_BASH bash)
  if(GTOPT_BASH)
    add_test(
      NAME cmake.find_highs
      COMMAND "${GTOPT_BASH}"
              "${CMAKE_CURRENT_SOURCE_DIR}/../tools/test_find_highs.sh"
    )
    set_tests_properties(cmake.find_highs PROPERTIES TIMEOUT 120)
  endif()
endif()

# install(CODE) / install(SCRIPT) run in cmake_install.cmake without the
# project's policies: no IN_LIST & co. there (CMake 3.31 rejects them;
# 1.4.0 release blocker).  Static scan, no build needed.
find_program(GTOPT_PYTHON3 NAMES python3)
if(GTOPT_PYTHON3)
  add_test(
    NAME cmake.install_code_policies
    COMMAND "${GTOPT_PYTHON3}" -I
            "${CMAKE_CURRENT_SOURCE_DIR}/../tools/check_install_code_policies.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/.."
  )
  set_tests_properties(cmake.install_code_policies PROPERTIES TIMEOUT 120)
endif()

# ELF / Mach-O link spellings (cmake_local/LinkerPlatform.cmake): both
# branches checked on any host, Linux values unchanged.  No build needed.
add_test(
  NAME cmake.linker_platform
  COMMAND ${CMAKE_COMMAND} "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/.."
          -P "${CMAKE_CURRENT_SOURCE_DIR}/check_linker_platform.cmake"
)
set_tests_properties(cmake.linker_platform PROPERTIES TIMEOUT 60)

# Build revision (cmake_local/GitRevision.cmake): only v* release tags name
# it, never a newer backup/* tag.  Scratch git repo, no build needed.
add_test(
  NAME cmake.git_revision_vtags
  COMMAND ${CMAKE_COMMAND} "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/.."
          "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/git_revision_check"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/check_git_revision.cmake"
)
set_tests_properties(cmake.git_revision_vtags PROPERTIES TIMEOUT 120)

# $GTOPT_PLUGIN_DIR is read once, when the SolverRegistry singleton is
# built, so its search-order canary needs the variable set at process
# start: run that one test case in its own process with a canary dir.
set(GTOPT_PLUGIN_DIR_CANARY "${CMAKE_CURRENT_BINARY_DIR}/plugin_dir_canary")
file(MAKE_DIRECTORY "${GTOPT_PLUGIN_DIR_CANARY}")
add_test(
  NAME gtoptTests.plugin_dir_env_canary
  COMMAND $<TARGET_FILE:${PROJECT_NAME}>
          "--test-case=SolverRegistry - GTOPT_PLUGIN_DIR canary*"
)
set_tests_properties(
  gtoptTests.plugin_dir_env_canary
  PROPERTIES ENVIRONMENT "GTOPT_PLUGIN_DIR=${GTOPT_PLUGIN_DIR_CANARY}"
             TIMEOUT 120
)

# Isolation: a gtopt_main() run with lp_compression=gzip must not leave
# the process-wide LP codec at gzip for the write_lp tests that run after
# it in the same process (ctest otherwise runs each case alone).
add_test(
  NAME gtoptTests.lp_codec_isolation
  COMMAND $<TARGET_FILE:${PROJECT_NAME}>
          "--test-case=gtopt_main - lp_debug with gzip writes compressed LP files,write_lp: a compression failure leaves nothing,PlanningLP::write_lp compresses the dump on request"
          --order-by=file
)
set_tests_properties(gtoptTests.lp_codec_isolation
                     PROPERTIES ENVIRONMENT "${_gtopt_doctest_env}" TIMEOUT 300)

# Two concurrent gtoptTests processes running a fixed-name probe must not
# collide: proves the per-process private TMPDIR made by main.cpp.
if(GTOPT_TEST_PRIVATE_TMPDIR)
  add_test(
    NAME gtoptTests.private_tmpdir_concurrent
    COMMAND ${CMAKE_COMMAND} -DTEST_EXECUTABLE=$<TARGET_FILE:${PROJECT_NAME}>
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/private_tmpdir_check"
            -P "${CMAKE_CURRENT_LIST_DIR}/check_private_tmpdir.cmake"
  )
  set_tests_properties(gtoptTests.private_tmpdir_concurrent
                       PROPERTIES TIMEOUT 300)
endif()

# check_install_rpath_scan.cmake: configure_install_rpath() follows the
# transitive link graph (gtopt -> gtopt_core -> Parquet -> Arrow) to the
# non-system library directories, and keeps the plugin
# order.  Configures a mini project with fake libraries: hermetic,
# whatever Arrow the host has.  The installed-ELF counterpart is
# gtopt.install_runpath (standalone/CMakeLists.txt).
if(NOT APPLE AND NOT WIN32)
  add_test(
    NAME gtopt.install_rpath_scan
    COMMAND ${CMAKE_COMMAND}
            "-DCMAKE_LOCAL=${CMAKE_CURRENT_SOURCE_DIR}/../cmake_local"
            "-DCXX=${CMAKE_CXX_COMPILER}" "-DGENERATOR=${CMAKE_GENERATOR}"
            "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/install_rpath_scan_run"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_install_rpath_scan.cmake"
  )
  set_tests_properties(gtopt.install_rpath_scan PROPERTIES TIMEOUT 120)
  # Regression: run it with the make program's directory OFF the PATH
  # (as a non-login shell on a host with ninja in ~/.local/bin); it
  # must pass from CMAKE_MAKE_PROGRAM alone.  A make program in a system
  # directory stays (removing /usr/bin would drop the toolchain too).
  if(CMAKE_MAKE_PROGRAM)
    get_filename_component(_make_dir "${CMAKE_MAKE_PROGRAM}" DIRECTORY)
    if(NOT _make_dir MATCHES "^/(usr/)?s?bin$")
      # The configure-time PATH minus that directory, as `set:` (the
      # `path_list_remove` operation is not in CMake 3.31, the minimum:
      # ctest reported the test as BAD_COMMAND there).
      string(REPLACE ":" ";" _rpath_scan_path "$ENV{PATH}")
      list(REMOVE_ITEM _rpath_scan_path "${_make_dir}")
      list(JOIN _rpath_scan_path ":" _rpath_scan_path)
      set_tests_properties(gtopt.install_rpath_scan PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=set:${_rpath_scan_path}")
    endif()
  endif()
endif()

# ---- Plugin trust: --plugin-trust strict and --plugin-allowlist ----
# check_plugin_runpath.cmake: the installed HiGHS plugin searches the
# linked HiGHS directory before <prefix>/lib, so a stray libhighs.so.1 in
# the prefix is never loaded.  readelf + ldd only.
if(TARGET gtopt_solver_highs AND CMAKE_READELF AND NOT APPLE AND NOT WIN32
   AND NOT GTOPT_STATIC_BUILD)
  add_test(
    NAME gtopt.plugin_runpath
    COMMAND ${CMAKE_COMMAND} "-DPLUGIN=$<TARGET_FILE:gtopt_solver_highs>"
            "-DINSTALL_RPATH=$<JOIN:$<TARGET_PROPERTY:gtopt_solver_highs,INSTALL_RPATH>,:>"
            "-DREADELF=${CMAKE_READELF}"
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/plugin_runpath_run"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_plugin_runpath.cmake"
  )
  set_tests_properties(gtopt.plugin_runpath
                       PROPERTIES TIMEOUT 60 LABELS plugin_integrity)
endif()
# Same check for the Ipopt NLP plugin (DT_RPATH: --disable-new-dtags).
if(TARGET gtopt_nlp_ipopt AND CMAKE_READELF AND NOT APPLE AND NOT WIN32
   AND NOT GTOPT_STATIC_BUILD)
  add_test(
    NAME gtopt.plugin_runpath.ipopt
    COMMAND ${CMAKE_COMMAND} "-DPLUGIN=$<TARGET_FILE:gtopt_nlp_ipopt>"
            -DLIB=ipopt
            "-DINSTALL_RPATH=$<JOIN:$<TARGET_PROPERTY:gtopt_nlp_ipopt,INSTALL_RPATH>,:>"
            "-DREADELF=${CMAKE_READELF}"
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/plugin_runpath_ipopt_run"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_plugin_runpath.cmake"
  )
  set_tests_properties(gtopt.plugin_runpath.ipopt
                       PROPERTIES TIMEOUT 60 LABELS plugin_integrity)
endif()

# check_plugin_trust.cmake runs the real gtopt with a copy of the HiGHS
# plugin in the pinned directory (docs/security.md).
# (Plugin tests: not in a sealed static build, which has no plugins.)
if(TARGET gtopt_solver_highs AND TARGET gtoptStandalone AND NOT APPLE
   AND NOT WIN32 AND NOT GTOPT_STATIC_BUILD)
  add_test(
    NAME gtopt.plugin_trust
    COMMAND ${CMAKE_COMMAND} "-DGTOPT=$<TARGET_FILE:gtoptStandalone>"
            "-DPLUGIN=$<TARGET_FILE:gtopt_solver_highs>"
            "-DCASE=${CMAKE_CURRENT_SOURCE_DIR}/../cases/ieee_4b_ori/ieee_4b_ori.json"
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/plugin_trust_run"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_plugin_trust.cmake"
  )
  set_tests_properties(gtopt.plugin_trust
                       PROPERTIES TIMEOUT 300 LABELS plugin_integrity)

  # Strict trust: every failed plugin check is a hard error (exit code 2).
  # TEST_HOOKS mirrors GTOPT_TEST_HOOKS (AUTO = all but Release/MinSizeRel)
  # for the probe-failure hook.
  string(TOUPPER "${GTOPT_TEST_HOOKS}" _strict_hooks_mode)
  if(_strict_hooks_mode STREQUAL "" OR _strict_hooks_mode STREQUAL "AUTO")
    set(_strict_hooks "$<IF:$<CONFIG:Release,MinSizeRel>,OFF,ON>")
  elseif(_strict_hooks_mode)
    set(_strict_hooks ON)
  else()
    set(_strict_hooks OFF)
  endif()
  add_test(
    NAME gtopt.plugin_trust_strict
    COMMAND ${CMAKE_COMMAND} "-DGTOPT=$<TARGET_FILE:gtoptStandalone>"
            "-DPLUGIN=$<TARGET_FILE:gtopt_solver_highs>"
            "-DCASE=${CMAKE_CURRENT_SOURCE_DIR}/../cases/ieee_4b_ori/ieee_4b_ori.json"
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/plugin_trust_strict_run"
            "-DTEST_HOOKS=${_strict_hooks}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_plugin_trust_strict.cmake"
  )
  set_tests_properties(gtopt.plugin_trust_strict
                       PROPERTIES TIMEOUT 300 LABELS plugin_integrity)

  # gdb can debug a gtopt that loaded its plugins, live and from a core
  # (plugins are mapped from /proc/<pid>/fd/<n>, never /proc/self/fd:
  # gdb resolves link-map names in its own process and hung).  Skipped
  # (77) without gdb and on a sanitizer build (a core of its shadow
  # address space cannot be written within the check's 60 s).
  add_test(
    NAME gtopt.gdb_debuggable
    COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/../tools/check_gdb_debuggable.sh"
            "$<TARGET_FILE:gtoptStandalone>"
  )
  set_tests_properties(gtopt.gdb_debuggable
                       PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77
                                  LABELS plugin_integrity)
endif()

# ---- Fake solver library: the identity check refuses it ----
# A fake HiGHS that reports the pinned version (LD_PRELOAD interposer and a
# libhighs.so.1 replacement for LD_LIBRARY_PATH), built only here, in the
# build tree.  check_fake_solver_library.cmake runs the real gtopt with it
# and requires exit code 3 with the solver-library identity refusal.
if(TARGET gtopt_solver_highs AND TARGET gtoptStandalone AND NOT APPLE
   AND NOT WIN32 AND NOT GTOPT_STATIC_BUILD AND GTOPT_HIGHS_PIN_VERSION MATCHES
                     "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
  set(_fake_defs GTOPT_FAKE_HIGHS_MAJOR=${CMAKE_MATCH_1}
                 GTOPT_FAKE_HIGHS_MINOR=${CMAKE_MATCH_2}
                 GTOPT_FAKE_HIGHS_PATCH=${CMAKE_MATCH_3})
  set(_fake_dir "${CMAKE_CURRENT_BINARY_DIR}/fake_solver_lib")
  set(_fake_src "${CMAKE_CURRENT_SOURCE_DIR}/fake_solver_lib")

  add_library(gtopt_fake_highs_preload SHARED
              "${_fake_src}/fake_highs_version.cpp")
  add_library(gtopt_fake_highs_real_stub SHARED
              "${_fake_src}/highs_real_stub.cpp")
  add_library(gtopt_fake_highs_libhighs SHARED
              "${_fake_src}/fake_highs_version.cpp")
  # Keep the DT_NEEDED although no stub symbol is used (--as-needed).
  target_link_options(gtopt_fake_highs_libhighs PRIVATE
                      "LINKER:--no-as-needed")
  target_link_libraries(gtopt_fake_highs_libhighs
                        PRIVATE gtopt_fake_highs_real_stub)
  # The fakes stand in for an uninstrumented third-party library and are
  # LD_PRELOADed into every process of the check, cmake itself included:
  # sanitizer instrumentation would leave them with undefined
  # __tsan_* / __asan_* references there (symbol lookup error, exit 127).
  if(USE_SANITIZER)
    foreach(_t gtopt_fake_highs_preload gtopt_fake_highs_real_stub
               gtopt_fake_highs_libhighs)
      target_compile_options(${_t} PRIVATE -fno-sanitize=all)
      target_link_options(${_t} PRIVATE -fno-sanitize=all)
    endforeach()
  endif()
  foreach(_t gtopt_fake_highs_preload gtopt_fake_highs_libhighs)
    target_compile_definitions(${_t} PRIVATE ${_fake_defs})
    target_include_directories(${_t} SYSTEM PRIVATE
      "$<TARGET_PROPERTY:gtopt_solver_highs,INCLUDE_DIRECTORIES>")
  endforeach()
  set_target_properties(gtopt_fake_highs_preload PROPERTIES
    OUTPUT_NAME gtopt_fake_highs
    LIBRARY_OUTPUT_DIRECTORY "${_fake_dir}/preload")
  set_target_properties(gtopt_fake_highs_real_stub PROPERTIES
    OUTPUT_NAME highs_real VERSION 1 SOVERSION 1
    LIBRARY_OUTPUT_DIRECTORY "${_fake_dir}/stub")
  set_target_properties(gtopt_fake_highs_libhighs PROPERTIES
    OUTPUT_NAME highs VERSION 1 SOVERSION 1 SKIP_BUILD_RPATH ON
    LIBRARY_OUTPUT_DIRECTORY "${_fake_dir}/libhighs")
  add_dependencies(${PROJECT_NAME} gtopt_fake_highs_preload
                   gtopt_fake_highs_libhighs)

  foreach(_mode preload ldpath)
    if(_mode STREQUAL "preload")
      set(_fake "$<TARGET_FILE:gtopt_fake_highs_preload>")
    else()
      set(_fake "$<TARGET_FILE:gtopt_fake_highs_libhighs>")
    endif()
    add_test(
      NAME gtopt.fake_solver_library.${_mode}
      COMMAND ${CMAKE_COMMAND} "-DGTOPT=$<TARGET_FILE:gtoptStandalone>"
              "-DPLUGIN=$<TARGET_FILE:gtopt_solver_highs>"
              "-DCASE=${CMAKE_CURRENT_SOURCE_DIR}/../cases/ieee_4b_ori/ieee_4b_ori.json"
              "-DFAKE=${_fake}" "-DMODE=${_mode}"
              "-DWORK=${_fake_dir}/run_${_mode}"
              -P "${CMAKE_CURRENT_SOURCE_DIR}/check_fake_solver_library.cmake"
    )
    set_tests_properties(gtopt.fake_solver_library.${_mode}
                         PROPERTIES TIMEOUT 300 LABELS plugin_integrity)
    # Same check with ONLY the HiGHS plugin visible (a CI runner without
    # COIN-OR): once HiGHS is refused no plugin loads at all.
    add_test(
      NAME gtopt.fake_solver_library.${_mode}.highs_only
      COMMAND ${CMAKE_COMMAND} "-DGTOPT=$<TARGET_FILE:gtoptStandalone>"
              "-DPLUGIN=$<TARGET_FILE:gtopt_solver_highs>"
              "-DCASE=${CMAKE_CURRENT_SOURCE_DIR}/../cases/ieee_4b_ori/ieee_4b_ori.json"
              "-DFAKE=${_fake}" "-DMODE=${_mode}" -DHIGHS_ONLY=ON
              "-DWORK=${_fake_dir}/run_${_mode}_highs_only"
              -P "${CMAKE_CURRENT_SOURCE_DIR}/check_fake_solver_library.cmake"
    )
    set_tests_properties(gtopt.fake_solver_library.${_mode}.highs_only
                         PROPERTIES TIMEOUT 300 LABELS plugin_integrity)
  endforeach()

  # A modified copy of the real libhighs with its build-id note intact:
  # refused only under -DGTOPT_SOLVER_LIB_FULL_HASH=ON, accepted otherwise.
  if(CMAKE_OBJCOPY AND CMAKE_READELF)
    add_test(
      NAME gtopt.fake_solver_library.tampered
      COMMAND ${CMAKE_COMMAND} "-DGTOPT=$<TARGET_FILE:gtoptStandalone>"
              "-DPLUGIN=$<TARGET_FILE:gtopt_solver_highs>"
              "-DCASE=${CMAKE_CURRENT_SOURCE_DIR}/../cases/ieee_4b_ori/ieee_4b_ori.json"
              "-DOBJCOPY=${CMAKE_OBJCOPY}" "-DREADELF=${CMAKE_READELF}"
              "-DFULL_HASH=${GTOPT_SOLVER_LIB_FULL_HASH}"
              "-DWORK=${_fake_dir}/run_tampered"
              -P "${CMAKE_CURRENT_SOURCE_DIR}/check_tampered_solver_library.cmake"
    )
    set_tests_properties(gtopt.fake_solver_library.tampered
                         PROPERTIES TIMEOUT 300 LABELS plugin_integrity)
  endif()
endif()

# ---- Coverage ----
include(Coverage)
if(ENABLE_TEST_COVERAGE)
  target_enable_coverage(${PROJECT_NAME})
  # Also instrument the gtopt library itself so that source/*.cpp files are
  # included in the coverage report (not just the headers).
  if(NOT TEST_INSTALLED_VERSION AND TARGET gtopt)
    target_enable_coverage(gtopt PRIVATE)
  endif()
  # gtopt_core (JSON canonical form, PluginLoader, ResourcePool, AC power
  # flow, sparse LU, sealed steps) is a library of its own: without this
  # its source/*.cpp never reach the report.
  if(NOT TEST_INSTALLED_VERSION AND TARGET gtopt_core)
    target_enable_coverage(gtopt_core PRIVATE)
  endif()
endif()
