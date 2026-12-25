/**
 * @file      lossless_mode.hpp
 * @brief     Signed flows of the lossless verification mode
 * @date      2026-12-16
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * With a round-trip efficiency η < 1 a battery that charges and
 * discharges in the same block, or a pump and a turbine that move the same
 * water both ways, burn (1 − η) of the cycled energy: at a negative LMP
 * the LP uses that as a sink, and no line flow shows it.  Under
 * `model_options.lossless` every such pair converts at 100 % and is ONE
 * signed column p.  It is never split again into two non-negative sides:
 * a row that names one side (a reserve headroom, a commitment, a cycle
 * limit, a user constraint) is rewritten on p by `resolve_signed_flows`.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <gtopt/basic_types.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/signed_flow_pair.hpp>

namespace gtopt
{

class DemandLP;
class GeneratorLP;
class ScenarioLP;
class StageLP;
class SystemContext;

/// Rows that a signed flow could not keep exactly, by "Class.constraint".
using SignedFlowRelaxed = std::map<std::string, std::size_t>;

/**
 * @brief Rewrite on the signed flow p every row that names a side of a
 *        registered pair (`LinearProblem::add_signed_flow`).
 *
 * With P and N the ratings of the two directions, `g = max(p, 0)`,
 * `d = max(−p, 0)`:
 *
 *   - `g − d` (a balance) → p, and any equality → its net on p;
 *   - an upper limit on one side, `g + r ≤ P` → `p + r ≤ P` (the headroom
 *     of a storage includes the charge it can stop);
 *   - a lower limit, `g − r ≥ 0` → `p − r ≥ −N`; with a status u,
 *     `g ≥ m·u` → `p ≥ m·u − N·(1 − u)`; a plain floor `g ≥ m > 0` →
 *     `p ≥ m`;
 *   - an upper limit on a SUM of sides (cycle limit, load-based reserve
 *     requirement) → an envelope `z ≥ p, z ≥ 0` that appears in that row
 *     only.  It is no flow: no balance sees it.
 *
 * Every rewritten row holds for each schedule that runs one direction at a
 * time.  Returns the rows that became looser than the original ones.
 */
SignedFlowRelaxed resolve_signed_flows(LinearProblem& lp);

/// Upper envelopes of a signed flow, only inside `≤` rows.
static constexpr std::string_view SignedFlowUpName {"signed_flow_forward"};
static constexpr std::string_view SignedFlowDownName {"signed_flow_backward"};

/**
 * @brief Joint reserve headroom of a generator and a load that are the two
 *        sides of one signed flow: `p + Σ r_up ≤ P`, `Σ r_dn − p ≤ N`.
 *
 * Only when the per-provision rows are not enough: both sides offer
 * reserve (each row alone would grant the full range twice), an offline
 * provision, or an expandable rating (@p capacity_col).
 */
void add_signed_flow_headroom(const SystemContext& sc,
                              const ScenarioLP& scenario,
                              const StageLP& stage,
                              LinearProblem& lp,
                              const GeneratorLP& generator,
                              const DemandLP& demand,
                              const SignedFlowPair& pair);
static constexpr std::string_view SignedFlowUpHeadroomName {
    "signed_flow_up_headroom"};
static constexpr std::string_view SignedFlowDnHeadroomName {
    "signed_flow_dn_headroom"};

/// Whether @p generator and @p demand exchange power with the same bus.
[[nodiscard]] bool same_bus(const SystemContext& sc,
                            const GeneratorLP& generator,
                            const DemandLP& demand);

/// Bounds of the signed flow of two directions with their own floors and
/// ratings, `[forward_min, forward_max]` and `[backward_min, backward_max]`
/// (same unit).  A floor on one side fixes the direction; floors on both
/// keep their net range.
[[nodiscard]] constexpr std::pair<double, double> signed_flow_bounds(
    double forward_min,
    double forward_max,
    double backward_min,
    double backward_max) noexcept
{
  const double fmin = std::max(forward_min, 0.0);
  const double bmin = std::max(backward_min, 0.0);
  const double bmax = std::max(backward_max, 0.0);
  const double low = fmin > 0.0 && bmin <= 0.0 ? fmin : fmin - bmax;
  const double upp = bmin > 0.0 && fmin <= 0.0 ? -bmin : forward_max - bmin;
  return {low, upp};
}

/// LP labels of the cost column of a signed flow.
static constexpr std::string_view SignedFlowCostName {"signed_flow_cost"};
static constexpr std::string_view SignedFlowPosName {"signed_flow_pos"};
static constexpr std::string_view SignedFlowNegName {"signed_flow_neg"};

/// Move the costs of a pair onto its signed flow column @p flow (positive
/// = first direction): @p pos and @p neg [objective / flow unit] are the
/// costs of the positive and of the negative direction.  Equal and
/// opposite costs are a plain column cost; otherwise one column
/// `u >= pos·p, u >= −neg·p` (normalised) carries max(pos·p, −neg·p).
/// Convex only for `pos + neg >= 0` (see `signed_flow_cost_convex`).
void add_signed_flow_cost(LinearProblem& lp,
                          ColIndex flow,
                          double pos,
                          double neg,
                          const SignedFlowLabels& labels);

[[nodiscard]] constexpr bool signed_flow_cost_convex(double pos,
                                                     double neg) noexcept
{
  return pos + neg >= 0.0;
}

/// Charge and discharge [MW, or the flow unit] of a storage whose `fout`
/// column may be signed: charge = finp + max(−fout, 0), discharge =
/// max(fout, 0).  The identity for a pair that kept two columns.
template<typename Primal>
[[nodiscard]] auto split_signed_flow(const Primal& primal,
                                     const STBIndexHolder<ColIndex>& finps,
                                     const STBIndexHolder<ColIndex>& fouts)
    -> std::pair<STBIndexHolder<double>, STBIndexHolder<double>>
{
  std::pair<STBIndexHolder<double>, STBIndexHolder<double>> out;
  auto& [charge, discharge] = out;
  map_reserve_all(fouts.size(), charge, discharge);
  for (const auto& [key, cols] : finps) {
    auto& c = charge[key];
    for (const auto& [buid, col] : cols) {
      c[buid] = primal(col);
    }
  }
  for (const auto& [key, cols] : fouts) {
    auto& c = charge[key];
    auto& d = discharge[key];
    for (const auto& [buid, col] : cols) {
      const double p = primal(col);
      d[buid] = std::max(p, 0.0);
      if (p < 0.0) {
        c[buid] += -p;
      }
    }
  }
  return out;
}

}  // namespace gtopt
