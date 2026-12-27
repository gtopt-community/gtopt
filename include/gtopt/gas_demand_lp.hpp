/**
 * @file      gas_demand_lp.hpp
 * @brief     LP wrapper for ``GasDemand`` — load RHS + shedding column
 * @date      Mon Nov 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Per block: the GasNode balance right-hand side grows by ``load[b]``;
 * with ``fail_cost`` set a shedding column ``fail[b] ∈ [0, load[b]]``
 * (cost ``fail_cost · dur``) enters the balance with ``+1``.
 * Outputs ``GasDemand/load_sol`` and ``GasDemand/fail_sol``.
 */

#pragma once

#include <gtopt/gas_demand.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/object_lp.hpp>
#include <gtopt/schedule.hpp>

namespace gtopt
{

class InputContext;
class LinearProblem;
class OutputContext;
class SystemContext;

class GasDemandLP : public ObjectLP<GasDemand>
{
public:
  static constexpr std::string_view LoadName {"load"};
  static constexpr std::string_view FailName {"fail"};
  /// PAMPL-only: served gas ``load − fail`` (no LP column).
  static constexpr std::string_view ServedName {"served"};

  explicit GasDemandLP(const GasDemand& demand, const InputContext& ic);

  [[nodiscard]] constexpr auto&& gas_demand(this auto&& self) noexcept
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

  [[nodiscard]] const auto& fail_cols_at(const ScenarioLP& scenario,
                                         const StageLP& stage) const
  {
    return fail_cols_.at({scenario.uid(), stage.uid()});
  }

  /// @name Parameter accessors for PAMPL user-constraint resolution
  /// @{
  /// Scheduled gas load [km³/h] (the JSON ``load`` field, pre-clamp).
  [[nodiscard]] auto param_load(StageUid s, BlockUid b) const
  {
    return load_.at(s, b);
  }
  [[nodiscard]] auto param_fail_cost(StageUid s) const
  {
    return fail_cost_.at(s);
  }
  /// @}

private:
  OptTBRealSched load_;
  OptTRealSched fail_cost_;

  STBIndexHolder<ColIndex> fail_cols_;
  /// Blocks with a zero load and no fail column (`lp_reduction`).
  ZeroCells zero_cells_;
  STBIndexHolder<double> load_values_;
};

using GasDemandLPId = ObjectId<class GasDemandLP>;
using GasDemandLPSId = ObjectSingleId<class GasDemandLP>;

static_assert(GasDemandLP::Element::class_name == LPClassName {"GasDemand"},
              "GasDemand::class_name must remain \"GasDemand\"");

}  // namespace gtopt
