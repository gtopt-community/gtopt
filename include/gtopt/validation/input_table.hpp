// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      input_table.hpp
 * @brief     Read-only access to long-layout input tables for load-time
 *            validation checks
 * @date      2026-12-16
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Validation checks that look INTO file-backed schedules (the bound
 * consistency scan, the aperture wetness order) read the same tables the
 * LP build reads later, through the same readers and guards:
 *
 *  - `read_validation_table` opens `<path>.parquet` / `<path>.csv` (and
 *    their `.gz` / `.zst` variants), preferred format first, under the
 *    input-file size cap, and normalises every integer column to int32
 *    (an out-of-range index is an error, never a silent wrap);
 *  - `numeric_column_values` reads one numeric column as doubles;
 *  - `ScenarioLongTable` indexes a long table `[scenario,] [stage,]
 *    [block,] uid, value` by element uid and keeps the SCENARIO axis
 *    (the bound check's own index drops scenario tables).
 *
 * Paths are built by the caller with `build_table_path` after
 * `unsafe_table_ref` (never outside the input directory).
 */

#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <gtopt/arrow_types.hpp>
#include <gtopt/basic_types.hpp>
#include <gtopt/block.hpp>
#include <gtopt/input_options.hpp>
#include <gtopt/scenario.hpp>
#include <gtopt/stage.hpp>

namespace gtopt
{

/// Read an input table for a validation check: @p path (no extension)
/// as Parquet then CSV when @p parquet_first, else CSV then Parquet; the
/// integer columns are normalised to int32.  The error names the path and
/// the reader's (or the normaliser's) reason.
[[nodiscard]] auto read_validation_table(const std::filesystem::path& path,
                                         bool parquet_first,
                                         std::optional<std::uint64_t> max_bytes,
                                         const InputOptions& input_options)
    -> std::expected<ArrowTable, std::string>;

/// Numeric values of an Arrow column as doubles (nulls → NaN);
/// `nullopt` for a missing or non-numeric column.  Integer columns are
/// int32 here (see `read_validation_table`).
[[nodiscard]] auto numeric_column_values(const ArrowChunkedArray& col)
    -> std::optional<std::vector<double>>;

/// A long input table indexed per element uid with its scenario axis:
/// uid → scenario → (stage, block) → value.  An index column the table
/// does not carry is broadcast (its key is 0), as the LP reader does.
class ScenarioLongTable
{
public:
  /// Index @p table, keeping only the rows of @p wanted uids (all rows
  /// when empty).  Fails (with the reason) when the table is not in long
  /// layout or a needed column is not numeric.  A row whose uid /
  /// scenario / stage / block is null, fractional or out of int32 is
  /// skipped (the LP build rejects the file).
  [[nodiscard]] static auto index(const ArrowTable& table,
                                  std::span<const Uid> wanted)
      -> std::expected<ScenarioLongTable, std::string>;

  [[nodiscard]] bool has_scenario() const noexcept { return m_has_scenario_; }
  [[nodiscard]] bool has_stage() const noexcept { return m_has_stage_; }
  [[nodiscard]] bool has_block() const noexcept { return m_has_block_; }

  /// True when @p uid has at least one row.
  [[nodiscard]] bool has_uid(Uid uid) const noexcept
  {
    return m_cells_.contains(uid);
  }

  /// True when any row (of any indexed uid) is of @p scenario; always
  /// true for a table without a scenario column (broadcast).
  [[nodiscard]] bool has_scenario_rows(ScenarioUid scenario) const
  {
    return !m_has_scenario_ || m_scenarios_.contains(Uid {scenario});
  }

  /// Value of @p uid at (@p scenario, @p stage, @p block): an absent cell
  /// of a listed uid is 0 (the long-format sparse-zero convention);
  /// `nullopt` when @p uid has no rows at all.
  [[nodiscard]] auto value(Uid uid,
                           ScenarioUid scenario,
                           StageUid stage,
                           BlockUid block) const -> std::optional<double>;

private:
  [[nodiscard]] static constexpr auto stage_block_key(Uid stage,
                                                      Uid block) noexcept
      -> std::uint64_t
  {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(stage))
            << 32U)
        | static_cast<std::uint32_t>(block);
  }

  using StageBlockCells = std::unordered_map<std::uint64_t, double>;

  bool m_has_scenario_ {false};
  bool m_has_stage_ {false};
  bool m_has_block_ {false};
  std::unordered_set<Uid> m_scenarios_ {};
  std::unordered_map<Uid, std::unordered_map<Uid, StageBlockCells>> m_cells_ {};
};

}  // namespace gtopt
