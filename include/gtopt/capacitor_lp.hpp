/**
 * @file      capacitor_lp.hpp
 * @brief     LP wrapper for ``Capacitor`` (LinDistFlow reactive support)
 * @date      Fri Nov 28 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Per (scenario, stage, block), only under `network_model =
 * "lindistflow"`: one ``steps`` column n ≥ 0 (steps in service), with
 *
 *   bus Q balance:  + q_step · κ · n,        κ = vmin_pu² of the bus
 *   fixed bank:     q_step · n = K            (every step in service)
 *   switched bank:  q_step · n ≤ K,  n integer unless integer_steps=false
 *
 * K is the bank size [MVAr]: the capacity column of an expandable bank
 * or the fixed ``capacity``.
 */

#pragma once

#include <gtopt/bus_lp.hpp>
#include <gtopt/capacitor.hpp>
#include <gtopt/capacity_object_lp.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/scenario_lp.hpp>
#include <gtopt/schedule.hpp>
#include <gtopt/stage_lp.hpp>

namespace gtopt
{

class LinearProblem;
class OutputContext;
class SystemContext;

class CapacitorLP : public CapacityObjectLP<Capacitor>
{
public:
  using CapacityBase = CapacityObjectLP<Capacitor>;

  static constexpr std::string_view StepsName {"steps"};
  static constexpr std::string_view CapacityName {"capacity"};

  explicit CapacitorLP(const Capacitor& capacitor, const InputContext& ic);

  [[nodiscard]] constexpr auto&& capacitor(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]] constexpr auto bus_sid() const noexcept
  {
    return BusLPSId {capacitor().bus};
  }

  /// Active in @p stage AND every part the element needs to build is
  /// active (its bus / junction / node ends).  `add_to_lp` builds
  /// nothing when this is false, and the UserConstraint resolver's
  /// activity probe reads it, so a term on such an element is an
  /// implicit 0 (active audit; ).
  [[nodiscard]] bool is_built(const SystemContext& sc,
                              const StageLP& stage) const;

  [[nodiscard]] bool add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// Steps columns per block (empty outside the LinDistFlow model).
  [[nodiscard]] const BIndexHolder<ColIndex>& steps_cols_at(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    static const BIndexHolder<ColIndex> empty {};
    const auto it = steps_cols_.find({scenario.uid(), stage.uid()});
    return it == steps_cols_.end() ? empty : it->second;
  }

  /// Size of one step [MVAr at 1 p.u.] in (scenario, stage) (0 when the
  /// bank has no LinDistFlow rows there).
  [[nodiscard]] double q_step_at(const ScenarioLP& scenario,
                                 const StageLP& stage) const
  {
    const auto it = q_steps_.find({scenario.uid(), stage.uid()});
    return it == q_steps_.end() ? 0.0 : it->second;
  }

private:
  STIndexHolder<double> q_steps_;
  OptTBRealSched ldf_vsq_;
  STBIndexHolder<ColIndex> steps_cols_;
  STBIndexHolder<RowIndex> qinj_rows_;
};

using CapacitorLPId = ObjectId<class CapacitorLP>;
using CapacitorLPSId = ObjectSingleId<class CapacitorLP>;

}  // namespace gtopt
