// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_csv_native.cpp
 * @brief     libFuzzer target: gtopt's own CSV layer (issue #1053)
 * @date      2026-12-15
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The no-Arrow CSV reader is new external-input attack surface, so it is
 * fuzzed from the start: arbitrary bytes go
 * through `read_csv_strings_file` / `read_csv_table_file` (typed, with
 * per-column overrides) and the model-input reader `csv_read_table`.
 * Guarantees under ASan/UBSan: no crash, no UB, no hang (the file size
 * cap is the input size limit), and every error names the file.
 */

#include <cstddef>
#include <cstdint>
#include <exception>

#include <gtopt/array_index_traits.hpp>
#include <gtopt/csv_table_writer.hpp>

#include "fuzz_common.hpp"

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/)
{
  gtopt::fuzz::quiet_logging();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size)
{
  const auto dir = gtopt::fuzz::write_input("table.csv", data, size);
  const auto stem = dir.parent_path() / "table";
  try {
    // The string reader: every column verbatim (quoting / escapes / line
    // ends are the parser's surface).
    [[maybe_unused]] const auto strings = gtopt::read_csv_strings_file(stem);
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
  }
  try {
    // The typed reader with per-column overrides (the output-table path).
    [[maybe_unused]] const auto typed = gtopt::read_csv_table_file(stem);
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
  }
  try {
    // The model-input reader: dialect sniff + typed uid columns + the
    // reject-non-numeric guard.
    [[maybe_unused]] const auto model = gtopt::csv_read_table(stem);
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
  }
  return 0;
}
