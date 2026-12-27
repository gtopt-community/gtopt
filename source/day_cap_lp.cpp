/**
 * @file      day_cap_lp.cpp
 * @brief     LP rows of a daily cap on fuel burn (one fuel or a group)
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <optional>
#include <utility>

#include <gtopt/cost_helper.hpp>
#include <gtopt/day_cap_lp.hpp>
#include <gtopt/day_windows.hpp>
#include <gtopt/lp_context.hpp>

namespace gtopt
{

DayCapRows add_day_cap_rows(const DayCapSpec& spec,
                            const OptTBRealSched& cap,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            const BurnLegs& burn,
                            LinearProblem& lp)
{
  static constexpr double day_hours = 24.0;

  const auto& blocks = stage.blocks();
  // The slack is a total of the day, not a rate: no block duration.
  const double slack_cost = spec.cost > 0.0 ? spec.cost
          * CostHelper::cost_factor(scenario.probability_factor(),
                                    stage.discount_factor())
                                            : 0.0;

  DayCapRows out;
  for (const auto& window : day_windows(stage, spec.day_start)) {
    // The row lives under the last block of the day.
    const auto key = blocks[window.back()].uid();
    const auto context = make_block_context(scenario.uid(), stage.uid(), key);
    SparseRow row {
        // The dual is a price per fuel unit (Energy time-basis).
        .cost_scale_type = ConstraintScaleType::Energy,
        .class_name = spec.class_name,
        .constraint_name = spec.row_name,
        .variable_uid = spec.uid,
        .context = context,
    };
    std::optional<double> rhs {0.0};
    bool burns = false;
    for (const auto k : window) {
      const auto& block = blocks[k];
      const auto value = cap.optval(stage.uid(), block.uid());
      if (!value) {
        rhs.reset();
        break;
      }
      *rhs += *value * block.duration() / day_hours;
      if (const auto it = burn.find(block.uid()); it != burn.end()) {
        for (const auto& [col, coef] : it->second) {
          row[col] += coef;
          burns = true;
        }
      }
    }
    if (!rhs || !burns) {
      continue;
    }
    if (slack_cost > 0.0) {
      const auto slack = lp.add_col(SparseCol {
          .lowb = 0.0,
          .cost = slack_cost,
          .cost_scale_type = ConstraintScaleType::Energy,
          .class_name = spec.class_name,
          .variable_name = spec.slack_name,
          .variable_uid = spec.uid,
          .context = context,
      });
      row[slack] = -1.0;
      out.slacks[key] = slack;
    }
    out.rows[key] = lp.add_row(std::move(row).less_equal(*rhs));
  }
  return out;
}

}  // namespace gtopt
