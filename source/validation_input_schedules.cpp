// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      validation_input_schedules.cpp
 * @brief     Field schedules resolved for the load-time input checks
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#endif
#include <gtopt/array_index_traits.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/utils.hpp>
#include <gtopt/validation/input_schedules.hpp>
#include <gtopt/validation/input_table.hpp>

namespace gtopt::input_sched
{

namespace
{

[[nodiscard]] constexpr std::uint64_t cell_key(Uid stage, Uid block) noexcept
{
  return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(stage)) << 32U)
      | static_cast<std::uint32_t>(block);
}

}  // namespace

std::optional<BoundTable> index_table(const ArrowTable& table, bool with_cells)
{
  if (!table || !is_long_layout(table)) {
    return std::nullopt;
  }
  const auto uids = numeric_column_values(table->GetColumnByName("uid"));
  const auto values = numeric_column_values(table->GetColumnByName("value"));
  if (!uids || !values) {
    return std::nullopt;
  }
  BoundTable out;
  out.indexed = with_cells;
  // An index column: absent (empty) is fine, not numeric is not.
  const auto index_column =
      [&table](const char* name,
               bool& present) -> std::optional<std::vector<double>>
  {
    const auto col = table->GetColumnByName(name);
    present = col != nullptr;
    return present ? numeric_column_values(col)
                   : std::optional<std::vector<double>> {std::in_place};
  };
  bool has_scenario = false;
  const auto stages = index_column("stage", out.has_stage);
  const auto blocks = index_column("block", out.has_block);
  const auto scenarios = index_column("scenario", has_scenario);
  if (!stages || !blocks || !scenarios) {
    return std::nullopt;
  }
  if (has_scenario) {
    const std::unordered_set<double> distinct(scenarios->begin(),
                                              scenarios->end());
    out.scenarios = std::max<std::size_t>(distinct.size(), 1);
  }

  const std::span<const double> uid_col {*uids};
  const std::span<const double> value_col {*values};
  const std::span<const double> stage_col {*stages};
  const std::span<const double> block_col {*blocks};
  // Rows come grouped by uid in most files: keep the last uid at hand.
  std::optional<Uid> last_uid;
  BoundTable::Range* range = nullptr;
  std::unordered_map<std::uint64_t, double>* cells = nullptr;
  for (std::size_t i = 0; i < uid_col.size(); ++i) {
    // A null / NaN / fractional / out-of-int32 uid, stage or block cell is
    // skipped (the bound stays unknown) -- the schedule reader rejects
    // such a file when the LP is built.
    const auto uid = checked_integral<Uid>(uid_col[i]);
    const auto stage = stage_col.empty() ? std::optional<Uid> {0}
                                         : checked_integral<Uid>(stage_col[i]);
    const auto block = block_col.empty() ? std::optional<Uid> {0}
                                         : checked_integral<Uid>(block_col[i]);
    if (!uid || !stage || !block) {
      continue;
    }
    if (last_uid != uid) {
      last_uid = uid;
      range = &out.ranges[*uid];
      cells = with_cells ? &out.cells[*uid] : nullptr;
    }
    const double v = value_col[i];
    if (!std::isnan(v)) {
      if (range->rows == 0) {
        range->ext = Extrema {
            .min = v,
            .max = v,
        };
      } else {
        range->ext.add(v);
      }
      ++range->rows;
    }
    if (cells != nullptr && !out.ambiguous) {
      out.ambiguous = !cells->emplace(cell_key(*stage, *block), v).second;
    }
  }
  return out;
}

std::optional<double> Sched::at(const StageInfo& st,
                                std::size_t t,
                                std::size_t b) const
{
  std::optional<double> v;
  switch (kind) {
    case Kind::scalar:
      v = scalar;
      break;
    case Kind::grid:
      if (t < grid.size()) {
        const auto& row = grid[t];
        const auto idx = per_stage ? std::size_t {0} : b;
        if (idx < row.size()) {
          v = row[idx];
        }
      }
      break;
    case Kind::file: {
      const auto stage = file_has_stage ? st.uid : Uid {0};
      const auto block = (file_has_block && b < st.block_uids.size())
          ? st.block_uids[b]
          : Uid {0};
      const auto it = cells->find(cell_key(stage, block));
      v = (it != cells->end()) ? it->second : 0.0;  // sparse zero
      break;
    }
    case Kind::unset:
    case Kind::unknown:
      break;
  }
  if (v && std::isnan(*v)) {
    return std::nullopt;
  }
  return v;
}

Resolver::Resolver(const Planning& planning)
{
  const PlanningOptionsLP opts(planning.options);
  m_input_dir_ = std::string(opts.input_directory());
  m_parquet_first_ = opts.input_format() == "parquet";
  m_input_options_ = opts.input_options();
  m_max_bytes_ = opts.resource_limits().input_file_cap();
  const auto& sim = planning.simulation;
  const auto nblocks = sim.block_array.size();
  std::size_t first_phase_end = sim.stage_array.size();
  if (const auto it = std::ranges::find_if(
          sim.phase_array, [](const Phase& ph) { return ph.is_active(); });
      it != sim.phase_array.end() && it->count_stage != std::dynamic_extent)
  {
    first_phase_end = it->first_stage + it->count_stage;
  }
  for (std::size_t si = 0; si < sim.stage_array.size(); ++si) {
    const auto& stage = sim.stage_array[si];
    if (!stage.is_active()) {
      continue;
    }
    StageInfo info {
        .uid = stage.uid,
        .chronological = stage.chronological.value_or(false),
        .first_phase = si < first_phase_end,
        .cycle_grouped = stage.cycle_group.has_value(),
        .periodic = stage.is_periodic(),
        .period_hours = stage.period_hours,
        .point_sampling = stage.sampling.value_or("block") == "point",
    };
    const auto first = std::min<std::size_t>(stage.first_block, nblocks);
    const auto count = stage.count_block == std::dynamic_extent
        ? nblocks - first
        : std::min<std::size_t>(stage.count_block, nblocks - first);
    for (std::size_t i = first; i < first + count; ++i) {
      info.block_uids.push_back(sim.block_array[i].uid);
      info.durations.push_back(sim.block_array[i].duration);
    }
    m_stages_.push_back(std::move(info));
  }
  for (const auto& st : m_stages_) {
    m_num_blocks_ += st.block_uids.size();
  }
}

std::size_t Resolver::tables_read() const
{
  const std::scoped_lock lock(m_tables_mutex_);
  return m_tables_.size();
}

std::vector<std::string> Resolver::unusable_tables() const
{
  const std::scoped_lock lock(m_tables_mutex_);
  std::vector<std::string> out;
  for (const auto& [label, entry] : m_tables_) {
    const std::scoped_lock entry_lock(entry->problem_mutex);
    if (!entry->problem.empty()) {
      out.push_back(std::format("{} ({})", label, entry->problem));
    }
  }
  return out;
}

Resolver::TableEntry& Resolver::entry_of(const std::string& label)
{
  // Entries are never erased, so the references and the `cells` pointers
  // handed out stay valid for the life of the resolver.
  const std::scoped_lock lock(m_tables_mutex_);
  auto& slot = m_tables_[label];
  if (!slot) {
    slot = std::make_unique<TableEntry>();
  }
  return *slot;
}

void Resolver::resolve_file(Sched& out,
                            std::string_view owner_class,
                            Uid uid,
                            const FileSched& fsched)
{
  const auto ref = parse_file_sched_ref(owner_class, fsched);
  out.kind = Sched::Kind::unknown;
  if (unsafe_table_ref(ref.class_name, ref.field_name)) {
    // Never read outside the input directory; the table reader reports
    // the reference as an error when the LP is built.
    out.source = std::format("file {} (refused)", fsched);
    return;
  }
  const auto label = std::format("{}/{}", ref.class_name, ref.field_name);
  out.source = std::format("file {}", label);

  // Each table is read once, by the first worker that needs it; the
  // others wait on its once_flag.
  auto& entry = entry_of(label);
  std::call_once(
      entry.full_once,
      [&]
      {
        entry.full =
            load(entry,
                 build_table_path(m_input_dir_, ref.class_name, ref.field_name)
                     .string(),
                 /*with_cells=*/true);
        entry.full_done.store(true, std::memory_order_release);
      });
  if (!entry.full || entry.full->ambiguous) {
    return;
  }
  const auto& table = *entry.full;
  const auto cit = table.cells.find(ref.uid.value_or(uid));
  if (cit == table.cells.end()) {
    return;
  }
  out.kind = Sched::Kind::file;
  out.cells = &cit->second;
  out.file_has_stage = table.has_stage;
  out.file_has_block = table.has_block;
}

std::optional<Extrema> Resolver::file_extrema(std::string_view owner_class,
                                              Uid uid,
                                              const FileSched& fsched)
{
  const auto ref = parse_file_sched_ref(owner_class, fsched);
  if (unsafe_table_ref(ref.class_name, ref.field_name)) {
    return std::nullopt;
  }
  auto& entry = entry_of(std::format("{}/{}", ref.class_name, ref.field_name));
  const auto* table = &entry.full;
  if (!entry.full_done.load(std::memory_order_acquire)) {
    std::call_once(
        entry.range_once,
        [&]
        {
          entry.range = load(
              entry,
              build_table_path(m_input_dir_, ref.class_name, ref.field_name)
                  .string(),
              /*with_cells=*/false);
        });
    table = &entry.range;
  }
  if (!table->has_value()) {
    return std::nullopt;
  }
  const auto& t = **table;
  const auto it = t.ranges.find(ref.uid.value_or(uid));
  if (it == t.ranges.end() || it->second.rows == 0) {
    return std::nullopt;
  }
  auto ext = it->second.ext;
  std::size_t axis = t.has_stage ? m_stages_.size() : 1;
  if (t.has_block) {
    axis = m_num_blocks_;
  }
  if (it->second.rows < axis * t.scenarios) {
    ext.add(0.0);  // cells left out of a long table are zeros
  }
  return ext;
}

std::optional<BoundTable> Resolver::load(TableEntry& entry,
                                         const std::string& path,
                                         bool with_cells) const
{
  const auto note = [&entry](std::string_view why)
  {
    const std::scoped_lock lock(entry.problem_mutex);
    entry.problem = why;
  };
  // Every integer column of any width becomes int32 (range-checked),
  // as for the schedule reader; an out-of-range index skips the check.
  const auto table = read_validation_table(
      path, m_parquet_first_, m_max_bytes_, m_input_options_);
  if (!table) {
    SPDLOG_DEBUG("Input check: cannot read '{}': {}", path, table.error());
    note("cannot be read");
    return std::nullopt;
  }
  auto indexed = index_table(*table, with_cells);
  if (!indexed) {
    note("not a long table with numeric columns");
  } else if (indexed->ambiguous) {
    note("more than one row for the same uid, stage and block");
  }
  return indexed;
}

}  // namespace gtopt::input_sched
