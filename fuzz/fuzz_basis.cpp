// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_basis.cpp
 * @brief     libFuzzer target: the binary LP basis reader (basis_io)
 */

#include <cstddef>
#include <cstdint>
#include <exception>

#include <gtopt/basis_io.hpp>

#include "fuzz_common.hpp"

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/)
{
  gtopt::fuzz::quiet_logging();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size)
{
  const auto file = gtopt::fuzz::write_input("root.basis", data, size);
  try {
    [[maybe_unused]] const auto result = gtopt::load_basis(file);
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
  }
  return 0;
}
