/**
 * @file      day_windows.hpp
 * @brief     Blocks of each day of a stage, for limits that hold per day
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A daily limit (`Fuel.max_offtake_day`, `ReservoirDischargeLimit` with
 * `period = "day"`) writes one row per window returned here:
 *
 *  - `chronological` stage: one window per day.  The day starts at the
 *    clock hour `day_start` (6 for a gas day) and the stage at
 *    `Stage.start_hour`, so the first and the last window may be shorter
 *    than 24 h;
 *  - `typical_period` stage: one window per day of the period.  The day
 *    wraps from the end of the period to its start, so a typical day is
 *    one window (the mean of the stage) for every `day_start`, and a
 *    typical week has 7.  A period that is not a whole number of days is
 *    one window;
 *  - `load_blocks` stage: the blocks have no hour, one window with the
 *    whole stage (the mean day of the stage).
 *
 * A block joins the day that holds its midpoint, as in
 * `cell_partition.hpp`.
 */

#pragma once

#include <cmath>
#include <cstddef>
#include <functional>
#include <numeric>
#include <span>
#include <utility>
#include <vector>

#include <gtopt/cell_partition.hpp>
#include <gtopt/constraint_expr.hpp>

namespace gtopt
{

/// Positions (in the stage, ascending) of the blocks of one day.
using DayWindow = std::vector<std::size_t>;

/// Windows of a stage whose blocks last @p hours real hours each.
/// @param hours Real duration of every block [h], in stage order
/// @param start_hour Clock time of the stage start [h]
/// @param day_start Clock time at which a day starts [h]
/// @param kind Kind of the stage
/// Every block is in exactly one window and no window is empty.
[[nodiscard]] inline std::vector<DayWindow> day_windows(
    std::span<const double> hours,
    double start_hour,
    double day_start,
    StageKind kind)
{
  constexpr double day_hours = 24.0;
  constexpr double tol = 1e-9;

  std::vector<DayWindow> windows;
  if (hours.empty()) {
    return windows;
  }

  const double period =
      std::accumulate(hours.begin(), hours.end(), 0.0, std::plus<> {});
  const double days = period / day_hours;
  const bool periodic = kind == StageKind::TypicalPeriod;
  const bool whole_days =
      days >= 1.0 - tol && std::abs(days - std::round(days)) <= tol;

  if (kind == StageKind::LoadBlocks || (periodic && !whole_days)) {
    DayWindow all(hours.size());
    std::ranges::iota(all, std::size_t {0});
    windows.push_back(std::move(all));
    return windows;
  }

  const double offset = clock_of_day(start_hour) - clock_of_day(day_start);
  const auto ndays = static_cast<long>(std::round(days));
  std::vector<long> day_of_window;
  double elapsed = 0.0;
  for (std::size_t k = 0; k < hours.size(); ++k) {
    const double mid = offset + elapsed + (0.5 * hours[k]);
    elapsed += hours[k];
    auto day = static_cast<long>(std::floor((mid / day_hours) + tol));
    if (periodic) {
      day = ((day % ndays) + ndays) % ndays;
    }
    // Days are consecutive; on a periodic stage only the first window can
    // come back, at the end of the period.
    if (!windows.empty() && day_of_window.back() == day) {
      windows.back().push_back(k);
    } else if (!windows.empty() && periodic && day_of_window.front() == day) {
      windows.front().push_back(k);
    } else {
      windows.push_back({
          k,
      });
      day_of_window.push_back(day);
    }
  }
  return windows;
}

/// Windows of an LP stage (`StageLP`), see the overload above.
template<typename Stage>
[[nodiscard]] std::vector<DayWindow> day_windows(const Stage& stage,
                                                 double day_start)
{
  std::vector<double> hours;
  hours.reserve(stage.blocks().size());
  for (const auto& block : stage.blocks()) {
    hours.push_back(stage.real_duration(block));
  }
  return day_windows(
      hours,
      stage.start_hour(),
      day_start,
      stage_kind_of(stage.is_chronological(), stage.is_periodic()));
}

}  // namespace gtopt
