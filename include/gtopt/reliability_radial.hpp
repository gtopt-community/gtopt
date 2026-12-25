/**
 * @file      reliability_radial.hpp
 * @brief     Reliability rows of a radial distribution network (EENS,
 *            SAIDI, SAIFI as linear expressions of the radial topology)
 * @date      2026-12-14
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `model_options.reliability_mode = "radial_flow"`.  Per (scenario,
 * stage), on the spanning-tree parent binaries β of the LinDistFlow
 * radiality rows (`lindistflow_radiality.hpp`):
 *
 *   d_ab, d_ba ≥ 0, d_ab ≤ P̄ β_ab           downstream average load
 *   Σ_in d − Σ_out d = P̄_i  (non-root i)      fictitious KCL
 *   h_ab, h_ba (customers, N_i)               idem with customers
 *
 * Upstream load / customers of a section (`reliability_upstream_form`):
 *
 *   feeder_label: F_i = load of the feeder of bus i, propagated down
 *     the tree (|F_b − d_ab| ≤ M(1−β_ab) on a head arc, |F_b − F_a| ≤
 *     M(1−β_ab) otherwise); u_ab ≥ F_b − d_ab − M(1−β_ab), u ≥ 0;
 *   first_branch: Jooshaki et al. (IEEE TSG 2020) eqs. (17)-(21),
 *     z_{l,h} over every path from section l to head section h.
 *
 * Per line l with a `failure_rate` (status s_l, λ_l = rate·length):
 *
 *   ENS_l ≥ λ_l (t^r_l |d_e| + t^sw_l δ_e) − M (1 − s_l)    [MWh/yr]
 *   CID_l ≥ λ_l (t^r_l |h_e| + t^sw_l η_e) − M (1 − s_l)    [cust·h/yr]
 *   CI_l  ≥ λ_l (|h_e| + η_e)              − M (1 − s_l)    [cust/yr]
 *
 * and the zone's index columns are defined by
 *
 *   eens = Σ ENS_l,  saidi = Σ CID_l / N,  saifi = Σ CI_l / N.
 *
 * The lower bounds are exact at the optimum because the objective is
 * non-decreasing in every index (validated rates ≥ 0).  Design:
 * an internal design note §6.
 */

#pragma once

#include <gtopt/collection.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/lindistflow_radiality.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/reliability_zone_lp.hpp>
#include <gtopt/scenario_lp.hpp>
#include <gtopt/stage_lp.hpp>

namespace gtopt
{

class LinearProblem;
class SystemContext;

/// Most paths the `first_branch` form enumerates before giving up.
inline constexpr std::size_t reliability_max_paths = 10'000;

/// Writes the reliability rows of one (scenario, stage) on @p tree and
/// defines the index columns of the active `ReliabilityZone`.  Throws
/// `std::runtime_error` on parallel circuits that can be in service
/// together, on a radiality form without parent binaries, or when the
/// `first_branch` form exceeds `reliability_max_paths`.
void add_reliability_radial(const SystemContext& sc,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp,
                            const LdfRadialTree& tree,
                            const Collection<LineLP>& lines,
                            const Collection<DemandLP>& demands,
                            Collection<ReliabilityZoneLP>& zones);

}  // namespace gtopt
