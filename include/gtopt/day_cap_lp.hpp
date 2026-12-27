/**
 * @file      day_cap_lp.hpp
 * @brief     LP rows of a daily cap on fuel burn (one fuel or a group)
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Shared by `FuelLP` (`Fuel.max_offtake_day`) and `FuelGroupLP`: one row
 * per day window `w` of the stage (`day_windows.hpp`),
 *
 *     Σ_{b∈w} Σ_legs coef · col  (− slack)  ≤  Σ_{b∈w} cap(b) · Δ_b / 24
 *
 * where the legs of a block are its fuel burn [fuel unit].  A day with a
 * block without a cap, or without any burn, has no row.
 */

#pragma once

#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/index_holder.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/scenario_lp.hpp>
#include <gtopt/schedule.hpp>
#include <gtopt/stage_lp.hpp>

namespace gtopt
{

/// `(column, burn · duration)` legs of every block of a stage: their sum
/// is the fuel burnt in the block [fuel unit].
using BurnLegs = BIndexHolder<std::vector<std::pair<ColIndex, double>>>;

/// Labels and data of the daily cap of one element.
struct DayCapSpec
{
  std::string_view class_name;
  std::string_view row_name;
  std::string_view slack_name;
  Uid uid {unknown_uid};
  double day_start {0.0};  ///< Clock hour at which a day starts [h]
  double cost {0.0};  ///< Cost of the excess [$/fuel unit]; 0 = hard
};

/// Rows and slack columns of one stage, under the last block of each day.
struct DayCapRows
{
  BIndexHolder<RowIndex> rows;
  BIndexHolder<ColIndex> slacks;
};

/// Add the daily rows of one (scenario, stage) to @p lp.
/// @param cap Cap of each block [fuel unit/day]
[[nodiscard]] DayCapRows add_day_cap_rows(const DayCapSpec& spec,
                                          const OptTBRealSched& cap,
                                          const ScenarioLP& scenario,
                                          const StageLP& stage,
                                          const BurnLegs& burn,
                                          LinearProblem& lp);

}  // namespace gtopt
