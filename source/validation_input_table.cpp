// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      validation_input_table.cpp
 * @brief     Long-layout input tables for load-time validation checks
 * @date      2026-12-16
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <stdexcept>
#include <string>
#include <utility>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#endif
#include <gtopt/array_index_traits.hpp>
#include <gtopt/arrow_input_guards.hpp>
#include <gtopt/utils.hpp>
#include <gtopt/validation/input_table.hpp>

namespace gtopt
{

auto read_validation_table(const std::filesystem::path& path,
                           bool parquet_first,
                           std::optional<std::uint64_t> max_bytes,
                           const InputOptions& input_options)
    -> std::expected<ArrowTable, std::string>
{
  auto table = parquet_first
      ? parquet_read_table(path, {}, max_bytes)
      : csv_read_table(path, {}, max_bytes, input_options);
  if (!table) {
    auto other = parquet_first
        ? csv_read_table(path, {}, max_bytes, input_options)
        : parquet_read_table(path, {}, max_bytes);
    if (!other) {
      return std::unexpected(table.error());
    }
    table = std::move(other);
  }
  try {
    return normalize_integer_columns_to_int32(*table, path.string());
  } catch (const std::runtime_error& e) {
    return std::unexpected(std::string {e.what()});
  }
}

auto numeric_column_values(const ArrowChunkedArray& col)
    -> std::optional<std::vector<double>>
{
  if (!col) {
    return std::nullopt;
  }
  std::vector<double> out;
  out.reserve(static_cast<std::size_t>(col->length()));
#if GTOPT_USE_ARROW
  const auto append = [&out]<typename ArrayT>(const arrow::Array& chunk)
  {
    const auto& arr = static_cast<const ArrayT&>(chunk);
    for (int64_t i = 0; i < arr.length(); ++i) {
      out.push_back(arr.IsNull(i) ? std::nan("")
                                  : static_cast<double>(arr.Value(i)));
    }
  };
  for (const auto& chunk : col->chunks()) {
    switch (chunk->type_id()) {
      case arrow::Type::INT32:
        append.operator()<arrow::Int32Array>(*chunk);
        break;
      case arrow::Type::FLOAT:
        append.operator()<arrow::FloatArray>(*chunk);
        break;
      case arrow::Type::DOUBLE:
        append.operator()<arrow::DoubleArray>(*chunk);
        break;
      default:
        return std::nullopt;
    }
  }
#else
  const auto append = [&out]<typename ArrayT>(const ColumnArray& chunk)
  {
    const auto& arr = static_cast<const ArrayT&>(chunk);
    for (int64_t i = 0; i < arr.length(); ++i) {
      out.push_back(arr.is_null(i) ? std::nan("")
                                   : static_cast<double>(arr.value(i)));
    }
  };
  for (const auto& chunk : col->chunks()) {
    switch (chunk->type()) {
      case ColumnType::int32:
        append.operator()<Int32Array>(*chunk);
        break;
      case ColumnType::float32:
        append.operator()<FloatArray>(*chunk);
        break;
      case ColumnType::float64:
        append.operator()<DoubleArray>(*chunk);
        break;
      default:
        return std::nullopt;
    }
  }
#endif
  return out;
}

auto ScenarioLongTable::index(const ArrowTable& table,
                              std::span<const Uid> wanted)
    -> std::expected<ScenarioLongTable, std::string>
{
  if (!table || !is_long_layout(table)) {
    return std::unexpected(
        std::string {"not a long-layout table (no `uid` + `value` columns)"});
  }
  const auto uids = numeric_column_values(table->GetColumnByName("uid"));
  if (!uids) {
    return std::unexpected(std::string {"the `uid` column is not numeric"});
  }
  const std::unordered_set<Uid> wanted_set(wanted.begin(), wanted.end());
  const auto keep = [&wanted_set](Uid uid)
  { return wanted_set.empty() || wanted_set.contains(uid); };

  // Rows of the wanted uids only: the value and index columns are read
  // once, but only these rows are indexed.
  std::vector<std::size_t> rows;
  for (std::size_t i = 0; i < uids->size(); ++i) {
    if (const auto uid = checked_integral<Uid>((*uids)[i]); uid && keep(*uid)) {
      rows.push_back(i);
    }
  }

  ScenarioLongTable out;
  const auto optional_index =
      [&table](std::string_view name,
               bool& present) -> std::expected<std::vector<double>, std::string>
  {
    const auto col = table->GetColumnByName(std::string {name});
    if (!col) {
      present = false;
      return std::vector<double> {};
    }
    present = true;
    auto values = numeric_column_values(col);
    if (!values) {
      return std::unexpected(
          std::format("the `{}` column is not numeric", name));
    }
    return std::move(*values);
  };
  auto scenarios = optional_index("scenario", out.m_has_scenario_);
  auto stages = optional_index("stage", out.m_has_stage_);
  auto blocks = optional_index("block", out.m_has_block_);
  for (const auto* col : {&scenarios, &stages, &blocks}) {
    if (!col->has_value()) {
      return std::unexpected(col->error());
    }
  }
  const auto values = numeric_column_values(table->GetColumnByName("value"));
  if (!values) {
    return std::unexpected(std::string {"the `value` column is not numeric"});
  }

  const auto at = [](const std::vector<double>& col,
                     std::size_t row) -> std::optional<Uid>
  {
    return col.empty() ? std::optional<Uid> {0}
                       : checked_integral<Uid>(col[row]);
  };

  if (out.m_has_scenario_) {
    // Every scenario of the table (not only of the wanted rows): a
    // scenario absent from the whole table is a coverage gap, one absent
    // for a single uid is a sparse zero.
    for (const double s : *scenarios) {
      if (const auto suid = checked_integral<Uid>(s)) {
        out.m_scenarios_.insert(*suid);
      }
    }
  }
  for (const auto i : rows) {
    const auto uid = checked_integral<Uid>((*uids)[i]);
    const auto scenario = at(*scenarios, i);
    const auto stage = at(*stages, i);
    const auto block = at(*blocks, i);
    if (!uid || !scenario || !stage || !block) {
      continue;
    }
    out.m_cells_[*uid][*scenario][stage_block_key(*stage, *block)] =
        (*values)[i];
  }
  return out;
}

auto ScenarioLongTable::value(Uid uid,
                              ScenarioUid scenario,
                              StageUid stage,
                              BlockUid block) const -> std::optional<double>
{
  const auto uit = m_cells_.find(uid);
  if (uit == m_cells_.end()) {
    return std::nullopt;
  }
  const auto sit = uit->second.find(m_has_scenario_ ? Uid {scenario} : Uid {0});
  if (sit == uit->second.end()) {
    return 0.0;  // sparse zero
  }
  const auto key = stage_block_key(m_has_stage_ ? Uid {stage} : Uid {0},
                                   m_has_block_ ? Uid {block} : Uid {0});
  const auto cit = sit->second.find(key);
  return cit != sit->second.end() ? cit->second : 0.0;
}

}  // namespace gtopt
