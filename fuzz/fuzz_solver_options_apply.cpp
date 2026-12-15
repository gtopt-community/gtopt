// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fuzz_solver_options_apply.cpp
 * @brief     libFuzzer target: apply fuzzed (name, value) solver-option
 *            pairs to a real `Highs` instance (issue #1079)
 *
 * Complement of `fuzz_solver_params` (which fuzzes the PARSERS): this
 * target fuzzes the gtopt hardening at the option-application boundary —
 * `cached_solver_param_file` / `filter_solver_params` (the
 * case-supplied file-parameter filter, all three policy modes) and the
 * string `Highs::setOptionValue` application the HiGHS plugin's
 * warm-start path performs, followed by a tiny solve so `run()` sees the
 * fuzzed option combination.
 *
 * Harness guards (the target must never be a finding for a KNOWN
 * hostile input class):
 * - `k_solver_file_params` names are skipped before the apply even when
 *   the fuzzed policy kept them, so HiGHS never opens a fuzzed path
 *   (`log_file` is fopen'd at set-option time).
 * - `threads` is clamped like gtopt's HiGHS backend does: HiGHS sizes
 *   its task executor from `threads` before the solve's try/catch, so a
 *   huge value is a bad_alloc DoS by design of the solver, not a gtopt
 *   bug.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <optional>
#include <string>
#include <string_view>

#include <Highs.h>
#include <gtopt/solver_cfg.hpp>

#include "fuzz_common.hpp"

namespace
{

/// Route the scratch file through the real plugin path: the per-process
/// cache parses it and applies the case-supplied filter the solver
/// plugins run under (the scratch dir is recorded as case data, like a
/// parameter file resolved against a case `input_directory`).
void record_scratch_as_case_dir(const std::filesystem::path& dir)
{
  ::setenv(std::string {gtopt::k_case_solver_param_dirs_env}.c_str(),
           dir.lexically_normal().string().c_str(),
           1);
}

/// True for the names HiGHS (or any solver) would use to touch the
/// filesystem; the harness never applies them to the live instance.
[[nodiscard]] bool names_file_or_server(std::string_view name)
{
  return std::ranges::any_of(gtopt::k_solver_file_params,
                             [&](std::string_view f)
                             { return gtopt::cfg_iequals(f, name); });
}

}  // namespace

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/)
{
  gtopt::fuzz::quiet_logging();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size)
{
  const auto prm = gtopt::fuzz::write_input("solver.opts", data, size);
  record_scratch_as_case_dir(prm.parent_path());
  try {
    // The production path: parse + per-process cache + case filter under
    // the process policy (default mode: file/server entries dropped).
    if (const auto* cached = gtopt::cached_solver_param_file(prm);
        cached != nullptr)
    {
      // Exercise the policy modes the process policy cannot switch
      // between: default / strict / permissive x case-supplied or not.
      const auto mode = size == 0 ? 0 : data[0] % 3;
      gtopt::SolverParamPolicy pol;
      if (mode == 1) {
        pol.strict = true;
      } else if (mode == 2) {
        pol.permissive = true;
      }
      const bool case_supplied = size > 1 && (data[1] % 2) == 0;
      const auto kept = gtopt::filter_solver_params(
          *cached, prm.string(), case_supplied, pol);

      Highs highs;
      highs.setOptionValue("output_flag", false);
      highs.setOptionValue("log_to_console", false);
      for (const auto& [name, value] : kept) {
        if (names_file_or_server(name)) {
          continue;  // never let the solver open a fuzzed path
        }
        if (gtopt::cfg_iequals(name, "threads")) {
          // Mirror the gtopt-side clamp (highs_solver_backend.cpp):
          // HiGHS builds its thread executor before the solve's
          // try/catch, so a huge `threads` is a resource DoS by design.
          long requested = 0;
          try {
            requested = std::stol(value);
          } catch (const std::exception&) {
            continue;
          }
          if (requested < 0 || requested > 64) {
            continue;
          }
        }
        highs.setOptionValue(name, value);
      }

      // A tiny LP so run() executes with the fuzzed option combination.
      HighsLp lp;
      lp.num_col_ = 2;
      lp.num_row_ = 1;
      lp.sense_ = ObjSense::kMinimize;
      lp.col_cost_ = {1.0, 1.0};
      lp.col_lower_ = {0.0, 0.0};
      lp.col_upper_ = {1.0, 1.0};
      lp.row_lower_ = {1.0};
      lp.row_upper_ = {kHighsInf};
      lp.a_matrix_.format_ = MatrixFormat::kColwise;
      lp.a_matrix_.start_ = {0, 1, 2};
      lp.a_matrix_.index_ = {0, 0};
      lp.a_matrix_.value_ = {1.0, 1.0};
      if (highs.passModel(std::move(lp)) == HighsStatus::kOk) {
        (void)highs.run();
      }
    }
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
  }
  return 0;
}
