# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Canonical options metadata for the gtopt JSON contract.

Pure data — partitions the flat ``options`` keys into the JSON
sub-objects (``sddp_options``, ``model_options``, ``simulation``,
``monolithic_options``, ``solver_options``).

The frozensets below mirror the C++ ``json_data_contract<...>`` field lists
in :file:`include/gtopt/json/*.hpp`.  Keep them in sync.

``_OPTIONS_FIELDS`` is the ordered list ``(key, description, default)``
that drives the rows of the ``options`` worksheet in igtopt's Excel
template (and any other consumer that needs the canonical option
catalog).

The default column of an option with a built-in default is read from
gtopt's defaults file (``share/gtopt/gtopt-defaults.conf``, bundled as
``gtopt_shared/data/gtopt-defaults.conf``) via
:func:`gtopt_shared.builtin_defaults.builtin_default`, so it can never
drift from the solver.  ``test_builtin_defaults_sync.py`` checks the rows
that still carry a literal.

Lifted from ``igtopt/_options_meta.py`` to ``gtopt_shared/`` on 2026-06-06
as part of issue #507 Phase 1.  The original ``igtopt._options_meta``
module remains as a thin re-export shim for backward compatibility.
"""

from __future__ import annotations

from typing import Any

from gtopt_shared.builtin_defaults import builtin_default as _builtin

# Keys that belong inside the ``sddp_options`` JSON sub-object.
# Must match the fields in ``json_data_contract<SddpOptions>`` in
# ``include/gtopt/json/json_sddp_options.hpp``.
SDDP_OPTION_KEYS: frozenset[str] = frozenset(
    {
        "cut_sharing_mode",
        "markov_states",
        "markov_transition",
        "cut_directory",
        "api_enabled",
        "max_iterations",
        "min_iterations",
        "convergence_tol",
        "elastic_penalty",
        "cut_recovery_mode",
        "recovery_mode",
        "save_per_iteration",
        "cuts_input_file",
        "sentinel_file",
        "setup_honours_stop",
        "hot_start_cuts_persist",
        "elastic_mode",
        "fact_eps",
        "fact_max_cycles",
        "fcut_log",
        "multi_cut_threshold",
        "feasibility_cut_links",
        "apertures",
        "num_apertures",
        "aperture_selection_mode",
        "aperture_quantile",
        "aperture_order_check",
        "aperture_order",
        "aperture_solve_order",
        "dependent_hydrology_mode",
        "aperture_directory",
        "aperture_system_file",
        "aperture_timeout",
        "save_aperture_lp",
        "aperture_use_manual_clone",
        "release_backends",
        "free_solver_scratch",
        "release_after_alpha",
        "share_cell_scales",
        "aperture_drop_fcuts",
        "aperture_chunk_mode",
        "aperture_chunk_size",
        "aperture_solve_mode",
        "aperture_screen_count",
        "aperture_seed_basis",
        "aperture_warm_presolve",
        "backward_update_lp",
        "aperture_dedup",
        "aperture_infeasibility",
        "aperture_fcut_sharing",
        "aperture_fcut_after_drops",
        "aperture_drop_weighting",
        "aperture_failure_dump",
        "aperture_failure_dump_max",
        "aperture_rescue",
        "aperture_timeout_retry",
        "aperture_fcut_cell_cut",
        "aperture_failure_value",
        "aperture_drop_floor_alpha_min",
        "aperture_fcut_eps",
        "aperture_fcut_max_repeats",
        "aperture_fcut_repeat_tol",
        "aperture_fcut_dump_after",
        "aperture_drop_tolerance",
        "forward_infeas_rollback_scope",
        "infeasibility_dump_after",
        "infeasibility_dump_iis",
        "infeasibility_dump_factor",
        "infeasibility_dump_keep",
        "infeasibility_dump_max_mb",
        "aperture_fcut_reduced_iterations",
        "basis_cross_mode",
        "forward_param_profile",
        "forward_warm_fallback_ratio",
        "backward_seed_source",
        "backward_warm_fallback_ratio",
        "aperture_timeout_barrier_factor",
        "aperture_barrier_after_timeouts",
        "aperture_timeout_floor",
        "aperture_barrier_reset",
        "forward_crossover_with_simulation",
        "algorithm_switch_iteration",
        "algorithm_after_switch",
        "simulation_state_mode",  # removed in 1.5.0: parsed, ignored
        "simulation_ub_check",
        "boundary_cuts_file",
        "boundary_cuts_mode",
        "boundary_cut_sharing_mode",
        "boundary_cuts_mean_shift",
        "boundary_max_iterations",
        "cut_drain_mode",
        "stop_simulation_mode",
        "stateless_mode",
        "cut_dedup",
        "api_stop_auth",
        "api_status_mode",
        "missing_cut_var_mode",
        "max_cuts_per_phase",
        "cut_prune_interval",
        "prune_dual_threshold",
        "single_cut_storage",
        "max_stored_cuts",
        "cut_filter_mode",
        "cut_filter_interval",
        "cut_filter_keep_recent_iters",
        "cut_filter_min_cell_cuts",
        "cut_filter_tol",
        "simulation_mode",
        "stationary_tol",
        "stationary_window",
        "stationary_lb_tol",
        "stationary_stop_with_fcuts",
        "stationary_gap_floor",
        "stationary_bound",
        "stationary_ub_best_filter",
        "stationary_ub_best_max_gap",
        "stationary_window_scope",
        "cut_audit_oracle",
        "cut_sharing_sync",
        "exchangeability_check",
        "shared_root_phase",
        "terminal_failure_threshold",
        "convergence_mode",
        "convergence_confidence",
        "cut_coeff_eps",
        "scale_alpha",
        "alpha_min",
        "alpha_floor_mode",
        "lower_bound_mode",
        "update_lp_skip",
        "forward_sampling_mode",
        "integer_cuts_mode",
        "strengthened_mip_time_limit",
        "forward_solver_options",
        "forward_max_fallbacks",
        "forward_fail_stop",
        "forward_no_progress_stop",
        "forward_snap_tol",
        "forward_tolerance_factor",
        "forward_roundoff_factor",
        "fcut_inward_margin",
        "multi_cut_projection",
        "fcut_deepen",
        "fcut_skip_implied",
        "cut_sign_check",
        "fcut_box_check",
        "elastic_algorithm",
        "elastic_second_pass",
        "forward_accept_elastic",
        "elastic_energy_alpha",
        "elastic_base_cost",
        "fcut_strip_edge_duals",
        "fcut_slack_cost_factor",
        "fcut_edge_nudge_shrink",
        "fcut_edge_dual_mode",
        "share_cut_own_scene",
        "cut_coeff_rel_eps",
        "cut_coeff_safe_drop",
        "forward_infeas_rollback",
        "backward_resolve_target",
        "aperture_cut_resolve",
        "backward_solver_options",
        "backward_max_fallbacks",
        "max_async_spread",
        "pool_max_process_swap_mb",
        "pool_swap_growth_mb",
        "low_memory_mode",
        "memory_codec",
        "memory_checksum",
        "lp_debug_passes",
    }
)

# Keys that belong inside the ``cascade_options`` JSON sub-object.
# Must match ``json_data_contract<CascadeOptions>``.  In the flat Excel
# sheet they carry a ``cascade_`` prefix; ``level_array`` /
# ``model_options`` / ``sddp_options`` take a JSON value in the cell.
CASCADE_OPTION_KEYS: frozenset[str] = frozenset(
    {
        "model_options",
        "sddp_options",
        "level_array",
        "write_level_outputs",
        "model_options_inherit",
        "reenter_changed_levels",
        "lazy_base_build",
    }
)

# Keys that belong inside the ``gas_options`` JSON sub-object.
# Must match ``json_data_contract<GasOptions>`` in
# ``include/gtopt/json/json_gas_options.hpp``.  Unique names, routed
# without a prefix.
GAS_OPTION_KEYS: frozenset[str] = frozenset(
    {
        "gas_specific_gravity",
        "gas_temperature",
        "compressibility",
        "slp_iterations",
        "slp_tolerance",
        "slp_damping",
        "slp_min_flow",
        "slp_initial_flow",
        "slp_proximal_cost",
        "linepack_cyclic",
    }
)

# Keys that belong inside the ``sanity_options`` JSON sub-object.
# Must match ``json_data_contract<SanityOptions>``.  In the flat Excel
# sheet they carry a ``sanity_`` prefix (``sanity_enable`` → ``enable``).
SANITY_OPTION_KEYS: frozenset[str] = frozenset(
    {
        "enable",
        "reward_fail_cost_ratio",
        "profile_tolerance",
        "line_x_outlier_factor",
        "line_x_min_class_size",
        "line_x_pu_max",
        "line_xr_max",
        "transformer_xr_max",
        "max_offenders",
        "seepage_check",
        "seepage_tolerance",
        "bound_check",
        "bound_check_max_lines",
        "pampl_limits",
        "state_bound_rule_check",
        "validation_threads",
        "hydro_factor_tolerance",
    }
)

# Keys that belong inside the ``resource_limits`` JSON sub-object.
# Must match ``json_data_contract<ResourceLimits>``.  In the flat Excel
# sheet they carry a ``resource_limits_`` prefix
# (``resource_limits_max_blocks`` → ``resource_limits.max_blocks``).
RESOURCE_LIMIT_OPTION_KEYS: frozenset[str] = frozenset(
    {
        "max_scenarios",
        "max_stages",
        "max_blocks",
        "max_lp_rows",
        "max_lp_cols",
        "max_lp_nonzeros",
        "max_input_file_size",
    }
)

# Keys that belong inside the ``input_options`` JSON sub-object.
# Must match ``json_data_contract<InputOptions>``.  In the flat Excel
# sheet they carry an ``input_options_`` prefix
# (``input_options_csv_delimiter`` → ``input_options.csv_delimiter``).
INPUT_OPTION_KEYS: frozenset[str] = frozenset(
    {
        "csv_delimiter",
        "csv_decimal",
        "null_cells",
        "missing_rows",
        "missing_cuts_file",
        "long_index_build",
        "schedule_value_cache",
        "uc_expression_cache",
    }
)

# Keys that belong inside the ``integrity_options`` JSON sub-object.
# Must match ``json_data_contract<IntegrityOptions>``.  In the flat Excel
# sheet they carry an ``integrity_`` prefix (``integrity_manifest`` →
# ``manifest``).
INTEGRITY_OPTION_KEYS: frozenset[str] = frozenset(
    {
        "manifest",
        "fingerprint_level",
        "deterministic",
        "policy_file",
        "policy_signature",
        "cut_verify",
        "cut_trust_dir",
        "cut_text_output",
        "cut_parquet_manifest",
        "cascade_cut_seal",
        "cascade_cut_seal_digest",
        "cut_page_checksum",
        "hot_start_cut_verify",
        "hot_start_cut_splice",
        "hot_start_cut_phase_map",
        "hot_start_cut_state_map",
        "hot_start_cut_source_discount_rate",
        "hot_start_cut_pv_offset_hours",
        "hot_start_cut_target_discount",
        "security_checks",
        "input_verify",
        "case_trust_dir",
        "case_credential",
        "output_cert",
        "output_sign_key",
        "decrypt_key_file",
        "encrypt_outputs",
        "seal_recipients",
        "confidential_audit",
        "bidder_keys_dir",
        "require_bidder_signature",
    }
)

# Keys that belong inside the ``reserve_market_options`` JSON sub-object.
# Must match ``json_data_contract<ReserveMarketOptions>``.  In the flat
# Excel sheet they carry a ``reserve_market_`` prefix
# (``reserve_market_clearing_rule`` → ``clearing_rule``).
RESERVE_MARKET_OPTION_KEYS: frozenset[str] = frozenset(
    {
        "clearing_rule",
        "priority_rhs",
        "epsilon",
        "bid_cost",
        "semicontinuous",
        "settlement",
        "settlement_nonbidder_cost",
        "cap_margin",
        "delta_array",
        "offer_time_scope",
        "offer_quantity_source",
        "delta_table",
        "raw_bands",
        "raw_zero_price",
        "raw_invalid_rows",
        "raw_hour_base",
        "publish_requirement_dual",
    }
)

#: Flat-sheet prefixes of the sub-objects whose keys are routed by prefix
#: (``solver_time_limit`` → ``solver_options.time_limit``).
PREFIXED_OPTION_SECTIONS: dict[str, str] = {
    "solver_": "solver_options",
    "monolithic_": "monolithic_options",
    "sanity_": "sanity_options",
    "integrity_": "integrity_options",
    "reserve_market_": "reserve_market_options",
    "cascade_": "cascade_options",
    "resource_limits_": "resource_limits",
    "input_options_": "input_options",
}

# Keys that belong inside the ``monolithic_options`` JSON sub-object.
# Must match the fields in ``json_data_contract<MonolithicOptions>``.
# In the flat Excel sheet these are prefixed with ``monolithic_`` to
# distinguish them from the identically-named SDDP fields.  The
# ``boundary_*`` keys here (and in ``SDDP_OPTION_KEYS``) are DEPRECATED
# aliases of the FutureCost element fields (see
# :mod:`gtopt_shared.future_cost`); they are kept only because the C++
# contract still parses them for the alias translation.
MONOLITHIC_OPTION_KEYS: frozenset[str] = frozenset(
    {
        "solve_mode",
        "boundary_cuts_file",
        "boundary_cuts_mode",
        "boundary_cut_sharing_mode",
        "boundary_max_iterations",
        "solver_options",
        "mip_start",
    }
)

# Keys that belong inside the ``solver_options`` JSON sub-object.
# Must match the fields in ``json_data_contract<SolverOptions>`` in
# ``include/gtopt/json/json_solver_options.hpp``.
# In the flat Excel sheet these are prefixed with ``solver_`` to
# distinguish them from other options (e.g.
# ``solver_time_limit`` → ``time_limit``).
SOLVER_OPTION_KEYS: frozenset[str] = frozenset(
    {
        "algorithm",
        "threads",
        "presolve",
        "optimal_eps",
        "feasible_eps",
        "barrier_eps",
        "mip_gap",
        "log_level",
        "time_limit",
        "scaling",
        "log_mode",
        "max_fallbacks",
        "crossover",
        "mip_gap_abs",
        "integrality_tolerance",
        "memory_emphasis",
        "mip_polish",
        "param_file",
        "advanced_basis",
        "barrier_solver",
        "hipo_engine",
        "dual_pricing",
        "mip_lp_algorithm",
        "mip_polish_algorithm",
        "mip_polish_crossover",
        "mip_heuristic_effort",
        "mip_root_diving",
        "basis_lu",
        "kappa_mode",
        "cold_solve_without_basis",
        "deterministic_parallel",
        "accept_optimal_infeas",
        "reset_native_params",
        "dse_carry_over",
        "mip_speed_profile",
    }
)

# Keys that belong inside the ``model_options`` JSON sub-object.
# Must match the fields in ``json_data_contract<ModelOptions>``.
MODEL_OPTION_KEYS: frozenset[str] = frozenset(
    {
        "use_single_bus",
        "use_kirchhoff",
        "use_line_losses",
        "kirchhoff_threshold",
        "loss_segments",
        "scale_objective",
        "scale_theta",
        "demand_fail_cost",
        "demand_fail_segments",
        "reserve_shortage_cost",  # renamed from reserve_fail_cost per §11.10
        "reserve_fail_cost",  # legacy alias (gtopt-legacy dialect)
        "hydro_spill_cost",  # renamed from hydro_fail_cost per §11.10
        "hydro_fail_cost",  # legacy alias (gtopt-legacy dialect)
        "hydro_use_value",
        "spill_om_cost",
        "continuous_phases",
        "skip_commitment",
        "use_flow_ramp",
        "pricing_mode",
        "price_convention",
        "fast_start_max_hours",
        "risk_measure",
        "cvar_alpha",
        "cvar_weight",
        "risk_rank_by",
        "risk_tail",
        "datacenter_priority",
        "operating_map_mode",
        "process_max_modes",
        "transition_integrality",
        "transition_status_rows",  # removed 2026-11-26: parsed, ignored
        "startup_tier_integrality",
        "naming_dialect",
        "units_mode",
        "kirchhoff_mode",
        "line_losses_mode",
        "line_losses_override",
        "lossless",
        "dc_line_reactance_threshold",
        "tiny_reactance_mode",
        "line_impedance_units",
        "tiny_reactance_rel_threshold",
        "tiny_reactance_rel_scope",
        "tie_cycle_mode",
        "tie_line_losses",
        "dc_line_resistance_threshold",
        "scale_loss_link",
        "reserve_coupling",
        "uc_nonchronological_data",
        "loss_thermal_cost",
        "loss_flow_abs_cost",
        "loss_overflow_cost",
        "loss_secant_segments",
        "loss_use_sos2",
        "sos2_fallback",
        "loss_segment_bound",
        "loss_allocation_mode",
        "line_thermal_limit_mode",
        "unlimited_line_losses",
        "line_losses_pwl",
        "line_losses_tangent_points",
        "line_losses_secant_nodes",
        "line_direction_mode",
        "seepage_mode",
        "seepage_mode_reservoirs",
        "production_factor_mode",
        "network_model",
        "mva_polygon_sides",
        "mva_polygon_inscribed",
        "ldf_radiality",
        "ldf_loop_rows",
        "ldf_qflow_bound",
        "ldf_mesh_form",
        "ldf_vmin_margin",
        "ldf_vmax_margin",
        "ldf_voltage_max",
        "ldf_boundary_q",
        "ldf_boundary_pf",
        "ldf_boundary_q_cost",
        "ldf_boundary_export_q",
        "ldf_boundary_pf_ind",
        "ldf_boundary_pf_cap",
        "ldf_boundary_export_guard",
        "ldf_phase_model",
        "ldf_disjunction",
        "ldf_tie_floor",
        "ldf_big_m",
        "ldf_isolated_bus_mode",
        "ldf_q_loss_segments",
        "ldf_q_loss_guard",
        "ldf_radiality_form",
        "reliability_mode",
        "reliability_upstream_form",
        "ldf_ac_check",
        "ldf_ac_method",
        "ldf_ac_tolerance",
        "ldf_ac_fractional",
        "ldf_slp_iterations",
        "ldf_slp_tolerance",
        "ldf_slp_obj_tolerance",
        "ldf_slp_damping",
        "ldf_slp_trust_region",
        "ldf_slp_fix_integers",
        "ldf_calibrate",
        "ldf_ac_slack",
        "ldf_ac_threads",
        "ldf_ac_block_stride",
        "ldf_use_smax",
        "ldf_use_vset",
        "ac_check",
        "ac_check_slack",
        "ac_check_q_limits",
        "ac_check_emit_operating_points",
        "ac_check_shunt_control",
        "ac_check_shunt_dispatch",
        "ac_check_tolerance",
        "ac_check_threads",
        "ac_check_base_mva",
        "f_base",
        "ac_check_iterations",
        "ac_check_derate_tolerance",
        "ac_check_derate_damping",
        "ac_check_derate_strategy",
        "ac_check_derate_freeze_after",
        "ac_check_reactive_candidates",
        "ac_check_reactive_step",
        "ac_check_reactive_candidate_model",
        "ac_check_reactive_candidates_pv",
        "ac_check_reactive_invest",
        "ac_check_reactive_candidate_cost",
        "ac_check_loss_update",
        "ac_check_mva_update",
        "ac_check_voltage_rows",
        "ac_check_voltage_row_cost",
        "ac_check_voltage_trust_region",
        "ac_check_reoptimize_investment",
        "ac_check_max_mip_resolves",
        "ac_check_chunk_mode",
        "ac_check_chunk_size",
        "ac_check_warm_start",
        "ac_check_warm_max_iterations",
        "ac_check_vmin_floor",
        "ac_check_linear_solver",
        "ac_check_lu_pivot_mode",
        "ac_check_lu_growth_limit",
        "ac_check_lu_threshold_fallback",
        "ac_check_tie_mode",
        "ac_check_lindistflow",
        "ac_check_slack_buses",
        "ac_check_voltage_control",
        "ac_check_pv_dispatched",
        "ac_check_q_limits_retry",
        "ac_check_cold_start",
        "ac_check_validator",
        "ac_check_blocks",
        "ac_check_block_selectors",
        "ac_check_blocks_per_selector",
        "ac_check_selection_scope",
        "ac_check_subset_apply",
        "ac_check_block_hours",
        "ac_check_block_uids",
        "ac_opf_mode",
        "ac_opf_solver",
        "ac_opf_blocks",
        "ac_opf_warm_start",
        "ac_opf_nlp_linear_solver",
        "ac_opf_tolerance",
        "ac_opf_max_iterations",
        "ac_opf_nlp_max_iterations",
        "ac_opf_load_shed",
        "ac_opf_redispatch_premium",
        "ac_opf_vmin",
        "ac_opf_vmax",
        "ac_check_calibrate",
        "ac_check_calibrate_zones",
        "ac_check_calibrate_margin",
        "ac_check_calibrate_slack_q",
        "contingency_mode",
        "contingency_auto",
        "contingency_min_kv",
        "contingency_phases",
        "contingency_screening",
        "contingency_rating",
        "contingency_penalty",
        "contingency_tolerance",
        "contingency_max_rows_per_round",
        "contingency_max_rounds",
        "contingency_lodf_threshold",
        "contingency_islanding",
        "contingency_corrective_minutes",
        "contingency_post_rating",
        "contingency_copy",
        "prev_stage_link",
        "use_line_dlr",
        "candidate_line_kvl_disjunctive",
        "kvl_big_m_mode",
        "power_scale_mode",
        "candidate_line_kvl_indicator",
        "expansion_capacity_bound_mode",
        "default_expansion_capacity_bound",
        "dlr_limit_mode",
        "overload_slack_bound",
        "max_overload_ratio",
        "outage_reserve_mode",
        "periodic_storage",
        "auto_relax_unchargeable_close",
        "lp_label_style",
        "theta_max",
        "auto_scale",
        "auto_scale_batteries",
        "auto_scale_storage",
        "energy_scale_mode",
        "elastic_cost_model",
        "demand_fail_rhs_shift",
        "objective_mode",
        "emission_slack_zone",
        "strict_storage_emin",
        "use_water_travel_time",
        "periodic_water_travel",
        "regulation_ponds",
        "regulation_pond_min_mwh",
        "emin_ramp",
        "lp_reduction",
        "allow_oversupply",
        "battery_annual_standing_loss",
        "battery_annual_loss",  # legacy alias (gtopt-legacy dialect)
        "line_losses_lower_bound",  # deprecated alias of line_losses_pwl
        "battery_cost_eps",
        "battery_power_envelope",
        "battery_energy_envelope",
        "battery_simultaneity_check",
        "battery_simultaneity_tol",
        "battery_mode_binary",
        "battery_flow_mode",
        "battery_spill_check",
        "battery_spill_tol",
        "demand_emin_mode",
        "ramp_formula",
        "ramp_wrap",
        "commitment_cross_stage",
        "use_prohibited_zones",
        "uc_formulation",
        "storage_integration",
        "reservoir_storage_integration",
        "reservoir_spill_mode",
        "reservoir_spill_profile",
        "reservoir_periodic_bounds",
        "storage_cap_margin",
        "battery_storage_integration",
        "long_transition",
        "battery_commitment_model",
        "battery_commitment_synthetic",
        "commitment_breaks",
    }
)

# Keys that belong inside the ``lp_matrix_options`` JSON sub-object.
# Must match ``json_data_contract<LpMatrixOptions>`` (the nested
# ``validation`` block is JSON-only and not part of the flat sheet).
LP_MATRIX_OPTION_KEYS: frozenset[str] = frozenset(
    {
        "lp_coeff_ratio_threshold",
        "equilibration_method",
        "fast_sqrt_method",
        "ruiz_max_iterations",
        "ruiz_tolerance",
        "pin_logic_rows",
        "drop_tiny_cut_coeffs",
        "cut_coeff_raw_rel_eps",
        "water_dual_target",
        "water_dual_clamp",
        "kvl_row_scale",
        "kvl_row_clamp",
        "kvl_x_ref",
        "kvl_theta_row_scale",
        "compute_stats",
        "label_meta_without_names",
        "share_label_meta",
        "deferred_label_check",
        "lp_build_threads",
        "drop_element_collections",
        "output_plan",
        "output_plan_max_cells",
        "output_plan_storage",
        "aperture_resident_storage",
        "solution_cache_storage",
        "basis_storage",
        "aperture_resident_collections",
    }
)

# Flat-sheet prefix for FutureCost fields (``future_cost_cuts_file`` →
# ``system.future_cost_array[0].cuts_file``).
FUTURE_COST_OPTION_PREFIX = "future_cost_"

# Keys that belong in the ``simulation`` JSON section rather than ``options``.
# ``annual_discount_rate`` is the canonical simulation-level field; its
# presence under ``options`` is deprecated (the C++ parser emits a warning).
SIMULATION_OPTION_KEYS: frozenset[str] = frozenset(
    {
        "annual_discount_rate",
    }
)

# Keys that LEGITIMATELY appear in more than one sub-object partition.
# SDDP / monolithic both still parse the same (deprecated) boundary-cuts
# alias keys under the same JSON name; the canonical home of those
# settings is the FutureCost element (``system.future_cost_array``).  Consumers that need to
# verify partition disjointness must subtract this set first.
INTENTIONAL_OPTION_KEY_OVERLAPS: frozenset[str] = frozenset(
    {
        "boundary_cuts_file",
        "boundary_cuts_mode",
        "boundary_cut_sharing_mode",
        "boundary_max_iterations",
    }
)

# Python-side keys that are LEGACY ALIASES of canonical C++ fields
# (kept for the ``gtopt-legacy`` dialect) and therefore do NOT appear
# in ``include/gtopt/json/*.hpp``.  The C++ → Python sync gate must
# subtract these before checking subset-of-contract.
#
# Each entry has a canonical C++ counterpart in the SAME partition:
#   reserve_fail_cost → reserve_shortage_cost  (model)
#   hydro_fail_cost   → hydro_spill_cost       (model)
#   battery_annual_loss → battery_annual_standing_loss  (model)
#   line_losses_lower_bound → line_losses_pwl  (model; deprecated)
LEGACY_OPTION_KEY_ALIASES: frozenset[str] = frozenset(
    {
        "reserve_fail_cost",
        "hydro_fail_cost",
        "battery_annual_loss",
        "line_losses_lower_bound",
    }
)


OPTIONS_FIELDS: list[tuple[str, str, Any]] = [
    # ------------------------------------------------------------------
    # Top-level options (stay at root of "options" JSON object)
    # ------------------------------------------------------------------
    ("input_directory", "Directory for input time-series files", "input"),
    (
        "input_format",
        "Preferred input file format: 'parquet' or 'csv'",
        "parquet",
    ),
    # ------------------------------------------------------------------
    # Model options (nested into "model_options" in JSON output)
    # ------------------------------------------------------------------
    (
        "demand_fail_cost",
        "[model] Penalty for unserved load [$/MWh]",
        _builtin("model_options", "demand_fail_cost"),
    ),
    (
        "reserve_shortage_cost",
        "[model] Penalty for unserved spinning reserve [$/MW]",
        5000,
    ),
    (
        "use_line_losses",
        "[model] Enable line loss modelling (true/false)",
        _builtin("model_options", "use_line_losses"),
    ),
    (
        "line_losses_override",
        "[model] Global use_line_losses / line_losses_mode beat every per-line value "
        "(true: use_line_losses=false turns losses off on every line; "
        "default false: per-line values win)",
        _builtin("model_options", "line_losses_override"),
    ),
    (
        "lossless",
        "[model] Lossless verification run: lines, batteries and other storages, "
        "pumps, fuel routes and gas compressors convert at 100 % and each flow pair "
        "is one signed flow (unset: on when the line losses are forced off)",
        None,
    ),
    (
        "loss_segments",
        "[model] Number of piecewise-linear loss segments (1=linear only)",
        _builtin("model_options", "loss_segments"),
    ),
    (
        "use_kirchhoff",
        "[model] Apply DC Kirchhoff OPF constraints (true/false)",
        _builtin("model_options", "use_kirchhoff"),
    ),
    (
        "use_single_bus",
        "[model] Copper-plate (no network) mode – ignores all line limits (true/false)",
        _builtin("model_options", "use_single_bus"),
    ),
    (
        "kirchhoff_threshold",
        "[model] Minimum bus voltage [kV] for Kirchhoff constraints",
        None,
    ),
    (
        "scale_objective",
        "[model] Divide objective coefficients by this value for solver numerics",
        _builtin("model_options", "scale_objective"),
    ),
    (
        "scale_theta",
        "[model] Angle variable scaling factor (template example: 1000 = "
        "milliradians; unset = auto-scaled)",
        1000,
    ),
    (
        "continuous_phases",
        "[model] Phase range to LP-relax (all binary/integer vars become "
        "continuous).  Syntax: 'all', 'none' (default), '0', '1,3:5,8:'.  "
        "Equivalent to --no-mip when set to 'all'.",
        None,
    ),
    (
        "skip_commitment",
        "[model] No commitment at all: no u/v/w vars, no C1/C3 logic, no "
        "ramp / min up-down / startup rows, not even Commitment.pmin as a "
        "floor (that would drag the u-gating back in).  Only Generator.pmin "
        "applies.  For long-term LP/SDDP levels ahead of a short UC MIP; "
        "gtopt-daily writes it on every LP cascade level.",
        None,
    ),
    (
        "use_flow_ramp",
        "[model] Build the hydro flow_ramp rows (Waterway / Turbine ramp "
        "rates and daily band) on chronological stages (default true); "
        "false keeps the data but builds no row.",
        None,
    ),
    (
        "pricing_mode",
        "[model] MIP only: LP that supplies the nodal prices after the MIP: "
        "'fixed' (default, integers fixed at the incumbent), 'relaxed' "
        "(LP relaxation of the MIP) or 'fast_start' (fixed except fast-start "
        "commitments).  Dispatch is unchanged.",
        _builtin("model_options", "pricing_mode"),
    ),
    (
        "price_convention",
        "[model] Market price convention preset: 'default', 'cl', 'pe', "
        "'bo', 'pjm', 'nyiso' or 'ercot'.  Supplies pricing_mode when that "
        "is unset (pjm / nyiso: fast_start; the others: fixed); an explicit "
        "pricing_mode wins.  See docs/market-price-conventions.md.",
        None,
    ),
    (
        "risk_measure",
        "[model] Social (planner / regulator) risk measure of the scenario "
        "costs: 'expected' (default, risk-neutral), 'cvar' (tail weighted "
        "up) or 'trim' (tail excluded), blended with the expectation by "
        "cvar_weight; tail of mass 1 - cvar_alpha chosen by risk_rank_by / "
        "risk_tail.  Monolithic: single phase only.  SDDP / cascade "
        "(experimental, cvar only): the nested mean-CVaR of the backward "
        "pass over each cell's apertures; LB risk-adjusted, stop when the "
        "stationary_bound signals stall (no gap test).  Use instead of a "
        "risk premium in the wacc, never on top of one.",
        _builtin("model_options", "risk_measure"),
    ),
    (
        "cvar_alpha",
        "[model] CVaR tail level alpha in [0, 1): CVaR averages the worst "
        "(1 - alpha) share of scenario costs (default: 0.95)",
        _builtin("model_options", "cvar_alpha"),
    ),
    (
        "cvar_weight",
        "[model] Weight lambda in [0, 1] of CVaR in the mean-CVaR objective "
        "(default: 0.5)",
        _builtin("model_options", "cvar_weight"),
    ),
    (
        "risk_rank_by",
        "[model] Tail ranking of risk_measure: 'cost' (default, endogenous "
        "system cost, upper-tail cvar only) or 'index' (exogenous "
        "Scenario.risk_index, e.g. a hydrology index)",
        _builtin("model_options", "risk_rank_by"),
    ),
    (
        "risk_tail",
        "[model] Tail side: 'upper' (default, highest cost / index) or "
        "'lower' (lowest index; index ranking only)",
        _builtin("model_options", "risk_tail"),
    ),
    (
        "datacenter_priority",
        "[model] DataCenter load against public demand: 'below_public' "
        "(default; token value clipped below 0.9 x demand_fail_cost, firm "
        "rows soft at that price, so public demand is never curtailed while "
        "a data center is served) or 'economic' (token value as given)",
        _builtin("model_options", "datacenter_priority"),
    ),
    (
        "operating_map_mode",
        "[model] Global override of every OperatingMap formulation: `fixed`, "
        "`indexed` or `modes` (CarrierProcess hosts), `fixed`, `iterative` or "
        "`taylor` (Turbine; Pump: `fixed`, `iterative`); unset (default) = "
        "each map's own formulation, else the default by its axis sources",
        None,
    ),
    (
        "process_max_modes",
        "[model] Largest number of hand-written CarrierProcess modes (default "
        "8); a process hosting an OperatingMap gets one generated mode per "
        "map point",
        _builtin("model_options", "process_max_modes"),
    ),
    (
        "fast_start_max_hours",
        "[model] Auto fast-start rule: a commitment without an explicit "
        "fast_start is fast-start when min_up_time and min_down_time are "
        "both <= this many hours (default: 1)",
        _builtin("model_options", "fast_start_max_hours"),
    ),
    (
        "transition_integrality",
        "[model] Commitment startup/shutdown integrality: 'auto' (default, "
        "binary), 'continuous', 'binary' or 'selective' (binary only where a "
        "ramp, tier, min-starts or user row or a negative cost needs it).  "
        "Commitment.transition_integrality overrides it per unit.",
        _builtin("model_options", "transition_integrality"),
    ),
    (
        "startup_tier_integrality",
        "[model] Commitment hot/warm/cold start selector integrality: "
        "'continuous' (default; totally unimodular tier rows) or 'integer'.  "
        "Commitment.startup_tier_integrality overrides it per unit.",
        _builtin("model_options", "startup_tier_integrality"),
    ),
    (
        "naming_dialect",
        "[model] Enforce a naming dialect on input + output: 'gtopt', 'plp', "
        "'sddp', 'plexos', 'pypsa', 'pandapower'.  Empty = silent legacy "
        "behaviour.  Drives the input warn pass at JSON parse time and the "
        "output rename pass at planning.json write time.",
        None,
    ),
    (
        "units_mode",
        "[model] Strictness of unit strings read from files (SI unit "
        "catalog share/gtopt/units_catalog.json): 'strict' "
        "(default; unknown units, case-variants such as KWh and deprecated "
        "aliases are errors) or 'lenient' (deprecated aliases warn and "
        "normalize).",
        "strict",
    ),
    # ------------------------------------------------------------------
    # Simulation fields (moved into "simulation" in JSON output)
    # ------------------------------------------------------------------
    (
        "annual_discount_rate",
        "[simulation] Annual discount rate for CAPEX [p.u.] (e.g. 0.10 = 10 %)",
        0.1,
    ),
    ("output_directory", "Directory for solution output files", "output"),
    ("output_format", "Output file format: 'parquet' or 'csv'", "parquet"),
    (
        "output_compression",
        "Parquet compression codec: 'gzip', 'snappy', 'zstd', or ''",
        "gzip",
    ),
    (
        "use_uid_fname",
        "Use uid-based filenames for output (true/false)",
        None,
    ),
    (
        "method",
        "Planning method: 'monolithic' (default), 'sddp', or 'cascade'",
        None,
    ),
    ("log_directory", "Directory for solver log files", "logs"),
    (
        "lp_debug",
        "Save debug LP files to log directory (true/false)",
        None,
    ),
    (
        "lp_error",
        "Write an error LP file on cell infeasibility (true/false)",
        None,
    ),
    (
        "lp_compression",
        "Compression codec for debug LP files (e.g. 'gzip')",
        None,
    ),
    ("lp_only", "Build LP without solving (true/false)", None),
    (
        "lp_coeff_ratio_threshold",
        "[lp_matrix] Warn when LP coefficient ratio exceeds this value",
        None,
    ),
    # ------------------------------------------------------------------
    # Solver options (nested into "solver_options" in JSON output)
    # In the flat Excel sheet these use a "solver_" prefix.
    # The prefix is stripped when writing the JSON sub-object.
    # ------------------------------------------------------------------
    (
        "solver_algorithm",
        "[solver] LP algorithm: 0=default, 1=primal, 2=dual, 3=barrier,"
        " 4=automatic (default: 3)",
        3,
    ),
    (
        "solver_threads",
        "[solver] Number of parallel LP threads (0 = automatic, default: 0)",
        0,
    ),
    (
        "solver_presolve",
        "[solver] Apply LP presolve optimizations (true/false, default: true)",
        True,
    ),
    (
        "solver_time_limit",
        "[solver] Per-solve time limit in seconds; "
        "passed to LP backend (CLP setMaximumSeconds, HiGHS time_limit). "
        "0 = no limit",
        None,
    ),
    (
        "solver_optimal_eps",
        "[solver] Optimality tolerance (blank = use solver default)",
        None,
    ),
    (
        "solver_feasible_eps",
        "[solver] Feasibility tolerance (blank = use solver default)",
        None,
    ),
    (
        "solver_barrier_eps",
        "[solver] Barrier convergence tolerance (blank = use solver default)",
        None,
    ),
    (
        "solver_mip_gap",
        "[solver] Target relative MIP optimality gap (blank = use solver "
        "default).  Ignored on continuous LPs.  Backend mapping: "
        "CPX_PARAM_EPGAP, HiGHS mip_rel_gap, Gurobi MIPGap, MindOpt "
        "MIP/RelGap, CBC ratioGap.",
        None,
    ),
    (
        "solver_log_level",
        "[solver] Solver output verbosity (0 = none, default: 0)",
        0,
    ),
    # ------------------------------------------------------------------
    # SDDP options (nested into "sddp_options" in JSON output)
    # ------------------------------------------------------------------
    (
        "cut_sharing_mode",
        "[sddp] How Benders cuts are shared between scenes: 'none', "
        "'multicut' (one future-cost column per source scene), 'markov' "
        "(experimental) or 'one_phi' (PLP one-phi: every scene's cut on "
        "every scene's single future-cost column; exact for scenes with the "
        "same future, checked at start-up: otherwise a warning and the "
        "shared cuts are an approximation, as in PLP) or 'exchangeable' (the same "
        "sharing, but only inside the groups of scenes the start-up check "
        "proves to have the same future)",
        None,
    ),
    (
        "cut_directory",
        "[sddp] Directory for SDDP Benders cut files",
        _builtin("sddp_options", "cut_directory"),
    ),
    (
        "api_enabled",
        "[sddp] Write SDDP status JSON for monitoring (true/false)",
        None,
    ),
    (
        "update_lp_skip",
        "[sddp] SDDP iterations between LP coefficient updates (e.g. "
        "volume-dependent production factors)",
        None,
    ),
    ("max_iterations", "[sddp] Maximum SDDP outer iterations", None),
    ("min_iterations", "[sddp] Minimum SDDP outer iterations", None),
    (
        "convergence_tol",
        "[sddp] SDDP convergence tolerance (gap between bounds)",
        None,
    ),
    (
        "elastic_penalty",
        "[sddp] Penalty for elastic constraint relaxation",
        None,
    ),
    (
        "cut_recovery_mode",
        "[sddp] Cut persistence mode: 'none' (default), 'keep', 'append', or 'replace'",
        None,
    ),
    (
        "recovery_mode",
        "[sddp] Recovery mode: 'none' (0), 'cuts' (1), or 'full' (2, default)",
        None,
    ),
    (
        "save_per_iteration",
        "[sddp] Save cuts after every iteration (true/false)",
        None,
    ),
    (
        "cuts_input_file",
        "[sddp] Path to pre-computed Benders cuts file",
        None,
    ),
    (
        "sentinel_file",
        "[sddp] Path to sentinel file that stops SDDP early",
        None,
    ),
    (
        "setup_honours_stop",
        "[sddp] A stop request during the alpha / state-link setup ends the run "
        "before any iteration (default true)",
        None,
    ),
    (
        "hot_start_cuts_persist",
        "[sddp] Directory hot-start cuts enter the cut store: saved again and "
        "handed to the next cascade level (default true)",
        None,
    ),
    (
        "elastic_mode",
        "[sddp] Elastic filter mode: 'chinneck' (default), 'single_cut', "
        "'multi_cut', 'state_repair' (alias 'plp'), or 'elastic_recursive'",
        None,
    ),
    (
        "multi_cut_threshold",
        "[sddp] Threshold for multi-cut aggregation",
        None,
    ),
    (
        "feasibility_cut_links",
        '[sddp] Links in the aggregated forward-pass feasibility cut: "all" '
        '(default; every priced link, valid with coupled reservoirs) or "plp" '
        "(PLP parity; drops links whose slack barely moved)",
        None,
    ),
    (
        "num_apertures",
        "[sddp] Number of backward-pass apertures",
        None,
    ),
    (
        "aperture_quantile",
        "[sddp] Quantile aperture selection: with num_apertures, keep the "
        "apertures nearest this exceedance probability of the wettest-first "
        "Phase.apertures list (0.10 = P10; replaces aperture_selection_mode)",
        None,
    ),
    (
        "aperture_directory",
        "[sddp] Directory for aperture definition files",
        None,
    ),
    (
        "aperture_timeout",
        "[sddp] Timeout in seconds for each aperture solve",
        None,
    ),
    (
        "save_aperture_lp",
        "[sddp] Save LP files for infeasible apertures (true/false)",
        None,
    ),
    # ------------------------------------------------------------------
    # FutureCost (FCF boundary cuts) — written to
    # ``system.future_cost_array[0]`` for EVERY method.  In the flat Excel
    # sheet these use a ``future_cost_`` prefix that is stripped when the
    # field is placed on the element.  (The legacy ``boundary_*`` /
    # ``monolithic_boundary_*`` option keys are deprecated aliases.)
    # ------------------------------------------------------------------
    (
        "future_cost_cuts_file",
        "[future_cost] Path to the boundary (future-cost) cuts CSV "
        "(relative to input_directory)",
        None,
    ),
    (
        "future_cost_mode",
        "[future_cost] Boundary cuts load mode: 'noload', 'separated', "
        "'combined', 'phi_expectation', 'average'",
        None,
    ),
    (
        "future_cost_cut_filter",
        "[future_cost] Boundary cut-set reduction: 'none', 'dominated' "
        "(drop cuts dominated on the terminal state box)",
        None,
    ),
    (
        "future_cost_iteration_limit",
        "[future_cost] Keep only the cuts of the last N source iterations (0=all)",
        None,
    ),
    (
        "max_cuts_per_phase",
        "[sddp] Max retained cuts per (scene,phase) LP (0=unlimited, no pruning)",
        _builtin("sddp_options", "max_cuts_per_phase"),
    ),
    (
        "cut_prune_interval",
        "[sddp] Iterations between cut pruning passes (requires max_cuts_per_phase>0)",
        _builtin("sddp_options", "cut_prune_interval"),
    ),
    (
        "prune_dual_threshold",
        "[sddp] Dual threshold for inactive cut detection during pruning",
        _builtin("sddp_options", "prune_dual_threshold"),
    ),
    (
        "single_cut_storage",
        "[sddp] Store cuts per-scene only, build combined on demand (saves memory)",
        _builtin("sddp_options", "single_cut_storage"),
    ),
    (
        "max_stored_cuts",
        "[sddp] Max stored cuts per scene (0=unlimited; oldest dropped first)",
        _builtin("sddp_options", "max_stored_cuts"),
    ),
    (
        "cut_filter_mode",
        "[sddp] Dominated-cut filter: 'off' or 'dominance' (exact box-dominance "
        "sweep of stored optimality cuts; the lower bound does not move)",
        _builtin("sddp_options", "cut_filter_mode"),
    ),
    (
        "cut_filter_interval",
        "[sddp] Iterations between dominance-filter sweeps [count]",
        _builtin("sddp_options", "cut_filter_interval"),
    ),
    (
        "cut_filter_keep_recent_iters",
        "[sddp] Never filter cuts younger than this many iterations [count]",
        _builtin("sddp_options", "cut_filter_keep_recent_iters"),
    ),
    (
        "cut_filter_min_cell_cuts",
        "[sddp] Only (scene,phase) cells with more stored optimality cuts "
        "than this are swept [count]",
        _builtin("sddp_options", "cut_filter_min_cell_cuts"),
    ),
    (
        "cut_filter_tol",
        "[sddp] Dominance tolerance: delete a cut when its box margin "
        ">= -tol against a kept cut (absorbs roundoff only)",
        _builtin("sddp_options", "cut_filter_tol"),
    ),
    (
        "simulation_mode",
        "[sddp] Forward-only evaluation of loaded cuts, no training (true/false)",
        None,
    ),
    (
        "stationary_lb_tol",
        "[sddp] LB stall tolerance of the `ub_lb` stationary stop: the LB "
        "need only be moderately stationary (relative change over the "
        "window below max(stationary_tol, this); default: 0.02 = 2 %).  The "
        "UB-LB gap is not a stop criterion",
        _builtin("sddp_options", "stationary_lb_tol"),
    ),
    (
        "stationary_stop_with_fcuts",
        "[sddp] Accept a stationary stop on an iteration whose backward pass "
        "built aperture feasibility cuts (default true; false = the cuts "
        "block it like dropped apertures).  The gap and statistical tests "
        "always count them",
        _builtin("sddp_options", "stationary_stop_with_fcuts"),
    ),
    (
        "stationary_gap_floor",
        "[sddp] Opt-in: refuse a stationary stop while the signed gap <= "
        "this value (LB above UB, expected with cuts from a different "
        "system; default: -1e30 = off; e.g. -0.05)",
        None,
    ),
    (
        "stationary_bound",
        "[sddp] Signal the stationary stop watches: `ub_lb` (default: "
        "current UB not moving and LB moderately stationary, "
        "stationary_lb_tol), `ub_best_lb` (best UB not improving and LB "
        "stalled), `ub_best` (best UB not improving over the window), "
        "`ub` (pre-2026-12 |ΔUB| rule), `lb`, "
        "`either` (UB or LB), `both` or `off` (gap test only)",
        _builtin("sddp_options", "stationary_bound"),
    ),
    (
        "stationary_ub_best_filter",
        "[sddp] Iterations the best-UB stall signal ranks: `none` (raw "
        "minimum over every iteration) or `clean` (skip iterations with a "
        "lost scene, a gap above stationary_ub_best_max_gap or a UB below "
        "the current LB; rank the effective UB)",
        _builtin("sddp_options", "stationary_ub_best_filter"),
    ),
    (
        "stationary_ub_best_max_gap",
        "[sddp] Largest effective gap of a best-UB eligible iteration under "
        "stationary_ub_best_filter = clean (<= 0 disables the clause)",
        _builtin("sddp_options", "stationary_ub_best_max_gap"),
    ),
    (
        "stationary_window_scope",
        "[sddp] Whether a cascade level's stationary window counts the "
        "previous levels' iterations: `cumulative` (seeded previous-level "
        "bounds count) or `level` (own iterations only)",
        _builtin("sddp_options", "stationary_window_scope"),
    ),
    (
        "cut_audit_oracle",
        "[sddp] Independent cut-validity oracle (diagnostic): `off`, "
        "`sample` (each new cut vs the next-phase LPs at sampled states; "
        "about one extra backward pass per sampled state) or `full` (exact "
        "deterministic-equivalent check, small cases only)",
        _builtin("sddp_options", "cut_audit_oracle"),
    ),
    (
        "cut_sharing_sync",
        "[sddp] When shared cuts reach the other scenes (cut_sharing_mode "
        "one_phi / exchangeable): `barrier` (per-phase synchronised backward "
        "pass) or `lagged` (no per-phase wait; cuts copied at the end of the "
        "backward pass, one iteration late for the other scenes)",
        _builtin("sddp_options", "cut_sharing_sync"),
    ),
    (
        "exchangeability_check",
        "[sddp] How the scenes are proven to share the same future "
        "(cut_sharing_mode one_phi / exchangeable): `input` (default; "
        "input-data check before the LP build, groups in "
        "Scene.exchange_group), `full` (start-up LP check, every backward "
        "aperture of every phase), `sample` (LP check, first / middle / last "
        "aperture), `both` (input + LP full) or `off` (no check; one_phi "
        "only).  Under one_phi the LP comparison never runs (full / sample "
        "ignored with a warning, both = input only) and every result is a "
        "warning",
        _builtin("sddp_options", "exchangeability_check"),
    ),
    (
        "shared_root_phase",
        "[sddp] Solve the first phase once for all scenes in the training "
        "forward passes: `off` (default) or `auto` (when the scenes' "
        "phase-0 LPs are identical and cut_sharing_mode is multicut or "
        "one_phi, the first scene solves phase 0 and the others adopt its "
        "solution; otherwise a warning and off)",
        _builtin("sddp_options", "shared_root_phase"),
    ),
    (
        "terminal_failure_threshold",
        "[sddp] Consecutive elastic-filter failures before terminal-skip "
        "marks a scene (default: 2; 0 disables)",
        None,
    ),
    (
        "lp_debug_passes",
        "[sddp] Comma-separated SDDP passes to dump LP files for "
        "(e.g. 'forward,backward,aperture'; default: all when --lp-debug)",
        None,
    ),
    # NOTE: Cascade options now use a hierarchical ``levels`` array
    # structure (with lp_options, solver, and transition sub-objects per
    # level).  This is too complex for the flat Excel template; cascade
    # configuration should be done directly in JSON.
    # ------------------------------------------------------------------
    # Monolithic options (nested into "monolithic_options" in JSON output)
    # In the flat Excel sheet these use a "monolithic_" prefix to avoid
    # name collisions with the SDDP options above.  The prefix is
    # stripped when writing the JSON sub-object.
    # ------------------------------------------------------------------
    (
        "monolithic_solve_mode",
        "[monolithic] Solve mode: 'monolithic' or 'relaxed'",
        None,
    ),
    # ------------------------------------------------------------------
    # Remaining contract options (one row per C++ option field).  Flat
    # routing: model / sddp / lp_matrix / gas keys by name, solver /
    # monolithic / sanity / cascade keys by their ``<section>_`` prefix.
    # Rows marked "(JSON value)" take a JSON object / array in the cell.
    # ------------------------------------------------------------------
    # -- PlanningOptions ---------------------------------------------
    (
        "output_compression_level",
        "Level of the output codec (Parquet result streams and compressed CSV): "
        "unset = 3 for zstd, the codec default otherwise; 0 = codec default "
        "(the former writer)",
        None,
    ),
    (
        "output_round_decimals",
        "Round written output values to this many decimals (unset = full precision)",
        None,
    ),
    (
        "output_drop_rounded_zeros",
        "Sparse result streams (output_dense_continuous / "
        "output_dense_integer = false) drop rows whose stored value is 0 "
        "after rounding, not only exact zeros (default true; false = former "
        "writer); dense streams keep them as 0 rows",
        None,
    ),
    (
        "output_precision",
        "Result value storage: 'float32' (decimals + float32, default), "
        "'bits' (float64, mantissa rounded to output_mantissa_bits), 'full'",
        None,
    ),
    (
        "output_mantissa_bits",
        "Significant mantissa bits with output_precision=bits (default 24 = "
        "float32 precision; 20 -> 9.5e-7 relative error)",
        None,
    ),
    (
        "output_write_empty",
        "Write a file for a result stream without rows (default true; false "
        "= no footer-only files, a stale file of an earlier run is removed)",
        None,
    ),
    (
        "output_partition",
        "Result-stream layout: 'per_scene' (default; one file per stream and "
        "scene, one row group per phase, explicit phase column) or "
        "'per_phase' (one file per stream, scene and phase; the former "
        "default)",
        None,
    ),
    (
        "output_buffer_cells",
        "per_scene layout: most (scene, phase) cells pending at once in the "
        "write-out (bounds the queued tables and the open files); unset or "
        "<= 0 = auto (512 cells)",
        None,
    ),
    (
        "output_row_group_rows",
        "per_scene layout: rows of a Parquet row group (whole phases, closed "
        "once it has this many rows; default 65536; 0 = one row group per "
        "phase, the former writer)",
        None,
    ),
    (
        "output_key_encoding",
        "Parquet encoding of the result-stream key columns: 'delta' "
        "(default, DELTA_BINARY_PACKED) or 'dictionary' (the former writer)",
        None,
    ),
    (
        "output_value_encoding",
        "Parquet encoding of the result-stream value column: 'auto' (default; "
        "plain, byte_stream_split for float64 trimmed to <= 20 bits), 'plain' "
        "or 'byte_stream_split' (the former writer)",
        None,
    ),
    (
        "output_probe_overlap",
        "per_scene layout: dispatch the first cells of the write-out "
        "together with the probe cells instead of writing the probes alone "
        "first (default true; false = the former serial probe)",
        None,
    ),
    (
        "output_flush_parallel",
        "per_scene layout: write the ready files in parallel, one pool task "
        "per file, instead of the serial drain by the thread that finished "
        "a cell (default false)",
        None,
    ),
    (
        "output_fsync",
        "fsync policy of the output files: 'none', 'critical' (default: "
        "solution.csv, state JSON, manifest / certificate, final cut save get "
        "fsync(file) + fsync(dir)) or 'all' (every result stream too)",
        None,
    ),
    (
        "output_preflight",
        "check before the LP build that the output directory is writable "
        "(default true; an unwritable directory stops the run with exit 2)",
        None,
    ),
    (
        "output_min_free_mb",
        "free space (MiB) below which the output pre-flight logs a WARNING "
        "(default 1024; 0 = off); never fatal",
        None,
    ),
    (
        "keep_partial_outputs",
        "keep a result file cut short by an interrupted write-out under its "
        "hidden staging name .<name>.tmp (default false: removed); refused "
        "in confidential mode",
        None,
    ),
    (
        "output_anonymous_staging",
        "stage result files as anonymous O_TMPFILE inodes named only at "
        "commit (default false; always on in confidential mode); a SIGKILL "
        "leaves no trace",
        None,
    ),
    (
        "signal_handling",
        "Signal handling of the gtopt binary: 'graceful' (default; SIGTERM / "
        "Ctrl-C save cuts and outputs, then stop) or 'os' (operating-system "
        "defaults)",
        None,
    ),
    (
        "time_limits_count_suspended",
        "Whether gtopt's own time-limit budgets count time spent suspended "
        "(Ctrl-Z); default false",
        None,
    ),
    (
        "output_usage_metrics",
        "Write the per-block usage-accounting streams (Generator/usage_on, "
        "usage_ramp, Commitment/usage_pmin, usage_at_pmin) for gtopt_usage; "
        "output only (default false)",
        None,
    ),
    (
        "output_dense_integer",
        "Write the _sol streams of integer / binary columns (commitment "
        "status, startup, shutdown, line switching, ...) dense, with explicit "
        "0 rows (default true; false = sparse, zero rows omitted); the other "
        "streams follow output_dense_continuous",
        None,
    ),
    (
        "output_dense_continuous",
        "Write the _sol streams of continuous columns and every _cost stream "
        "dense: one row per (scenario, stage, block) cell where the variable "
        "exists, 0 values included, and no row where it does not (default "
        "true; false = former sparse output, zero rows omitted)",
        None,
    ),
    (
        "build_mode",
        'How per-cell `SystemLP` objects are assembled: `"serial"`, `"scene-parallel"`, '
        '`"full-parallel"`, `"direct-parallel"`',
        None,
    ),
    (
        "lp_fingerprint",
        "Write LP fingerprint JSON for formulation audit",
        None,
    ),
    (
        "lp_scales",
        'Write the LP scales next to each LP file: "summary" or "full"',
        None,
    ),
    (
        "lp_debug_scene_min",
        "Minimum scene UID (inclusive) for LP debug file saving",
        None,
    ),
    (
        "lp_debug_scene_max",
        "Maximum scene UID (inclusive) for LP debug file saving",
        None,
    ),
    (
        "lp_debug_phase_min",
        "Minimum phase UID (inclusive) for LP debug file saving",
        None,
    ),
    (
        "lp_debug_phase_max",
        "Maximum phase UID (inclusive) for LP debug file saving",
        None,
    ),
    (
        "variable_scales",
        'Per-variable LP scales, e.g. [{"class_name": "Reservoir", "variable": "energy", "scale":'
        " 1000}] (JSON value)",
        None,
    ),
    (
        "constraint_mode",
        'User-constraint error policy: "strict" (default, error), "normal" (warn and drop the '
        'constraint), "debug" (drop unresolved terms)',
        None,
    ),
    (
        "write_out",
        "Results to write, comma-separated: solution (sol), dual, reduced_cost (rc), all "
        "(default), none; optional ':Class' filters",
        None,
    ),
    (
        "ampl",
        'PAMPL run-time options, module -> param -> value, e.g. {"conv_laja": '
        '{"costo_x": 100}} (JSON value; --set ampl.<module>.<param>=v)',
        None,
    ),
    # -- CascadeOptions ----------------------------------------------
    (
        "cascade_model_options",
        "[cascade] Global model options — serve as defaults for all levels (JSON value)",
        None,
    ),
    (
        "cascade_sddp_options",
        "[cascade] Global SDDP options — serve as defaults for all levels (JSON value)",
        None,
    ),
    (
        "cascade_level_array",
        "[cascade] Array of cascade level configurations (JSON value); a level's "
        '`transition.inherit_cuts_missing_key` defaults to `"skip_cut"`',
        None,
    ),
    (
        "cascade_write_level_outputs",
        "[cascade] When `true`, every active level except the last one also runs its SDDP "
        "simulation pass and writes a complete output set into its own subdirectory",
        None,
    ),
    (
        "cascade_reenter_changed_levels",
        "[cascade] Restart on a checkpoint whose done level ran with other stopping options "
        "(max_iterations, min_iterations, convergence_tol, stationary_*, simulation_mode): "
        "`true` (default) re-enters that level with its own cuts, `false` skips it",
        None,
    ),
    (
        "cascade_model_options_inherit",
        '[cascade] How level `model_options` merge: `"cumulative"` (default; onto the '
        'previous level, warning on inherited overrides) or `"base"` (onto the cascade base)',
        None,
    ),
    (
        "cascade_lazy_base_build",
        "[cascade] When `true` (default), the base LP of the full `case.json` system is not "
        "built up front when the first cascade level never reuses it",
        None,
    ),
    # -- GasOptions --------------------------------------------------
    (
        "gas_specific_gravity",
        "[gas] Gas specific gravity G (air = 1) (default 0.6)",
        None,
    ),
    ("gas_temperature", "[gas] Flowing temperature T [K] (default 288.15)", None),
    ("compressibility", "[gas] Compressibility factor Z (default 0.9)", None),
    (
        "slp_iterations",
        "[gas] SLP passes after the first monolithic solve (default 0)",
        None,
    ),
    (
        "slp_tolerance",
        "[gas] Stop when the largest relative flow change is below it (default 1e-4)",
        None,
    ),
    ("slp_damping", "[gas] ω in f₀ ← f₀ + ω (f − f₀) (default 0.5)", None),
    (
        "slp_min_flow",
        "[gas] Floor on |f₀| as a fraction of `fmax` (default 1e-3)",
        None,
    ),
    (
        "slp_initial_flow",
        "[gas] First-pass |f₀| as a fraction of `fmax` (no `reference_flow`) (default 0.1)",
        None,
    ),
    ("slp_proximal_cost", "[gas] ρ on |f̄ − f₀| (0 = off) (default 1e-6)", None),
    (
        "linepack_cyclic",
        "[gas] Each stage closes with at least its initial line pack (default true)",
        None,
    ),
    # -- LpMatrixOptions ---------------------------------------------
    (
        "equilibration_method",
        '[lp_matrix] Matrix scaling: `"none"`, `"row_max"`, `"ruiz"`',
        None,
    ),
    ("fast_sqrt_method", "[lp_matrix] Approximate sqrt used by Ruiz scaling", None),
    ("ruiz_max_iterations", "[lp_matrix] Ruiz iteration cap", None),
    ("ruiz_tolerance", "[lp_matrix] Ruiz convergence tolerance", None),
    (
        "water_dual_target",
        "[lp_matrix] Target `|y_LP|` for reservoir energy-balance rows",
        None,
    ),
    (
        "water_dual_clamp",
        "[lp_matrix] Symmetric clamp `c in [1/k, k]` for the water-row factor",
        None,
    ),
    (
        "kvl_row_scale",
        "[lp_matrix] EXPERIMENTAL: post-equilibration factor on node-angle KVL rows",
        None,
    ),
    (
        "kvl_theta_row_scale",
        "[lp_matrix] KVL rows carry row scale 1/scale_theta "
        '(default: true only under line_impedance_units = "pu")',
        None,
    ),
    ("kvl_row_clamp", "[lp_matrix] Clamp `c in [1/k, k]` of the KVL row factor", None),
    (
        "kvl_x_ref",
        "[lp_matrix] Reference `x_tau` of the KVL factor `c = x_ref / x_tau` (setting it also "
        "enables the factor)",
        None,
    ),
    (
        "compute_stats",
        "[lp_matrix] Compute and log coefficient min/max/ratio during `flatten()`",
        None,
    ),
    (
        "pin_logic_rows",
        "[lp_matrix] Keep row factor 1 on pure commitment-logic rows (default false)",
        None,
    ),
    (
        "drop_tiny_cut_coeffs",
        "[lp_matrix] Drop sub-1e-10 LP cut coefficients, relaxing the row "
        "(default true)",
        None,
    ),
    (
        "cut_coeff_raw_rel_eps",
        "[lp_matrix] Drop cut terms below this fraction of the row maximum "
        "after scaling, relaxing the row (default 1e-9, 0 = off)",
        None,
    ),
    (
        "label_meta_without_names",
        "[lp_matrix] Keep the label metadata when LP names are off (default false)",
        None,
    ),
    (
        "share_label_meta",
        "[lp_matrix] Share the label metadata with the flat-LP snapshot (default true)",
        None,
    ),
    (
        "deferred_label_check",
        "[lp_matrix] Duplicate-label check once at flatten, not per insert (default true)",
        None,
    ),
    (
        "lp_build_threads",
        "[lp_matrix] Threads of the flatten / Ruiz loops of one LP cell (default auto)",
        None,
    ),
    (
        "drop_element_collections",
        "[lp_matrix] Drop element collections after the build under low_memory off (default true)",
        None,
    ),
    (
        "output_plan",
        (
            '[lp_matrix] Write-out of dropped collections: `"capture"` '
            "(default; replay a plan recorded at the build) or "
            '`"rebuild"` (re-flatten)'
        ),
        None,
    ),
    (
        "output_plan_max_cells",
        "[lp_matrix] output_plan = capture only up to this many (scene, phase) "
        "cells, rebuild above (default 1024; 0 = no cap)",
        None,
    ),
    (
        "output_plan_storage",
        (
            "[lp_matrix] Where a captured output plan waits for write-out: memory, "
            "compressed (zstd + XXH3 in RAM, default) or disk (zstd files in the "
            "run's spill directory)"
        ),
        None,
    ),
    (
        "aperture_resident_storage",
        (
            "[lp_matrix] Where the aperture state of Flow / profile elements waits "
            "between aperture visits: memory, compressed (zstd + XXH3 in RAM) or "
            "disk (zstd files in the run's spill directory); default compressed "
            "under low_memory = compress, else memory"
        ),
        None,
    ),
    (
        "solution_cache_storage",
        (
            "[lp_matrix] Where a released cell's solution cache (col_sol, "
            "reduced costs, row duals) waits under low_memory: memory, "
            "compressed (zstd + XXH3 in RAM) or disk (zstd files in the run's "
            "spill directory); restored on the first read; default compressed "
            "under low_memory = compress, else memory"
        ),
        None,
    ),
    (
        "basis_storage",
        (
            "[lp_matrix] Where the saved SDDP warm-start bases of each cell "
            "wait: memory (one byte per column / row) or compressed (2 bits "
            "per status + zstd + XXH3 in RAM; disk = compressed); default "
            "compressed under low_memory = compress, else memory"
        ),
        None,
    ),
    (
        "aperture_resident_collections",
        (
            "[lp_matrix] Keep the aperture-updated element types (Flow, "
            "profiles) resident: no per-visit collection rebuild in the "
            "SDDP aperture pass (default true)"
        ),
        None,
    ),
    # -- ModelOptions ------------------------------------------------
    (
        "kirchhoff_mode",
        '[model] KVL formulation: `"node_angle"` (B–θ, default) or `"cycle_basis"` (loop flow)',
        None,
    ),
    (
        "line_losses_mode",
        '[model] Line loss formulation: `"none"`, `"linear"`, `"piecewise"`, `"bidirectional"`, '
        '`"adaptive"` (piecewise for fixed lines, bidirectional for expandable ones)',
        None,
    ),
    (
        "dc_line_reactance_threshold",
        "[model] Per-unit floor `|X/V²|` below which a line's KVL flow term is dropped (see "
        "`tiny_reactance_mode`)",
        None,
    ),
    (
        "tiny_reactance_mode",
        '[model] Lines with reactance 0 or below dc_line_reactance_threshold: "tie" '
        "(zero-impedance tie, equal bus angles) or the other modes in planning-options.md",
        None,
    ),
    (
        "line_impedance_units",
        '[model] Declared line impedance units: "ohm_kv" (R/X in Ohm, every AC line has '
        'voltage > 0 kV) or "pu" (R/X per unit on the system base, no line voltage); unset = '
        "per-line rule (voltage set -> Ohm/kV, else p.u.)",
        None,
    ),
    (
        "dc_line_resistance_threshold",
        "[model] Per-unit resistance floor `|R/V²|` below which a transmission line's quadratic "
        "losses are dropped (the line is treated as lossless)",
        None,
    ),
    (
        "scale_loss_link",
        "[model] Row-scale factor for the line-loss linking constraint (`loss − Σ loss_k · seg_k "
        "= 0`)",
        None,
    ),
    (
        "loss_thermal_cost",
        (
            "[model] Loss thermal cost, $/MWh of losses (heat dissipated; also "
            "prevents fictitious losses under negative LMPs)"
        ),
        None,
    ),
    (
        "loss_overflow_cost",
        "[model] $/MWh on the loss carried by the overflow tier past a decoupled "
        "`Line.loss_envelope` (flow between the envelope and `tmax`); not charged on "
        "`tangent_signed_flow` lines with a finite `tmax` (unless "
        "`loss_flow_abs_cost` or `loss_use_sos2` is set)",
        None,
    ),
    (
        "loss_secant_segments",
        "[model] Global default for `Line.loss_secant_segments` (issue #504)",
        None,
    ),
    (
        "loss_use_sos2",
        "[model] Global default for `Line.loss_use_sos2` (issue #504)",
        None,
    ),
    (
        "sos2_fallback",
        "[model] SOS2 on a backend without native SOS2 (HiGHS, CBC, MindOpt): "
        "`error` (default), `binary` (binary segment-selector encoding) or "
        "`binary_always`",
        None,
    ),
    (
        "theta_max",
        "[model] Bound for voltage-angle variables: `θ ∈ [−theta_max, +theta_max]`",
        None,
    ),
    (
        "auto_scale",
        "[model] Enable per-element automatic scaling (reservoir energy/flow, LNG terminal "
        "energy, bus theta) that `PlanningLP` computes at construction time",
        None,
    ),
    (
        "auto_scale_batteries",
        "[model] Battery energy auto-scale: power of ten of `emax` (else `capacity`, "
        "`capmax`); > 1000 MWh scaled down, < 1 MWh up, clamped to [1e-3, 1e6]; "
        "explicit `variable_scales` win; off under `auto_scale = false`",
        None,
    ),
    (
        "energy_scale_mode",
        "[model] Storage LP energy scale: energy (one LP unit ~ 1 MWh, default), band "
        "(size rule clamped to factor in [0.1, 100]) or magnitude (size rule)",
        None,
    ),
    (
        "auto_scale_storage",
        "[model] Same energy auto-scale for ThermalStorage, HydrogenStorage, "
        "AmmoniaStorage and AllowancePool",
        None,
    ),
    (
        "demand_fail_segments",
        "[model] Default stepwise curtailment curve `[{fraction, cost}, …]` (scalar costs) for "
        "demands with neither `fcost` nor `fail_segments`",
        None,
    ),
    (
        "hydro_spill_cost",
        "[model] Default penalty cost for unmet hydro rights [$/m³]",
        None,
    ),
    (
        "hydro_use_value",
        (
            "[model] Default benefit $/m³ for exercising hydro rights (falls back to "
            "`0.0` when unset)"
        ),
        None,
    ),
    (
        "spill_om_cost",
        "[model] Spill O&M cost [$/hm³] of each reservoir's own spill (drain, junction "
        "drain, _ver arcs), default 1; capped at 0.01 $/MWh of energy equivalent; 0 = off",
        None,
    ),
    (
        "elastic_cost_model",
        "[model] SDDP elastic slack weighting (priced as energy at demand_fail_cost): "
        "penalty (uniform, default) or energy (per-state "
        "demand_fail_cost x energy_equivalent_factor blend)",
        None,
    ),
    (
        "demand_fail_rhs_shift",
        "[model] Demand-failure substitution with RHS shift",
        None,
    ),
    (
        "objective_mode",
        '[model] "cost" (default) minimises cost; "emissions" zeroes dispatch costs and charges '
        "each zone's emissions at its price relative to the reference zone (tCO2-eq objective)",
        None,
    ),
    (
        "emission_slack_zone",
        "[model] Reference EmissionZone of the emissions objective (unset = the only zone; "
        '"none" = absolute zone prices)',
        None,
    ),
    (
        "strict_storage_emin",
        "[model] Enforce the per-stage emin floor as a hard bound on the reservoir's stage-end "
        "volume (default false)",
        None,
    ),
    (
        "use_water_travel_time",
        "[model] Apply the hydro links' water travel times (lag / buffer) in "
        "monolithic solves; periodic stages under SDDP / cascade need "
        "periodic_water_travel too (default false: unvalidated, own calculations)",
        None,
    ),
    (
        "periodic_water_travel",
        "[model] With use_water_travel_time: travel times wrap around the period of "
        "periodic (typical-day / week) stages, no in-transit state, also under SDDP "
        "/ cascade (default false: unvalidated, own calculations)",
        None,
    ),
    (
        "regulation_ponds",
        "[model] Regulation ponds of the hydro plants (Turbine.regulation_*): off "
        "(default) or cyclic (cyclic storage on the plant intake)",
        None,
    ),
    (
        "regulation_pond_min_mwh",
        "[model] Energy threshold of regulation_ponds = cyclic [MWh] (default 0.5)",
        None,
    ),
    (
        "emin_ramp",
        "[model] Reservoir emin ramp: none (default) or from_eini (hard floor = min(emin, "
        "deliverable level from eini))",
        None,
    ),
    (
        "lp_reduction",
        "[model] Drop provably-zero LP columns/rows at assembly (e.g. units with pmax = pmin = "
        "0); default false",
        None,
    ),
    (
        "allow_oversupply",
        "[model] Turn the bus balance into generation >= demand, so surplus energy is discarded "
        "for free (default false)",
        None,
    ),
    (
        "battery_annual_standing_loss",
        "[model] Self-discharge [p.u./year] for every Battery whose `annual_standing_loss` is "
        "unset",
        None,
    ),
    (
        "battery_cost_eps",
        "[model] $/MWh on BOTH the charge and discharge of every Battery without "
        "its own `cost_eps`: 0 (off); 0.1 $/MWh recommended to suppress "
        "simultaneous charge/discharge under negative prices (cycling is "
        "unprofitable while the price stays above -eps(1+eta_rt)/(1-eta_rt))",
        None,
    ),
    (
        "battery_power_envelope",
        "[model] Emit `p_charge/Pc_max + p_discharge/Pd_max ≤ 1` per block on every battery "
        "converter (`Converter/power_envelope`), cutting simultaneous full-power charge + "
        "discharge",
        None,
    ),
    (
        "battery_energy_envelope",
        "[model] Emit the single-period convex-hull facets `a·e_{k-1} + η_in·Δ·p_c ≤ emax` and "
        "`a·e_{k-1} − Δ·p_d/η_out ≥ emin` per block (`Battery/envelope_up|dn`), cutting "
        "simultaneous charge + discharge that one direction alone could not hold",
        None,
    ),
    (
        "battery_simultaneity_check",
        "[model] Post-solve report of blocks where a battery charges and discharges "
        "simultaneously (log + `Battery/simultaneous_sol`, `Battery/simultaneous_loss_sol`)",
        None,
    ),
    (
        "battery_simultaneity_tol",
        "[model] Tolerance [MW] of `battery_simultaneity_check` on min(charge, discharge)",
        None,
    ),
    (
        "battery_mode_binary",
        "[model] One per-block charge/discharge mode binary z on every battery without "
        "its own `mode_binary` (`p_dis <= Pd*z`, `p_ch <= Pc*(1-z)`); batteries with "
        "commitment or pmin floors keep their form",
        None,
    ),
    (
        "battery_flow_mode",
        "[model] Battery formulation: `split` (default, charge + discharge columns, "
        "equality SoC) or `single` (one signed flow, two SoC rows; exact at "
        "non-negative prices)",
        None,
    ),
    (
        "battery_spill_check",
        "[model] Post-solve energy-spill check of `single`-flow batteries: `warn` "
        "(default, log + `Battery/spill_sol`), `error` (fail the run) or `off`",
        None,
    ),
    (
        "battery_spill_tol",
        "[model] Tolerance of `battery_spill_check`, relative to the block energy "
        "capacity (default 1e-6)",
        None,
    ),
    (
        "demand_emin_mode",
        "[model] Demand `emin` formulation: `served` (default, floor on the served "
        "load, shortfall at `ecost`) or `lman` (legacy PLP extra load)",
        None,
    ),
    (
        "reserve_coupling",
        "[model] How `validate_planning` treats a ReserveZone requirement coupled to dispatch",
        None,
    ),
    (
        "uc_nonchronological_data",
        "[model] Commitment ramp / start-up / min up-down data on a "
        "non-chronological stage (ignored there): `warn` (default, one "
        "warning listing the commitments), `error` (reject) or `ignore`",
        None,
    ),
    (
        "loss_allocation_mode",
        "[model] Default loss allocation of every line: `receiver`, `sender` or "
        "`split`; unset follows the losses mode (`split` for tangent_signed_flow, "
        "`receiver` otherwise).  Per-line `Line.loss_allocation_mode` overrides",
        None,
    ),
    (
        "line_thermal_limit_mode",
        "[model] How the line thermal limit treats losses: `flow` (flow variable only, no extra "
        "row), `sending` (sending-end power `f + a·ℓ ≤ tmax`, `a` = sending-bus loss share)",
        None,
    ),
    (
        "unlimited_line_losses",
        "[model] Loss model of an unlimited line (no `tmax`, or a cap >= the "
        "9999 MW placeholder; no `loss_envelope`, not expandable): `none` "
        "(default; lossless, one signed flow column), `tangent_signed_flow` "
        "(losses over the physical range of the system) or `keep` (the line's "
        "own loss mode; historical)",
        None,
    ),
    (
        "line_losses_pwl",
        "[model] PWL shape of the `tangent_signed_flow` loss rows: `tangent` "
        "(outer approximation, underestimates by at most c*(F/K)^2) or `secant` "
        "(inner approximation, overestimates by at most c*F^2/(4m^2); exact at 0, "
        "at the nodes and at the rating) or `centered` (secants lowered by c*w^2/8, "
        "w = F/m: error +-c*F^2/(8m^2), exact at 0) or `mean_value` (secants "
        "lowered by c*w^2/6: zero mean error per piece, pieces on the signed flow "
        "only, the loss bound c*F^2 the only upper limit).  Deprecated alias: "
        "`line_losses_lower_bound`",
        None,
    ),
    (
        "line_losses_tangent_points",
        "[model] Tangent points of `tangent_signed_flow` (only with "
        "`line_losses_pwl = tangent`): `midpoint` (default), "
        "`rating` (exact at 0 and at the rating) or `minimax` (equi-oscillating error)",
        None,
    ),
    (
        "line_losses_secant_nodes",
        "[model] Breakpoints of the `tangent_signed_flow` secant-family pieces "
        "(`line_losses_pwl = secant | centered | mean_value`), m = ceil(K/2) per "
        "direction: `uniform` (default, j*F/m) or `quadratic` (F*(j/m)^2, narrow "
        "pieces near zero flow; with `mean_value` the P2L layout)",
        None,
    ),
    (
        "network_model",
        "[model] Network power-flow model: `dc` (default; transport / DC power flow) "
        "or `lindistflow` (linearised DistFlow: squared voltages, reactive power, "
        "taps, MVA polygons)",
        None,
    ),
    (
        "mva_polygon_sides",
        "[model] Sides of the line MVA polygon under `lindistflow` (default 8; 0 = "
        "only the active-power limit)",
        None,
    ),
    (
        "mva_polygon_inscribed",
        "[model] Inscribe the `lindistflow` MVA polygons in the circle (radius × "
        "cos(π/n), so √(P²+Q²) ≤ S holds exactly; default false = circumscribed, "
        "over-estimate ≤ 1/cos(π/n) − 1)",
        None,
    ),
    (
        "ldf_radiality",
        "[model] Radiality rows under `lindistflow`: the in-service lines form a "
        "spanning forest rooted at the source buses (default false)",
        None,
    ),
    (
        "ldf_loop_rows",
        "[model] Loop (KVL) rows under `lindistflow` on meshed networks: `off` "
        "(default) or `auto` (linearised angle drop on the lines of every loop)",
        None,
    ),
    (
        "ldf_qflow_bound",
        "[model] Bounds of the `lindistflow` reactive-flow column `Line.qflow`: "
        "`free` (default) or `rating` (|Q| bounded by the line MVA polygon)",
        None,
    ),
    (
        "ldf_mesh_form",
        "[model] Form of the LinDistFlow loop rows: `angle` (default; angle "
        "columns on meshed buses) or `cycle` (one row per fundamental cycle)",
        None,
    ),
    (
        "ldf_vmin_margin",
        "[model] Margin [p.u.] added to every bus `vmin_pu` under `lindistflow` "
        "(default 0), to cover the LinDistFlow far-end optimism",
        None,
    ),
    (
        "ldf_vmax_margin",
        "[model] Margin [p.u.] subtracted from every bus `vmax_pu` under "
        "`lindistflow` (default 0), to cover the AC voltage rise LinDistFlow "
        "misses (the series-loss term)",
        None,
    ),
    (
        "ldf_voltage_max",
        "[model] Mixed per-zone model under `lindistflow`: buses above this "
        "nominal voltage [kV] keep the DC model, the others LinDistFlow "
        "(unset: all LinDistFlow)",
        None,
    ),
    (
        "ldf_boundary_q",
        "[model] Reactive power at the DC / LinDistFlow boundary branches: "
        "`pf_band` (default) or `free`",
        None,
    ),
    (
        "ldf_boundary_pf",
        "[model] Power factor of the boundary band (default 0.95)",
        None,
    ),
    (
        "ldf_big_m",
        "[model] Big-M of the LinDistFlow replacement drop rows: `bounds` "
        "(default, from the voltage bounds) or `circuit` (largest drop of "
        "the circuit in service; per-edge radiality flow bounds)",
        None,
    ),
    (
        "ldf_isolated_bus_mode",
        "[model] LinDistFlow buses whose island has no voltage source (no "
        "reference bus, generator or DC-zone bus): `drop` (default, no "
        "voltage rows, load unserved through demand_fail) or `keep` (legacy "
        "full rows, infeasible with a voltage band and a shunt)",
        None,
    ),
    (
        "ldf_q_loss_segments",
        "[model] Reactive series losses r*Q^2/V^2 under `lindistflow` as N "
        "secant segments of |Q| (default 0: off)",
        None,
    ),
    (
        "ldf_q_loss_guard",
        "[model] Direction binary per line and block so |Q| in the reactive "
        "losses is exact (default false)",
        None,
    ),
    (
        "ldf_radiality_form",
        "[model] Radiality rows: `scf` (default; `st_scf` under "
        "`reliability_mode`), `st_scf` or `mcf_st`",
        None,
    ),
    (
        "reliability_mode",
        "[model] Distribution reliability indices EENS / SAIDI / SAIFI: "
        "`none` (default) or `radial_flow` (needs `lindistflow` + "
        "`ldf_radiality`, one ReliabilityZone)",
        None,
    ),
    (
        "reliability_upstream_form",
        "[model] Upstream load of a section under `reliability_mode`: "
        "`feeder_label` (default) or `first_branch` (path enumeration, "
        "small networks)",
        None,
    ),
    (
        "ldf_disjunction",
        "[model] Replacement alternatives under `lindistflow`: `big_m` "
        "(default) or `hull` (one exact drop row, the convex hull)",
        None,
    ),
    (
        "ldf_tie_floor",
        "[model] LinDistFlow zero-impedance tie floor: `absolute` (default, "
        "dc_line_reactance_threshold) or `level` (rel × median |Z|/V² per "
        "voltage level)",
        None,
    ),
    (
        "ldf_boundary_q_cost",
        "[model] Cost of |Q| at the boundary branches [$/MVArh] (default 0)",
        None,
    ),
    (
        "ldf_boundary_export_q",
        "[model] Reactive power of a `pf_band` boundary branch on export: "
        "`free` (default, only the MVA polygon) or `band` (the symmetric band)",
        None,
    ),
    (
        "ldf_boundary_pf_ind",
        "[model] Inductive power factor of the boundary band on import, "
        "Q_in <= tan(acos pf)*P_in (unset: ldf_boundary_pf; NTSyCS < 30 kV: "
        "0.93)",
        None,
    ),
    (
        "ldf_boundary_pf_cap",
        "[model] Capacitive power factor of the boundary band on import, "
        "-Q_in <= tan(acos pf)*P_in (unset: ldf_boundary_pf; NTSyCS < 30 kV: "
        "0.96)",
        None,
    ),
    (
        "ldf_boundary_export_guard",
        "[model] Import/export binary per boundary branch and block so the "
        "band is exact (default true; false = LP relaxation)",
        None,
    ),
    (
        "ldf_phase_model",
        "[model] LinDistFlow phase model: `balanced` (default; the LP is "
        "unchanged) or `coupled` (three-phase LinDistFlow: the mutual "
        "impedance of Line.ldf_mutual_* couples the drop rows of the phase "
        "lines of a section)",
        None,
    ),
    (
        "ldf_ac_check",
        "[model] In-process AC power flow of the LinDistFlow solution: `off`, "
        "`report` (AC check: Bus `vac_sol`, Line `iac_sol`/`lossac_sol`, "
        "`ac_check_*.csv`), `slp` (sequential LP to AC agreement) (default off)",
        None,
    ),
    (
        "ldf_ac_method",
        "[model] AC power flow: `auto` (sweep, loop compensation when meshed, "
        "Newton fallback), `sweep`, `newton` (default auto)",
        None,
    ),
    (
        "ldf_ac_tolerance",
        "[model] AC power-flow tolerance [p.u.] (default 1e-10)",
        None,
    ),
    (
        "ldf_ac_fractional",
        "[model] Fractional lines in the AC check: `scale` (admittance x built "
        "fraction) or `skip` (default scale)",
        None,
    ),
    (
        "ldf_slp_iterations",
        "[model] Max re-solves of `ldf_ac_check = slp` (default 8)",
        None,
    ),
    (
        "ldf_slp_tolerance",
        "[model] SLP stop: max abs(V_LDF - V_AC) [p.u.] (default 1e-4)",
        None,
    ),
    (
        "ldf_slp_obj_tolerance",
        "[model] SLP stop: relative objective change (default 1e-4)",
        None,
    ),
    (
        "ldf_slp_damping",
        "[model] SLP under-relaxation of the AC terms in (0, 1] (default 1)",
        None,
    ),
    (
        "ldf_slp_trust_region",
        "[model] SLP trust region on every bus w [p.u.^2] (0 = off) (default 0)",
        None,
    ),
    (
        "ldf_slp_fix_integers",
        "[model] SLP: fix the integer columns at the first MIP solution (false "
        "re-solves the MIP) (default true)",
        None,
    ),
    (
        "ldf_calibrate",
        "[model] SLP: re-fit the LinDistFlow drop coefficients per line and "
        "stage from the AC points (calibrated LinDistFlow; default false)",
        None,
    ),
    (
        "ldf_ac_slack",
        "[model] Who takes the AC-minus-scheduled P mismatch (the extra "
        "losses): `single` (the reference bus: a radial feeder's substation), "
        "`headroom`, `pmax` or `marginal` (distributed over the units by pmax "
        "− p, by pmax, or over the block's marginal units; Newton) (default "
        "single)",
        None,
    ),
    (
        "ldf_ac_threads",
        "[model] Threads of the AC check (blocks solved in parallel; 0 = "
        "hardware) (default 0)",
        None,
    ),
    (
        "ldf_ac_block_stride",
        "[model] AC-check every k-th block of each stage (1 = every block; > "
        "1 only for quick runs) (default 1)",
        None,
    ),
    (
        "ldf_use_smax",
        "[model] LinDistFlow: Line.smax is the MVA polygon radius and "
        "Generator.smax adds a (P, Q) capability polygon (default false)",
        None,
    ),
    (
        "ldf_use_vset",
        "[model] LinDistFlow: a generator with vset fixes its bus at w = vset^2 "
        "(default false)",
        None,
    ),
    (
        "ac_check",
        "[model] AC validation of the DC dispatch on every block: `off`, "
        "`report` (Bus `vac_sol`/`thetaac_sol`, Line `iac_sol`/`lossac_sol`/"
        "`sac_sol`, `ac_check_*.csv`), `derate` (report, then derate the line "
        "limits by the AC Q flow, book the AC losses and re-solve) (default off)",
        None,
    ),
    (
        "ac_check_slack",
        "[model] AC check: who takes the AC-minus-DC mismatch: `single` (the "
        "reference bus), `headroom` (units by pmax - p), `pmax` (default "
        "headroom)",
        None,
    ),
    (
        "ac_check_q_limits",
        "[model] AC check: PV -> PQ switching at the units' Q limits (default true)",
        None,
    ),
    (
        "ac_check_emit_operating_points",
        "[model] AC check: write the AC operating point of every checked block "
        "(gtopt-stability hand-off, default false)",
        None,
    ),
    (
        "ac_check_shunt_control",
        "[model] AC check: switch Capacitor steps within their vmin_pu/vmax_pu "
        "band (default true)",
        None,
    ),
    (
        "ac_check_shunt_dispatch",
        "[model] AC check: auto (a switched Capacitor without integer steps "
        "holds its bus at the band edge, Q continuous in [0, capacity]) or "
        "steps (every bank switches q_step steps) (default auto)",
        None,
    ),
    (
        "ac_check_tolerance",
        "[model] AC check: power-flow tolerance [MVA] (default 1e-8)",
        None,
    ),
    (
        "ac_check_threads",
        "[model] AC check: block pool threads (0 = the LP solver pool's count "
        "and CPU factor, 1 = sequential; results do not depend on it) "
        "(default 0)",
        None,
    ),
    (
        "ac_check_base_mva",
        "[model] AC check: base [MVA] of the impedances of lines without a "
        "voltage (per-unit lines) (default 100)",
        None,
    ),
    (
        "f_base",
        "[model] Nominal system frequency [Hz] published in the "
        "operating-point hand-off (ac_check_op_meta f_base) so "
        "gtopt-stability does not fall back to its built-in default; "
        "unset/0 = not fixed",
        None,
    ),
    (
        "ac_check_iterations",
        "[model] AC check: max LP re-solves of `ac_check = derate` (default 5)",
        None,
    ),
    (
        "ac_check_derate_tolerance",
        "[model] AC check: `derate` stop, max change of a limit or booked loss "
        "[MW] (default 0.1)",
        None,
    ),
    (
        "ac_check_derate_damping",
        "[model] AC check: `derate` step after the first iteration, in (0, 1] "
        "(halved while the change grows) (default 0.5)",
        None,
    ),
    (
        "ac_check_derate_strategy",
        "[model] AC check: `derate` with expansion: monotone (derating never "
        "shrinks), free, freeze (investment fixed after "
        "ac_check_derate_freeze_after re-solves), capacity_cuts (C >= S_AC on "
        "overloaded expandable lines) (default monotone)",
        None,
    ),
    (
        "ac_check_derate_freeze_after",
        "[model] AC check: re-solves before `freeze` fixes the investment (default 2)",
        None,
    ),
    (
        "ac_check_reactive_candidates",
        "[model] AC check: size shunt support at the AC-infeasible blocks and "
        "write it as Capacitor elements (ac_check_capacitors_s*_p*.json) "
        "(default false)",
        None,
    ),
    (
        "ac_check_reactive_step",
        "[model] AC check: step [MVAr] of the reactive candidates (default 10)",
        None,
    ),
    (
        "ac_check_reactive_candidate_model",
        "[model] AC check: emitted reactive banks: switched (continuous), "
        "stepped or fixed (default switched)",
        None,
    ),
    (
        "ac_check_reactive_candidates_pv",
        "[model] AC check: a PV bus whose units hit a Q limit is a reactive "
        "candidate site like a PQ bus (default true)",
        None,
    ),
    (
        "ac_check_reactive_invest",
        "[model] AC check: a voltage row with a deficit gets a switched "
        "reactive investment at its most sensitive bus "
        "(default ac_check_reoptimize_investment)",
        None,
    ),
    (
        "ac_check_reactive_candidate_cost",
        "[model] AC check: > 0 emits the reactive banks as expansion "
        "candidates at this annual cost [$/MVAr-year] (default 0: installed)",
        None,
    ),
    (
        "ac_check_loss_update",
        "[model] AC check: derate loss booking: constant (L_AC - L_DC), "
        "tangent (iterative loss factors at the LP flow) or loss_factors "
        "(marginal loss factors of the AC point, V2-corrected) "
        "(default constant)",
        None,
    ),
    (
        "ac_check_mva_update",
        "[model] AC check: derate limit of an overloaded expandable line: "
        "constant (C - f >= delta) or tangent (first-order MVA row "
        "a*C - f >= Q^2/P that prices the upgrade) (default constant)",
        None,
    ),
    (
        "ac_check_voltage_rows",
        "[model] AC check: derate adds lazy linear voltage rows (dV/dP, "
        "dV/dQ of the AC point) at the buses outside their band; their duals "
        "price voltage support (default false)",
        None,
    ),
    (
        "ac_check_voltage_row_cost",
        "[model] AC check: voltage row deficit penalty [$/p.u.h] (0 = hard "
        "rows; > 0 = a priced slack that reports a deficit the LP cannot close)",
        None,
    ),
    (
        "ac_check_voltage_trust_region",
        "[model] AC check: max voltage change [p.u.] a voltage row asks for "
        "per derate iteration (0 = no limit)",
        None,
    ),
    (
        "ac_check_reoptimize_investment",
        "[model] AC check: derate on a MIP re-optimizes the investment at "
        "each AC iteration instead of keeping the polished plan fixed "
        "(default false)",
        None,
    ),
    (
        "ac_check_max_mip_resolves",
        "[model] AC check: cap on the MIP re-solves of "
        "ac_check_reoptimize_investment (default 40)",
        None,
    ),
    (
        "ac_check_chunk_mode",
        "[model] AC check: pool tasks of the blocks: chunked "
        "(ac_check_chunk_size blocks per task), per_scene (one per "
        "(scenario, stage)), per_block; blocks of a task by net load "
        "(default chunked)",
        None,
    ),
    (
        "ac_check_chunk_size",
        "[model] AC check: blocks per task of chunked (unset: "
        "max(ceil(n / (4 threads)), min(8, n)), about 4 tasks per thread)",
        None,
    ),
    (
        "ac_check_warm_start",
        "[model] AC check: Newton start: none, previous_iteration, scenario, "
        "neighbor_block, auto (default none)",
        None,
    ),
    (
        "ac_check_warm_max_iterations",
        "[model] AC check: a warm start over this many Newton iterations is "
        "redone from a flat start (default 30)",
        None,
    ),
    (
        "ac_check_vmin_floor",
        "[model] AC check: a Newton solution with a bus below this |V| "
        "[p.u.] is a low-voltage branch, redone from a higher-voltage start "
        "or the block is AC-unsolvable (default 0.7; 0 accepts it)",
        None,
    ),
    (
        "ac_check_linear_solver",
        "[model] AC check: sparse LU of the Newton Jacobian: auto, builtin, "
        "klu, eigen, superlu (default auto; gtopt --list-linear-solvers)",
        None,
    ),
    (
        "ac_check_lu_pivot_mode",
        "[model] AC check: builtin LU pivot test: relative (default; pivot "
        "against the largest entry of its row) or absolute (against 1e-12); "
        "a failing pivot takes the dense LU",
        None,
    ),
    (
        "ac_check_tie_mode",
        "[model] AC check: the LP's zero-impedance ties: merge (default; "
        "their buses are joined, tie flows from the bus balance) or floor "
        "(stamped at |z| >= 1e-9 p.u., the behaviour before)",
        None,
    ),
    (
        "ac_check_lindistflow",
        "[model] AC check under network_model = lindistflow: skip (default; "
        "the behaviour before) or system (one AC power flow of the whole "
        "network, DC zone and LinDistFlow feeders together)",
        None,
    ),
    (
        "ac_check_slack_buses",
        "[model] AC check: comma-separated bus names / uids; the slack of an "
        "island is the first of them in it (before the reference_theta bus)",
        None,
    ),
    (
        "ac_check_voltage_control",
        "[model] AC check: units with vset are PV buses (default true); "
        "false treats every unit as PQ",
        None,
    ),
    (
        "ac_check_pv_dispatched",
        "[model] AC check: a unit with vset holds its bus only when "
        "dispatched (P > 0); default false",
        None,
    ),
    (
        "ac_check_q_limits_retry",
        "[model] AC check: with ac_check_q_limits, a power flow that fails "
        "with every PV bus at its set point is re-solved with the PV buses "
        "beyond their Q range at the best Newton iterate held at that limit "
        "(default on under ac_check_lindistflow = system, else off)",
        None,
    ),
    (
        "ac_check_lu_growth_limit",
        "[model] AC check: builtin LU element-growth limit max|U| / max|A| "
        "above which the dense LU takes over (default 1e8; 0 = off)",
        None,
    ),
    (
        "ac_check_lu_threshold_fallback",
        "[model] AC check: a builtin LU static-order failure re-pivots the "
        "Jacobian with threshold pivoting before the dense LU (default true; "
        "false = straight to the dense LU)",
        None,
    ),
    (
        "ac_check_cold_start",
        "[model] AC check: Newton start without a warm start: dc (DC "
        "power-flow angles, flat magnitudes), flat, or ldf (the DC angles on "
        "the LP's LinDistFlow magnitudes, the default of "
        "ac_check_lindistflow = system); a failed start is redone from the "
        "next one (default dc)",
        None,
    ),
    (
        "ac_check_blocks",
        "[model] AC check: selected (representative blocks, for iterating) or "
        "all (every block: run once before reporting results) (default selected)",
        None,
    ),
    (
        "ac_check_block_selectors",
        "[model] AC check: comma-separated selectors of ac_check_blocks = "
        "selected: peak_demand, peak_net_demand, solar_peak, night "
        "(= min_net_demand), min_demand, min_net_demand, max_flow, hours, uids "
        "(default peak_net_demand,solar_peak,night)",
        None,
    ),
    (
        "ac_check_blocks_per_selector",
        "[model] AC check: top-k blocks per selector (default 1)",
        None,
    ),
    (
        "ac_check_selection_scope",
        "[model] AC check: block selection per (scenario, stage) or global "
        "(default stage)",
        None,
    ),
    (
        "ac_check_subset_apply",
        "[model] AC check: reach of a derate found on the selected blocks: "
        "checked, stage (tightest one to every block of the stage) or all "
        "(default checked)",
        None,
    ),
    (
        "ac_check_block_hours",
        "[model] AC check: comma-separated hours of day of the hours selector",
        None,
    ),
    (
        "ac_check_block_uids",
        "[model] AC check: comma-separated block uids of the uids selector",
        None,
    ),
    (
        "ac_check_validator",
        "[model] AC check block solver: power_flow (default; Newton with the distributed slack) or"
        " opf (minimal-redispatch AC-OPF with unit P/Q limits and bus voltage bands; line ratings "
        "left to the derate)",
        None,
    ),
    (
        "ac_opf_mode",
        "[model] AC-OPF: off (default), validate (minimal MW redispatch for AC feasibility), "
        "redispatch (cheapest AC-feasible move from the dispatch) or cost (economic AC-OPF)",
        None,
    ),
    (
        "ac_opf_solver",
        "[model] AC-OPF route: slp (default; sequential LP on the --solver LP plugin) or ipopt "
        "(NLP plugin libgtopt_nlp_ipopt.so; falls back to slp when missing)",
        None,
    ),
    (
        "ac_opf_blocks",
        "[model] AC-OPF blocks: selected (default; the AC check's representative-block selectors) "
        "or all",
        None,
    ),
    (
        "ac_opf_warm_start",
        "[model] AC-OPF start: automatic (default), none (DC angles), power_flow (NR of the "
        "dispatch), previous_iteration, scenario, neighbor_block",
        None,
    ),
    (
        "ac_opf_nlp_linear_solver",
        "[model] AC-OPF Ipopt linear solver: auto (default; spral if built in, else mumps), mumps,"
        " spral, ma27, ...",
        None,
    ),
    (
        "ac_opf_tolerance",
        "[model] AC-OPF mismatch / KKT tolerance [p.u. of 100 MVA] (default 1e-6)",
        None,
    ),
    (
        "ac_opf_max_iterations",
        "[model] AC-OPF max SLP iterations (default 300)",
        None,
    ),
    (
        "ac_opf_nlp_max_iterations",
        "[model] AC-OPF max Ipopt iterations, Ipopt max_iter (default 3000)",
        None,
    ),
    (
        "ac_opf_load_shed",
        "[model] AC-OPF: offer load shedding at demand_fail_cost (default false)",
        None,
    ),
    (
        "ac_opf_redispatch_premium",
        "[model] AC-OPF redispatch mode: cost [$/MWh] of each MW moved (default 1)",
        None,
    ),
    (
        "ac_opf_vmin",
        "[model] AC-OPF bus voltage minimum [p.u.] where Bus.vmin_pu is unset (default 0.9)",
        None,
    ),
    (
        "ac_opf_vmax",
        "[model] AC-OPF bus voltage maximum [p.u.] where Bus.vmax_pu is unset (default 1.1)",
        None,
    ),
    (
        "ac_check_calibrate",
        "[model] AC check: calibrate the ReserveZone reactive / fault-level "
        "requirements: off, voltage (virtual-SVC deficit, monotone), "
        "strength (Z-bus fault-level data) or both (default off)",
        None,
    ),
    (
        "ac_check_calibrate_zones",
        "[model] AC check calibration zones without explicit reactive "
        "requirements: reserve (the case's reserve zones, else one "
        "system-wide zone), system or explicit (default reserve)",
        None,
    ),
    (
        "ac_check_calibrate_margin",
        "[model] AC check: margin [MVAr] added to every calibrated reactive "
        "requirement (default 0)",
        None,
    ),
    (
        "ac_check_calibrate_slack_q",
        "[model] AC check: also raise the reactive requirement when the "
        "slack unit's Q exceeds its qmax with every |V| in band (default false)",
        None,
    ),
    (
        "contingency_mode",
        "[model] Security-constrained dispatch: `off` (default), `report` (post-solve "
        "DC N-1 check via LODF, no rows), `preventive` (lazy post-contingency rows "
        "C81 + warm re-solve) or `corrective` (post-outage redispatch C84-C87 "
        "bounded by spinning reserves + per-contingency DC angles); monolithic only",
        None,
    ),
    (
        "contingency_auto",
        "[model] Contingency list: `none` (default, `contingency_array` only), "
        "`lines` (also every AC branch, see contingency_min_kv), `generators` "
        "(also every generator) or `all` (both); generator outages in report/corrective",
        None,
    ),
    (
        "contingency_min_kv",
        "[model] `contingency_auto = lines`: only branches with Line.voltage >= this "
        "[kV] (default: all)",
        None,
    ),
    (
        "contingency_phases",
        "[model] Phases screened under SDDP / cascade: `operational` (default) or "
        "`all` (reserved; the MVP is monolithic only)",
        None,
    ),
    (
        "contingency_screening",
        "[model] `lazy` (default, violated rows round by round) or `full` (every "
        "checked pair before the first re-solve)",
        None,
    ),
    (
        "contingency_rating",
        "[model] Post-contingency rating: `normal`, `lte` or `ste` (default); per "
        "line ste -> lte -> normal fallback",
        None,
    ),
    (
        "contingency_penalty",
        "[model] Soft-row price [$/MWh] of a post-contingency overload (default "
        "unset: hard rows)",
        None,
    ),
    (
        "contingency_tolerance",
        "[model] Overload [MW] above which a pair is a violation (default 0.1)",
        None,
    ),
    (
        "contingency_max_rows_per_round",
        "[model] Rows added per block and round, worst first (default 5)",
        None,
    ),
    (
        "contingency_max_rounds",
        "[model] Re-solve rounds of `preventive` (default 20); residual violations "
        "are reported",
        None,
    ),
    (
        "contingency_lodf_threshold",
        "[model] |LODF| below which the check skips a pair (default 1e-4); rows keep "
        "exact factors",
        None,
    ),
    (
        "contingency_islanding",
        "[model] A contingency that splits an island: `skip` (default, warn), `error`, "
        "or `shed` (corrective only: per-island balance + demand_fail_cost slack)",
        None,
    ),
    (
        "contingency_corrective_minutes",
        "[model] `corrective` redispatch window [min]: 0 (default, reserve-only "
        "recourse) or > 0 (NTSyCS Art. 5-30: immediate STE check + recourse capped "
        "by Commitment ramps x window/60)",
        None,
    ),
    (
        "contingency_post_rating",
        "[model] `corrective` rating after the recourse window (default `lte` when "
        "contingency_corrective_minutes > 0, else contingency_rating)",
        None,
    ),
    (
        "contingency_copy",
        "[model] `corrective` post-outage network copy: `angles` (default, sparse "
        "DC angle network per contingency)",
        None,
    ),
    (
        "line_direction_mode",
        "[model] Radial-line flow-direction certificate: `off` (default, today's LP), "
        "`report` (log the classification only), `structural` (one-way and dead-end "
        "radial lines lose their impossible direction / are dropped)",
        None,
    ),
    (
        "seepage_mode",
        "[model] Piecewise ReservoirSeepage formulation: `convex_hull` (default; "
        "convex hull of the curve over the efin range, any curve shape, LP, "
        "SDDP-valid), `max_of_lines` (q >= c_k + s_k*efin for every segment plus "
        "a chord cap), `segment_at_start` (PLP: the segment selected at the "
        "start-of-stage volume, one equality row), `exact_mip` (q = curve(efin) "
        "with one binary per piece, monolithic only) or `segment_at_start_hull` "
        "(PLP form on the first stage of each phase, convex_hull on its later "
        "stages)",
        None,
    ),
    (
        "seepage_mode_reservoirs",
        "[model] Reservoirs (uid or name) that seepage_mode applies to (JSON array, "
        'e.g. ["Lago Laja"]); unset, [] or ["all"] = every reservoir, the others '
        "keep the default (convex_hull)",
        None,
    ),
    (
        "production_factor_mode",
        "[model] How a ReservoirProductionFactor curve pf(V) enters the turbine "
        "row: `fixed` (the turbine production_factor), `iterative` (default; "
        "pf(V0) re-evaluated between solves, no head value inside the LP), "
        "`stage_start` (the same at the stage-start volume, as PLP) or "
        "`taylor` (first-order plane gen <= pf(V0)*q + pf'(V0)*q0*(V - V0) on "
        "the reservoir volume, with the guard gen <= pf_max*q)",
        None,
    ),
    (
        "prev_stage_link",
        "[model] What a user-constraint `<attr>_prev` term reads at the first block of a stage "
        "whose previous stage is in the same phase: `stage` = that stage's last block, "
        "`none` = 0, `period` = on a periodic stage its own last block (the cycle wraps), "
        "`phase` = also chain across phase boundaries to the previous phase's terminal "
        "value (cross-phase state link; the horizon start still reads `initial_<attr>`)",
        None,
    ),
    (
        "candidate_line_kvl_disjunctive",
        "[model] Disjunctive (big-M) KVL for candidate lines (no installed capacity "
        "+ expansion): an unbuilt candidate no longer ties its end angles "
        "(default false)",
        None,
    ),
    (
        "kvl_big_m_mode",
        "[model] Big-M of the disjunctive KVL rows of switchable / candidate lines: "
        "`shortest_path` = min(per_cycle, existing-network path bound, Binato 2001) (default), "
        "`per_cycle` = the cycle's own Σ |x_τ|·F (node_angle: 2·θ_max + |φ|), "
        "`global_theta` = legacy 2·θ_max·|C|",
        None,
    ),
    (
        "power_scale_mode",
        "[model] Per-area power base for LinDistFlow zones: `off` (default) or "
        "`area` = column scale 1/median(|kr|+|kx|) per feeder "
        "(exact; duals and outputs unchanged)",
        None,
    ),
    (
        "candidate_line_kvl_indicator",
        "[model] Build indicator of the disjunctive candidate KVL for continuous "
        "modules: `fraction` (default, u = capainst/C_max, pure LP; a partly built "
        "line relaxes its voltage law) or `binary` (kvlbuild binary, law exact "
        "once built; MIP)",
        None,
    ),
    (
        "expansion_capacity_bound_mode",
        "[model] Finite bound of an expansion line with `capacity` unset and no "
        "finite expansion limit, used only where the LP needs one (candidate KVL "
        "C_max, loss range F): `by_voltage` (3*SIL at the line kV, else "
        "default_expansion_capacity_bound), `fixed` or `off`",
        _builtin("model_options", "expansion_capacity_bound_mode"),
    ),
    (
        "default_expansion_capacity_bound",
        "[model] Bound [MW] of expansion_capacity_bound_mode = fixed, and the "
        "no-kV fallback of by_voltage",
        _builtin("model_options", "default_expansion_capacity_bound"),
    ),
    (
        "use_line_dlr",
        "[model] Global switch for the dynamic line rating: `false` ignores every `Line.dlr` "
        "block and the lines keep their static `tmax` (static-vs-DLR comparisons)",
        None,
    ),
    (
        "overload_slack_bound",
        "[model] Upper bound of the line overload slack (`overload_penalty` band): `thermal` = "
        "`min(hard − normal, max_overload_ratio × normal)`",
        None,
    ),
    (
        "max_overload_ratio",
        "[model] Overload headroom as a fraction of the normal threshold (slack ≤ +150 %, flow ≤ "
        "2.5 × normal)",
        None,
    ),
    (
        "outage_reserve_mode",
        "[model] Reserve reaction to Generator.outage_fraction (maintenance): "
        "'none' (default; only the headroom shrinks), 'proportional' "
        "(urmax/drmax scaled by 1 - f) or 'exclude' (no reserve while f > 0)",
        _builtin("model_options", "outage_reserve_mode"),
    ),
    (
        "periodic_storage",
        "[model] Storages on periodic stages: `true` = a `daily_cycle` storage starts each "
        "periodic stage free and closes on itself, a state storage runs one real cycle and "
        "ends at `s + n (x_last - s)`, a VolumeRight keeps the balance of the whole stage; "
        "unset / `false` = the legacy chained rules",
        None,
    ),
    (
        "auto_relax_unchargeable_close",
        "[model] `true` = a battery stage that cannot meet efin == eini for lack of "
        "charging (no charge capability, incl. co-located sources, on the stage or a "
        "full start) with eini > 0 closes with efin <= eini (only where the battery "
        "gives no explicit cycle_close); `false` (default) keeps the equal close",
        _builtin("model_options", "auto_relax_unchargeable_close"),
    ),
    (
        "lp_label_style",
        "[model] LP column / row label style (issue #508): 'compact' (default; "
        "element UID in the id segment) or 'extended' (ASCII-fied element "
        "name).  Only rendered labels change (--lp-file, --lp-debug).",
        _builtin("model_options", "lp_label_style"),
    ),
    (
        "tiny_reactance_rel_threshold",
        "[model] Relative zero-impedance tie floor on |X/V²| "
        "(default 0.01; 0 = absolute floor only)",
        None,
    ),
    (
        "tiny_reactance_rel_scope",
        "[model] Median population of the relative tie floor: "
        "`voltage_level` (default, one median per line voltage level) or "
        "`global` (legacy, one median over every line)",
        None,
    ),
    (
        "tie_cycle_mode",
        "[model] Cycles of zero-impedance ties: `split` (default, one row "
        "per tie cycle and block; parallel ties share by rating, no free "
        "circulation) or `keep` (legacy, warn only)",
        None,
    ),
    (
        "tie_line_losses",
        "[model] Keep the loss model on zero-impedance ties (default false)",
        None,
    ),
    (
        "loss_flow_abs_cost",
        (
            "[model] tangent_signed_flow: opt-in |f| proxy; unset (default) = "
            "no proxy, set (0 allowed) = proxy with this cost on |f|"
        ),
        None,
    ),
    (
        "loss_segment_bound",
        "[model] Cap PWL loss segments at the remaining flow cap (default true)",
        None,
    ),
    (
        "ramp_formula",
        "[model] Point-stage ramp-rate difference formula",
        None,
    ),
    (
        "ramp_wrap",
        "[model] central2 ramps: treat the stage as a cycle (default false)",
        None,
    ),
    (
        "commitment_cross_stage",
        "[model] Commitment state carried across consecutive stages of one "
        "phase (default true)",
        None,
    ),
    (
        "use_prohibited_zones",
        "[model] Emit Commitment.prohibited_zones on integer commitments "
        "(default true; false ignores every zone)",
        _builtin("model_options", "use_prohibited_zones"),
    ),
    (
        "uc_formulation",
        "[model] UC formulation: `energy_block` or `power_based`",
        None,
    ),
    (
        "storage_integration",
        "[model] Point-stage storage integration (all storages)",
        None,
    ),
    (
        "reservoir_storage_integration",
        "[model] Point-stage storage integration of reservoirs (default lg4_pos)",
        None,
    ),
    (
        "reservoir_spill_mode",
        "[model] Default Reservoir.spill_mode: free (drain at any level) or overflow "
        "(uncontrolled overflow spillway at spill_crest; default free)",
        None,
    ),
    (
        "reservoir_spill_profile",
        "[model] Default Reservoir.spill_profile: auto (one spill flow per "
        "non-chronological stage, free by block on chronological stages; default), "
        "uniform or free",
        None,
    ),
    (
        "reservoir_periodic_bounds",
        "[model] Cycles of a periodic stage that hold the volume limits of a "
        "reservoir with a state variable, under periodic_storage: last (default, "
        "the last cycle only), "
        "first_last or none (only the stage start and end)",
        None,
    ),
    (
        "storage_cap_margin",
        "[model] Margin [hm³] over the volume cap of reservoirs and water rights "
        "inside a stage (at most 0.1 % of the cap), so that a full storage has one "
        "water value; the stage-end cap of a reservoir stays exact; default 0 = off",
        None,
    ),
    (
        "battery_storage_integration",
        "[model] Point-stage storage integration of batteries and other storages (default block)",
        None,
    ),
    (
        "long_transition",
        "[model] Default Commitment.long_transition: `on`, `off` or `no_uc`",
        None,
    ),
    (
        "battery_commitment_model",
        "[model] Expansion of Battery.commitment: `converter` (default, "
        "Converter u_charge) or `commitment` (two battery-mode Commitments)",
        _builtin("model_options", "battery_commitment_model"),
    ),
    (
        "battery_commitment_synthetic",
        "[model] Legacy: synthesise the LP-relaxed `uc_<bat>_gen` commitment "
        "for EVERY battery (default false: battery UC is opt-in via "
        "Battery.commitment or a battery-mode Commitment); ignored under "
        "method sddp / cascade",
        _builtin("model_options", "battery_commitment_synthetic"),
    ),
    (
        "commitment_breaks",
        "[model] Default daily commitment grid: cell boundaries in hours of "
        "the day (JSON array, e.g. [3.5, 7.5, 10.5, 14.5, 17.5, 23.5])",
        None,
    ),
    (
        "dlr_limit_mode",
        "[model] Default Line.dlr.limit_mode: `replace` or `min`",
        None,
    ),
    # -- MonolithicOptions -------------------------------------------
    (
        "monolithic_solver_options",
        "[monolithic] Per-method LP solver configuration (JSON value)",
        None,
    ),
    (
        "monolithic_mip_start",
        '[monolithic] MIP-start settings object, e.g. {"enabled": true} (JSON value)',
        None,
    ),
    # -- SanityOptions -----------------------------------------------
    ("sanity_enable", "[sanity] Master switch", None),
    (
        "sanity_reward_fail_cost_ratio",
        "[sanity] Reward / demand-fail-cost ratio above which a reward is flagged",
        None,
    ),
    ("sanity_profile_tolerance", "[sanity] Slack on `[0, 1]`", None),
    (
        "sanity_line_x_outlier_factor",
        "[sanity] Allowed ratio to the kV-class median of `|X|/V²`",
        None,
    ),
    (
        "sanity_line_x_min_class_size",
        "[sanity] Minimum lines in a kV class for the outlier test",
        None,
    ),
    ("sanity_line_x_pu_max", "[sanity] Reactance ceiling [p.u., 100 MVA base]", None),
    ("sanity_line_xr_max", "[sanity] X/R ceiling", None),
    ("sanity_transformer_xr_max", "[sanity] Transformer X/R ceiling", None),
    ("sanity_max_offenders", "[sanity] Offenders named per summary line", None),
    (
        "sanity_hydro_factor_tolerance",
        "[sanity] Hydro generation vs eff·pf(V)·q at the final volumes: "
        "relative difference that raises a warning",
        None,
    ),
    (
        "sanity_seepage_check",
        "[sanity] Seepage-line check: off, warn (default) or strict",
        None,
    ),
    (
        "sanity_seepage_tolerance",
        "[sanity] Seepage-line check slack [hm³ / m³/s]",
        None,
    ),
    (
        "sanity_bound_check",
        "[sanity] Bound-consistency check: off, warn or strict (default)",
        None,
    ),
    (
        "sanity_bound_check_max_lines",
        "[sanity] Bound-check offenders listed one per line (default 20)",
        None,
    ),
    (
        "sanity_state_bound_rule_check",
        "[sanity] Warn on reservoir-volume bound_rules under sddp / "
        "cascade (cuts may be invalid; default true)",
        None,
    ),
    (
        "sanity_validation_threads",
        "[sanity] Validation worker threads (0 = physical cores, 1 = serial; "
        "the findings do not depend on it; default 0)",
        None,
    ),
    (
        "sanity_pampl_limits",
        "[sanity] PAMPL / user-constraint parser limits, e.g. "
        '{"max_file_bytes": 268435456} (JSON value; defaults ON)',
        None,
    ),
    # -- ResourceLimits (opt-in; unset = no limit) --------------------
    ("resource_limits_max_scenarios", "[limits] Maximum scenarios", None),
    ("resource_limits_max_stages", "[limits] Maximum stages", None),
    ("resource_limits_max_blocks", "[limits] Maximum blocks", None),
    ("resource_limits_max_lp_rows", "[limits] Maximum rows of one built LP", None),
    ("resource_limits_max_lp_cols", "[limits] Maximum columns of one built LP", None),
    (
        "resource_limits_max_lp_nonzeros",
        "[limits] Maximum nonzeros of one built LP",
        None,
    ),
    (
        "resource_limits_max_input_file_size",
        "[limits] Maximum size of one input data file [bytes]",
        None,
    ),
    # -- InputOptions -----------------------------------------------------
    (
        "input_options_csv_delimiter",
        "[input] CSV field separator: auto (default; ';' = semicolon/"
        "decimal-comma dialect, warned), comma or semicolon",
        None,
    ),
    (
        "input_options_csv_decimal",
        "[input] CSV decimal mark: auto (default; comma in ';' files), point or comma",
        None,
    ),
    (
        "input_options_null_cells",
        "[input] Empty / NA / NaN input cells: error (default) or zero",
        None,
    ),
    (
        "input_options_missing_rows",
        "[input] Element with missing rows in a long table: warn (default), "
        "error or zero",
        None,
    ),
    (
        "input_options_missing_cuts_file",
        "[input] Missing FutureCost cuts_file: error (default) or warn",
        None,
    ),
    (
        "input_options_long_index_build",
        "[input] Long-table row index build: sorted (default; any row "
        "order, index columns released) or incremental (legacy)",
        None,
    ),
    (
        "input_options_schedule_value_cache",
        "[input] Resolve a file schedule's value column once per schedule: "
        "true (default) or false (legacy per-access read; same LP)",
        None,
    ),
    (
        "input_options_uc_expression_cache",
        "[input] Parse each user-constraint expression once and share it "
        "across cells: true (default) or false (legacy per-cell parse; same LP)",
        None,
    ),
    # -- ReserveMarketOptions ----------------------------------------
    (
        "reserve_market_clearing_rule",
        "[reserve market] How bidders get priority: `hard_priority` "
        "(default: hard cut, one binary) or `cap_penalty` (soft: "
        "non-bidders cost their technology cap)",
        None,
    ),
    (
        "reserve_market_priority_rhs",
        "[reserve market] hard_priority cut right-hand side: `committed` "
        "(default, sum of offered MW of online units) or `constant`",
        None,
    ),
    (
        "reserve_market_epsilon",
        "[reserve market] Stage-1 reserve cost epsilon [$/MW-h] (default 0.1)",
        None,
    ),
    (
        "reserve_market_bid_cost",
        "[reserve market] hard_priority bidder cost: `scaled` (default, "
        "epsilon * b / T_max) or `price` (b)",
        None,
    ),
    (
        "reserve_market_semicontinuous",
        "[reserve market] Model the minimum award with a binary (default true)",
        None,
    ),
    (
        "reserve_market_settlement",
        "[reserve market] Run the stage-2 pay-as-bid settlement (default true; "
        "monolithic only)",
        None,
    ),
    (
        "reserve_market_settlement_nonbidder_cost",
        "[reserve market] Stage-2 tie-break cost of non-bidder reserve (default 0.001)",
        None,
    ),
    (
        "reserve_market_cap_margin",
        "[reserve market] Margin m of the non-pivotal cap theta*(1+m)+delta",
        None,
    ),
    (
        "reserve_market_delta_array",
        "[reserve market] Operator delta rows {market?, service, block, delta} "
        "(confidential; keep in its own planning file)",
        None,
    ),
    (
        "reserve_market_offer_time_scope",
        "[reserve market] Honour the per-day scope (`day`) of offers, "
        "capacities and pivotal flags (default true; false = every row "
        "applies to every day)",
        None,
    ),
    (
        "reserve_market_offer_quantity_source",
        "[reserve market] Offer quantity: `availability` (default; price-only "
        "offers, quantity = computed availability) or `offer` (each offer "
        "carries `mw`, its maximum per block and day; award <= min(mw, "
        "availability))",
        None,
    ),
    (
        "reserve_market_delta_table",
        "[reserve market] Input table with more operator delta rows",
        None,
    ),
    (
        "reserve_market_raw_bands",
        "[reserve market] Raw offers: bands above 1 `first` (dropped) or `error`",
        None,
    ),
    (
        "reserve_market_raw_zero_price",
        "[reserve market] Raw offers priced 0: `keep` or `drop`",
        None,
    ),
    (
        "reserve_market_raw_invalid_rows",
        "[reserve market] Invalid raw offer rows: `error` (default in the "
        "clear) or `discard` (default with sealed inputs)",
        None,
    ),
    (
        "reserve_market_raw_hour_base",
        "[reserve market] First hour number of the raw `hour` column (0 or 1)",
        None,
    ),
    (
        "reserve_market_publish_requirement_dual",
        "[reserve market] With sealed inputs, publish the reserve "
        "requirement duals and the clearing price (default false: sealed)",
        None,
    ),
    # -- IntegrityOptions --------------------------------------------
    (
        "integrity_manifest",
        "[integrity] Write gtopt_manifest.json (SHA-256 of every input) and "
        "tag the outputs with its manifest_id",
        None,
    ),
    (
        "integrity_fingerprint_level",
        "[integrity] LP fingerprint level: 0 off, 1 structural, 2 + value "
        "digests, 3 + exact flat-LP hash",
        None,
    ),
    (
        "integrity_deterministic",
        "[integrity] One solver thread, fingerprint level >= 3, manifest on",
        None,
    ),
    (
        "integrity_policy_file",
        "[integrity] Signed run policy (minisign) to verify and enforce; "
        "failures are fatal",
        None,
    ),
    (
        "integrity_policy_signature",
        "[integrity] Signature of policy_file (default <policy_file>.minisig)",
        None,
    ),
    (
        "integrity_cut_verify",
        "[integrity] Boundary-cut file audit: `off`, `warn` (default: "
        "log payload/signature problems) or `strict` (refuse unsigned, "
        "untrusted or tampered cut files)",
        None,
    ),
    (
        "integrity_cut_trust_dir",
        "[integrity] Directory of trusted minisign public keys for cut files "
        "(default $GTOPT_CUT_TRUST_DIR, else /etc/gtopt/cut_keys.d)",
        None,
    ),
    (
        "integrity_cut_text_output",
        "[integrity] Also write SDDP cuts as audited text "
        "(<cuts>.csv + .manifest.json) next to the Parquet cut file",
        None,
    ),
    (
        "integrity_cut_parquet_manifest",
        "[integrity] Embed the cut manifest (gtopt.cut_manifest, same payload "
        "hash as the text twin) in the SDDP Parquet cut file (unset: follows "
        "cut_text_output)",
        None,
    ),
    (
        "integrity_cascade_cut_seal",
        "[integrity] Seal cascade level-to-level cut files: per-run key, "
        "run-id guard, digest, atomic 0600 writes (default true)",
        None,
    ),
    (
        "integrity_cascade_cut_seal_digest",
        "[integrity] Cascade cut seal digest: `file` (default, keyed BLAKE2b "
        "of the file bytes in a <file>.seal sidecar) or `rows` (row digest + "
        "HMAC in the Parquet metadata)",
        None,
    ),
    (
        "integrity_cut_page_checksum",
        "[integrity] Parquet page CRC32 on SDDP / cascade cut files, "
        "verified on load (default true)",
        None,
    ),
    (
        "integrity_hot_start_cut_verify",
        "[integrity] Hot-start cut file audit: `off`, `warn` (default) or "
        "`strict` (refuse unsigned, untrusted or tampered certified files)",
        None,
    ),
    (
        "integrity_hot_start_cut_splice",
        "[integrity] Hot-start cut splice: `auto` (default: per-phase PV "
        "shift, units, states from the manifest) or `off`",
        None,
    ),
    (
        "integrity_hot_start_cut_phase_map",
        "[integrity] Hot-start phase map `src:dst,...` (phases not listed are dropped)",
        None,
    ),
    (
        "integrity_hot_start_cut_state_map",
        "[integrity] Hot-start state renames `old:new,...` (empty new = drop)",
        None,
    ),
    (
        "integrity_hot_start_cut_source_discount_rate",
        "[integrity] Source annual discount rate of the hot-start cuts "
        "(default: manifest)",
        None,
    ),
    (
        "integrity_hot_start_cut_pv_offset_hours",
        "[integrity] Hours from the hot-start source start to this case's "
        "start (default 0)",
        None,
    ),
    (
        "integrity_hot_start_cut_target_discount",
        "[integrity] Target present-value factor of the hot-start splice: "
        "`stage` (default: annual factor x the stage discount_factor "
        "override) or `annual` (annual factor only, pre internal #914)",
        None,
    ),
    (
        "integrity_security_checks",
        "[integrity] Security-check profile: `auto` (default: `full` for an "
        "installed gtopt, `light` in a build tree), `full` (every check incl. "
        "full-file SHA-256 of solver plugins/libraries) or `light` (cheap "
        "checks only)",
        None,
    ),
    (
        "integrity_input_verify",
        "[integrity] Input-case credential check: `off`, `warn` "
        "(default: log unsigned/tampered/expired credentials) or `strict` "
        "(refuse them and cases without one)",
        None,
    ),
    (
        "integrity_case_trust_dir",
        "[integrity] Directory of trusted minisign public keys for case "
        "credentials (default $GTOPT_CASE_TRUST_DIR, else "
        "/etc/gtopt/case_keys.d)",
        None,
    ),
    (
        "integrity_case_credential",
        "[integrity] Explicit case credential file (default "
        "gtopt_case.cred.json next to each planning file)",
        None,
    ),
    (
        "integrity_output_cert",
        "[integrity] Run certificate gtopt_output.cert.json: `on` / `off` "
        "(unset: on with the manifest or input_verify=strict)",
        None,
    ),
    (
        "integrity_output_sign_key",
        "[integrity] minisign secret key signing the run certificate "
        "(default $GTOPT_OUTPUT_SIGN_KEY; fd:N from run_gtopt)",
        None,
    ),
    (
        "integrity_decrypt_key_file",
        "[integrity] Operator X25519 key file (0600) opening sealed "
        "*.gtseal inputs; --decrypt-key-file / $GTOPT_DECRYPT_KEY_FILE win",
        None,
    ),
    (
        "integrity_encrypt_outputs",
        "[integrity] Seal every output file to the operator key (+ "
        "seal_recipients); needs sealed inputs",
        None,
    ),
    (
        "integrity_seal_recipients",
        "[integrity] Extra public keys (.pub files) the sealed outputs "
        "and audit are sealed to (e.g. a regulator)",
        None,
    ),
    (
        "integrity_confidential_audit",
        "[integrity] Confidential market outputs: `sealed` (default) or `omit`",
        None,
    ),
    (
        "integrity_bidder_keys_dir",
        "[integrity] Allow-list dir of signer public keys (minisign *.pub) "
        "for sealed inputs",
        None,
    ),
    (
        "integrity_require_bidder_signature",
        "[integrity] Every sealed input needs a valid signature from the "
        "allow-list (default true)",
        None,
    ),
    # -- SddpOptions -------------------------------------------------
    (
        "forward_sampling_mode",
        '[sddp] Forward-pass sampling: `"persistent"` (each scene-driver on its own path), '
        '`"resampled"` (scene re-drawn per phase) or `"apertures"` (one aperture of the '
        "phase drawn per phase)",
        None,
    ),
    (
        "integer_cuts_mode",
        '[sddp] Backward cuts on integer-bearing cells: "none" (default) or "strengthened" (LP '
        "cut + Lagrangian intercept)",
        None,
    ),
    (
        "strengthened_mip_time_limit",
        "[sddp] Time limit [s] of the auxiliary Lagrangian MIP of each strengthened cut "
        "(administrative; default 30, 0 = no limit; on expiry the LP cut is kept)",
        None,
    ),
    (
        "cut_drain_mode",
        '[sddp] Which cuts survive an iteration drain: "count", "iteration" (default) or "all"',
        None,
    ),
    (
        "stop_simulation_mode",
        "[sddp] Simulation pass after a graceful stop: "
        '"no_backtrack" (default; none after a cut-free stop, no forward backtrack '
        'under a pending stop), "full" (legacy) or "skip"',
        None,
    ),
    (
        "stateless_mode",
        "[sddp] Problem without state variables: "
        '"auto" (default; no training, every phase solved once in the '
        'simulation pass, LB = UB), "train" (iterate; an exact zero gap '
        'stops) or "stationary" (legacy: iterate, configured rules only)',
        None,
    ),
    (
        "cut_dedup",
        "[sddp] Skip a backward cut equal to one already installed on the "
        'phase: "stateless" (default; constant cuts of a problem without '
        'state variables), "all" or "off"; never under cut sharing',
        None,
    ),
    (
        "api_stop_auth",
        "[sddp] Which stop / sentinel files stop a run: "
        '"owner" (default; an own regular file, not a symlink, not writable '
        "by others nor by a group other than the user's primary group) or "
        '"any" (legacy: existence only)',
        None,
    ),
    (
        "api_status_mode",
        "[sddp] File mode of solver_status.json: "
        '"owner" (default, 0600), "group" (0640) or "umask" (legacy)',
        None,
    ),
    ("scale_alpha", "[sddp] Scale of the α / `varphi_s` columns", None),
    ("alpha_min", "[sddp] Universal lower bound for α", None),
    (
        "alpha_floor_mode",
        '[sddp] α floor after a cut: "auto" (default; max(0, cut box '
        'minimum) when the future cost is provably >= 0) or "box_min"',
        None,
    ),
    (
        "lower_bound_mode",
        '[sddp] Reported LB: "best" (default; running maximum of the '
        'master values) or "last"; the raw value is lower_bound_raw',
        None,
    ),
    (
        "apertures",
        "[sddp] Aperture UIDs (absent = from Phase, `[]` = pure Benders) (JSON value)",
        None,
    ),
    (
        "aperture_selection_mode",
        "[sddp] Which `num_apertures` entries of each phase's wettest -> driest order are"
        " taken: `strata` (default, SDDP and cascade levels: ranges around quantile"
        " points of the cumulative water, each weighted by its own probability and"
        " represented by its median aperture, moved wetter only as needed: never"
        " drier than the whole list, as close as possible),"
        " `strata_probability` (the same rule, points on the"
        " cumulative probability), `head` (the N"
        " wettest), `stride` (spread over the order, wettest and driest included),"
        " `tail` (the N driest)",
        _builtin("sddp_options", "aperture_selection_mode"),
    ),
    (
        "aperture_order_check",
        "[sddp] Wetness-order safeguard of `Phase.apertures` when `num_apertures` "
        "sub-selects: `warn` (one warning per phase whose list is not ordered "
        "wettest -> driest) or `off`; never changes the selection",
        _builtin("sddp_options", "aperture_order_check"),
    ),
    (
        "aperture_order",
        "[sddp] Whose wetness order of `Phase.apertures` the aperture selection, solve"
        " order and `wettest` rank follow: `auto` (default: gtopt ranks each phase list"
        " by inflow energy into an index, the list unchanged; every case) or `given`"
        " (set by hand: the list as written)",
        _builtin("sddp_options", "aperture_order"),
    ),
    (
        "aperture_solve_order",
        "[sddp] Order in which the backward pass solves the apertures of a (scene, phase),"
        " after `num_apertures` picked them: `given` (the `Phase.apertures` order, wettest"
        " first with `plp2gtopt`), `reverse` (default), `uid` (ascending uid, PLP's order). Only"
        " the warm-chain pivot path changes",
        None,
    ),
    (
        "dependent_hydrology_mode",
        "[sddp] Backward apertures of stages flagged `dependent_hydrology` (PLP `FDesh`):"
        " `apertures` (default) re-draws only the flows marked `independent_hydrology`,"
        " the others keep the scene's forward inflow; `persistent` also prices only the"
        " scene's own future-cost column on a dependent phase (PLP); `off` ignores the"
        " stage flag",
        None,
    ),
    (
        "aperture_system_file",
        "[sddp] Simplified system for this level's backward-pass apertures",
        None,
    ),
    (
        "aperture_use_manual_clone",
        "[sddp] Build aperture LP clones by manual copy instead of the solver-native clone "
        "(default false)",
        None,
    ),
    (
        "aperture_drop_fcuts",
        "[sddp] DEPRECATED, ignored (still parsed so old cases load)",
        None,
    ),
    (
        "aperture_chunk_mode",
        '[sddp] Backward aperture grouping: "per_scene" (default; all apertures of a (scene, '
        'phase) on one LP clone), "per_aperture", "chunked"',
        None,
    ),
    (
        "aperture_chunk_size",
        '[sddp] K apertures per task for `aperture_chunk_mode = "chunked"` (unset = auto formula)',
        None,
    ),
    (
        "aperture_solve_mode",
        '[sddp] Per-aperture solve / cut recovery: `"cold"` (barrier + crossover, exact vertex '
        'duals), `"warm"`',
        None,
    ),
    (
        "aperture_screen_count",
        '[sddp] Synthesized cuts re-solved exactly under `aperture_solve_mode = "screened"` '
        "(picked by largest |intercept correction|)",
        None,
    ),
    (
        "aperture_seed_basis",
        "[sddp] Seed each iteration's first backward aperture from the previous iteration's basis"
        " (dual warm start",
        None,
    ),
    (
        "aperture_warm_presolve",
        "[sddp] Keep solver presolve on for the warm aperture re-solves (CPLEX crushes the"
        " resident basis through presolve; leave false on HiGHS)",
        None,
    ),
    (
        "aperture_dedup",
        "[sddp] Solve identical backward apertures once, with the summed weight of the"
        " copies (same expected cut), and report phases whose aperture list repeats a"
        " hydrology. Default true; false solves every listed aperture",
        None,
    ),
    (
        "backward_update_lp",
        "[sddp] Re-evaluate volume-dependent coefficients (turbine production factor, seepage,"
        " discharge limit) at the forward solution before the backward pass (legacy). Default"
        " false: the backward / aperture LPs keep the coefficients the forward LP solved with",
        None,
    ),
    (
        "aperture_infeasibility",
        '[sddp] Proven-infeasible backward aperture: `"feasibility_cut"` (default; elastic '
        "fcut on phase s-1, next forward pass; drop fallback when no cut), "
        '`"feasibility_cut_reforward"` (PLP fasedual: fcut installed at once, re-forward, '
        're-solve) or `"drop"` (expected cut per aperture_drop_weighting)',
        None,
    ),
    (
        "aperture_fcut_sharing",
        "[sddp] Install aperture feasibility cuts on every scene (sync path; default false)",
        None,
    ),
    (
        "aperture_fcut_after_drops",
        "[sddp] Proven-infeasible drops per (scene, phase, aperture) before that aperture "
        "switches to feasibility cuts (default 0: L-shaped rule from the first "
        "infeasibility; N > 0 drops the first N)",
        None,
    ),
    (
        "aperture_drop_weighting",
        '[sddp] Expected cut of a cell with dropped apertures: `"lower_bound"` (default; '
        "keeps the probability mass, dropped apertures at alpha_min, skips the cut without "
        'alpha_min), `"skip_cut"` (no optimality cut) or `"renormalise"` (legacy, possibly '
        "invalid: overestimates Q when the cheap apertures are dropped)",
        None,
    ),
    (
        "aperture_failure_dump",
        "[sddp] Failed backward apertures whose LP is saved to "
        'log_directory/aperture_failures (compressed, JSON sidecar): `"no_cut"` (default; '
        "timed out, abandoned / non-optimal after the rescue, infeasible without a "
        'feasibility cut), `"all"` (also infeasible apertures with a cut), `"timed_out"` '
        "(only apertures that hit aperture_timeout, rescued by the elastic retry or "
        'not) or `"none"`',
        None,
    ),
    (
        "aperture_failure_dump_max",
        "[sddp] Aperture-failure dumps per run (default 20; also caps the "
        "infeasibility-loop dumps, counted separately)",
        None,
    ),
    (
        "aperture_rescue",
        '[sddp] Retry of an abandoned / non-optimal aperture: `"numerics"` (default; '
        "presolve off, numerical emphasis, the other algorithm family, within "
        'min(timeout - elapsed, timeout / 2)) or `"none"` (legacy cold barrier retry)',
        None,
    ),
    (
        "aperture_timeout_retry",
        "[sddp] Handling of an aperture solve that hit aperture_timeout: "
        '`"elastic"` (default; its elastic clone solved with barrier + crossover '
        "in a fresh aperture_timeout window: zero slack = value cut, positive "
        'slack = under-estimating value cut) or `"none"` (dropped)',
        None,
    ),
    (
        "forward_infeas_rollback_scope",
        '[sddp] Cuts the forward-infeasibility rollback deletes: `"all"` (default) '
        'or `"fcuts_only"` (the optimality cuts stay; they are valid whatever the '
        "trajectory)",
        None,
    ),
    (
        "aperture_fcut_cell_cut",
        "[sddp] Optimality cut of a cell whose infeasible apertures produced "
        'feasibility cuts: `"lower_bound"` (default; with aperture_drop_weighting = '
        "lower_bound, the probability-preserving cut next to the feasibility cuts: "
        "feasible apertures at their original probabilities, failed ones at the floor) "
        'or `"skip"` (feasibility cuts only, L-shaped)',
        None,
    ),
    (
        "aperture_failure_value",
        '[sddp] Value of an aperture that stays failed: `"wettest"` '
        '(default, alias `"cheapest"`: the cut of the wettest feasible aperture '
        "of the cell at the failed aperture's own probability, next to its "
        "feasibility cut; else stale; else drop_weighting), "
        '`"drop_weighting"` (dropped, cell cut per aperture_drop_weighting), '
        '`"elastic"` (elastic solve with the objective kept gives a valid value '
        'cut; else stale; else drop_weighting) or `"stale"` (last per-aperture '
        "cut; else drop_weighting).  A valued aperture keeps its probability and "
        "is not counted as dropped",
        None,
    ),
    (
        "aperture_drop_floor_alpha_min",
        "[sddp] Use alpha_min as the per-aperture floor L of the "
        "probability-preserving cut (default false: L only from the "
        "alpha_floor_mode = auto non-negativity proof).  Opt-in: alpha_min "
        "must bound EVERY aperture's cost-to-go, not only the expectation",
        None,
    ),
    (
        "aperture_fcut_eps",
        "[sddp] PLP FactEPS-style margin of repeated aperture feasibility cuts "
        "(default 0 = off): when a new cut repeats the previous one of its "
        "(scene, phase, aperture) (aperture_fcut_repeat_tol), its k-th "
        "consecutive repeat raises the cut rhs by k*eps*max(1,|rhs|) + |repair "
        "distance| (outward, as PLP's rhs + FactEPS*|rhs|)",
        None,
    ),
    (
        "aperture_fcut_max_repeats",
        "[sddp] Feasibility cuts per (scene, phase, aperture) under "
        "aperture_fcut_eps > 0 before the aperture is dropped (default -1 = auto "
        "= 2·(state variables); 0 = never cut)",
        None,
    ),
    (
        "aperture_fcut_repeat_tol",
        "[sddp] Normalised distance (coefficients and rhs, each cut scaled by "
        "its largest coefficient) under which a new aperture feasibility cut "
        "repeats the previous one of that aperture (default 1e-4); only a "
        "repeat is relaxed by aperture_fcut_eps",
        None,
    ),
    (
        "aperture_fcut_dump_after",
        "[sddp] Proven infeasibilities of a (scene, phase, aperture) from which "
        "its LP and trial state are dumped under aperture_fcut_eps > 0, up to "
        "the aperture_fcut_max_repeats cap (default -1 = auto = floor(state "
        "variables / 2) + 1; 0 = off)",
        None,
    ),
    (
        "aperture_drop_tolerance",
        "[sddp] Largest fraction of an iteration's backward aperture solves that "
        "may be infeasible (dropped or cut) and still let a convergence stop "
        "through (default 0 = strict; e.g. 0.001 = 0.1 %).  The stationary "
        "stop counts the dropped ones only (stationary_stop_with_fcuts)",
        None,
    ),
    (
        "infeasibility_dump_after",
        "[sddp] Infeasibility-loop dump threshold T: a (scene, phase[, aperture]) is "
        "dumped to log_directory/infeasibility_loops at T, 2T, 3T, ... infeasibilities "
        "(-1 = auto, the default: T = ceil(infeasibility_dump_factor x state variables); "
        "0 = off)",
        None,
    ),
    (
        "infeasibility_dump_iis",
        "[sddp] Add the conflict refiner output (CPLEX) to infeasibility-loop dumps "
        "(default true)",
        None,
    ),
    (
        "infeasibility_dump_factor",
        "[sddp] k of the auto infeasibility-loop threshold ceil(k x state variables) "
        "(default 1.0)",
        None,
    ),
    (
        "infeasibility_dump_keep",
        "[sddp] Infeasibility-loop dumps kept per key: the first plus the latest K-1 "
        "(default 3)",
        None,
    ),
    (
        "infeasibility_dump_max_mb",
        "[sddp] Size cap of all infeasibility-loop dumps of a run, MiB (default 2048)",
        None,
    ),
    (
        "aperture_fcut_reduced_iterations",
        "[sddp] With feasibility_cut_reforward: iterations whose re-forward covers phases "
        "s-1..s only (PLP DualFactIter, default 10); later ones re-forward to the last phase",
        None,
    ),
    (
        "basis_cross_mode",
        "[sddp] Cross-pass basis reuse between forward and backward solves of the same (scene, "
        "phase)",
        None,
    ),
    (
        "forward_param_profile",
        "[sddp] Solver parameters of a seeded forward solve: `warm` (default; dual simplex,"
        " presolve off, warm-start sibling: barrier + crossover only on the first solve of"
        " a cell) or `main` (main param_file + typed forward options)",
        None,
    ),
    (
        "forward_warm_fallback_ratio",
        "[sddp] Warm forward guard: a cell whose warm forward solves take longer than this"
        " factor times its last cold one, twice in a row, solves its next forward cold"
        " (default 0 = off: it times wall seconds, so a run with it on is not"
        " reproducible)",
        None,
    ),
    (
        "backward_seed_source",
        "[sddp] Seed basis of the first solve of each backward aperture chain: `auto`"
        " (default; the previous first-aperture basis under aperture_seed_basis unless"
        " basis_cross_mode forward_to_backward / full_cross, else the forward basis), `forward`,"
        " `previous` (iteration 1: barrier + crossover) or `none`",
        None,
    ),
    (
        "backward_warm_fallback_ratio",
        "[sddp] Backward warm guard: a cell whose seeded backward chain starts take longer"
        " than this factor times its last cold start (or cold forward solve), twice in a"
        " row, starts its next chain cold (default 0 = off)",
        None,
    ),
    (
        "aperture_timeout_barrier_factor",
        "[sddp] Adaptive warm aperture time-out: a warm aperture solve gets this"
        " factor times the cell's cold barrier + crossover time (at least 2 s, at"
        " most aperture_timeout); default 0 = off",
        None,
    ),
    (
        "aperture_barrier_after_timeouts",
        "[sddp] Warm aperture time-outs of a (scene, phase) cell after which all its"
        " apertures are solved directly with barrier + crossover; default 0 = off",
        None,
    ),
    (
        "aperture_timeout_floor",
        "[sddp] Shortest adaptive warm aperture time-out in seconds"
        " (aperture_timeout_barrier_factor); default 2",
        None,
    ),
    (
        "aperture_barrier_reset",
        "[sddp] A cell on barrier (aperture_barrier_after_timeouts) tries one warm"
        " dual solve per backward pass and returns to the simplex when it is"
        " optimal; default true",
        None,
    ),
    (
        "forward_crossover_with_simulation",
        "[sddp] Training forward pass crosses over when a simulation pass follows (default"
        " true; false = barrier without crossover; the simulation pass always crosses"
        " over)",
        None,
    ),
    (
        "algorithm_switch_iteration",
        "[sddp] Mixed LP algorithm schedule: the first N iterations (per run / cascade"
        " level) use the configured forward/backward algorithms (e.g. barrier), then"
        " both passes switch to algorithm_after_switch with a warm basis (0 = off)",
        None,
    ),
    (
        "algorithm_after_switch",
        "[sddp] LP algorithm of both passes from algorithm_switch_iteration on"
        " (default dual)",
        None,
    ),
    (
        "simulation_ub_check",
        "[sddp] Simulation vs training upper bound check: `warn_and_unconverge`"
        " (default), `warn` or `off`",
        None,
    ),
    ("low_memory_mode", "[sddp] One of `off` or `compress`", None),
    (
        "memory_codec",
        "[sddp] Compression codec for `compress` mode (`auto` = zstd level 1, `lz4`, `snappy`, "
        "`zstd`, `gzip`, `none`)",
        None,
    ),
    (
        "memory_checksum",
        "[sddp] XXH3-64 integrity checksum of the in-memory LP snapshots, verified on every "
        "restore (default true; false = legacy unchecked buffers)",
        None,
    ),
    (
        "cut_coeff_eps",
        "[sddp] Drop cut coefficients below this magnitude (default 0 = keep all; typical "
        "1e-12..1e-8)",
        None,
    ),
    (
        "convergence_mode",
        '[sddp] Criterion mode: `"gap_only"`, `"gap_stationary"`, `"statistical"`',
        None,
    ),
    (
        "stationary_tol",
        "[sddp] Tolerance for stationary-gap convergence (0 = disabled)",
        None,
    ),
    ("stationary_window", "[sddp] Look-back window for stationary-gap check", None),
    (
        "convergence_confidence",
        "[sddp] Confidence level for PLP-style statistical convergence (0 = disabled)",
        None,
    ),
    (
        "forward_max_fallbacks",
        "[sddp] Algorithm fallback attempts for non-optimal forward-pass solves (default 2)",
        None,
    ),
    (
        "forward_fail_stop",
        "[sddp] Stop the forward pass of a scene at the first infeasible phase (default true; "
        "false = PLP-style backtracking)",
        None,
    ),
    (
        "forward_no_progress_stop",
        "[sddp] Declare a scene infeasible when a forward backtrack makes no progress "
        "(default true; false = loop until forward_max_attempts)",
        None,
    ),
    (
        "forward_snap_tol",
        "[sddp] Relative state move below which a no-progress backtrack re-solves the "
        "phase cold at the repaired state (default 1e-6; 0 = off)",
        None,
    ),
    (
        "forward_tolerance_factor",
        "[sddp] Forward tolerance accept: an elastic repair V (unit-cut units) of at "
        "most this many solver feasibility tolerances is accepted, no fcut, no "
        "backtrack (default 10; 0 = off)",
        None,
    ),
    (
        "forward_roundoff_factor",
        "[sddp] Forward tolerance accept: an elastic repair V of at most this factor "
        "x eps x |cut rhs| is roundoff and accepted (default 1000; 0 = off)",
        None,
    ),
    (
        "fcut_inward_margin",
        "[sddp] Inward margin of forward feasibility cuts, in solver feasibility "
        "tolerances, so the next trial state lands strictly inside (default 0 = off)",
        None,
    ),
    (
        "fcut_deepen",
        "[sddp] Raise each aggregated forward feasibility cut to the deepest valid "
        "right-hand side over the infeasible phase's feasible region (default true)",
        None,
    ),
    (
        "fcut_skip_implied",
        "[sddp] Skip forward feasibility-cut rows an installed fcut already implies; "
        "they no longer count as backtrack progress (default true)",
        None,
    ),
    (
        "cut_sign_check",
        "[sddp] Warn after each backward pass when an optimality cut has a positive "
        "future-cost slope d(alpha)/d(state) on a volume-like state (more stored "
        "volume -> higher future cost), per state with count, max slope and units "
        "(default true)",
        None,
    ),
    (
        "fcut_box_check",
        "[sddp] Limit new feasibility cuts to the previous phase box: 'clip' "
        "(default; box maximum, minimal joint shift, residual logged) or 'off'",
        None,
    ),
    (
        "elastic_algorithm",
        "[sddp] LP algorithm of pass 1 of the forward elastic clone: 'dual' "
        "(default), 'inherit' (the forward algorithm), 'primal', 'barrier' "
        "or 'auto'",
        None,
    ),
    (
        "elastic_second_pass",
        "[sddp] Second solve of the forward elastic clone, warm from pass 1: "
        "'dual' (default), 'crossover' (warm primal) or 'none' (legacy)",
        None,
    ),
    (
        "forward_accept_elastic",
        "[sddp] Accept the priced elastic repair of a phase at a forward "
        "no-progress point (slacks at demand_fail_cost x energy factor, "
        "penalty in the UB): 'box_clipped' (default), 'always' or 'never'",
        None,
    ),
    (
        "elastic_energy_alpha",
        "[sddp] Energy share of the elastic slack price in [0, 1]: "
        "(1 - alpha) * elastic_base_cost + alpha * energy weight (default 1)",
        None,
    ),
    (
        "elastic_base_cost",
        "[sddp] Uniform part of the elastic slack price blended by "
        "elastic_energy_alpha (default 1)",
        None,
    ),
    (
        "fcut_strip_edge_duals",
        "[sddp] Evaluate elastic states parked at emin/emax just inside their box "
        "so their degenerate duals do not enter feasibility cuts (default true)",
        None,
    ),
    (
        "fcut_slack_cost_factor",
        "[sddp] Cost factor of the elastic slacks on installed fcut rows, relative "
        "to the state slack (default 2; 1 = legacy tie)",
        None,
    ),
    (
        "fcut_edge_nudge_shrink",
        "[sddp] When the box-edge nudge eats the whole elastic repair, re-solve "
        "inside the box with the nudge scaled to this fraction of the repair "
        "(default 0.05, in [0, 0.45]; 0 = legacy at-trial edge duals)",
        None,
    ),
    (
        "fcut_edge_dual_mode",
        "[sddp] Box-edge dual handling of the elastic feasibility cuts: "
        "'nudge' (default, sparse support), 'free_bound' (exact, no extra "
        "solve), 'rc_strip' (exact post-process), 'both' or 'off' (legacy)",
        None,
    ),
    (
        "share_cut_own_scene",
        "[sddp] Multicut broadcast also re-installs each cut on the scene that "
        "produced it, a repeated row (default false; true = legacy, #961)",
        None,
    ),
    (
        "multi_cut_projection",
        "[sddp] Replace each multi_cut per-state bound by the projection of the phase's "
        "feasible region on that state; drop it when the state is substitutable (default true)",
        None,
    ),
    (
        "cut_coeff_rel_eps",
        "[sddp] Drop a cut term when |coef| x box width is below this fraction of the row's "
        "largest such product, relaxing the bound by its worst case (default 1e-9; 0 = off)",
        None,
    ),
    (
        "cut_coeff_safe_drop",
        "[sddp] Relax the cut bound by the worst case over the box of every dropped "
        "coefficient (default true; false = legacy plain drop)",
        None,
    ),
    (
        "forward_infeas_rollback",
        "[sddp] Roll back the cuts of a scene declared infeasible in the forward pass (default "
        "false)",
        None,
    ),
    (
        "backward_resolve_target",
        "[sddp] Re-solve each phase LP after installing its new cut in the backward pass (default"
        " false)",
        None,
    ),
    (
        "aperture_cut_resolve",
        "[sddp] Re-solve the source phase LP after installing each aperture-built cut",
        None,
    ),
    (
        "backward_max_fallbacks",
        "[sddp] Algorithm fallback attempts for non-optimal backward/aperture solves (default 0)",
        None,
    ),
    (
        "max_async_spread",
        "[sddp] EXPERIMENTAL: max iteration spread between asynchronous scenes "
        "(0 = synchronous, default)",
        None,
    ),
    (
        "pool_max_process_swap_mb",
        "[sddp] Process swap (VmSwap, MB) at/above which the work pool throttles dispatch, only "
        "while VmSwap keeps growing (default 2048; 0 = off)",
        None,
    ),
    (
        "pool_swap_growth_mb",
        "[sddp] `VmSwap` growth (MB per 5 s window) above which the process counts as actively "
        "swapping",
        None,
    ),
    (
        "forward_solver_options",
        '[sddp] Solver options for forward-pass solves, e.g. {"algorithm": "dual"} (JSON value)',
        None,
    ),
    (
        "backward_solver_options",
        "[sddp] Solver options for backward-pass solves (JSON value)",
        None,
    ),
    ("markov_states", "[sddp] Markov-chain state per scenario (JSON value)", None),
    ("markov_transition", "[sddp] Markov transition matrix (JSON value)", None),
    (
        "fact_eps",
        "[sddp] PLP FactEPS tolerance for `state_repair` / `elastic_recursive`",
        None,
    ),
    (
        "fact_max_cycles",
        "[sddp] PLP FactMXC per-(scene, phase) solve-cycle cap for `state_repair` / "
        "`elastic_recursive`",
        None,
    ),
    (
        "fcut_log",
        "[sddp] Write the PLP-style feasibility-cut debug log `gtopt_fcut.log` (`plpfact.log` "
        "analogue) to `log_directory`",
        None,
    ),
    (
        "release_backends",
        "[sddp] Release each solver backend after its solve (default true)",
        None,
    ),
    (
        "free_solver_scratch",
        "[sddp] Free the solver getter scratch after each solve (default true)",
        None,
    ),
    (
        "release_after_alpha",
        "[sddp] Release low-memory backends right after alpha registration (default true)",
        None,
    ),
    (
        "share_cell_scales",
        "[sddp] Share the cell scale vectors across the scenes of a phase under "
        "compress (default true)",
        None,
    ),
    # -- SolverOptions -----------------------------------------------
    (
        "solver_mip_gap_abs",
        "[solver] Absolute MIP gap (objective units); MIP only",
        None,
    ),
    (
        "solver_integrality_tolerance",
        "[solver] MIP integrality tolerance (CPLEX EPINT, HiGHS "
        "mip_feasibility_tolerance, Gurobi IntFeasTol); 1e-9 for switching / "
        "TNEP big-M models; MIP only",
        None,
    ),
    (
        "solver_log_mode",
        '[solver] Solver log-file policy: `"nolog"` or `"detailed"` (per-scene/phase/aperture '
        "file)",
        None,
    ),
    (
        "solver_scaling",
        "[solver] Internal solver scaling strategy (default / unset = "
        '`"auto_equilibrated"`: off on gtopt-equilibrated monolithic LPs for HiGHS '
        'simplex and cuOpt PDLP, else the solver default): `"none"`, `"automatic"`, '
        '`"aggressive"`, `"auto_equilibrated"`, `"auto_equilibrated_with_cuts"` (also '
        "with boundary cut rows) (or the codes `0` / `1` / `2` / `3` / `4`)",
        None,
    ),
    (
        "solver_crossover",
        "[solver] Run crossover after a barrier solve (barrier only)",
        None,
    ),
    (
        "solver_max_fallbacks",
        (
            "[solver] On non-optimal exit, cycle through barrier → dual → primal up "
            "to this many times"
        ),
        None,
    ),
    (
        "solver_memory_emphasis",
        "[solver] Ask the solver to economise memory (true/false)",
        None,
    ),
    (
        "solver_param_file",
        "[solver] Backend-native parameter file (CPLEX `.prm`, …), read before the typed fields "
        "above",
        None,
    ),
    (
        "solver_advanced_basis",
        "[solver] Warm-start simplex from the resident basis (true/false)",
        None,
    ),
    (
        "solver_mip_polish",
        "[solver] MIP only: fix integers at the incumbent and re-solve the LP for duals (default "
        "true)",
        None,
    ),
    (
        "solver_barrier_solver",
        "[solver] HiGHS only: interior-point code used by algorithm=barrier",
        None,
    ),
    (
        "solver_hipo_engine",
        "[solver] gtopt HiGHS fork only: HiPO engine of barrier_solver=hipo: `auto`"
        " (= adaptive), `v1` (HiGHS 1.16.1) or `adaptive`",
        None,
    ),
    (
        "solver_dual_pricing",
        "[solver] Dual simplex pricing: `auto`, `dantzig`, `devex` or `steepest` (CPLEX"
        " DGradient, HiGHS dual edge weights; others ignore it; unset = solver default)",
        None,
    ),
    (
        "solver_mip_lp_algorithm",
        '[solver] MIP only: algorithm of the root LP relaxation, `"default"`, `"primal"`, '
        '`"dual"` or `"barrier"` (the `barrier_solver` IPM on HiGHS)',
        None,
    ),
    (
        "solver_mip_polish_algorithm",
        "[solver] MIP only, CPLEX only: LP method of the fixed-integer polish /"
        ' dual-recovery LP: `"barrier"` (cold, presolved, crossover), `"primal"` /'
        ' `"dual"` (warm simplex off the incumbent basis) or `"default"` (former'
        " warm primal); unset = barrier from 500 000 rows, else warm",
        None,
    ),
    (
        "solver_mip_polish_crossover",
        "[solver] MIP only: crossover of the cold barrier fixed-integer LP (the"
        ' polish / dual-recovery LP, the skip_proven fixed LP): `"none"` (interior'
        ' duals, no crossover), `"auto"`, `"primal"` or `"dual"`; unset = always'
        " cross over",
        None,
    ),
    (
        "solver_mip_heuristic_effort",
        "[solver] MIP only, HiGHS only: share of the MIP effort spent in primal heuristics, 0–1",
        None,
    ),
    (
        "solver_mip_root_diving",
        "[solver] MIP only, gtopt HiGHS fork only: root dive for a first solution:"
        " `auto` (the fork decides), `off`, `early` (before the root cuts) or `late`",
        None,
    ),
    (
        "solver_basis_lu",
        "[solver] gtopt HiGHS fork with gtopt-lu only: sparse LU of the simplex basis:"
        " `auto` (gtlu where available), `native` or `gtlu`",
        None,
    ),
    (
        "solver_kappa_mode",
        '[solver] Basis condition number read after each solve: `"estimate"` (HiGHS Hager '
        'estimate, CPLEX `CPX_KAPPA`), `"exact"`',
        None,
    ),
    (
        "solver_cold_solve_without_basis",
        "[solver] HiGHS: solve cold with the normal settings when advanced_basis is requested but"
        " no basis exists yet (default true)",
        None,
    ),
    (
        "solver_deterministic_parallel",
        "[solver] CPLEX deterministic parallel mode (default unset = opportunistic)",
        None,
    ),
    (
        "solver_accept_optimal_infeas",
        "[solver] CPLEX: accept OPTIMAL_INFEAS as optimal (default true)",
        None,
    ),
    (
        "solver_reset_native_params",
        "[solver] CPLEX, HiGHS: reset the solver parameters to their defaults before each"
        " apply, so a solve never inherits an earlier bundle's settings (default true)",
        None,
    ),
    (
        "solver_dse_carry_over",
        "[solver] HiGHS fork only (gtopt-community/HiGHS-dse): carry dual steepest-edge"
        " weights across added rows/cols and identical-basis sets on warm dual re-solves"
        " (default unset = fork default off)",
        None,
    ),
    (
        "solver_mip_speed_profile",
        "[solver] HiGHS fork only: MIP solves run with the measured fastest cut-loop"
        " options (primal IPM clean-up, DSE carry-over across cut rounds);"
        " each option only when the loaded HiGHS has it (default unset = off)",
        None,
    ),
]


# Backward-compat alias: ``OPTIONS_FIELDS`` was previously named
# ``_OPTIONS_FIELDS``; the leading underscore implied "private" but
# the data is part of the package contract (re-exported via the
# ``igtopt._options_meta`` shim).  Keep the alias so existing imports
# of ``_OPTIONS_FIELDS`` continue to work.
_OPTIONS_FIELDS = OPTIONS_FIELDS
