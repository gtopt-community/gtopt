/**
 * @file      monolithic_options_defaults.hpp
 * @brief     Defaults-file schema of the `[monolithic]` and `[monolithic.*]`
 * option group
 * @date      2026-12-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[monolithic]` and `[monolithic.*]`
 * sections of `share/gtopt/gtopt-defaults.conf`: type, range,
 * accepted values, unit and a one-line doc.  The values live in that file
 * only; see builtin_defaults.hpp.  Keep the order of the file.
 */

#pragma once

#include <array>

#include <gtopt/defaults_schema.hpp>
#include <gtopt/monolithic_enums.hpp>
#include <gtopt/solver_enums.hpp>

namespace gtopt
{

// clang-format off
inline constexpr std::array k_monolithic_default_specs {
    defaults_spec::enumeration<SolveMode>("monolithic", "solve-mode", "Solve all phases in one LP or one after the other"),
    defaults_spec::enumeration<BarrierSolver>("monolithic", "barrier-solver", "What solver_options.barrier_solver = auto means for a monolithic solve"),
    defaults_spec::boolean("monolithic.mip-start", "enabled", "Compute and inject a MIP start"),
    defaults_spec::boolean("monolithic.mip-start", "skip-relaxation", "Skip the LP relaxation when a seed or a dump gives the integers"),
    defaults_spec::boolean("monolithic.mip-start", "root-basis-cache-refresh", "Save the root basis again after a run that loaded one"),
    defaults_spec::choice("monolithic.mip-start", "root-basis-cache-algorithm", "primal, dual", "Simplex used on a loaded root basis"),
    defaults_spec::boolean("monolithic.mip-start", "reuse-verify-basis", "Warm-start the final fixed-integer LP from the verify LP"),
    defaults_spec::boolean("monolithic.mip-start", "reuse-verify-solution", "Publish the verify LP solution when it is the final one"),
    defaults_spec::boolean("monolithic.mip-start.relax", "check", "Solve the LP relaxation for a diagnosis even without a MIP start"),
    defaults_spec::boolean("monolithic.mip-start.relax", "report-saturated", "Print the binding rows of the relaxation"),
    defaults_spec::enumeration<RelaxInfeasibleAction>("monolithic.mip-start.relax", "on-infeasible", "What an infeasible relaxation does"),
    defaults_spec::real("monolithic.mip-start.round", "threshold", defaults_range::unit_interval, "p.u.", "Relaxed value from which a binary is rounded up"),
    defaults_spec::boolean("monolithic.mip-start.domain-rules", "min-up-down", "Repair minimum up and down times"),
    defaults_spec::boolean("monolithic.mip-start.domain-rules", "commitment-logic", "Repair the startup / shutdown logic"),
    defaults_spec::boolean("monolithic.mip-start.domain-rules.peak-injection", "enabled", "Commit hydro and batteries in the peak and solar windows"),
    defaults_spec::real("monolithic.mip-start.domain-rules.peak-injection.peak-window", "start", defaults_range::between(0.0, 24.0), "h", "First hour of the evening peak"),
    defaults_spec::real("monolithic.mip-start.domain-rules.peak-injection.peak-window", "end", defaults_range::between(0.0, 24.0), "h", "End hour of the evening peak (excluded)"),
    defaults_spec::real("monolithic.mip-start.domain-rules.peak-injection.solar-window", "start", defaults_range::between(0.0, 24.0), "h", "First hour of the solar charge window"),
    defaults_spec::real("monolithic.mip-start.domain-rules.peak-injection.solar-window", "end", defaults_range::between(0.0, 24.0), "h", "End hour of the solar charge window (excluded)"),
    defaults_spec::boolean("monolithic.mip-start.dive", "enabled", "Build the start with the propagation dive"),
    defaults_spec::boolean("monolithic.mip-start.dive", "propagate", "Propagate bounds during the dive"),
    defaults_spec::boolean("monolithic.mip-start.dive", "verify", "Solve the fixed-integer LP of the candidate"),
    defaults_spec::integer("monolithic.mip-start.dive", "repair-rounds", defaults_range::non_negative, "", "Elastic repair rounds of an infeasible candidate (0 = none)"),
    defaults_spec::boolean("monolithic.mip-start.dive", "sub-mip", "Solve a small MIP over the cells the repair could not fix"),
    defaults_spec::enumeration<LPAlgo>("monolithic.mip-start.dive", "elastic-algorithm", "LP algorithm of the elastic repair"),
    defaults_spec::boolean("monolithic.mip-start.dive", "verify-crossover", "Run a crossover in the verify LP"),
    defaults_spec::boolean("monolithic.mip-start.dive", "verify-unclear-retry", "Solve again a verify LP without a clear status"),
    defaults_spec::real("monolithic.mip-start.dive", "verify-accept-tol", defaults_range::any, "p.u.", "Relative infeasibility at which an unclear verify LP is accepted (0 or less = off)"),
    defaults_spec::boolean("monolithic.mip-start.dive", "elastic-crossover", "Run a crossover in the elastic repair LP"),
    defaults_spec::boolean("monolithic.mip-start.dive", "polish-vertex", "Move a verified start to a vertex"),
    defaults_spec::enumeration<LPAlgo>("monolithic.mip-start.dive", "polish-algorithm", "LP algorithm of the vertex polish"),
    defaults_spec::boolean("monolithic.mip-start.dive", "repair-by-unit", "Round the repair moves per commitment unit"),
    defaults_spec::real("monolithic.mip-start.dive", "repair-move-tol", defaults_range::non_negative, "", "Smallest move of an integer cell that counts"),
    defaults_spec::boolean("monolithic.mip-start.scip-repair", "enabled", "Repair the candidate with SCIP"),
    defaults_spec::boolean("monolithic.mip-start.unserved-guard", "enabled", "The start may not shed more load than the relaxation"),
    defaults_spec::boolean("monolithic.mip-start.unserved-guard", "drop-on-fail", "Inject no start when no guarded start is found"),
    defaults_spec::real("monolithic.mip-start.unserved-guard", "tolerance", defaults_range::non_negative, "", "Shedding allowed above the relaxation, per column [raw LP units]"),
    defaults_spec::integer("monolithic.mip-start.unserved-guard", "repair-rounds", defaults_range::non_negative, "", "Elastic repair rounds of the guard without the dive"),
    defaults_spec::boolean("monolithic.mip-start.unserved-guard", "rerun-unguarded", "Always run the generator again without the guard when it fails"),
    defaults_spec::boolean("monolithic.mip-start.unserved-check", "enabled", "Check the unserved energy of the MIP result"),
    defaults_spec::boolean("monolithic.mip-start.unserved-check", "tighten", "Solve again with a smaller gap when the gap can hide unserved energy"),
    defaults_spec::integer("monolithic.mip-start.unserved-check", "max-rounds", defaults_range::non_negative, "", "Most re-solves of the check"),
    defaults_spec::real("monolithic.mip-start.unserved-check", "gap-fraction", defaults_range::non_negative, "p.u.", "Target gap as a fraction of the cost of the unserved energy"),
    defaults_spec::real("monolithic.mip-start.unserved-check", "min-gap", defaults_range::non_negative, "p.u.", "Smallest relative gap the check asks for"),
    defaults_spec::real("monolithic.mip-start.unserved-check", "min-unserved", defaults_range::non_negative, "MWh", "Unserved energy that is ignored"),
    defaults_spec::real("monolithic.mip-start.unserved-check", "tolerance", defaults_range::non_negative, "", "Shedding above the reference that is ignored, per column [raw LP units]"),
    defaults_spec::boolean("monolithic.mip-start.skip-proven", "enabled", "Skip the MIP when the start is already within the gap"),
    defaults_spec::real("monolithic.mip-start.skip-proven", "gap-factor", DefaultRange {.min = 0.0, .max = 1.0, .min_open = true}, "p.u.", "Share of the MIP gap the start must be within"),
};
// clang-format on

}  // namespace gtopt
