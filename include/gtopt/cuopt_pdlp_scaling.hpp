/**
 * @file      cuopt_pdlp_scaling.hpp
 * @brief     cuOpt effective LP method and PDLP Curtis-Reid scaling policy
 * @date      2026-12-17
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `solver_options.scaling = none` reaches cuOpt only through PDLP: its one
 * scaling knob with a parameter name in 26.10.1 is
 * `pdlp_hyper_enable_curtis_reid_scaling` (Ruiz and Pock-Chambolle are
 * C++-only hyper-parameters; dual simplex and barrier scaling are not
 * settable at all).  On gtopt-equilibrated monolithic LPs (CEN PCP,
 * Santiago VAD) Curtis-Reid off needed 2-12x fewer PDLP iterations at
 * 1e-6 and was the only setting that converged on PCP 24 h / 110 h; on
 * SDDP phase LPs it was 17x slower, so the auto mode keeps it there
 * (solver_scaling_policy.hpp).
 *
 * gtopt never maps an `LPAlgo` to PDLP (cuopt_barrier_interior.hpp):
 * PDLP runs only through `GTOPT_CUOPT_METHOD=pdlp` or `method pdlp` in the
 * cuOpt tuning file.  The tuning file is applied LAST, so its `method`
 * wins over the environment, which wins over the algorithm mapping.
 *
 * Header-only and free of cuOpt headers, so the policy is unit-tested on
 * any host.
 */

#pragma once

#include <charconv>
#include <optional>
#include <string_view>

#include <gtopt/cuopt_barrier_interior.hpp>
#include <gtopt/solver_cfg.hpp>
#include <gtopt/solver_enums.hpp>

namespace gtopt
{

/// cuOpt `CUOPT_METHOD_PDLP` (static_assert'ed in the plugin).
inline constexpr int k_cuopt_method_pdlp = 1;

/// cuOpt `CUOPT_METHOD` parameter name, the tuning-file key of the method.
inline constexpr std::string_view k_cuopt_method_key = "method";

/// cuOpt PDLP Curtis-Reid scaling switch (string-keyed parameter).
inline constexpr const char* k_cuopt_pdlp_curtis_reid_param =
    "pdlp_hyper_enable_curtis_reid_scaling";

/// @p method after the `GTOPT_CUOPT_METHOD` override @p env (empty or an
/// unknown value: unchanged).
[[nodiscard]] constexpr int cuopt_method_with_env(int method,
                                                  std::string_view env) noexcept
{
  if (env == "pdlp" || env == "primal") {
    return k_cuopt_method_pdlp;
  }
  if (env == "dual") {
    return k_cuopt_method_dual_simplex;
  }
  if (cuopt_method_env_selects_barrier(env)) {
    return k_cuopt_method_barrier;
  }
  if (env == "concurrent") {
    return k_cuopt_method_concurrent;
  }
  return method;
}

/// The numeric `method` of the cuOpt tuning-file pairs (names are already
/// translated to codes by `load_solver_cfg`), or nullopt when the file
/// does not set it or the value is not an integer.
[[nodiscard]] inline std::optional<int> cuopt_cfg_method(
    const SolverCfgPairs& pairs) noexcept
{
  std::optional<int> method;
  for (const auto& [name, value] : pairs) {
    if (name != k_cuopt_method_key) {
      continue;
    }
    int code = 0;
    const auto* const first = value.data();
    const auto* const last = first + value.size();
    const auto [ptr, ec] = std::from_chars(first, last, code);
    if (ec == std::errc {} && ptr == last) {
      method = code;  // the last pair wins, as cuOptSetParameter does
    }
  }
  return method;
}

/// The cuOpt LP method a solve runs: the tuning-file `method` when set,
/// else @p method_after_env.
[[nodiscard]] constexpr int cuopt_effective_lp_method(
    int method_after_env, std::optional<int> cfg_method) noexcept
{
  return cfg_method.value_or(method_after_env);
}

/// True when gtopt switches PDLP's Curtis-Reid scaling off: an LP solve
/// with @p scaling `none` on the PDLP @p method.  Any other method has no
/// scaling knob, so `none` is ignored there.
[[nodiscard]] constexpr bool cuopt_disable_curtis_reid(
    std::optional<SolverScaling> scaling, int method, bool is_mip) noexcept
{
  return !is_mip && scaling == SolverScaling::none
      && method == k_cuopt_method_pdlp;
}

}  // namespace gtopt
