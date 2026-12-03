// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_pampl.cpp
 * @brief     libFuzzer target: the PAMPL user-constraint parser
 *            (statements and, with the default limits, the expression of
 *            every active constraint)
 */

#include <cstddef>
#include <cstdint>
#include <exception>

#include <gtopt/pampl_limits.hpp>
#include <gtopt/pampl_parser.hpp>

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
  // Default limits (every active expression is parsed too) and the
  // legacy path with the limits off: neither may crash or hang.
  try {
    (void)gtopt::PamplParser::parse(text, gtopt::Uid {1});
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
  }
  try {
    (void)gtopt::PamplParser::parse(text,
                                    gtopt::Uid {1},
                                    gtopt::PamplLimits {
                                        .enable = false,
                                    });
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
  }
  return 0;
}
