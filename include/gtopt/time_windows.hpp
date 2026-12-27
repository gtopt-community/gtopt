/**
 * @file      time_windows.hpp
 * @brief     Blocks of a rolling window, a calendar week or a month
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Windows of the user-constraint aggregates `sum{b in W}` / `mean{b in W}`
 * with `W` = `rolling(H)`, `week` or `month`.  Unlike `stage` and `day`,
 * these windows may span several stages of one phase (one LP), so they are
 * computed on the list of all the stages of the simulation:
 *
 *  - `rolling_window`: the H hours that end with a block;
 *  - `calendar_window`: the week (Monday 00:00 to Monday 00:00) or the
 *    calendar month that holds a block.
 *
 * Nothing is guessed: a window that needs a date, a month or an order of
 * the blocks that the stage does not give, or blocks that live in another
 * phase (another LP), is an error with the text for the user.
 * The rules per kind of stage are in `docs/user-constraints.md`,
 * "Time windows".
 *
 * `day_windows.hpp` has the days inside one stage.
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/constraint_expr.hpp>
#include <gtopt/stage_enums.hpp>

namespace gtopt
{

/// What the windows need to know of one stage.
struct WindowStage
{
  int uid {0};
  int phase {0};  ///< Stages of one phase share one LP
  StageKind kind {StageKind::LoadBlocks};
  bool point_sampling {false};  ///< Block values are samples, not intervals
  bool in_cycle_group {false};  ///< `Stage.cycle_group` is set
  double start_hour {0.0};  ///< Clock hour of the stage start
  std::optional<std::chrono::sys_days> start_date {};  ///< Day of the start
  std::optional<MonthType> month {};  ///< `Stage.month`
  double repetitions {1.0};  ///< Periods inside the stage (typical period)
  std::vector<double> hours {};  ///< Real hours of every block, in order

  /// Hours of one period (the stage itself when it does not repeat).
  [[nodiscard]] double period() const noexcept;
  /// Hours of the stage, repetitions included.
  [[nodiscard]] double duration() const noexcept
  {
    return period() * repetitions;
  }
};

/// One block of a window and its weight in the aggregate.
struct WindowBlock
{
  std::size_t stage {0};  ///< Position in the list of stages
  std::size_t block {0};  ///< Position in the stage
  double weight {0.0};  ///< Hours, or number of times, inside the window
};

/// Blocks of one window, in order of time.
struct BlockWindow
{
  std::vector<WindowBlock> blocks {};
  /// Hours of the window: H of a rolling window, else the hours covered.
  double hours {0.0};
  /// False when a part of the window is before or after the known hours.
  bool complete {true};
  /// Times that the window repeats inside the stage (typical period).
  double occurrences {1.0};
};

/// Longest window accepted by `rolling(H)` [h].
inline constexpr double max_rolling_hours = 8784.0;

/// Day named by an ISO date `YYYY-MM-DD`; nullopt when it is not one.
[[nodiscard]] std::optional<std::chrono::sys_days> parse_iso_date(
    std::string_view text) noexcept;

/// The @p window_hours hours that end with the end of a block.
///
/// `TimeAggWeight::Count`: the blocks that START less than
/// @p window_hours hours before the start of the ambient block, the
/// ambient block included, each with weight 1 (events at the start of a
/// block, such as a startup).  `Duration` / `Mean`: the hours of every
/// block inside the window, a block cut by its start with its part.
///
/// Chronological stages go back into the chronological stages before them
/// in the same phase.  A typical period wraps to its own end, as many times
/// as needed.  Load blocks have no order: an error.
[[nodiscard]] std::expected<BlockWindow, std::string> rolling_window(
    std::span<const WindowStage> stages,
    std::size_t stage,
    std::size_t block,
    double window_hours,
    TimeAggWeight weight);

/// The week or the month that holds a block, over all the stages of its
/// phase.  @p unit is `TimeWindow::Week` or `TimeWindow::Month`.
[[nodiscard]] std::expected<BlockWindow, std::string> calendar_window(
    std::span<const WindowStage> stages,
    std::size_t stage,
    std::size_t block,
    TimeWindow unit,
    TimeAggWeight weight);

}  // namespace gtopt
