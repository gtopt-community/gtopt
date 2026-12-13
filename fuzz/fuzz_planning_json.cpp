// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_planning_json.cpp
 * @brief     libFuzzer target: the planning JSON parser (daw_json_link +
 *            key canonicalisation) and the writer on what it accepts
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
    const auto planning =
        gtopt::parse_planning_json(gtopt::fuzz::as_text(data, size));
    // Round trip through daw's writer too: it decodes every string with
    // an unchecked UTF-8 iterator, so raw invalid UTF-8 that the parse
 // accepted would over-read here (validate_json_utf8).
    (void)gtopt::planning_to_json_string(planning);
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
    // Rejecting bad input with an exception is the expected outcome.
  }
  return 0;
}
