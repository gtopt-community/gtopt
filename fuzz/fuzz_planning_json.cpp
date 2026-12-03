// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_planning_json.cpp
 * @brief     libFuzzer target: the planning JSON parser (daw_json_link +
 *            key canonicalisation)
 */

#include <cstddef>
#include <cstdint>
#include <exception>

#include <gtopt/gtopt_json_io.hpp>

#include "fuzz_common.hpp"

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/)
{
  gtopt::fuzz::quiet_logging();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size)
{
  try {
    (void)gtopt::parse_planning_json(gtopt::fuzz::as_text(data, size));
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
    // Rejecting bad input with an exception is the expected outcome.
  }
  return 0;
}
