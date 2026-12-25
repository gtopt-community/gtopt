/**
 * @file      option_defaults.hpp
 * @brief     Namespace-level handles of built-in option defaults
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defaults used outside `PlanningOptionsLP` (engine structs, enum
 * helpers) as `DefaultRef` handles into share/gtopt/gtopt-defaults.conf.
 * The values live in that file only; see builtin_defaults.hpp.
 */

#pragma once

#include <gtopt/builtin_defaults.hpp>

namespace gtopt
{

/// `[model] cvar-alpha`: CVaR tail level α.
inline constexpr DefaultRef<double> default_cvar_alpha {
    "model",
    "cvar-alpha",
};
/// `[model] cvar-weight`: weight λ of CVaR in the mean-CVaR objective.
inline constexpr DefaultRef<double> default_cvar_weight {
    "model",
    "cvar-weight",
};
/// `[model] fast-start-max-hours`: auto fast-start threshold [h].
inline constexpr DefaultRef<double> default_fast_start_max_hours {
    "model",
    "fast-start-max-hours",
};

/// `[sddp] aperture-chunk-mode`: backward-pass aperture grouping.
inline constexpr DefaultRef<ApertureChunkMode> default_aperture_chunk_mode {
    "sddp",
    "aperture-chunk-mode",
};
/// `[sddp] aperture-screen-count`: aperture cuts re-solved exactly under
/// `aperture_solve_mode = screened` (the PlanningOptionsLP accessor, the
/// `SDDPOptions::aperture_screen_count` field default and the
/// `solve_apertures_for_phase` parameter default).
inline constexpr DefaultRef<int> default_sddp_aperture_screen_count {
    "sddp",
    "aperture-screen-count",
};
/// `[sddp] aperture-infeasibility`.
inline constexpr DefaultRef<ApertureInfeasibilityMode>
    default_aperture_infeasibility_mode {
        "sddp",
        "aperture-infeasibility",
    };
/// `[sddp] aperture-fcut-after-drops`: drops of an aperture before it
/// switches to feasibility cuts.
inline constexpr DefaultRef<int> default_aperture_fcut_after_drops {
    "sddp",
    "aperture-fcut-after-drops",
};
/// `[sddp] aperture-fcut-eps`: margin step of repeated aperture
/// feasibility cuts (0 = off).
inline constexpr DefaultRef<double> default_aperture_fcut_eps {
    "sddp",
    "aperture-fcut-eps",
};
/// `[sddp] aperture-fcut-max-repeats`: feasibility cuts per aperture
/// under `aperture-fcut-eps > 0` (-1 = auto = 2 x state variables).
inline constexpr DefaultRef<int> default_aperture_fcut_max_repeats {
    "sddp",
    "aperture-fcut-max-repeats",
};
/// `[sddp] forward-warm-fallback-ratio`: a cell whose warm forward
/// solves are slower than this factor times its last cold forward solve,
/// twice in a row, solves its next forward cold (<= 0 = off).
inline constexpr DefaultRef<double> default_sddp_forward_warm_fallback_ratio {
    "sddp",
    "forward-warm-fallback-ratio",
};
/// `[sddp] backward-warm-fallback-ratio`: a cell whose seeded backward
/// chain starts are slower than this factor times its last cold start
/// (or its cold forward solve), twice in a row, starts its next backward
/// chain cold (<= 0 = off).
inline constexpr DefaultRef<double> default_sddp_backward_warm_fallback_ratio {
    "sddp",
    "backward-warm-fallback-ratio",
};
/// `[sddp] aperture-timeout-barrier-factor`: a warm aperture solve gets
/// k x the cell's cold barrier + crossover time, capped by
/// `aperture-timeout` (<= 0 = off).
inline constexpr DefaultRef<double>
    default_sddp_aperture_timeout_barrier_factor {
        "sddp",
        "aperture-timeout-barrier-factor",
    };
/// `[sddp] aperture-timeout-floor`: shortest adaptive warm aperture
/// time-out [s].
inline constexpr DefaultRef<double> default_sddp_aperture_timeout_floor {
    "sddp",
    "aperture-timeout-floor",
};
/// `[sddp] aperture-barrier-reset`: a cell on barrier tries one warm dual
/// solve per backward pass.
inline constexpr DefaultRef<bool> default_sddp_aperture_barrier_reset {
    "sddp",
    "aperture-barrier-reset",
};
/// `[sddp] aperture-barrier-after-timeouts`: warm aperture time-outs of a
/// (scene, phase) cell after which its apertures go straight to barrier +
/// crossover (0 = off).
inline constexpr DefaultRef<int> default_sddp_aperture_barrier_after_timeouts {
    "sddp",
    "aperture-barrier-after-timeouts",
};
/// `[sddp] aperture-fcut-repeat-tol`: normalised distance under which a
/// new aperture feasibility cut repeats the previous one (and is
/// relaxed by `aperture-fcut-eps`).
inline constexpr DefaultRef<double> default_aperture_fcut_repeat_tol {
    "sddp",
    "aperture-fcut-repeat-tol",
};
/// `[sddp] aperture-fcut-dump-after`: proven infeasibilities of an
/// aperture before its LP + trial state are dumped under
/// `aperture-fcut-eps > 0` (-1 = auto = floor(state variables / 2) + 1,
/// 0 = off).
inline constexpr DefaultRef<int> default_aperture_fcut_dump_after {
    "sddp",
    "aperture-fcut-dump-after",
};
/// `[sddp] aperture-drop-tolerance`: infeasible aperture share that
/// still lets a convergence stop through (0 = strict).
inline constexpr DefaultRef<double> default_aperture_drop_tolerance {
    "sddp",
    "aperture-drop-tolerance",
};
/// `[sddp] aperture-drop-weighting`: how the expected cut of a cell with
/// dropped apertures is weighted (lower_bound / skip_cut / renormalise).
inline constexpr DefaultRef<ApertureDropWeighting>
    default_aperture_drop_weighting {
        "sddp",
        "aperture-drop-weighting",
    };
/// `[sddp] aperture-fcut-reduced-iterations`: iterations whose aperture
/// re-forward is reduced to phases s-1..s (PLP DualFactIter).
inline constexpr DefaultRef<int> default_aperture_fcut_reduced_iterations {
    "sddp",
    "aperture-fcut-reduced-iterations",
};
/// `[sddp] aperture-failure-dump`: which failed apertures are dumped.
inline constexpr DefaultRef<ApertureFailureDump> default_aperture_failure_dump {
    "sddp",
    "aperture-failure-dump",
};
/// `[sddp] aperture-failure-dump-max`: dump cap per run.
inline constexpr DefaultRef<int> default_aperture_failure_dump_max {
    "sddp",
    "aperture-failure-dump-max",
};
/// `[sddp] aperture-rescue`: retry of abandoned / non-optimal apertures.
inline constexpr DefaultRef<ApertureRescueMode> default_aperture_rescue_mode {
    "sddp",
    "aperture-rescue",
};
/// `[sddp] aperture-timeout-retry`: what happens to a timed-out aperture.
inline constexpr DefaultRef<ApertureTimeoutRetry>
    default_aperture_timeout_retry {
        "sddp",
        "aperture-timeout-retry",
    };
/// `[sddp] infeasibility-dump-after`: infeasibility-loop dump trigger.
inline constexpr DefaultRef<int> default_infeasibility_dump_after {
    "sddp",
    "infeasibility-dump-after",
};
/// `[sddp] infeasibility-dump-factor`: k of the auto threshold ceil(k·M).
inline constexpr DefaultRef<double> default_infeasibility_dump_factor {
    "sddp",
    "infeasibility-dump-factor",
};
/// `[sddp] infeasibility-dump-keep`: loop dumps kept per key.
inline constexpr DefaultRef<int> default_infeasibility_dump_keep {
    "sddp",
    "infeasibility-dump-keep",
};
/// `[sddp] infeasibility-dump-max-mb`: byte cap of the loop dumps (MiB).
inline constexpr DefaultRef<int> default_infeasibility_dump_max_mb {
    "sddp",
    "infeasibility-dump-max-mb",
};
/// `[sddp] forward-infeas-rollback-scope`: cuts the rollback deletes.
inline constexpr DefaultRef<RollbackScope>
    default_forward_infeas_rollback_scope {
        "sddp",
        "forward-infeas-rollback-scope",
    };
/// `[sddp] aperture-failure-value`: value of an aperture that stays failed
/// (wettest / drop_weighting / elastic / stale).  The default (`wettest`
/// since 1.4) is this ONE entry of the defaults file.
inline constexpr DefaultRef<ApertureFailureValue>
    default_aperture_failure_value {
        "sddp",
        "aperture-failure-value",
    };
/// `[sddp] aperture-fcut-cell-cut`: optimality cut of a cell with fcuts.
inline constexpr DefaultRef<ApertureFcutCellCut>
    default_aperture_fcut_cell_cut {
        "sddp",
        "aperture-fcut-cell-cut",
    };
/// `[sddp] aperture-drop-floor-alpha-min`: alpha_min as aperture floor.
inline constexpr DefaultRef<bool> default_aperture_drop_floor_alpha_min {
    "sddp",
    "aperture-drop-floor-alpha-min",
};
/// `[sddp] infeasibility-dump-iis`: conflict refiner in loop dumps.
inline constexpr DefaultRef<bool> default_infeasibility_dump_iis {
    "sddp",
    "infeasibility-dump-iis",
};
/// `[sddp] feasibility-cut-links`.
inline constexpr DefaultRef<FeasibilityCutLinks> default_feasibility_cut_links {
    "sddp",
    "feasibility-cut-links",
};
/// `[sddp] strengthened-mip-time-limit` [s].
inline constexpr DefaultRef<double> default_strengthened_mip_time_limit {
    "sddp",
    "strengthened-mip-time-limit",
};

/// `[cascade] model-options-inherit`.
inline constexpr DefaultRef<ModelOptionsInherit>
    default_cascade_model_options_inherit {
        "cascade",
        "model-options-inherit",
    };
/// `[cascade] inherit-optimality-cuts`.
inline constexpr DefaultRef<int> default_cascade_inherit_optimality_cuts {
    "cascade",
    "inherit-optimality-cuts",
};
/// `[cascade] inherit-feasibility-cuts`.
inline constexpr DefaultRef<int> default_cascade_inherit_feasibility_cuts {
    "cascade",
    "inherit-feasibility-cuts",
};
/// `[cascade] inherit-cuts-missing-key`.
inline constexpr DefaultRef<CutMissingKeyMode>
    default_cascade_inherit_cuts_missing_key {
        "cascade",
        "inherit-cuts-missing-key",
    };

}  // namespace gtopt
