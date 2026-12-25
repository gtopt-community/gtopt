/**
 * @file      cuopt_barrier_interior.hpp
 * @brief     Warn that cuOpt's lone barrier returns the interior point.
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * cuOpt 26.10.1's lone BARRIER method runs crossover (its log reaches the
 * vertex: "Primal push complete. Objective ...") but `cuOptSolve` returns
 * the barrier's INTERIOR iterate: primal, duals and
 * `cuOptGetObjectiveValue` all belong to the pre-crossover point, whose
 * objective is about 6e-7 relative off the vertex optimum (ieee_14b
 * 1.45 USD, ieee_9b 1.12 USD above HiGHS).  The C API has no
 * other solution field and no setting that returns the vertex, so the
 * plugin keeps the method and warns once.
 *
 * Algorithm mapping (cuopt_lp_method_for(), internal #1093): the default
 * and `dual` are DUAL SIMPLEX, which always returns a vertex; `barrier`
 * is cuOpt's barrier (with crossover when crossover is on, so the warning
 * above applies); `primal` is also DUAL SIMPLEX, with a one-line notice,
 * because cuOpt has no primal simplex.  CONCURRENT is reachable only
 * explicitly, through `method concurrent` in cuopt.prm or
 * GTOPT_CUOPT_METHOD=concurrent: when BARRIER wins its race it returns
 * the barrier INTERIOR point (bat_single_flow_118, 54k x 80k: 1.0e-6
 * relative above HiGHS/CPLEX with PSLP presolve, 4.5e-5 without, on cuOpt
 * 26.10.1 and upstream main (26.12) alike).  After every LP solve the
 * plugin reads `CUOPT_SOLUTION_ATTR_LP_SOLVED_BY` and warns once when
 * barrier produced the result with crossover requested.
 *
 * Header-only and free of cuOpt headers, so the policy is unit-tested on
 * any host.
 */

#pragma once

#include <cstddef>
#include <format>
#include <optional>
#include <string>
#include <string_view>

#include <gtopt/solver_enums.hpp>

namespace gtopt
{

/// Environment override that forces cuOpt's method (plugin triage lever).
inline constexpr const char* k_cuopt_method_env = "GTOPT_CUOPT_METHOD";

/// True when a `GTOPT_CUOPT_METHOD` value selects cuOpt's lone barrier.
[[nodiscard]] constexpr bool cuopt_method_env_selects_barrier(
    std::string_view value) noexcept
{
  return value == "barrier";
}

/// The one-time warning for a lone-barrier cuOpt solve, or nullopt when
/// none applies: only lone barrier WITH crossover requested is affected
/// (without crossover the interior point is what the caller asked for),
/// and only when this solve does not return the vertex.  Pass
/// @p returns_vertex = cuopt_barrier_presolve_off(...) for the method and
/// version of the solve: on cuOpt >= 26.12 a lone-barrier LP runs with
/// presolve OFF and gets the crossover vertex, so a warning would be
/// spurious.
[[nodiscard]] inline std::optional<std::string> cuopt_barrier_interior_warning(
    bool lone_barrier, bool crossover, bool returns_vertex)
{
  if (!lone_barrier || !crossover || returns_vertex) {
    return std::nullopt;
  }
  return std::string {
      "cuOpt: barrier with crossover (algorithm barrier or "
      "GTOPT_CUOPT_METHOD=barrier): cuOpt 26.10.1 "
      "returns the barrier INTERIOR point, not the crossover vertex "
      "(objective about 6e-7 relative off the optimum, interior duals); "
      "the default method (dual simplex) returns the vertex "
      "(internal #1093)",
  };
}

/// cuOpt's `method_t` / `CUOPT_METHOD_BARRIER` value, as reported by
/// `CUOPT_SOLUTION_ATTR_LP_SOLVED_BY` (the plugin static_asserts it).
inline constexpr int k_cuopt_solved_by_barrier = 3;

/// True when an LP result is the barrier INTERIOR point although crossover
/// was requested: barrier produced it (lone or as the CONCURRENT winner).
/// The CONCURRENT winner is exempt in no cuOpt release: 26.10.1 and
/// upstream main (26.12) both return the interior point when barrier wins
/// CONCURRENT.  The one exemption is a lone-barrier LP on cuOpt >= 26.12,
/// which runs with presolve OFF and returns the crossover vertex: pass
/// @p lone_barrier_returns_vertex = cuopt_barrier_presolve_off(...) for the
/// method and version of the solve (false for CONCURRENT, so its barrier
/// win is still flagged).
[[nodiscard]] constexpr bool cuopt_result_is_barrier_interior(
    int solved_by, bool crossover, bool lone_barrier_returns_vertex) noexcept
{
  return crossover && solved_by == k_cuopt_solved_by_barrier
      && !lone_barrier_returns_vertex;
}

/// cuOpt `CUOPT_METHOD_CONCURRENT` / `CUOPT_METHOD_DUAL_SIMPLEX` /
/// `CUOPT_METHOD_BARRIER` (the plugin static_asserts all three).
inline constexpr int k_cuopt_method_concurrent = 0;
inline constexpr int k_cuopt_method_dual_simplex = 2;
inline constexpr int k_cuopt_method_barrier = 3;

/// cuOpt method for a gtopt LP algorithm: each option means what it says.
/// Default and `dual`: DUAL SIMPLEX (a vertex with basic duals, which LMPs
/// and SDDP cuts need).  `barrier`: cuOpt's barrier.  `primal`: DUAL
/// SIMPLEX, cuOpt has no primal simplex (see
/// cuopt_lp_algo_substituted()).  `automatic`: CONCURRENT, cuOpt's own
/// automatic method (an explicit opt-in: a barrier win returns the
/// interior point, flagged by cuopt_result_is_barrier_interior()).  PDLP
/// only through `method` in cuopt.prm or GTOPT_CUOPT_METHOD.
[[nodiscard]] constexpr int cuopt_lp_method_for(LPAlgo algo) noexcept
{
  switch (algo) {
    case LPAlgo::barrier:
      return k_cuopt_method_barrier;
    case LPAlgo::automatic:
      return k_cuopt_method_concurrent;
    case LPAlgo::primal:
    case LPAlgo::dual:
    case LPAlgo::default_algo:
    case LPAlgo::last_algo:
      return k_cuopt_method_dual_simplex;
  }
  return k_cuopt_method_dual_simplex;
}

/// The gtopt algorithm cuOpt really runs for @p algo
/// (`SolverBackend::native_lp_algo`): `barrier` for barrier, `dual` for
/// the rest (default, dual and primal are all dual simplex,
/// cuopt_lp_method_for(); `automatic` = CONCURRENT counts as dual too).
/// The fallback cycle then goes from a failed default or automatic solve
/// straight to barrier.
[[nodiscard]] constexpr LPAlgo cuopt_native_lp_algo(LPAlgo algo) noexcept
{
  return cuopt_lp_method_for(algo) == k_cuopt_method_barrier ? LPAlgo::barrier
                                                             : LPAlgo::dual;
}

/// True when a kernel release / version string (`/proc/sys/kernel/osrelease`
/// or `/proc/version`) names a WSL2 kernel ("microsoft" in any case, or
/// "WSL").
[[nodiscard]] constexpr bool kernel_string_is_wsl(
    std::string_view kernel) noexcept
{
  constexpr std::string_view needle {"microsoft"};
  if (kernel.contains("WSL")) {
    return true;
  }
  for (std::size_t i = 0; i + needle.size() <= kernel.size(); ++i) {
    bool match = true;
    for (std::size_t k = 0; k < needle.size(); ++k) {
      char c = kernel[i + k];
      if (c >= 'A' && c <= 'Z') {
        c = static_cast<char>(c - 'A' + 'a');
      }
      if (c != needle[k]) {
        match = false;
        break;
      }
    }
    if (match) {
      return true;
    }
  }
  return false;
}

/// First cuOpt release trusted to run lone barrier on WSL2 (cuOpt 26.08's
/// cuDSS barrier wedged in cuStreamSynchronize there; a hang is worse than
/// a slower method).  26.10.01 runs it on WSL2 without a hang, and there
/// concurrent is the harmful choice: PDLP shares the GPU with barrier
/// (about half the speed) and may win with a loose primal residual.
inline constexpr int k_cuopt_wsl_barrier_ok_major = 26;
inline constexpr int k_cuopt_wsl_barrier_ok_minor = 10;

/// True when `algorithm: barrier` must run CONCURRENT instead of lone
/// barrier: a WSL2 host with a cuOpt older than 26.10 (warned once).
[[nodiscard]] constexpr bool cuopt_barrier_guarded_on_host(LPAlgo algo,
                                                           bool wsl,
                                                           int major,
                                                           int minor) noexcept
{
  const bool ok_release = major > k_cuopt_wsl_barrier_ok_major
      || (major == k_cuopt_wsl_barrier_ok_major
          && minor >= k_cuopt_wsl_barrier_ok_minor);
  return algo == LPAlgo::barrier && wsl && !ok_release;
}

/// cuopt_lp_method_for() with the WSL2 lone-barrier guard applied.
[[nodiscard]] constexpr int cuopt_lp_method_for_host(LPAlgo algo,
                                                     bool wsl,
                                                     int major,
                                                     int minor) noexcept
{
  return cuopt_barrier_guarded_on_host(algo, wsl, major, minor)
      ? k_cuopt_method_concurrent
      : cuopt_lp_method_for(algo);
}

/// First cuOpt release whose lone barrier returns the crossover vertex
/// (NVIDIA/cuopt#2188), but only without presolve: on bat_single_flow_118
/// upstream main gives 23,887.68129 (exact) with presolve OFF and
/// 23,887.90885 (+9.5e-6) with PSLP.
inline constexpr int k_cuopt_barrier_vertex_major = 26;
inline constexpr int k_cuopt_barrier_vertex_minor = 12;

/// True when an LP solved by cuOpt's lone barrier must run with presolve
/// OFF: cuOpt >= 26.12, where only that returns the exact vertex.  Older
/// releases return the interior point either way (PSLP is then closer:
/// +1e-6 vs +4.5e-5), MIPs and the other methods keep their presolve.
[[nodiscard]] constexpr bool cuopt_barrier_presolve_off(int method,
                                                        bool is_mip,
                                                        int major,
                                                        int minor) noexcept
{
  const bool vertex_release = major > k_cuopt_barrier_vertex_major
      || (major == k_cuopt_barrier_vertex_major
          && minor >= k_cuopt_barrier_vertex_minor);
  return method == k_cuopt_method_barrier && !is_mip && vertex_release;
}

/// True when cuOpt cannot run the requested algorithm and the plugin
/// substitutes another (logged once): `primal` (no primal simplex).
[[nodiscard]] constexpr bool cuopt_lp_algo_substituted(LPAlgo algo) noexcept
{
  return algo == LPAlgo::primal;
}

/// The one-time warning for an LP result that is the barrier interior
/// point (see cuopt_result_is_barrier_interior()), for cuOpt
/// `major.minor.patch`.  Takes the raw version so the log call stays lazy.
[[nodiscard]] inline std::string cuopt_interior_result_warning(int major,
                                                               int minor,
                                                               int patch)
{
  return std::format(
      "cuOpt {}.{}.{}: barrier won the solve and crossover was requested, "
      "but this cuOpt returns the barrier INTERIOR point (objective 1e-6 to "
      "5e-5 relative off the vertex, interior duals); the default method, "
      "dual simplex, returns the vertex (internal #1093)",
      major,
      minor,
      patch);
}

}  // namespace gtopt
