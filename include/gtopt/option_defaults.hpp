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
/// `[cascade] inherit-cuts-missing-key`.
inline constexpr DefaultRef<CutMissingKeyMode>
    default_cascade_inherit_cuts_missing_key {
        "cascade",
        "inherit-cuts-missing-key",
    };

}  // namespace gtopt
