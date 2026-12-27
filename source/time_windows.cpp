/**
 * @file      time_windows.cpp
 * @brief     Blocks of a rolling window, a calendar week or a month
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <functional>
#include <iterator>
#include <memory>
#include <numeric>
#include <ranges>
#include <utility>

#include <gtopt/cell_partition.hpp>
#include <gtopt/time_windows.hpp>

namespace gtopt
{

namespace
{

constexpr double tw_tol = 1e-6;  ///< [h]
constexpr double tw_day = 24.0;
constexpr double tw_week = 168.0;
/// Hours of the shortest and of the longest month.
constexpr double tw_month_min = 28.0 * tw_day;
constexpr double tw_month_max = 31.0 * tw_day;

/// Hours since 1970-01-01 00:00 of the start of a dated stage.
[[nodiscard]] double tw_start(const WindowStage& stage)
{
  const auto days = stage.start_date.value_or(std::chrono::sys_days {})
                        .time_since_epoch()
                        .count();
  return (static_cast<double>(days) * tw_day) + clock_of_day(stage.start_hour);
}

/// Name of one week or month: its bounds when it is dated, else only the
/// month of the year.
struct TwKey
{
  std::optional<double> begin {};  ///< Hours since 1970-01-01
  std::optional<double> end {};
  unsigned month {0};  ///< 0 for a week

  /// Same window; an undated month matches the same month of any year.
  [[nodiscard]] bool same(const TwKey& other) const
  {
    if (month != other.month) {
      return false;
    }
    return !begin || !other.begin || std::abs(*begin - *other.begin) < tw_tol;
  }
};

/// Part of one stage in one window.
struct TwSlice
{
  std::optional<TwKey> key {};  ///< Unset: a window of the stage alone
  std::vector<std::size_t> blocks {};
  double hours_factor {1.0};  ///< Weight of an hour of a block
  double count_factor {1.0};  ///< Weight of an event of a block
  double occurrences {1.0};
  std::optional<double> begin {};  ///< Hours since 1970-01-01, when dated
  std::optional<double> end {};
};

using TwSlices = std::expected<std::vector<TwSlice>, std::string>;

[[nodiscard]] TwKey tw_key_at(double hour, TimeWindow unit)
{
  using namespace std::chrono;
  const auto days_since = static_cast<int>(std::floor(hour / tw_day));
  const sys_days day {days {days_since}};
  if (unit == TimeWindow::Week) {
    const auto monday = day - (weekday {day} - Monday);
    const auto begin =
        static_cast<double>(monday.time_since_epoch().count()) * tw_day;
    return TwKey {
        .begin = begin,
        .end = begin + tw_week,
    };
  }
  const year_month_day ymd {day};
  const sys_days first {ymd.year() / ymd.month() / 1};
  const sys_days last {ymd.year() / ymd.month() / std::chrono::last};
  return TwKey {
      .begin = static_cast<double>(first.time_since_epoch().count()) * tw_day,
      .end = static_cast<double>(last.time_since_epoch().count() + 1) * tw_day,
      .month = static_cast<unsigned>(ymd.month()),
  };
}

[[nodiscard]] std::vector<std::size_t> tw_all_blocks(const WindowStage& stage)
{
  std::vector<std::size_t> all(stage.hours.size());
  std::ranges::iota(all, std::size_t {0});
  return all;
}

/// The whole stage as one part of a window.
[[nodiscard]] TwSlice tw_whole_stage(const WindowStage& stage, TwKey key)
{
  TwSlice slice {
      .key = key,
      .blocks = tw_all_blocks(stage),
      .hours_factor = stage.repetitions,
      .count_factor = stage.repetitions,
  };
  if (stage.start_date) {
    slice.begin = tw_start(stage);
    slice.end = tw_start(stage) + stage.duration();
  }
  return slice;
}

/// Key of the window that holds the whole dated stage, if there is one.
[[nodiscard]] std::optional<TwKey> tw_holding_key(const WindowStage& stage,
                                                  TimeWindow unit)
{
  if (!stage.start_date) {
    return std::nullopt;
  }
  const double begin = tw_start(stage);
  const auto key = tw_key_at(begin, unit);
  if (begin + stage.duration() > key.end.value_or(begin) + tw_tol) {
    return std::nullopt;
  }
  return key;
}

/// Blocks of a dated chronological stage: each one joins the window that
/// holds its midpoint, as the days of `day_windows.hpp`.
[[nodiscard]] std::vector<TwSlice> tw_split_dated(const WindowStage& stage,
                                                  TimeWindow unit)
{
  std::vector<TwSlice> slices;
  double begin = tw_start(stage);
  for (std::size_t k = 0; k < stage.hours.size(); ++k) {
    const double end = begin + stage.hours[k];
    const auto key = tw_key_at((0.5 * (begin + end)) + tw_tol, unit);
    const bool same_window = !slices.empty()
        && slices.back()
               .key.transform([&](const auto& last) { return last.same(key); })
               .value_or(false);
    if (!same_window) {
      slices.push_back(TwSlice {
          .key = key,
          .begin = begin,
      });
    }
    slices.back().blocks.push_back(k);
    slices.back().end = end;
    begin = end;
  }
  return slices;
}

[[nodiscard]] TwSlices tw_week_slices(const WindowStage& stage)
{
  if (stage.kind == StageKind::Chronological) {
    if (!stage.start_date) {
      return std::unexpected(std::format(
          "`week` needs the date of stage uid={}: set Stage.start_date "
          "(\"YYYY-MM-DD\"); a week starts on Monday at 00:00",
          stage.uid));
    }
    return tw_split_dated(stage, TimeWindow::Week);
  }
  if (const auto key = tw_holding_key(stage, TimeWindow::Week)) {
    return std::vector {
        tw_whole_stage(stage, *key),
    };
  }
  if (stage.kind == StageKind::LoadBlocks) {
    return std::unexpected(std::format(
        "`week` has no meaning on stage uid={}: its load blocks have no "
        "order and the stage is not inside one dated week.  Restrict the "
        "constraint (`for(stage in chronological)`) or use `month` / "
        "`stage` there",
        stage.uid));
  }
  // A typical day or week that repeats: the typical week of the stage.
  const double period = stage.period();
  const double times = period > 0.0 ? tw_week / period : 0.0;
  if (stage.in_cycle_group || times < 1.0 - tw_tol
      || std::abs(times - std::round(times)) > tw_tol
      || stage.duration() < tw_week - tw_tol)
  {
    return std::unexpected(std::format(
        "`week` is not defined on the typical period of stage uid={} "
        "(period {} h, stage {} h{}): a week must be a whole number of "
        "periods, the stage must last a week and may not be in a "
        "cycle_group; otherwise set Stage.start_date on stages inside one "
        "week",
        stage.uid,
        period,
        stage.duration(),
        stage.in_cycle_group ? ", in a cycle_group" : ""));
  }
  return std::vector {
      TwSlice {
          .blocks = tw_all_blocks(stage),
          .hours_factor = times,
          .count_factor = times,
          .occurrences = stage.duration() / tw_week,
      },
  };
}

[[nodiscard]] TwSlices tw_month_slices(const WindowStage& stage)
{
  const bool ordered = stage.kind == StageKind::Chronological;
  if (ordered && stage.start_date) {
    return tw_split_dated(stage, TimeWindow::Month);
  }
  auto key = tw_holding_key(stage, TimeWindow::Month);
  if (stage.month) {
    const auto month = static_cast<unsigned>(*stage.month);
    if (!key || key->month != month) {
      key = TwKey {
          .month = month,
      };
    }
  }
  if (!key) {
    return std::unexpected(std::format(
        "`month` needs the month of stage uid={}: set Stage.month, or "
        "Stage.start_date (\"YYYY-MM-DD\") on a stage inside one month",
        stage.uid));
  }
  return std::vector {
      tw_whole_stage(stage, *key),
  };
}

[[nodiscard]] TwSlices tw_slices(const WindowStage& stage, TimeWindow unit)
{
  return unit == TimeWindow::Week ? tw_week_slices(stage)
                                  : tw_month_slices(stage);
}

/// Why @p stage has no hours to put in a window, if so.
[[nodiscard]] std::optional<std::string> tw_unordered(const WindowStage& stage)
{
  if (!(stage.period() > tw_tol)) {
    return std::format("stage uid={} has no hours for a time window",
                       stage.uid);
  }
  if (stage.point_sampling) {
    return std::format(
        "time windows are not available on stage uid={}: with sampling = "
        "\"point\" its blocks are samples, not intervals of time",
        stage.uid);
  }
  if (stage.kind == StageKind::Chronological
      && std::abs(stage.repetitions - 1.0) > tw_tol)
  {
    return std::format(
        "time windows are not available on stage uid={}: period_hours says "
        "that its hours repeat but periodic = false",
        stage.uid);
  }
  return std::nullopt;
}

[[nodiscard]] std::string tw_other_phase(std::string_view window,
                                         const WindowStage& stage,
                                         const WindowStage& other)
{
  return std::format(
      "the `{}` window of stage uid={} reaches stage uid={}, which is in "
      "another phase (another LP).  Put both stages in one phase, restrict "
      "the constraint with for(...) to the blocks whose window stays inside "
      "the phase, or carry the running total in a state: a `block_state` "
      "decision variable or a VolumeRight (docs/user-constraints.md, "
      "\"Time windows\")",
      window,
      stage.uid,
      other.uid);
}

/// Whether the hours of @p next follow those of @p prev.  Without both
/// dates the stages are taken as consecutive, as `<attr>_prev` does.
[[nodiscard]] bool tw_follows(const WindowStage& prev, const WindowStage& next)
{
  return !prev.start_date || !next.start_date
      || std::abs(tw_start(prev) + prev.duration() - tw_start(next)) < tw_tol;
}

/// Length of [lo, hi] inside (from, to].
[[nodiscard]] double tw_overlap(double lo, double hi, double from, double to)
{
  const double length = std::min(hi, to) - std::max(lo, from);
  return length > tw_tol ? length : 0.0;
}

}  // namespace

double WindowStage::period() const noexcept
{
  return std::accumulate(hours.begin(), hours.end(), 0.0, std::plus<> {});
}

std::optional<std::chrono::sys_days> parse_iso_date(
    std::string_view text) noexcept
{
  constexpr std::size_t iso_size = 10;
  if (text.size() != iso_size || text[4] != '-' || text[7] != '-') {
    return std::nullopt;
  }
  const auto number = [](std::string_view digits) -> std::optional<int>
  {
    if (!std::ranges::all_of(digits,
                             [](char c) { return c >= '0' && c <= '9'; }))
    {
      return std::nullopt;
    }
    return std::ranges::fold_left(
        digits, 0, [](int value, char c) { return (10 * value) + (c - '0'); });
  };
  const auto year = number(text.substr(0, 4));
  const auto month = number(text.substr(5, 2));
  const auto day = number(text.substr(8, 2));
  if (!year || !month || !day) {
    return std::nullopt;
  }
  const std::chrono::year_month_day ymd {
      std::chrono::year {*year},
      std::chrono::month {static_cast<unsigned>(*month)},
      std::chrono::day {static_cast<unsigned>(*day)},
  };
  if (!ymd.ok()) {
    return std::nullopt;
  }
  return std::chrono::sys_days {ymd};
}

std::expected<BlockWindow, std::string> rolling_window(
    std::span<const WindowStage> stages,
    std::size_t stage,
    std::size_t block,
    double window_hours,
    TimeAggWeight weight)
{
  const auto& own = stages[stage];
  if (own.kind == StageKind::LoadBlocks) {
    return std::unexpected(std::format(
        "`rolling({})` has no meaning on stage uid={}: its load blocks have "
        "no order.  Restrict the constraint, e.g. "
        "`for(stage in chronological)`",
        window_hours,
        own.uid));
  }
  if (auto error = tw_unordered(own)) {
    return std::unexpected(std::move(*error));
  }

  // Times from the start of the stage.  An event happens at the start of a
  // block, so a count looks back from the start of the ambient block; an
  // integral looks back from its end.
  const bool count = weight == TimeAggWeight::Count;
  const double begin =
      std::accumulate(own.hours.begin(),
                      own.hours.begin() + static_cast<std::ptrdiff_t>(block),
                      0.0,
                      std::plus<> {});
  const double to = count ? begin : begin + own.hours[block];
  const double from = to - window_hours;

  BlockWindow window {
      .hours = window_hours,
  };
  // Blocks in reverse order of time, turned around at the end.
  const auto take = [&](std::size_t s, double stage_begin, std::size_t blocks)
  {
    const auto& hours = stages[s].hours;
    double end = stage_begin
        + std::accumulate(hours.begin(),
                          hours.begin() + static_cast<std::ptrdiff_t>(blocks),
                          0.0,
                          std::plus<> {});
    for (std::size_t k = blocks; k-- > 0;) {
      const double start = end - hours[k];
      const double starts_inside = start > from + tw_tol ? 1.0 : 0.0;
      const double in_window =
          count ? starts_inside : tw_overlap(start, end, from, to);
      if (in_window > 0.0) {
        window.blocks.push_back({
            .stage = s,
            .block = k,
            .weight = in_window,
        });
      }
      end = start;
    }
  };

  take(stage, 0.0, block + 1);
  double known_from = 0.0;
  std::size_t s = stage;
  while (from < known_from - tw_tol) {
    if (own.kind == StageKind::TypicalPeriod) {
      known_from -= own.period();
      take(stage, known_from, own.hours.size());
      continue;
    }
    // Hours before the first chronological stage are not known.
    const bool known = s > 0 && stages[s - 1].kind == StageKind::Chronological
        && !tw_unordered(stages[s - 1]) && tw_follows(stages[s - 1], stages[s]);
    // The block before starts outside a count window: nothing is missing.
    // Unknown blocks are taken as long as the first known one.
    const double before =
        known ? stages[s - 1].hours.back() : stages[s].hours.front();
    if (count && known_from - before <= from + tw_tol) {
      break;
    }
    if (!known) {
      window.complete = false;
      break;
    }
    --s;
    if (stages[s].phase != own.phase) {
      return std::unexpected(tw_other_phase(
          std::format("rolling({})", window_hours), own, stages[s]));
    }
    known_from -= stages[s].period();
    take(s, known_from, stages[s].hours.size());
  }

  std::ranges::reverse(window.blocks);
  if (own.kind == StageKind::TypicalPeriod) {
    // A block met in several repetitions has one entry with the total.
    std::ranges::stable_sort(window.blocks, {}, &WindowBlock::block);
    std::vector<WindowBlock> merged;
    for (const auto& b : window.blocks) {
      if (!merged.empty() && merged.back().block == b.block) {
        merged.back().weight += b.weight;
      } else {
        merged.push_back(b);
      }
    }
    window.blocks = std::move(merged);
  }
  return window;
}

std::expected<BlockWindow, std::string> calendar_window(
    std::span<const WindowStage> stages,
    std::size_t stage,
    std::size_t block,
    TimeWindow unit,
    TimeAggWeight weight)
{
  const auto& own = stages[stage];
  if (auto error = tw_unordered(own)) {
    return std::unexpected(std::move(*error));
  }
  const auto name = time_window_name(unit);
  const auto own_slices = tw_slices(own, unit);
  if (!own_slices) {
    return std::unexpected(own_slices.error());
  }
  const auto own_it =
      std::ranges::find_if(*own_slices,
                           [block](const TwSlice& s)
                           { return std::ranges::contains(s.blocks, block); });
  if (own_it == own_slices->end()) {
    return std::unexpected(std::format(
        "`{}`: stage uid={} has no block {}", name, own.uid, block));
  }

  // Parts of the window, one per stage, in order of time.
  std::vector<std::pair<std::size_t, TwSlice>> parts {
      {stage, *own_it},
  };
  bool other_before = false;
  bool other_after = false;

  // Part of the neighbour stage @p s in the window: true = joined and the
  // window may go on beyond that stage.
  const auto join = [&](std::size_t s,
                        bool before) -> std::expected<bool, std::string>
  {
    const auto& other = stages[s];
    if (unit == TimeWindow::Week && other.kind != StageKind::Chronological
        && !tw_holding_key(other, unit))
    {
      return false;  // no dates there: the known hours end here
    }
    const auto slices = tw_slices(other, unit);
    if (!slices) {
      return std::unexpected(slices.error());
    }
    if (slices->empty()) {
      return false;
    }
    const auto& slice = before ? slices->back() : slices->front();
    const auto& edge = before ? parts.front().second : parts.back().second;
    if (!slice.key->same(*edge.key)) {
      (before ? other_before : other_after) = true;
      return false;
    }
    if (other.phase != own.phase) {
      return std::unexpected(tw_other_phase(name, own, other));
    }
    if (auto error = tw_unordered(other)) {
      return std::unexpected(std::move(*error));
    }
    parts.emplace(before ? parts.begin() : parts.end(), s, slice);
    return slices->size() == 1;
  };

  if (own_it->key) {
    const auto reaches_begin = [&]
    {
      const auto& edge = parts.front().second;
      return edge.begin && edge.key->begin
          && *edge.begin <= *edge.key->begin + tw_tol;
    };
    const auto reaches_end = [&]
    {
      const auto& edge = parts.back().second;
      return edge.end && edge.key->end && *edge.end >= *edge.key->end - tw_tol;
    };
    if (own_it == own_slices->begin()) {
      for (std::size_t s = stage; s > 0 && !reaches_begin(); --s) {
        const auto more = join(s - 1, /*before=*/true);
        if (!more) {
          return std::unexpected(more.error());
        }
        if (!*more) {
          break;
        }
      }
    }
    if (std::next(own_it) == own_slices->end()) {
      for (std::size_t s = stage + 1; s < stages.size() && !reaches_end(); ++s)
      {
        const auto more = join(s, /*before=*/false);
        if (!more) {
          return std::unexpected(more.error());
        }
        if (!*more) {
          break;
        }
      }
    }

    // A month without dates is complete when another month is next to it,
    // or when it has the hours of a month at the edge of the horizon.
    double covered = 0.0;
    for (const auto& [s, slice] : parts) {
      for (const auto k : slice.blocks) {
        covered += stages[s].hours[k] * slice.hours_factor;
      }
    }
    const bool month = unit == TimeWindow::Month;
    if (month && covered > tw_month_max + tw_tol) {
      return std::unexpected(std::format(
          "`month` window of stage uid={}: the stages of this month last {} h, "
          "more than one month.  Set Stage.start_date to tell the years "
          "apart, or use `stage`",
          own.uid,
          covered));
    }
    const auto full_month =
        [&](const std::pair<std::size_t, TwSlice>& edge, bool other_month)
    {
      const auto& s = stages[edge.first];
      const bool dated =
          s.kind == StageKind::Chronological && edge.second.begin.has_value();
      return month && !dated
          && (other_month || covered >= tw_month_min - tw_tol);
    };
    const auto& front = parts.front();
    const bool front_dated = front.second.begin.has_value() && front.second.key
        && front.second.key->begin.has_value();
    const bool begin_ok =
        reaches_begin() || (!front_dated && full_month(front, other_before));
    const bool end_ok = reaches_end() || full_month(parts.back(), other_after);
    // Dated chronological stages may leave a gap inside the window.
    bool no_gap = true;
    for (std::size_t i = 1; i < parts.size(); ++i) {
      const auto& end = parts[i - 1].second.end;
      const auto& begin = parts[i].second.begin;
      no_gap = no_gap && (!end || !begin || std::abs(*end - *begin) < tw_tol);
    }
    BlockWindow window {
        .hours = covered,
        .complete = begin_ok && end_ok && no_gap,
    };
    for (const auto& [s, slice] : parts) {
      if (weight == TimeAggWeight::Count
          && stages[s].kind == StageKind::LoadBlocks)
      {
        return std::unexpected(std::format(
            "an unweighted `sum{{b in {}}}` counts events, and the load "
            "blocks of stage uid={} have no order to count them: write "
            "`dur[b] * ...` or `mean{{b in {}}}`",
            name,
            stages[s].uid,
            name));
      }
      for (const auto k : slice.blocks) {
        window.blocks.push_back({
            .stage = s,
            .block = k,
            .weight = weight == TimeAggWeight::Count
                ? slice.count_factor
                : stages[s].hours[k] * slice.hours_factor,
        });
      }
    }
    return window;
  }

  // The typical week of a stage that repeats it.
  BlockWindow window {
      .hours = tw_week,
      .occurrences = own_it->occurrences,
  };
  for (const auto k : own_it->blocks) {
    window.blocks.push_back({
        .stage = stage,
        .block = k,
        .weight = weight == TimeAggWeight::Count
            ? own_it->count_factor
            : own.hours[k] * own_it->hours_factor,
    });
  }
  return window;
}

}  // namespace gtopt
