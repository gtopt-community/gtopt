/**
 * @file      battery_flow_mode.hpp
 * @brief     Battery flow formulation (split / single) and the post-solve
 *            energy-spill check of the single-flow relaxation
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `model_options.battery_flow_mode` (per-battery `Battery.flow_mode`):
 *
 *  - `split` (default): separate charge `c` and discharge `d` columns
 *    coupled to the bus by the synthetic Generator / Demand / Converter,
 *    with the equality balance
 *    `e_{t+1} = a·e_t + η_c·Δ·c − Δ·d/η_d`.
 *  - `single`: ONE free signed column `p ∈ [−Pc, Pd]` (+ = discharge)
 *    injected straight into the bus balance, and the equality replaced by
 *    two rows
 *
 *        e_{t+1} ≤ a·e_t − Δ·p/η_d
 *        e_{t+1} ≤ a·e_t − Δ·η_c·p
 *
 *    i.e. `e_{t+1} ≤ a·e_t − Δ·φ(p)` with the exact SoC drop
 *    `φ(p) = max(p/η_d, η_c·p) = α·p + β·|p|`,
 *    `α = (1/η_d + η_c)/2`, `β = (1/η_d − η_c)/2 ≥ 0`.  The relaxation is
 *    exact when spilling energy never pays (non-negative prices; Al Taha &
 *    Bitar, arXiv 2403.14010).  The slack of the tighter row is energy
 *    thrown away — the post-solve spill check below reports it.
 *
 *    Throughput cost: when the effective ε_b (`Battery.cost_eps`, else
 *    `model_options.battery_cost_eps`) is > 0, each block gets ONE extra
 *    column `u ≥ 0` (`throughput`, cost ε_b·block energy factor) and two
 *    rows `u ≥ p` (`throughput_pos`), `u ≥ −p` (`throughput_neg`), so
 *    `u = |p|` at the optimum.  Charging x MW only to spill it earns
 *    `(−π − ε_b)·Δ·x` at bus price π, so a spill pays only while
 *    `π < −ε_b` — independent of η_c, η_d (the spilled energy is lost
 *    whole).  ε_b = 0 (default) builds nothing: the LP is unchanged.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/block.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/scenario.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/stage.hpp>

namespace gtopt
{

/// Battery charge/discharge formulation.
enum class BatteryFlowMode : std::uint8_t
{
  split,  ///< charge + discharge columns, equality SoC balance (default)
  single,  ///< one signed column, two SoC inequalities (compact)
};

/// Parse a flow-mode name; nullopt for an unknown name.
[[nodiscard]] constexpr std::optional<BatteryFlowMode> parse_battery_flow_mode(
    std::string_view name) noexcept
{
  if (name == "split") {
    return BatteryFlowMode::split;
  }
  if (name == "single") {
    return BatteryFlowMode::single;
  }
  return std::nullopt;
}

/// Effective flow mode of one battery: its own `flow_mode`, else the
/// planning-wide `model_options.battery_flow_mode`, else the default of
/// the defaults file (`[model] battery-flow-mode`).  An
/// unknown name resolves to `split` (validate_planning rejects it).
[[nodiscard]] inline BatteryFlowMode resolve_battery_flow_mode(
    const std::optional<std::string_view>& element,
    const std::optional<std::string_view>& global) noexcept
{
  if (const auto pick = element ? element : global) {
    return parse_battery_flow_mode(*pick).value_or(BatteryFlowMode::split);
  }
  const std::string def =
      DefaultRef<std::string> {"model", "battery-flow-mode"};
  return parse_battery_flow_mode(def).value_or(BatteryFlowMode::split);
}

/// What the post-solve spill check does with a spill above tolerance.
enum class BatterySpillCheck : std::uint8_t
{
  warn,  ///< log a warning + write Battery/spill_sol (default)
  error,  ///< as `warn`, then fail the run
  off,  ///< no check
};

[[nodiscard]] constexpr std::optional<BatterySpillCheck>
parse_battery_spill_check(std::string_view name) noexcept
{
  if (name == "warn") {
    return BatterySpillCheck::warn;
  }
  if (name == "error") {
    return BatterySpillCheck::error;
  }
  if (name == "off") {
    return BatterySpillCheck::off;
  }
  return std::nullopt;
}

/// The two SoC rows of one block under `single`, recorded at build time
/// for the O(1) post-solve spill evaluation.  Both rows read
/// `e_cur − a·e_prev + coef·p ≤ rhs` (coefficients physical).
struct SingleFlowBalance
{
  ColIndex prev {};  ///< e_{t} (start-of-block level)
  ColIndex cur {};  ///< e_{t+1} (end-of-block level)
  ColIndex flow {};  ///< p (+ = discharge)
  double a {1.0};  ///< self-discharge factor of e_{t}
  double coef_d {0.0};  ///< Δ/η_d (discharge row)
  double coef_c {0.0};  ///< Δ·η_c (charge row)
  double rhs {0.0};  ///< constant RHS (−exogenous offtake·Δ)
  double emax {0.0};  ///< block energy capacity [MWh] (tolerance scale)
  double duration {0.0};  ///< block duration [h]
};

/// Energy spilled in one block [MWh]: the slack of the tighter SoC row,
/// `rhs − (e_cur − a·e_prev + max(coef_d·p, coef_c·p))`.  Zero (up to
/// round-off) when the SoC follows the exact balance.
[[nodiscard]] constexpr double single_flow_spill(const SingleFlowBalance& r,
                                                 double e_prev,
                                                 double e_cur,
                                                 double p) noexcept
{
  const double drop = std::max(r.coef_d * p, r.coef_c * p);
  return r.rhs - (e_cur - (r.a * e_prev) + drop);
}

/// Absolute spill tolerance [MWh] of a block: `tol` relative to the
/// energy capacity, `max(emax, 1)` (an unbounded store uses 1 MWh).
[[nodiscard]] constexpr double single_flow_spill_tol(double tol,
                                                     double emax) noexcept
{
  static constexpr double unbounded = 1e20;
  const double scale = emax > 1.0 && emax < unbounded ? emax : 1.0;
  return tol * scale;
}

/// Bus prices with |LMP| at or below this [$/MWh] count as zero.
inline constexpr double spill_zero_price_tol = 1e-6;

/// True when the bus price of a block is known and zero: spilling there
/// is a degenerate alternative optimum (the split model reaches the same
/// cost by charging less, the surplus being free), not a relaxation gap.
[[nodiscard]] inline bool spill_at_zero_price(
    const std::optional<double>& lmp) noexcept
{
  return lmp.has_value() && std::abs(lmp.value()) <= spill_zero_price_tol;
}

/// One flagged block of the spill check.
struct SpillBlock
{
  ScenarioUid scenario {};
  StageUid stage {};
  BlockUid block {};
  double flow {0.0};  ///< p [MW] (+ = discharge)
  double spill {0.0};  ///< energy spilled [MWh]
  std::optional<double> lmp {};  ///< bus price [$/MWh]; empty: no duals
};

/// Streaming summary of one battery: count, total spill, worst blocks.
/// Spills at a known zero bus price are counted apart (`zero_price_*`):
/// they leave the objective unchanged, so `empty()` ignores them.
struct SpillReport
{
  static constexpr std::size_t max_worst = 3;

  std::size_t blocks {0};
  double spill_mwh {0.0};
  std::vector<SpillBlock> worst {};
  std::size_t zero_price_blocks {0};
  double zero_price_mwh {0.0};

  void add(const SpillBlock& b)
  {
    if (spill_at_zero_price(b.lmp)) {
      ++zero_price_blocks;
      zero_price_mwh += b.spill;
      return;
    }
    ++blocks;
    spill_mwh += b.spill;
    const auto worse = [](const SpillBlock& x, const SpillBlock& y)
    { return x.spill > y.spill; };
    if (worst.size() == max_worst && !worse(b, worst.back())) {
      return;
    }
    worst.insert(std::ranges::upper_bound(worst, b, worse), b);
    if (worst.size() > max_worst) {
      worst.pop_back();
    }
  }

  /// No spill that changes the objective (zero-price spills aside).
  [[nodiscard]] constexpr bool empty() const noexcept { return blocks == 0; }
};

}  // namespace gtopt
