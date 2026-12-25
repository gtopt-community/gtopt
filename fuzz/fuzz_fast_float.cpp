// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_fast_float.cpp
 * @brief     Standalone / in-tree libFuzzer target for fast_float as used by
 *            the no-Arrow CSV layer (issue #1053)
 * @date      2026-12-15
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Independent of the Arrow / file-manager stack: arbitrary bytes go straight
 * to `fast_float::from_chars` with gtopt's full-cell predicate
 * (`ec == std::errc{} && ptr == last`), both with '.' and with ',' decimal
 * marks (the dialect translation of `csv_reader.cpp`).
 *
 * Oracle and invariants (checked under ASan / UBSan):
 *  - the returned pointer always stays inside `[first, last]`;
 *  - `invalid_argument` leaves the output untouched and `ptr == first`;
 *  - `result_out_of_range` (overflow / underflow) consumes the numeric
 *    prefix and yields +/-inf or a finite value (never NaN); unlike
 *    `std::from_chars`, fast_float writes that value on error, so callers
 *    must check `ec` before reading the output;
 *  - differential check against `std::from_chars`: identical error code,
 *    identical consumed length, and on success bit-identical doubles
 *    (including subnormals and the sign of zero);
 *  - with a ',' decimal mark, a cell carrying both ',' and '.' can never
 *    pass the full-cell parse (no thousands-separator reinterpretation);
 *  - in-tree (`GTOPT_FUZZ_IN_TREE`), the same bytes also feed the in-memory
 *    `gtopt::parse_csv_table` / `gtopt::parse_csv_text` readers, whose
 *    errors must name the source label.
 *
 * Build standalone (no gtopt library needed) with fuzz/run_fast_float.sh.
 */

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <print>
#include <string>
#include <string_view>

#include <fast_float/fast_float.h>

#ifdef GTOPT_FUZZ_IN_TREE
#  include <gtopt/csv_reader.hpp>
#endif

namespace
{

/// Bound per-cell work so a huge mutated input cannot stall one iteration.
constexpr std::size_t max_cell_bytes = 16384;

[[noreturn]] void fail(std::string_view what, std::string_view cell)
{
  std::print(
      stderr, "fuzz_fast_float: {} (cell of {} bytes): '", what, cell.size());
  for (const unsigned char c : cell) {
    if (c >= 0x20 && c < 0x7f) {
      std::print(stderr, "{}", static_cast<char>(c));
    } else {
      std::print(stderr, "\\x{:02x}", c);
    }
  }
  std::println(stderr, "'");
  std::abort();
}

/// gtopt's decimal-mark translation (`Scratch::translate`): ',' -> '.'.
[[nodiscard]] std::string translate_decimal(std::string_view raw,
                                            char decimal_point)
{
  std::string s(raw);
  if (decimal_point != '.') {
    std::ranges::replace(s, decimal_point, '.');
  }
  return s;
}

void check_cell(std::string_view raw, char decimal_point)
{
  const std::string storage = translate_decimal(raw, decimal_point);
  const std::string_view s(storage);
  if (s.empty() || s.size() > max_cell_bytes) {
    return;
  }
  const char* const first = s.data();
  const char* const last = first + s.size();

  constexpr double sentinel = 12345.6789;
  double ff_value = sentinel;
  double std_value = sentinel;

  const auto ff = fast_float::from_chars(first, last, ff_value);
  const auto st = std::from_chars(first, last, std_value);

  if (ff.ptr < first || ff.ptr > last || st.ptr < first || st.ptr > last) {
    fail("from_chars pointer outside [first, last]", raw);
  }
  if (ff.ec != st.ec) {
    fail("fast_float and std::from_chars disagree on errc", raw);
  }
  if ((ff.ptr - first) != (st.ptr - first)) {
    fail("fast_float and std::from_chars disagree on consumed length", raw);
  }

  if (ff.ec == std::errc::invalid_argument) {
    if (ff.ptr != first || ff_value != sentinel) {
      fail("invalid_argument modified output or advanced ptr", raw);
    }
    return;
  }

  if (ff.ec == std::errc::result_out_of_range) {
    if (ff.ptr == first || std::isnan(ff_value)) {
      fail("out_of_range did not consume a number or produced NaN", raw);
    }
    // std::from_chars leaves std_value at the sentinel on out_of_range.
    return;
  }

  if (ff.ec != std::errc {}) {
    fail("unexpected errc from from_chars", raw);
  }

  if (std::isnan(ff_value)) {
    if (!std::isnan(std_value)) {
      fail("NaN mismatch between fast_float and std::from_chars", raw);
    }
  } else if (std::bit_cast<std::uint64_t>(ff_value)
             != std::bit_cast<std::uint64_t>(std_value))
  {
    fail("rounded double bits differ from std::from_chars", raw);
  }

  if (decimal_point == ',' && raw.contains(',') && raw.contains('.')
      && ff.ptr == last)
  {
    fail("mixed ',' and '.' accepted as one number with ',' decimal mark", raw);
  }
}

#ifdef GTOPT_FUZZ_IN_TREE
void check_parsed_doubles(const gtopt::CsvParsedTable& table,
                          std::string_view label)
{
  for (std::size_t c = 0; c < table.columns.size(); ++c) {
    if (table.types[c] != gtopt::ColumnType::float64) {
      continue;
    }
    const auto arr = gtopt::array_as_double(table.columns[c]);
    if (!arr || arr->length() != table.num_rows) {
      fail("float64 column has wrong array type or length", label);
    }
    for (std::int64_t r = 0; r < arr->length(); ++r) {
      if (!arr->is_null(r)) {
        // Every stored cell (finite, subnormal, +/-inf or "nan") must be
        // readable; fast_float's exact value is checked in check_cell.
        [[maybe_unused]] const double v = arr->value(r);
      }
    }
  }
}

void check_csv_readers(std::string_view text, char decimal_point)
{
  if (text.size() > max_cell_bytes) {
    return;
  }
  gtopt::CsvParseOptions options;
  options.decimal_point = decimal_point;

  constexpr std::string_view label = "fuzz_fast_float.csv";
  const auto typed = gtopt::parse_csv_table(text, options, label);
  if (!typed) {
    if (!typed.error().contains(label)) {
      fail("parse_csv_table error does not name the file", text);
    }
  } else {
    check_parsed_doubles(*typed, text);
  }

  const auto strings = gtopt::parse_csv_text(text, options, label);
  if (!strings && !strings.error().contains(label)) {
    fail("parse_csv_text error does not name the file", text);
  }
}
#endif

}  // namespace

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/)
{
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size)
{
  if (size > max_cell_bytes) {
    return 0;
  }
  // libFuzzer bytes viewed as chars (the only cast between the two).
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  const std::string_view raw(reinterpret_cast<const char*>(data), size);

  // 1. Raw cell with '.' and ',' decimal marks (the hot, in-memory path).
  check_cell(raw, '.');
  check_cell(raw, ',');

  // 2. First byte steers the dialect so CSV seeds also reach the ','
  //    decimal-mark cell path with arbitrary payload bytes.
  if (size >= 2) {
    const char decimal_point = (data[0] & 1U) != 0U ? ',' : '.';
    check_cell(raw.substr(1), decimal_point);
  }

#ifdef GTOPT_FUZZ_IN_TREE
  // 3. Full in-memory CSV parse (typing + dialect translation + errors).
  check_csv_readers(raw, '.');
  check_csv_readers(raw, ',');
  if (size >= 2) {
    check_csv_readers(raw.substr(1), (data[0] & 1U) != 0U ? ',' : '.');
  }
#endif
  return 0;
}

#ifdef FF_FUZZ_STANDALONE_MAIN
#  include <filesystem>
#  include <fstream>
#  include <iterator>

/// Plain replay driver (no libFuzzer required): replays every file of the
/// corpus directories / files passed on the command line.
int main(int argc, char** argv)
{
  std::size_t files = 0;
  for (int i = 1; i < argc; ++i) {
    const std::filesystem::path path(argv[i]);
    if (std::filesystem::is_directory(path)) {
      for (const auto& entry : std::filesystem::directory_iterator(path)) {
        if (!entry.is_regular_file()) {
          continue;
        }
        std::ifstream in(entry.path(), std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
        LLVMFuzzerTestOneInput(
            reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size());
        ++files;
      }
    } else {
      std::ifstream in(path, std::ios::binary);
      const std::string bytes((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
      LLVMFuzzerTestOneInput(
          reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size());
      ++files;
    }
  }
  std::printf("fuzz_fast_float: replayed %zu inputs OK\n", files);
  return 0;
}
#endif
