/**
 * @file      sddp_options_defaults.hpp
 * @brief     Defaults-file schema of the `[sddp]` option group
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[sddp]` section of
 * `share/gtopt/gtopt-defaults.conf`: type, range, enum values, unit and a
 * one-line doc.  The values live in that file only; see
 * builtin_defaults.hpp.  Keep the order of the file.
 */

#pragma once

#include <array>

#include <gtopt/defaults_schema.hpp>
#include <gtopt/planning_enums.hpp>
#include <gtopt/sddp_enums.hpp>

namespace gtopt
{

// clang-format off
inline constexpr std::array k_sddp_default_specs {
    defaults_spec::enumeration<CutSharingMode>("sddp", "cut-sharing-mode", "Cut sharing across scenes"),
    defaults_spec::enumeration<ForwardSamplingMode>("sddp", "forward-sampling-mode", "Forward-pass scenario sampling"),
    defaults_spec::enumeration<IntegerCutsMode>("sddp", "integer-cuts-mode", "Cuts of MIP phases"),
    defaults_spec::real("sddp", "strengthened-mip-time-limit", defaults_range::any, "s", "Lagrangian MIP time limit of strengthened cuts when neither it nor the backward time_limit is set"),
    defaults_spec::enumeration<CutDrainMode>("sddp", "cut-drain-mode", "When staged cuts are installed"),
    defaults_spec::string("sddp", "cut-directory", "Directory of the cut files"),
    defaults_spec::boolean("sddp", "api-enabled", "Write the SDDP status / stop-request API files"),
    defaults_spec::integer("sddp", "update-lp-skip", defaults_range::non_negative, "", "Iterations between LP coefficient updates (0 = every iteration)"),
    defaults_spec::integer("sddp", "max-iterations", defaults_range::non_negative, "", "Maximum SDDP iterations"),
    defaults_spec::integer("sddp", "min-iterations", defaults_range::non_negative, "", "Minimum iterations before convergence"),
    defaults_spec::real("sddp", "convergence-tol", defaults_range::non_negative, "p.u.", "Relative gap tolerance"),
    defaults_spec::real("sddp", "elastic-penalty", defaults_range::non_negative, "", "Penalty of the elastic slack columns"),
    defaults_spec::real("sddp", "scale-alpha", defaults_range::non_negative, "", "Scale of the future-cost column alpha (0 = auto)"),
    defaults_spec::boolean("sddp", "save-per-iteration", "Save cuts after every iteration"),
    defaults_spec::boolean("sddp", "forward-fail-stop", "Stop on the first forward-pass failure"),
    defaults_spec::boolean("sddp", "forward-infeas-rollback", "Roll back the forward pass on infeasibility"),
    defaults_spec::boolean("sddp", "backward-resolve-target", "Re-solve the target phase in the backward pass"),
    defaults_spec::boolean("sddp", "aperture-cut-resolve", "Re-solve after installing aperture cuts"),
    defaults_spec::boolean("sddp", "simulation-mode", "Simulation only (no training)"),
    defaults_spec::enumeration<ElasticFilterMode>("sddp", "elastic-mode", "Elastic filter / feasibility-cut mode"),
    defaults_spec::real("sddp", "fact-eps", defaults_range::non_negative, "", "Feasibility-cut tolerance"),
    defaults_spec::integer("sddp", "fact-max-cycles", defaults_range::non_negative, "", "Maximum feasibility-cut cycles"),
    defaults_spec::boolean("sddp", "fcut-log", "Log every feasibility cut"),
    defaults_spec::real("sddp", "cut-coeff-eps", defaults_range::non_negative, "", "Cut coefficients below this are dropped"),
    defaults_spec::integer("sddp", "multi-cut-threshold", defaults_range::any, "", "Scene count above which single-cut is used"),
    defaults_spec::enumeration<ApertureSelectionMode>("sddp", "aperture-selection-mode", "How num_apertures picks apertures"),
    defaults_spec::real("sddp", "aperture-timeout", defaults_range::non_negative, "s", "Time limit of one aperture LP (0 = none)"),
    defaults_spec::boolean("sddp", "save-aperture-lp", "Write aperture LPs"),
    defaults_spec::boolean("sddp", "release-after-alpha", "Release the backend after the alpha solve"),
    defaults_spec::boolean("sddp", "free-solver-scratch", "Free solver scratch memory after solves"),
    defaults_spec::boolean("sddp", "release-backends", "Release solver backends between solves"),
    defaults_spec::boolean("sddp", "aperture-use-manual-clone", "Clone aperture LPs manually"),
    defaults_spec::enumeration<ApertureChunkMode>("sddp", "aperture-chunk-mode", "Backward-pass aperture grouping"),
    defaults_spec::integer("sddp", "aperture-chunk-size", defaults_range::any, "", "Apertures per task of the chunked mode (0 = auto)"),
    defaults_spec::enumeration<ApertureSolveMode>("sddp", "aperture-solve-mode", "How aperture LPs are solved"),
    defaults_spec::integer("sddp", "aperture-screen-count", defaults_range::non_negative, "", "Aperture cuts re-solved exactly under the screened mode"),
    defaults_spec::boolean("sddp", "aperture-seed-basis", "Seed aperture solves with the forward basis"),
    defaults_spec::enumeration<ApertureInfeasibilityMode>("sddp", "aperture-infeasibility", "What the backward pass does with an infeasible aperture"),
    defaults_spec::integer("sddp", "aperture-fcut-after-drops", defaults_range::non_negative, "", "Proven-infeasible drops of an aperture in a (scene, phase) before it switches to feasibility cuts (0 = cut at once)"),
    defaults_spec::enumeration<FeasibilityCutLinks>("sddp", "feasibility-cut-links", "State links kept in the forward-pass feasibility cut (all priced links, or the PLP reduced rule)"),
    defaults_spec::boolean("sddp", "aperture-fcut-sharing", "Share aperture feasibility cuts across scenes"),
    defaults_spec::enumeration<BasisCrossMode>("sddp", "basis-cross-mode", "Cross-pass basis reuse"),
    defaults_spec::integer("sddp", "backward-max-fallbacks", defaults_range::non_negative, "", "Backward-pass solver fallbacks"),
    defaults_spec::integer("sddp", "max-cuts-per-phase", defaults_range::non_negative, "", "Cut cap per phase (0 = none)"),
    defaults_spec::integer("sddp", "cut-prune-interval", defaults_range::non_negative, "", "Iterations between cut pruning"),
    defaults_spec::real("sddp", "prune-dual-threshold", defaults_range::non_negative, "", "Cuts with |dual| below this are pruned"),
    defaults_spec::boolean("sddp", "single-cut-storage", "Store one cut per (scene, phase)"),
    defaults_spec::integer("sddp", "max-stored-cuts", defaults_range::non_negative, "", "Stored-cut cap (0 = none)"),
    defaults_spec::enumeration<LowMemoryMode>("sddp", "low-memory-mode", "LP memory mode of SDDP / cascade runs"),
    defaults_spec::enumeration<CompressionCodec>("sddp", "memory-codec", "In-memory LP snapshot codec"),
    defaults_spec::boolean("sddp", "memory-checksum", "XXH3-64 integrity checksum of in-memory LP snapshots"),
    defaults_spec::integer("sddp", "max-async-spread", defaults_range::non_negative, "", "Iteration spread of the async forward pass (0 = sync)"),
    defaults_spec::real("sddp", "pool-cpu-factor", defaults_range::positive, "", "SDDP work-pool CPU over-commit factor"),
    defaults_spec::real("sddp", "build-pool-cpu-factor", defaults_range::positive, "", "LP-build work-pool CPU factor when pool_cpu_factor is unset"),
    defaults_spec::real("sddp", "pool-memory-limit-mb", defaults_range::non_negative, "MB", "Work-pool memory limit (0 = none)"),
    defaults_spec::real("sddp", "pool-max-process-swap-mb", defaults_range::non_negative, "MB", "Swap gate: process swap ceiling"),
    defaults_spec::real("sddp", "pool-swap-growth-mb", defaults_range::non_negative, "MB", "Swap gate: swap growth per check"),
    defaults_spec::enumeration<StateVariableLookupMode>("sddp", "state-variable-lookup-mode", "State-variable lookup"),
    defaults_spec::enumeration<ConvergenceMode>("sddp", "convergence-mode", "Convergence criterion"),
    defaults_spec::real("sddp", "stationary-tol", defaults_range::non_negative, "p.u.", "Stationary-gap tolerance"),
    defaults_spec::integer("sddp", "stationary-window", defaults_range::non_negative, "", "Iterations of the stationary window"),
    defaults_spec::real("sddp", "convergence-confidence", defaults_range::unit_interval, "", "Statistical convergence confidence (0 = off)"),
    defaults_spec::real("sddp", "stationary-gap-ceiling", defaults_range::any, "p.u.", "A stationary stop needs a gap below this (1 disables)"),
    defaults_spec::real("sddp", "stationary-gap-floor", defaults_range::any, "p.u.", "A stationary stop needs a gap above this (-1e30 = off)"),
    defaults_spec::enumeration<StationaryBound>("sddp", "stationary-bound", "Bound(s) the stationary stop watches"),
    defaults_spec::integer("sddp", "terminal-failure-threshold", defaults_range::non_negative, "", "Consecutive terminal failures before stop"),
    defaults_spec::enumeration<HotStartMode>("sddp", "cut-recovery-mode", "Hot-start cut recovery"),
    defaults_spec::enumeration<RecoveryMode>("sddp", "recovery-mode", "What a recovery restores"),
};
// clang-format on

}  // namespace gtopt
