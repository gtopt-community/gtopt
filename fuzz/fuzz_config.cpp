// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_config.cpp
 * @brief     libFuzzer target: `.gtopt.conf` (INI reader + option mapping)
 */

#include <cstddef>
#include <cstdint>
#include <exception>

#include <gtopt/config_file.hpp>
#include <gtopt/main_options.hpp>

#include "fuzz_common.hpp"

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/)
{
  gtopt::fuzz::quiet_logging();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size)
{
  const auto file = gtopt::fuzz::write_input("gtopt.conf", data, size);
  try {
    (void)gtopt::parse_ini_file(file);
    (void)gtopt::load_gtopt_config_from(file);
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
  }
  return 0;
}
