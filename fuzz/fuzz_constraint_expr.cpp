// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_constraint_expr.cpp
 * @brief     libFuzzer target: the user-constraint expression parser
 *
 * Feeds the input to `ConstraintParser::parse` twice: under the default
 * limits and with every limit disabled (the legacy path, which must
 * still never crash, hang or allocate without bound).
 */

#include <cstddef>
#include <cstdint>
#include <exception>

#include <gtopt/constraint_parser.hpp>
#include <gtopt/pampl_limits.hpp>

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
    (void)gtopt::ConstraintParser::parse("fuzz", text);
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
  }
  try {
    (void)gtopt::ConstraintParser::parse("fuzz",
                                         text,
                                         gtopt::PamplLimits {
                                             .enable = false,
                                         });
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
  }
  return 0;
}
