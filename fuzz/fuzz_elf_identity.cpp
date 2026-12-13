// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_elf_identity.cpp
 * @brief     libFuzzer target: the ELF reader of the plugin identity check
 *            (build-id note, DT_SONAME, DT_RUNPATH), which reads plugin
 *            files before they are loaded
 */

#include <cstddef>
#include <cstdint>
#include <exception>

#include <gtopt/plugin_integrity.hpp>

#include "fuzz_common.hpp"

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/)
{
  gtopt::fuzz::quiet_logging();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size)
{
  const auto file = gtopt::fuzz::write_input("plugin.so", data, size);
  try {
    [[maybe_unused]] const auto result = gtopt::read_elf_identity(file);
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
  }
  return 0;
}
