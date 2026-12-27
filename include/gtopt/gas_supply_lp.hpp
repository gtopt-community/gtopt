/**
 * @file      gas_supply_lp.hpp
 * @brief     LP wrapper for ``GasSupply`` — priced injection column
 * @date      Mon Nov 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Per block: ``flow[b] ∈ [fmin, fmax]`` with cost ``cost · dur``,
 * stamped ``+1`` into the GasNode balance.  Output ``GasSupply/flow_sol``.
 */

#pragma once

#include <gtopt/gas_supply.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/object_lp.hpp>
#include <gtopt/schedule.hpp>

namespace gtopt
{

class InputContext;
class LinearProblem;
class OutputContext;
class SystemContext;

class GasSupplyLP : public ObjectLP<GasSupply>
{
public:
  static constexpr std::string_view VolumeName {"volume"};
  static constexpr std::string_view FlowName {"flow"};

  explicit GasSupplyLP(const GasSupply& supply, const InputContext& ic);

  [[nodiscard]] constexpr auto&& gas_supply(this auto&& self) noexcept
  {
    return self.object();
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

  [[nodiscard]] const auto& flow_cols_at(const ScenarioLP& scenario,
                                         const StageLP& stage) const
  {
    return flow_cols_.at({scenario.uid(), stage.uid()});
  }

  /// @name Parameter accessors for PAMPL user-constraint resolution
  /// @{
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
    return gas_supply().volume;
  }
  /// @}

private:
  OptTBRealSched fmin_;
  OptTBRealSched fmax_;
  OptTRealSched cost_;

  STBIndexHolder<ColIndex> flow_cols_;
  /// Blocks with fmax = 0 and no flow column (`lp_reduction`).
  ZeroCells zero_cells_;
  STIndexHolder<RowIndex> volume_rows_;  ///< Stage `volume` cap rows
};

using GasSupplyLPId = ObjectId<class GasSupplyLP>;
using GasSupplyLPSId = ObjectSingleId<class GasSupplyLP>;

static_assert(GasSupplyLP::Element::class_name == LPClassName {"GasSupply"},
              "GasSupply::class_name must remain \"GasSupply\"");

}  // namespace gtopt
