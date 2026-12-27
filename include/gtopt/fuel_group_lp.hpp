/**
 * @file      fuel_group_lp.hpp
 * @brief     LP rows of a FuelGroup (daily cap on several fuels)
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The rows of `Fuel.max_offtake_day` (`day_cap_lp.hpp`) on the burn of all
 * member fuels, each one times its coefficient.  The coefficients go
 * directly on the generator columns: no other column is added, except the
 * slack of a soft cap.
 */

#pragma once

#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/element_index.hpp>
#include <gtopt/fuel_group.hpp>
#include <gtopt/fuel_lp.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/object_lp.hpp>
#include <gtopt/schedule.hpp>

namespace gtopt
{

using FuelGroupLPSId = ObjectSingleId<class FuelGroupLP>;

class FuelGroupLP : public ObjectLP<FuelGroup>
{
public:
  /// PAMPL attribute: weighted burn of the block [group unit].
  static constexpr std::string_view OfftakeName {"offtake"};
  /// Row and dual output of the daily cap, under the last block of a day.
  static constexpr std::string_view MaxOfftakeDayName {"max_offtake_day"};
  /// Burn above the daily cap [group unit] (soft cap only).
  static constexpr std::string_view MaxOfftakeDaySlackName {
      "max_offtake_day_slack"};

  explicit FuelGroupLP(const FuelGroup& group, const InputContext& ic);

  [[nodiscard]] constexpr auto&& fuel_group(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]] bool add_to_lp(const SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// Daily cap of the block [group unit/day]; nullopt = no cap.
  [[nodiscard]] auto param_max_offtake_day(StageUid s, BlockUid b) const
  {
    return max_offtake_day_.optval(s, b);
  }
  [[nodiscard]] auto param_max_offtake_day_cost(StageUid s) const
  {
    return max_offtake_day_cost_.at(s);
  }

  /// Rows and slacks of the cap, keyed by the last block of each day.
  [[nodiscard]] const auto& max_offtake_day_rows() const noexcept
  {
    return max_offtake_day_rows_;
  }
  [[nodiscard]] const auto& max_offtake_day_slack_cols() const noexcept
  {
    return max_offtake_day_slack_cols_;
  }

private:
  /// Member fuels and their coefficients, in the order of the input.
  std::vector<std::pair<ElementIndex<FuelLP>, double>> fuels_;

  OptTBRealSched max_offtake_day_;  ///< Cap [group unit/day]
  OptTRealSched max_offtake_day_cost_;  ///< Excess cost [$/group unit]

  STBIndexHolder<RowIndex> max_offtake_day_rows_;
  STBIndexHolder<ColIndex> max_offtake_day_slack_cols_;
};

}  // namespace gtopt
