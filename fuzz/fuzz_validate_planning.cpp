// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_validate_planning.cpp
 * @brief     libFuzzer target: parse + validate a planning from bytes,
 *            serial vs parallel
 *
 * `validate_planning_bytes` must never crash on any input, and the
 * parallel run (4 workers, forced past the size threshold) must give
 * exactly the serial findings; a difference aborts.
 */

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>

#include <gtopt/validate_planning.hpp>

#include "fuzz_common.hpp"

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/)
{
  gtopt::fuzz::quiet_logging();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size)
{
  const auto text = gtopt::fuzz::as_text(data, size);
  try {
    const auto serial = gtopt::validate_planning_bytes(text, 1);
    const auto parallel =
        gtopt::validate_planning_bytes(text, 4, /*min_parallel_size=*/0);
    if (!(serial == parallel)) {
      std::abort();  // order / text depends on the thread count
    }
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
    // A check rejecting a pathological (parsed) value by throwing is
    // allowed; crashes and divergence are not.
  }
  return 0;
}
