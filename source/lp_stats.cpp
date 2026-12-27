/**
 * @file      lp_stats.cpp
 * @brief     Implementation of LP coefficient static analysis logging
 * @date      2026-03-16
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <format>
#include <limits>

#include <gtopt/cut_coeff_filter.hpp>
#include <gtopt/fmap.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_stats.hpp>
#include <gtopt/planning_lp.hpp>

namespace gtopt
{

namespace
{

void log_stats_line(std::string_view label, const ScenePhaseLPStats& stats)
{
  SPDLOG_INFO(
      "  {:<28s} vars={:>7} cons={:>7} "
      "|coeff| [{:.3e}, {:.3e}] ratio={:.2e} ({})",
      label,
      stats.num_vars,
      stats.num_constraints,
      stats.stats_min_abs,
      stats.stats_max_abs,
      stats.coeff_ratio(),
      stats.quality_label());

  // Print per-column details for max/min coefficients when available.
  // ColIndex is `strong::formattable`; format its underlying value via
  // `value_of()` so spdlog gets a plain int for the `col=...` slot
  // without requiring a `std::formatter<std::optional<ColIndex>>`.
  if (stats.stats_max_col) {
    if (!stats.stats_max_col_name.empty()) {
      SPDLOG_INFO("    max |coeff|={:.3e}  col={}  name={}",
                  stats.stats_max_abs,
                  stats.stats_max_col->value_of(),
                  stats.stats_max_col_name);
    } else {
      SPDLOG_INFO("    max |coeff|={:.3e}  col={}",
                  stats.stats_max_abs,
                  stats.stats_max_col->value_of());
    }
  }
  if (stats.stats_min_col) {
    if (!stats.stats_min_col_name.empty()) {
      SPDLOG_INFO("    min |coeff|={:.3e}  col={}  name={}",
                  stats.stats_min_abs,
                  stats.stats_min_col->value_of(),
                  stats.stats_min_col_name);
    } else {
      SPDLOG_INFO("    min |coeff|={:.3e}  col={}",
                  stats.stats_min_abs,
                  stats.stats_min_col->value_of());
    }
  }
  if (stats.stats_zeroed > 0) {
    SPDLOG_INFO("    zeroed by eps: {} entries", stats.stats_zeroed);
  }
}

/// Ranges of all the LPs as one line.  With more than one LP each end that
/// moves the global range names its cell.
void log_ranges_line(const std::vector<ScenePhaseLPStats>& entries)
{
  LpRanges all;
  for (const auto& e : entries) {
    if (entries.size() == 1) {
      all.merge(e.ranges);
      continue;
    }
    auto ranges = e.ranges;
    for (auto* range :
         {&ranges.matrix, &ranges.cost, &ranges.rhs, &ranges.bounds})
    {
      for (auto* end : {&range->min, &range->max}) {
        end->where += std::format(" s{} p{}", e.scene_uid, e.phase_uid);
      }
    }
    all.merge(ranges);
  }
  if (!all.empty()) {
    SPDLOG_INFO("  LP ranges (scaled, as solved): {}", format_lp_ranges(all));
  }
}

}  // namespace

std::string format_lp_ranges(const LpRanges& ranges)
{
  std::string out;
  const auto add = [&out](std::string_view what, const LpRange& range)
  {
    if (range.empty()) {
      return;
    }
    out += std::format("{}{} {:.1e} ({}) to {:.1e} ({})",
                       out.empty() ? "" : "; ",
                       what,
                       range.min.value,
                       range.min.where,
                       range.max.value,
                       range.max.where);
  };
  add("matrix", ranges.matrix);
  add("cost", ranges.cost);
  add("rhs", ranges.rhs);
  add("bounds", ranges.bounds);
  return out;
}

void log_lp_stats_summary(const std::vector<ScenePhaseLPStats>& entries,
                          double ratio_threshold)
{
  if (entries.empty()) {
    return;
  }

  // Compute global aggregate.
  ScenePhaseLPStats global {};
  global.stats_min_abs = std::numeric_limits<double>::max();
  for (const auto& e : entries) {
    global.num_vars += e.num_vars;
    global.num_constraints += e.num_constraints;
    global.stats_nnz += e.stats_nnz;
    global.stats_zeroed += e.stats_zeroed;
    global.stats_max_abs = std::max(global.stats_max_abs, e.stats_max_abs);
    if (e.stats_nnz > 0 && e.stats_min_col) {
      if (e.stats_min_abs < global.stats_min_abs) {
        global.stats_min_abs = e.stats_min_abs;
        global.stats_min_col = e.stats_min_col;
        global.stats_min_col_name = e.stats_min_col_name;
      }
    }
    if (e.stats_max_abs > global.stats_max_abs && e.stats_max_col) {
      global.stats_max_col = e.stats_max_col;
      global.stats_max_col_name = e.stats_max_col_name;
    }
  }

  // P0-4 — when nothing was accumulated (e.g. under --low-memory=compress,
  // or any path that bypasses the flatten() stats scan), every entry has
  // `stats_nnz == 0` and the sentinel `stats_min_abs = DBL_MAX` has never
  // been overwritten.  Report "unavailable" instead of printing garbage.
  if (global.stats_nnz == 0) {
    SPDLOG_INFO(
        "  LP coefficient analysis: {} LP(s), stats unavailable "
        "(compute_stats disabled or low-memory path)",
        entries.size());
    return;
  }

  // If the global ratio is within the threshold, emit a one-liner.
  // Split into a (with-zeroed / without-zeroed) pair of `spdlog::info`
  // calls so the format pattern + args reach spdlog directly — when
  // info is filtered out (e.g. `--log-level=warn`) the format work is
  // skipped entirely.  Pre-building the message via `std::format` and
  // passing it as a `std::string` defeats spdlog's lazy formatting.
  if (global.coeff_ratio() <= ratio_threshold) {
    if (global.stats_zeroed > 0) {
      SPDLOG_INFO(
          "  LP coefficient analysis: {} LP(s), "
          "global |coeff| [{:.3e}, {:.3e}], ratio={:.2e} ({}), zeroed={}",
          entries.size(),
          global.stats_min_abs,
          global.stats_max_abs,
          global.coeff_ratio(),
          global.quality_label(),
          global.stats_zeroed);
    } else {
      SPDLOG_INFO(
          "  LP coefficient analysis: {} LP(s), "
          "global |coeff| [{:.3e}, {:.3e}], ratio={:.2e} ({})",
          entries.size(),
          global.stats_min_abs,
          global.stats_max_abs,
          global.coeff_ratio(),
          global.quality_label());
    }
    log_ranges_line(entries);
    return;
  }

  // Show global summary + worst-case entry only (not all 51 phases).
  // Same lazy-format split as above.
  if (global.stats_zeroed > 0) {
    SPDLOG_INFO(
        "  LP coefficient analysis: {} LP(s), "
        "global |coeff| [{:.3e}, {:.3e}], ratio={:.2e} ({}) — "
        "exceeds threshold {:.0e}, zeroed={}",
        entries.size(),
        global.stats_min_abs,
        global.stats_max_abs,
        global.coeff_ratio(),
        global.quality_label(),
        ratio_threshold,
        global.stats_zeroed);
  } else {
    SPDLOG_INFO(
        "  LP coefficient analysis: {} LP(s), "
        "global |coeff| [{:.3e}, {:.3e}], ratio={:.2e} ({}) — "
        "exceeds threshold {:.0e}",
        entries.size(),
        global.stats_min_abs,
        global.stats_max_abs,
        global.coeff_ratio(),
        global.quality_label(),
        ratio_threshold);
  }
  log_ranges_line(entries);

  // Show only the worst-case scene/phase.
  const auto& worst =
      *std::ranges::max_element(entries, {}, &ScenePhaseLPStats::coeff_ratio);
  log_stats_line(
      std::format("worst: scene {} phase {}", worst.scene_uid, worst.phase_uid),
      worst);

  // Per-row-type breakdown: aggregate across all scenes/phases.
  // Collect per-type stats from the first entry that has them (all
  // scene/phase LPs share the same constraint structure, so any entry
  // suffices for type classification).
  //
  // Key is `std::string_view` (not owning) —
  // `entries[i].row_type_stats[j].type` outlives this function, so the
  // views stay valid throughout the aggregate / sort / log walk.
  //
  // `gtopt::flat_map` (sorted contiguous storage) is preferred over
  // `std::unordered_map` here: the working set is small (~12-15 keys —
  // see `extract_row_type` in `linear_problem.cpp` for the truncation
  // behavior), iteration is hot (we walk the whole map to sort by
  // ratio), and insertion is cold (called once per `--stats` summary).
  // Cache locality + smaller per-entry overhead beats hash-table
  // indirection at this size.
  flat_map<std::string_view, RowTypeStats> type_map;
  // 32 is a tight upper-bound on distinct constraint types
  // (`extract_row_type` keys: balance/emission/cycle/flow/loss/target/
  // storage/elastic/scut/fcut/bcut/ecut/mcut/aperture/share/cut/...).
  map_reserve(type_map, 32);
  for (const auto& entry : entries) {
    for (const auto& rts : entry.row_type_stats) {
      auto& acc = type_map[rts.type];
      if (acc.type.empty()) {
        acc.type = rts.type;
      }
      acc.count += rts.count;
      acc.nnz += rts.nnz;
      acc.max_abs = std::max(acc.max_abs, rts.max_abs);
      if (rts.nnz > 0 && rts.min_abs < acc.min_abs) {
        acc.min_abs = rts.min_abs;
      }
    }
  }

  if (!type_map.empty()) {
    // Sort by ratio descending.
    std::vector<RowTypeStats> sorted_types;
    sorted_types.reserve(type_map.size());
    // `auto&&` — `gtopt::flat_map` (std::flat_map under GCC 15) yields a
    // proxy `pair<key&, value&>` temporary, so a plain `auto&` lvalue
    // reference would not bind.
    for (auto&& [_, v] : type_map) {
      sorted_types.push_back(std::move(v));
    }
    std::ranges::sort(sorted_types,
                      [](const RowTypeStats& a, const RowTypeStats& b)
                      { return a.coeff_ratio() > b.coeff_ratio(); });

    SPDLOG_INFO("  Per-row-type coefficient breakdown:");
    for (const auto& rts : sorted_types) {
      SPDLOG_INFO(
          "    {:<12s} rows={:>6} nnz={:>8} "
          "|coeff| [{:.3e}, {:.3e}] ratio={:.2e}",
          rts.type,
          rts.count,
          rts.nnz,
          rts.min_abs,
          rts.max_abs,
          rts.coeff_ratio());
    }
  }
}

void log_cut_coefficient_stats(const PlanningLP& planning_lp,
                               std::string_view what)
{
  CutRawCoeffStats cuts;
  CutCoeffFilterTotals filter;
  double base_min = std::numeric_limits<double>::max();
  double base_max = 0.0;
  std::size_t num_lps = 0;
  for (const auto& phase_systems : planning_lp.systems()) {
    for (const auto& system_lp : phase_systems) {
      const auto& li = system_lp.linear_interface();
      if (li.lp_stats_nnz() > 0) {
        base_min = std::min(base_min, li.lp_stats_min_abs());
        base_max = std::max(base_max, li.lp_stats_max_abs());
      }
      if (li.active_cuts_size() == 0) {
        continue;
      }
      ++num_lps;
      cuts.merge(li.cut_rows_raw_stats());
      filter.merge(li.cut_filter_totals());
    }
  }
  if (num_lps == 0 || cuts.nnz == 0) {
    return;
  }
  const auto quality = [](double ratio)
  {
    if (ratio <= 1e3) {
      return "excellent";
    }
    if (ratio <= 1e5) {
      return "good";
    }
    if (ratio <= 1e7) {
      return "fair";
    }
    return "poor";
  };
  const double gmin = std::min(base_min, cuts.min_abs);
  const double gmax = std::max(base_max, cuts.max_abs);
  const double gratio = gmin > 0.0 ? gmax / gmin : 1.0;
  SPDLOG_INFO(
      "  LP coefficient analysis with {}: {} cut row(s) in {} LP(s), cut "
      "|coeff| [{:.3e}, {:.3e}] (worst row ratio {:.2e}); global |coeff| "
      "[{:.3e}, {:.3e}], ratio={:.2e} ({})",
      what,
      cuts.rows,
      num_lps,
      cuts.min_abs,
      cuts.max_abs,
      cuts.max_row_ratio,
      gmin,
      gmax,
      gratio,
      quality(gratio));
  if (filter.rows > 0) {
    SPDLOG_INFO(
        "  cut coefficient filter ({}): {} of {} row(s) changed, {} term(s) "
        "dropped (abs {}, rel {}, LP-raw {}, plain {}), {} tiny kept "
        "(unbounded/fixed column); worst rhs relaxation {:.3e} (row units, "
        "USD for optimality cuts)",
        what,
        filter.rows_changed,
        filter.rows,
        filter.dropped(),
        filter.dropped_abs,
        filter.dropped_rel,
        filter.dropped_raw,
        filter.dropped_unsafe,
        filter.kept_unbounded,
        filter.max_loosening);
  }
}

}  // namespace gtopt
