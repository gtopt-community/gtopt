/**
 * @file      carrier_supply_lp.hpp
 * @brief     Shared LP wrapper for a carrier source at a balance node
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Generalisation of ``GasSupplyLP``.  Per (scenario, stage, block):
 *
 *   flow[b] ∈ [max(0, fmin), max(lo, fmax)]          cost = cost · Δt
 *   node balance row b:  … + flow[b]
 *   Σ_b Δt_b flow[b] ≤ volume                         (stage, when set)
 *
 * Ship arrivals (``Supply::arrivals``, input data): per scenario the
 * cargoes of every supply of the carrier sharing a berth are queued in
 * order of realised arrival (scheduled hour + per-scenario delay;
 * cancelled ships dropped); each unloads at its berth rate once the
 * previous one has finished.  In a block where this supply's cargoes
 * unload, flow[b] is fixed to the mean injection rate of the block
 * (lo = hi) at the cargo price; elsewhere ``fmin`` / ``fmax`` / ``cost``
 * apply, with ``fmax`` defaulting to 0 when ``arrivals`` is set.
 *
 * @tparam Supply   data struct (``DieselSupply``)
 * @tparam NodeLP   node LP of the supply's carrier (``DieselNodeLP``);
 *                  must expose ``NodeKey`` / ``TypeKey`` metadata keys
 * @tparam NodeRef  pointer to the ``SingleId`` node member
 */

#pragma once

#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <gtopt/cargo_arrival.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/object_lp.hpp>
#include <gtopt/schedule.hpp>

namespace gtopt
{

class InputContext;
class LinearProblem;
class OutputContext;
class SystemContext;

/// Maps a supply data struct to its LP element type (specialised next
/// to each ``*SupplyLP``); used to find the other supplies sharing a
/// berth.
template<typename Supply>
struct carrier_supply_lp_of;

/// A supply with scheduled cargo ``arrivals`` (diesel, coal, LNG); the
/// pipeline gas supply has none.
template<typename Supply>
concept SupplyWithArrivals = requires(const Supply& s) { s.arrivals; };

/// One cargo at a berth, as seen by the arrival queue.
struct BerthCargo
{
  const CargoArrival* cargo {nullptr};
  bool own {false};  ///< Cargo of the supply being built
};

/// Realised unloading window of one cargo [h from horizon start].
struct UnloadWindow
{
  double start {0.0};
  double end {0.0};
  double rate {0.0};  ///< [unit/h]
  OptReal price {};  ///< [$/unit]; unset = the supply ``cost``
  bool own {false};
  const CargoArrival* cargo {nullptr};
};

/// Queue the cargoes of one berth for scenario @p scenario_uid: realised
/// arrival = ``arrival`` + delay; cancelled cargoes dropped; one ship at
/// a time, in order of realised arrival (ties: input order).  Cargoes
/// without a positive ``unloading_rate`` or ``cargo`` are skipped.
[[nodiscard]] std::vector<UnloadWindow> queue_berth(
    std::span<const BerthCargo> cargoes, Uid scenario_uid);

template<typename Supply, typename NodeLP, auto NodeRef>
class CarrierSupplyLP : public ObjectLP<Supply>
{
public:
  using Base = ObjectLP<Supply>;
  using typename Base::Element;

  static constexpr std::string_view VolumeName {"volume"};
  static constexpr std::string_view FlowName {"flow"};

  explicit CarrierSupplyLP(const Supply& supply, const InputContext& ic);

  /// Active in @p stage AND every part the element needs to build is
  /// active (its node ends).  `add_to_lp` builds nothing when this is
  /// false, and the UserConstraint resolver's activity probe reads it,
  /// so a term on such an element is an implicit 0 (internal #937).
  [[nodiscard]] bool is_built(const SystemContext& sc,
                              const StageLP& stage) const;

  [[nodiscard]] bool add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  [[nodiscard]] const auto& flow_cols_at(const ScenarioLP& scenario,
                                         const StageLP& stage) const
  {
    return flow_cols_.at({scenario.uid(), stage.uid()});
  }

  [[nodiscard]] auto param_fmin(StageUid s, BlockUid b) const
  {
    return fmin_.at(s, b);
  }
  [[nodiscard]] auto param_fmax(StageUid s, BlockUid b) const
  {
    return fmax_.at(s, b);
  }
  [[nodiscard]] auto param_cost(StageUid s) const { return cost_.at(s); }
  [[nodiscard]] std::optional<double> param_volume() const noexcept
  {
    return this->object().volume;
  }

private:
  OptTBRealSched fmin_;
  OptTBRealSched fmax_;
  OptTRealSched cost_;

  /// Unloading windows of this supply's cargoes, per scenario uid.
  [[nodiscard]] const std::vector<UnloadWindow>& own_windows(
      const SystemContext& sc, const ScenarioLP& scenario)
    requires SupplyWithArrivals<Supply>;

  /// Warns, per cargo, about the volume of its unloading window that
  /// falls outside the blocks where this supply and its node are built
  /// (inactive stage / node, a gap, beyond the horizon): never injected.
  void warn_lost_cargo(const SystemContext& sc,
                       const ScenarioLP& scenario,
                       const std::vector<UnloadWindow>& windows) const
    requires SupplyWithArrivals<Supply>;

  STBIndexHolder<ColIndex> flow_cols_;
  STIndexHolder<RowIndex> volume_rows_;  ///< Stage `volume` cap rows
  gtopt::flat_map<ScenarioUid, std::vector<UnloadWindow>> windows_;
};

}  // namespace gtopt
