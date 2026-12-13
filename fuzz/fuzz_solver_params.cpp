// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_solver_params.cpp
 * @brief     libFuzzer target: solver parameter files (native `.prm` /
 *            `.opts`, cuOpt `.cfg`) and the plugin / parameter allow-lists
 */

#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>

#include <gtopt/plugin_integrity.hpp>
#include <gtopt/solver_cfg.hpp>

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
  const auto prm = gtopt::fuzz::write_input("solver.prm", data, size);
  (void)gtopt::fuzz::write_input("cuopt.cfg", data, size);
  try {
    (void)gtopt::parse_solver_param_file(prm);
    (void)gtopt::load_solver_cfg(
        std::optional<std::string> {prm.string()}, "cuopt", {});
    (void)gtopt::parse_solver_param_allowlist(text);
    [[maybe_unused]] const auto plugins = gtopt::parse_plugin_allowlist(text);
    (void)gtopt::parse_build_id_manifest(text);
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
  }
  return 0;
}
