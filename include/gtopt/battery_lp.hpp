/**
 * @file      battery_lp.hpp
 * @brief     Header for battery LP formulation
 * @date      Sun Apr 20 01:55:10 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the LP representation of batteries in power system
 * planning.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include <gtopt/battery.hpp>
#include <gtopt/battery_charge_source.hpp>
#include <gtopt/battery_flow_mode.hpp>
#include <gtopt/battery_simultaneity.hpp>
#include <gtopt/capacity_object_lp.hpp>
#include <gtopt/storage_lp.hpp>

namespace gtopt
{
using BatteryLPId = ObjectId<class BatteryLP>;
using BatteryLPSId = ObjectSingleId<class BatteryLP>;

/**
 * @class BatteryLP
 * @brief Linear programming representation of a battery energy storage system
 *
 * This class provides the LP formulation for battery models, including:
 * - Energy balance constraints
 * - State of charge tracking
 * - Charge/discharge limits
 * - Capacity constraints
 */
class BatteryLP : public StorageLP<CapacityObjectLP<Battery>>
{
public:
  static constexpr std::string_view FinpName {"finp"};
  static constexpr std::string_view FoutName {"fout"};
  // User-facing attribute aliases used by PAMPL expression resolution.
  // "charge" resolves to finp_cols, "discharge" resolves to fout_cols.
  static constexpr std::string_view ChargeName {"charge"};
  static constexpr std::string_view DischargeName {"discharge"};
  /// Filter metadata key published by `add_to_lp` for `sum(...)`
  /// predicate matching.  Battery `bus` is optional, so only `type`
  /// is registered (see `add_to_lp` for the rationale).
  static constexpr std::string_view TypeKey {"type"};
  /// Output streams of the simultaneity check: overlap
  /// `min(p_c, p_d)` [MW] and burned energy [MWh], flagged blocks only.
  static constexpr std::string_view SimultaneousName {"simultaneous"};
  static constexpr std::string_view SimultaneousLossName {"simultaneous_loss"};
  /// Signed flow column of a `single`-flow battery (+ = discharge) and
  /// its spill-check output stream [MWh] (battery_flow_mode.hpp).
  static constexpr std::string_view FlowName {"flow"};
  static constexpr std::string_view SpillName {"spill"};
  /// `single` flow with `cost_eps > 0` only: the throughput column
  /// u = |p| and its two rows u ≥ p, u ≥ −p (battery_flow_mode.hpp).
  static constexpr std::string_view ThroughputName {"throughput"};
  static constexpr std::string_view ThroughputPosName {"throughput_pos"};
  static constexpr std::string_view ThroughputNegName {"throughput_neg"};
  /// `Battery.charge_source` row ``charge[b] − generation[b] ≤ 0``.
  static constexpr std::string_view ChargeSourceName {"charge_source"};

  using CapacityBase = CapacityObjectLP<Battery>;
  using StorageBase = StorageLP<CapacityObjectLP<Battery>>;

  /**
   * @brief Access the underlying battery object (non-const)
   * @return Reference to the battery object
   */
  [[nodiscard]] constexpr auto&& battery(this auto&& self) noexcept
  {
    // Forward the object() call with same value category as self
    return self.object();
  }

  /**
   * @brief Constructs a BatteryLP from a Battery object
   * @tparam BatteryT Type of battery object (must satisfy BatteryLike concept)
   * @param ic Input context for parameter processing
   * @param pbattery Battery object to convert to LP representation
   */
  explicit BatteryLP(const Battery& pbattery, const InputContext& ic);

  /**
   * @brief Adds battery variables and constraints to the linear problem
   * @param sc       System context containing current state
   * @param scenario Current scenario LP object.
   * @param stage    Current stage LP object.
   * @param lp       Linear problem to add variables and constraints to
   */
  bool add_to_lp(SystemContext& sc,
                 const ScenarioLP& scenario,
                 const StageLP& stage,
                 LinearProblem& lp);

  /**
   * @brief Adds battery output results to the output context
   * @param out Output context to add results to
   */
  bool add_to_output(OutputContext& out) const;

private:
  /// `flow_mode = single` build path (battery_flow_mode.hpp).
  bool add_single_flow_to_lp(SystemContext& sc,
                             const ScenarioLP& scenario,
                             const StageLP& stage,
                             LinearProblem& lp,
                             double stage_capacity,
                             std::optional<ColIndex> capacity_col,
                             double energy_scale);
  /// `flow_mode = single` outputs + spill check.
  void add_single_flow_output(OutputContext& out) const;

public:
  /**
   * @brief Gets the flow variables for a specific scenario and stage
   * @return Reference to the flow variables
   */
  [[nodiscard]] const auto& finp_cols_at(const ScenarioLP& scenario,
                                         const StageLP& stage) const
  {
    return find_or_empty_inner(finp_cols, scenario, stage);
  }

  [[nodiscard]] const auto& fout_cols_at(const ScenarioLP& scenario,
                                         const StageLP& stage) const
  {
    return find_or_empty_inner(fout_cols, scenario, stage);
  }

  /// Signed flow columns `p` of a `single`-flow battery (empty under
  /// `split`).
  [[nodiscard]] const auto& flow_cols_at(const ScenarioLP& scenario,
                                         const StageLP& stage) const
  {
    return find_or_empty_inner(flow_cols, scenario, stage);
  }

  /// Throughput columns u = |p| of a `single`-flow battery; empty unless
  /// its effective `cost_eps` > 0.
  [[nodiscard]] const auto& throughput_cols_at(const ScenarioLP& scenario,
                                               const StageLP& stage) const
  {
    return find_or_empty_inner(throughput_cols, scenario, stage);
  }

  /// True when this battery was built with `flow_mode = single`.
  [[nodiscard]] constexpr bool single_flow() const noexcept
  {
    return m_single_flow_;
  }

  /// Post-solve energy-spill check of a `single`-flow battery
  /// (battery_flow_mode.hpp): one O(1) pass per recorded block over the
  /// solution.  `primal(col)` returns the physical value of a column,
  /// `lmp(scenario, stage, block)` the bus price (or 0).  `tol` is
  /// relative to the block energy capacity.  When given, `spill_out`
  /// receives the flagged blocks [MWh].
  template<typename Primal, typename Lmp>
  [[nodiscard]] SpillReport spill_report(
      Primal&& primal,
      Lmp&& lmp,
      double tol,
      STBIndexHolder<double>* spill_out = nullptr) const
  {
    SpillReport rep;
    for (const auto& [st_key, balances] : StorageBase::single_flow_balances()) {
      for (const auto& [buid, bal] : balances) {
        const double p = primal(bal.flow);
        const double spill =
            single_flow_spill(bal, primal(bal.prev), primal(bal.cur), p);
        if (spill <= single_flow_spill_tol(tol, bal.emax)) {
          continue;
        }
        const auto suid = std::get<0>(st_key);
        const auto tuid = std::get<1>(st_key);
        rep.add(SpillBlock {
            .scenario = suid,
            .stage = tuid,
            .block = buid,
            .flow = p,
            .spill = spill,
            .lmp = lmp(suid, tuid, buid),
        });
        if (spill_out != nullptr) {
          (*spill_out)[st_key][buid] = spill;
        }
      }
    }
    return rep;
  }

  /// Post-solve simultaneity check (report-only): one pass
  /// over the recorded blocks, O(1) each.  `primal(col)` returns the
  /// physical value of a column.  When given, `overlap_out` /
  /// `loss_out` receive the flagged blocks (MW / MWh).  Empty report
  /// when the check was off at build time.
  template<typename Primal>
  [[nodiscard]] SimultaneityReport simultaneity_report(
      Primal&& primal,
      double tol,
      STBIndexHolder<double>* overlap_out = nullptr,
      STBIndexHolder<double>* loss_out = nullptr) const
  {
    SimultaneityReport rep;
    for (const auto& [st_key, durations] : m_sim_duration_) {
      const auto fin_it = finp_cols.find(st_key);
      const auto fout_it = fout_cols.find(st_key);
      const auto coef_it = m_sim_loss_coef_.find(st_key);
      if (fin_it == finp_cols.end() || fout_it == fout_cols.end()
          || coef_it == m_sim_loss_coef_.end())
      {
        continue;
      }
      for (const auto& [buid, duration] : durations) {
        const auto c_it = fin_it->second.find(buid);
        const auto d_it = fout_it->second.find(buid);
        if (c_it == fin_it->second.end() || d_it == fout_it->second.end()) {
          continue;
        }
        const double c = primal(c_it->second);
        const double d = primal(d_it->second);
        const double ov = simultaneous_overlap(c, d, tol);
        if (ov <= 0.0) {
          continue;
        }
        const double loss = ov * coef_it->second.at(buid) * duration;
        rep.add(
            SimultaneousBlock {
                .scenario = std::get<0>(st_key),
                .stage = std::get<1>(st_key),
                .block = buid,
                .charge = c,
                .discharge = d,
                .overlap = ov,
                .loss = loss,
            },
            duration);
        if (overlap_out != nullptr) {
          (*overlap_out)[st_key][buid] = ov;
        }
        if (loss_out != nullptr) {
          (*loss_out)[st_key][buid] = loss;
        }
      }
    }
    return rep;
  }

  /// Per-(scenario, stage) per-block `charge_source` rows; empty when
  /// `Battery.charge_source` is unset.
  [[nodiscard]] const auto& charge_source_rows() const noexcept
  {
    return m_charge_source_rows_;
  }

  /// @name Parameter accessors for user constraint resolution
  /// @{
  [[nodiscard]] auto param_input_efficiency(StageUid s, BlockUid b) const
  {
    return input_efficiency.at(s, b);
  }
  [[nodiscard]] auto param_output_efficiency(StageUid s, BlockUid b) const
  {
    return output_efficiency.at(s, b);
  }
  /// @}

private:
  bool m_single_flow_ {false};  ///< `flow_mode = single` (first member)
  /// `model_options.lossless`: efficiencies of 1 (read before the schedules
  /// below are built).
  bool m_lossless_ {false};
  OptTBRealSched input_efficiency;
  OptTBRealSched output_efficiency;
  /// `pmax_charge`, resolved only under
  /// `model_options.auto_relax_unchargeable_close` (the LP bound itself
  /// lives on the synthetic charge Demand).
  OptTBRealSched pmax_charge;
  /// `pmax_discharge`, resolved only under `flow_mode = single` (the
  /// upper bound of the signed flow; under `split` it lives on the
  /// synthetic discharge Generator).
  OptTBRealSched pmax_discharge;
  /// Co-located charge sources (battery_charge_source.hpp), found on the
  /// first `add_to_lp` under `auto_relax_unchargeable_close`.
  std::optional<std::vector<ChargeSource>> m_charge_sources_ {};

  /// Per block of @p stage: 1 when the battery cannot charge there
  /// (`min(pmax_charge, pmax of a co-located source) <= 0`).
  [[nodiscard]] std::vector<std::uint8_t> no_charge_blocks(
      SystemContext& sc, const StageLP& stage);
  OptTBRealSched offtake;  ///< `Battery.offtake` [MW]

  /// `Battery.charge_source`: ``charge[b] ≤ generation[b]`` of the
  /// co-located generator, one row per block of @p stage.
  void add_charge_source_rows(const SystemContext& sc,
                              const ScenarioLP& scenario,
                              const StageLP& stage,
                              LinearProblem& lp,
                              const SingleId& src_id,
                              const BIndexHolder<ColIndex>& finps);
  STBIndexHolder<RowIndex> m_charge_source_rows_;

  STBIndexHolder<ColIndex> finp_cols;
  STBIndexHolder<ColIndex> fout_cols;

  /// `single` flow mode: the signed flow columns, the bus-balance row
  /// they enter (LMP of the spill report) and its inverse cost factor
  /// `scale_objective / (probability·discount·duration)`.
  STBIndexHolder<ColIndex> flow_cols;
  /// `single` flow with `cost_eps > 0`: throughput columns u ≥ |p|.
  STBIndexHolder<ColIndex> throughput_cols;
  STBIndexHolder<RowIndex> m_bus_rows_;
  STBIndexHolder<double> m_bus_icost_;
  double m_spill_tol_ {0.0};
  BatterySpillCheck m_spill_check_ {BatterySpillCheck::off};

  /// Simultaneity check data, recorded at build time when
  /// `battery_simultaneity_check` is on: block duration [h] and
  /// `1/η_out − η_in` per (scenario, stage, block).
  STBIndexHolder<double> m_sim_duration_;
  STBIndexHolder<double> m_sim_loss_coef_;
  double m_sim_tol_ {0.0};
};

// Pin the data-struct constant value so an accidental rename of the
// `Battery::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"Battery"`).
static_assert(BatteryLP::Element::class_name == LPClassName {"Battery"},
              "Battery::class_name must remain \"Battery\"");

}  // namespace gtopt
