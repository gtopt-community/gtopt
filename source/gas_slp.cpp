/**
 * @file      gas_slp.cpp
 * @brief     Sequential LP for linearised (meshed) gas pipes
 * @date      Mon Nov 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <format>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/gas_pipe_lp.hpp>
#include <gtopt/gas_slp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

std::expected<GasSlpStats, Error> gas_slp_refine(
    SystemLP& system, const SolverOptions& solver_options)
{
  GasSlpStats stats;
  const auto& go = system.options().gas_options();
  const int max_iter = go.slp_max_iterations();
  if (max_iter <= 0) {
    return stats;
  }
  // GasPipeLP is update_lp-resident, so its collection survives compress
  // mode; only a memory-limited full eviction drops it (then rebuilt).
  system.rebuild_collections_if_needed();
  auto& pipes = system.elements<GasPipeLP>();
  stats.linearized_pipes = static_cast<int>(std::ranges::count_if(
      pipes, [](const auto& p) { return p.is_linearized(); }));
  if (stats.linearized_pipes == 0) {
    return stats;
  }

  const double tol = go.slp_tol();
  // Same (scenario, stage) sweep as `SystemLP::update_lp`.
  const auto capture = [&]
  {
    const auto& li = system.linear_interface();
    double change = 0.0;
    for (auto& pipe : pipes) {
      for (const auto& scenario : system.scene().scenarios()) {
        for (const auto& stage : system.phase().stages()) {
          change =
              std::max(change, pipe.capture_slp_point(li, scenario, stage, go));
        }
      }
    }
    return change;
  };

  system.set_mip_unsettled(/*v=*/false);
  auto& li = system.linear_interface();
  const bool is_mip = !li.declared_integer_cols().empty()
      || li.has_integer_cols() || li.sos2_set_count() > 0;
  // On a MIP the passes run on the plan (integers) the last MIP left fixed.
  // That plan was chosen with another linearisation, so once the flows
  // settle the MIP is solved again at them; the SLP converges only when
  // the MIP confirms the plan and the flows.
  bool mip_pending = false;
  const auto resolve_pass = [&](bool settled) -> std::expected<int, Error>
  {
    if (!is_mip) {
      std::ignore = system.update_lp();
      return system.resolve(solver_options);
    }
    // read before `update_lp` edits the LP: the start of the next MIP
    const auto x0 = li.get_col_sol_raw();
    const std::vector<double> start(x0.begin(), x0.end());
    std::ignore = system.update_lp();
    if (!settled && li.mip_fixed()) {
      mip_pending = true;
      auto result = system.resolve(solver_options);
      if (result && *result == 0) {
        return result;
      }
      SPDLOG_INFO(
          "Gas SLP: the plan of the last MIP is infeasible at the new "
          "linearisation; re-solving the MIP");
    }
    if (li.mip_fixed()) {
      std::ignore = li.unfix_mip();
    }
    std::ignore = li.set_mip_start(start, MipStartEffort::repair);
    mip_pending = false;
    ++stats.mip_resolves;
    return system.resolve(solver_options);
  };

  stats.converged = false;
  for (int it = 1; it <= max_iter; ++it) {
    stats.max_change = capture();
    const bool settled = stats.max_change < tol;
    if (settled && !mip_pending) {
      stats.converged = true;
      break;
    }
    auto result = resolve_pass(settled);
    if (!result && is_mip && result.error().code == ErrorCode::SolverError
        && li.has_usable_solution())
    {
      // The MIP stopped at a limit: keep its incumbent, reported as not
      // proven optimal like a stopped first MIP.
      if (!li.is_optimal()) {
        li.mark_duals_unavailable();
      }
      system.set_mip_unsettled(/*v=*/true);
      stats.iterations = it;
      stats.incumbent_stop = std::move(result.error().message);
      SPDLOG_WARN(
          "Gas SLP: the MIP of pass {} stopped with an incumbent; the gas "
          "flows are not settled",
          it);
      return stats;
    }
    if (!result) {
      return std::unexpected(std::move(result.error()));
    }
    stats.iterations = it;
    if (*result != 0) {
      return std::unexpected(Error {
          .code = ErrorCode::SolverError,
          .message = std::format(
              "gas SLP iteration {}: LP not optimal (status {})", it, *result),
      });
    }
  }
  if (!stats.converged) {
    // Change of the last re-solve (f₀ moves once more, harmlessly).
    stats.max_change = capture();
    stats.converged = stats.max_change < tol && !mip_pending;
  }
  if (!stats.converged && is_mip) {
    system.set_mip_unsettled(/*v=*/true);
    stats.incumbent_stop = std::format(
        "gas SLP: the MIP plan and the linearised gas flows did not settle "
        "in {} passes",
        stats.iterations);
  }

  if (stats.converged) {
    SPDLOG_INFO(
        "Gas SLP: {} linearized pipe(s) converged after {} re-solve(s), {} "
        "of them MIP (max relative flow change {:.2e})",
        stats.linearized_pipes,
        stats.iterations,
        stats.mip_resolves,
        stats.max_change);
  } else {
    SPDLOG_WARN(
        "Gas SLP: not converged after {} re-solve(s) (max relative flow "
        "change {:.2e} >= slp_tolerance {:.2e}); raise slp_iterations or "
        "lower slp_damping",
        stats.iterations,
        stats.max_change,
        tol);
  }
  return stats;
}

}  // namespace gtopt
