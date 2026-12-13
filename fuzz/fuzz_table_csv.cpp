// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_table_csv.cpp
 * @brief     libFuzzer target: the CSV input-table reader (Arrow CSV with
 *            gtopt's typed uid columns and NaN rejection)
 */

#include <cstddef>
#include <cstdint>
#include <exception>

#include <gtopt/array_index_traits.hpp>

#include "fuzz_common.hpp"

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/)
{
  gtopt::fuzz::quiet_logging();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size)
{
  const auto file = gtopt::fuzz::write_input("table.csv", data, size);
  try {
    [[maybe_unused]] const auto result =
        gtopt::csv_read_table(file.parent_path() / "table");
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
  }
  return 0;
}
