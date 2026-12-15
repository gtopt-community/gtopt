// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      output_encoding.hpp
 * @brief     Parquet encoding knobs of the result streams
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The writer-side settings of the result-stream files that do not change
 * which rows or values are written, only how they are laid out and
 * encoded on disk: row-group size, column encodings, codec level, empty
 * files.  `PlanningOptionsLP::output_encoding()` fills it from the
 * options; a default-constructed value is the former writer, byte for
 * byte (one row group per phase, ...), which the unit tests of the
 * `per_scene` sink rely on.
 */

#pragma once

#include <cstdint>
#include <optional>

#include <gtopt/planning_enums.hpp>

namespace gtopt
{

struct OutputEncoding
{
  /// `per_scene` layout: a row group holds WHOLE phases and is closed
  /// once it has at least this many rows (`output_row_group_rows`), so
  /// small phases share one compression context and one set of column
  /// dictionaries.  `<= 0`: one row group per phase (the former writer).
  std::int64_t row_group_rows {0};
  /// Encoding of the int32 key columns (`output_key_encoding`).
  OutputKeyEncoding key_encoding {OutputKeyEncoding::dictionary};
  /// Encoding of the `value` column (`output_value_encoding`); `auto`
  /// resolves per file: plain for float32, and for float64 plain unless
  /// the mantissa is trimmed to <= `kAutoSplitMaxBits` (split).
  OutputValueEncoding value_encoding {OutputValueEncoding::byte_stream_split};
  /// Codec level of the Parquet files and of the compressed CSV files
  /// (`output_compression_level`); `0` = the codec's default level (the
  /// former writer).  Ignored by codecs without levels (snappy, lz4).
  int compression_level {0};
  /// `output_write_empty`: a stream without rows still gets its file (a
  /// schema + footer only).  `false`: no file, and an earlier run's file
  /// of that stream is removed.  Default true (also the options default).
  bool write_empty {true};
  /// Significant bits of the stored float64 values (`output_precision =
  /// bits`: `output_mantissa_bits`; else 53).  `auto` splits a float64
  /// value column (BYTE_STREAM_SPLIT) only at <= `kAutoSplitMaxBits`:
  /// on CEN 2y in the new layout plain was 16 % smaller than the split
  /// for full float64 and 3 % for 24 bits, the split 1 % smaller at 20.
  int float64_bits {53};
  static constexpr int kAutoSplitMaxBits = 20;
};

/// How the solution values of the result streams are rounded / stored,
/// and which rows of a sparse stream are dropped.  Filled by
/// `PlanningOptionsLP::output_value_rule()`; the default is the former
/// writer with full precision.
struct OutputValueRule
{
  /// `output_round_decimals`: the decimal grid (`float32`, unset) or the
  /// absolute zero floor (`bits`); `<= 0`: none.  Unset precision:
  /// `1..7` store float32, `>= 8` / `<= 0` float64.
  int round_digits {0};
  /// `output_drop_rounded_zeros`: a sparse stream (`_sol` / `_cost`,
  /// not dense integer) drops a row whose STORED value is 0 (after
  /// rounding and narrowing), not only an exact 0 from the solver.
  bool drop_rounded_zeros {false};
  /// `output_precision`; unset = the rule of `round_digits` alone.
  std::optional<OutputPrecision> precision {};
  /// `output_mantissa_bits` (`bits` only): significant bits kept,
  /// counting the implicit leading 1 (24 = float32 precision, 53 = all),
  /// clamped to [1, 53].
  int mantissa_bits {24};
};

/// Round the mantissa of @p v to @p bits significant bits (counting the
/// implicit leading 1; [1, 53]), to nearest with ties to even: relative
/// error <= 2^-bits.  NaN / inf pass unchanged; a carry that would
/// overflow to inf truncates instead.
[[nodiscard]] double trim_mantissa(double v, int bits) noexcept;

/// True when @p rule stores float32 values.
[[nodiscard]] bool output_value_float32(const OutputValueRule& rule) noexcept;

/// The value written for solver value @p v under @p rule (as a double:
/// the float32 value widened back when the column is float32).
[[nodiscard]] double output_stored_value(double v,
                                         const OutputValueRule& rule) noexcept;

/// Whether a sparse stream keeps the row of solver value @p v: an exact
/// 0 never, and with `drop_rounded_zeros` neither a value stored as 0.
[[nodiscard]] bool output_keeps_sparse_row(
    double v, const OutputValueRule& rule) noexcept;

}  // namespace gtopt
