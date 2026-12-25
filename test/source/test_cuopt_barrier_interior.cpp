// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cuopt_barrier_interior.cpp
 * @brief     Lone-barrier interior-point warning of the cuOpt plugin.
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Pure policy (no GPU): which `GTOPT_CUOPT_METHOD` value selects cuOpt's
 * lone barrier, and when the plugin warns that cuOpt 26.10.1 returns the
 * barrier interior point instead of the crossover vertex (#1093),
 * which LP results (barrier winner with crossover) are interior, and the
 * gtopt algorithm -> cuOpt method mapping (each option means what it says).
 */

#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cuopt_barrier_interior.hpp>

using namespace gtopt;

TEST_CASE("cuOpt barrier interior - env value selects lone barrier")  // NOLINT
{
  CHECK(std::string_view {k_cuopt_method_env} == "GTOPT_CUOPT_METHOD");
  CHECK(cuopt_method_env_selects_barrier("barrier"));
  CHECK_FALSE(cuopt_method_env_selects_barrier("concurrent"));
  CHECK_FALSE(cuopt_method_env_selects_barrier("pdlp"));
  CHECK_FALSE(cuopt_method_env_selects_barrier("primal"));
  CHECK_FALSE(cuopt_method_env_selects_barrier("dual"));
  CHECK_FALSE(cuopt_method_env_selects_barrier(""));
  CHECK_FALSE(cuopt_method_env_selects_barrier("Barrier"));
}

TEST_CASE(
    "cuOpt barrier interior - warning only for barrier + crossover")  // NOLINT
{
  SUBCASE("lone barrier with crossover warns")
  {
    const auto msg = cuopt_barrier_interior_warning(/*lone_barrier=*/true,
                                                    /*crossover=*/true,
                                                    /*returns_vertex=*/false);
    REQUIRE(msg.has_value());
    const std::string text = msg.value_or("");
    CHECK(text.find("algorithm barrier") != std::string::npos);
    CHECK(text.find("GTOPT_CUOPT_METHOD=barrier") != std::string::npos);
    CHECK(text.find("26.10.1") != std::string::npos);
    CHECK(text.find("interior") != std::string::npos);
    CHECK(text.find("dual simplex") != std::string::npos);
    CHECK(text.find("#1093") != std::string::npos);
  }
  SUBCASE("barrier without crossover: interior is what was asked")
  {
    CHECK_FALSE(cuopt_barrier_interior_warning(/*lone_barrier=*/true,
                                               /*crossover=*/false,
                                               /*returns_vertex=*/false)
                    .has_value());
  }
  SUBCASE("cuOpt >= 26.12 lone barrier (presolve off) returns the vertex")
  {
    // The flag is cuopt_barrier_presolve_off() of the solve's method and
    // gate version: no spurious warning on 26.12 final.
    const bool vertex = cuopt_barrier_presolve_off(
        k_cuopt_method_barrier, /*is_mip=*/false, 26, 12);
    CHECK_FALSE(cuopt_barrier_interior_warning(/*lone_barrier=*/true,
                                               /*crossover=*/true,
                                               vertex)
                    .has_value());
    // 26.10 (or a 26.12.0 pre-release, which gates as 26.11) still warns.
    const bool old_vertex = cuopt_barrier_presolve_off(
        k_cuopt_method_barrier, /*is_mip=*/false, 26, 11);
    CHECK(cuopt_barrier_interior_warning(/*lone_barrier=*/true,
                                         /*crossover=*/true,
                                         old_vertex)
              .has_value());
  }
  SUBCASE("any other method never warns")
  {
    CHECK_FALSE(cuopt_barrier_interior_warning(/*lone_barrier=*/false,
                                               /*crossover=*/true,
                                               /*returns_vertex=*/false)
                    .has_value());
    CHECK_FALSE(cuopt_barrier_interior_warning(/*lone_barrier=*/false,
                                               /*crossover=*/false,
                                               /*returns_vertex=*/false)
                    .has_value());
  }
}

TEST_CASE("cuOpt barrier interior - result check by solver")  // NOLINT
{
  constexpr int barrier = k_cuopt_solved_by_barrier;
  constexpr int pdlp = 1;
  constexpr int dual_simplex = 2;

  SUBCASE("barrier winner with crossover is the interior point")
  {
    // 26.10.1 and upstream main (26.12) alike: bat_single_flow_118
    // CONCURRENT + crossover won by barrier is 4.5e-5 above the vertex.
    CHECK(cuopt_result_is_barrier_interior(barrier, /*crossover=*/true, false));
  }
  SUBCASE("crossover off: the interior point is what was asked")
  {
    CHECK_FALSE(
        cuopt_result_is_barrier_interior(barrier, /*crossover=*/false, false));
  }
  SUBCASE("lone barrier on cuOpt >= 26.12 returns the vertex")
  {
    const bool vertex = cuopt_barrier_presolve_off(
        k_cuopt_method_barrier, /*is_mip=*/false, 26, 12);
    CHECK_FALSE(
        cuopt_result_is_barrier_interior(barrier, /*crossover=*/true, vertex));
    // ... but barrier winning CONCURRENT is interior on every release.
    const bool concurrent_vertex = cuopt_barrier_presolve_off(
        k_cuopt_method_concurrent, /*is_mip=*/false, 26, 12);
    CHECK_FALSE(concurrent_vertex);
    CHECK(cuopt_result_is_barrier_interior(
        barrier, /*crossover=*/true, concurrent_vertex));
  }
  SUBCASE("simplex or PDLP winners are not affected")
  {
    CHECK_FALSE(cuopt_result_is_barrier_interior(
        dual_simplex, /*crossover=*/true, false));
    CHECK_FALSE(
        cuopt_result_is_barrier_interior(pdlp, /*crossover=*/true, false));
  }
  SUBCASE("warning names the version, the default method and the issue")
  {
    const auto text = cuopt_interior_result_warning(26, 10, 1);
    CHECK(text.find("26.10.1") != std::string::npos);
    CHECK(text.find("dual simplex") != std::string::npos);
    CHECK(text.find("INTERIOR") != std::string::npos);
    CHECK(text.find("#1093") != std::string::npos);
  }
  SUBCASE("compile-time evaluable")
  {
    static_assert(cuopt_result_is_barrier_interior(
        3, /*crossover=*/true, /*lone_barrier_returns_vertex=*/false));
    static_assert(!cuopt_result_is_barrier_interior(
        2, /*crossover=*/true, /*lone_barrier_returns_vertex=*/false));
  }
}

TEST_CASE("cuOpt LP method - each algorithm means what it says")  // NOLINT
{
  // Stable first: default and dual return a vertex (#1093).
  CHECK(cuopt_lp_method_for(LPAlgo::default_algo)
        == k_cuopt_method_dual_simplex);
  CHECK(cuopt_lp_method_for(LPAlgo::dual) == k_cuopt_method_dual_simplex);
  CHECK(cuopt_lp_method_for(LPAlgo::last_algo) == k_cuopt_method_dual_simplex);
  // barrier is cuOpt's barrier, never CONCURRENT.
  CHECK(cuopt_lp_method_for(LPAlgo::barrier) == k_cuopt_method_barrier);
  // cuOpt has no primal simplex: dual simplex, with a notice.
  CHECK(cuopt_lp_method_for(LPAlgo::primal) == k_cuopt_method_dual_simplex);
  CHECK(cuopt_lp_algo_substituted(LPAlgo::primal));
  CHECK_FALSE(cuopt_lp_algo_substituted(LPAlgo::dual));
  CHECK_FALSE(cuopt_lp_algo_substituted(LPAlgo::barrier));
  CHECK_FALSE(cuopt_lp_algo_substituted(LPAlgo::default_algo));
  // Only the explicit `automatic` reaches CONCURRENT (else cuopt.prm /
  // the env var).
  CHECK(cuopt_lp_method_for(LPAlgo::automatic) == k_cuopt_method_concurrent);
  for (const auto algo :
       {
           LPAlgo::default_algo,
           LPAlgo::primal,
           LPAlgo::dual,
           LPAlgo::barrier,
           LPAlgo::last_algo,
       })
  {
    CHECK(cuopt_lp_method_for(algo) != k_cuopt_method_concurrent);
  }
  CHECK(k_cuopt_method_concurrent == 0);
  CHECK(k_cuopt_method_dual_simplex == 2);
  CHECK(k_cuopt_method_barrier == 3);
  static_assert(cuopt_lp_method_for(LPAlgo::default_algo) == 2);
  static_assert(cuopt_lp_method_for(LPAlgo::barrier) == 3);
}

TEST_CASE("cuOpt LP method - WSL2 lone-barrier guard")  // NOLINT
{
  SUBCASE("kernel strings")
  {
    CHECK(kernel_string_is_wsl("5.15.167.4-microsoft-standard-WSL2"));
    CHECK(kernel_string_is_wsl(
        "Linux version 4.4.0-19041-Microsoft (Microsoft@Microsoft.com)"));
    CHECK(kernel_string_is_wsl("6.6.36.6-MICROSOFT-standard"));
    CHECK(kernel_string_is_wsl("custom-WSL"));
    CHECK_FALSE(kernel_string_is_wsl("7.0.0-44-generic"));
    CHECK_FALSE(kernel_string_is_wsl(
        "Linux version 7.0.0-44-generic (buildd@lcy02) gcc 15"));
    CHECK_FALSE(kernel_string_is_wsl(""));
    CHECK_FALSE(kernel_string_is_wsl("micro"));
  }
  SUBCASE("barrier on WSL2 with cuOpt < 26.10 runs concurrent")
  {
    const bool wsl = kernel_string_is_wsl("5.15.167.4-microsoft-standard-WSL2");
    CHECK(cuopt_barrier_guarded_on_host(LPAlgo::barrier, wsl, 26, 8));
    CHECK(cuopt_lp_method_for_host(LPAlgo::barrier, wsl, 26, 8)
          == k_cuopt_method_concurrent);
    CHECK(cuopt_lp_method_for_host(LPAlgo::barrier, wsl, 25, 12)
          == k_cuopt_method_concurrent);
  }
  SUBCASE("barrier on WSL2 with cuOpt >= 26.10 is cuOpt's barrier")
  {
    CHECK_FALSE(
        cuopt_barrier_guarded_on_host(LPAlgo::barrier, /*wsl=*/true, 26, 10));
    CHECK(cuopt_lp_method_for_host(LPAlgo::barrier, /*wsl=*/true, 26, 10)
          == k_cuopt_method_barrier);
    CHECK(cuopt_lp_method_for_host(LPAlgo::barrier, /*wsl=*/true, 27, 0)
          == k_cuopt_method_barrier);
  }
  SUBCASE("native Linux keeps barrier on every version")
  {
    const bool wsl = kernel_string_is_wsl("7.0.0-44-generic");
    CHECK_FALSE(cuopt_barrier_guarded_on_host(LPAlgo::barrier, wsl, 26, 10));
    CHECK(cuopt_lp_method_for_host(LPAlgo::barrier, wsl, 26, 10)
          == k_cuopt_method_barrier);
  }
  SUBCASE("other algorithms are never guarded")
  {
    for (const auto algo :
         {
             LPAlgo::default_algo,
             LPAlgo::primal,
             LPAlgo::dual,
             LPAlgo::last_algo,
         })
    {
      CHECK_FALSE(cuopt_barrier_guarded_on_host(algo, /*wsl=*/true, 26, 10));
      CHECK(cuopt_lp_method_for_host(algo, /*wsl=*/true, 26, 10)
            == k_cuopt_method_dual_simplex);
    }
  }
  static_assert(kernel_string_is_wsl("x-microsoft-standard-WSL2"));
  static_assert(cuopt_lp_method_for_host(LPAlgo::barrier, /*wsl=*/true, 26, 8)
                == 0);
  static_assert(cuopt_lp_method_for_host(LPAlgo::barrier, /*wsl=*/true, 26, 10)
                == 3);
}

TEST_CASE("cuOpt LP method - barrier presolve off from 26.12")  // NOLINT
{
  constexpr int barrier = k_cuopt_method_barrier;
  SUBCASE("lone-barrier LP on cuOpt >= 26.12: presolve off")
  {
    CHECK(cuopt_barrier_presolve_off(barrier, /*is_mip=*/false, 26, 12));
    CHECK(cuopt_barrier_presolve_off(barrier, /*is_mip=*/false, 27, 0));
  }
  SUBCASE("older cuOpt keeps presolve (interior either way)")
  {
    CHECK_FALSE(cuopt_barrier_presolve_off(barrier, /*is_mip=*/false, 26, 10));
    CHECK_FALSE(cuopt_barrier_presolve_off(barrier, /*is_mip=*/false, 25, 12));
  }
  SUBCASE("other methods and MIPs keep presolve")
  {
    CHECK_FALSE(cuopt_barrier_presolve_off(
        k_cuopt_method_dual_simplex, /*is_mip=*/false, 26, 12));
    CHECK_FALSE(cuopt_barrier_presolve_off(
        k_cuopt_method_concurrent, /*is_mip=*/false, 26, 12));
    CHECK_FALSE(cuopt_barrier_presolve_off(barrier, /*is_mip=*/true, 26, 12));
  }
  SUBCASE("composes with the algorithm mapping")
  {
    const int m =
        cuopt_lp_method_for_host(LPAlgo::barrier, /*wsl=*/false, 26, 12);
    CHECK(cuopt_barrier_presolve_off(m, /*is_mip=*/false, 26, 12));
    const int d =
        cuopt_lp_method_for_host(LPAlgo::default_algo, /*wsl=*/false, 26, 12);
    CHECK_FALSE(cuopt_barrier_presolve_off(d, /*is_mip=*/false, 26, 12));
    // WSL2 + 26.10: lone barrier, which keeps presolve before 26.12.
    const int w =
        cuopt_lp_method_for_host(LPAlgo::barrier, /*wsl=*/true, 26, 10);
    CHECK_FALSE(cuopt_barrier_presolve_off(w, /*is_mip=*/false, 26, 10));
  }
  static_assert(cuopt_barrier_presolve_off(3, /*is_mip=*/false, 26, 12));
  static_assert(!cuopt_barrier_presolve_off(2, /*is_mip=*/false, 26, 12));
}

TEST_CASE(  // NOLINT
    "cuOpt fallback - a failed default solve goes to barrier (#1214)")
{
  // cuOpt runs default, dual and primal all as DUAL SIMPLEX: the cycle
  // default -> dual -> primal (max_fallbacks = 2) re-ran the method that
  // had just failed twice and never reached barrier.
  static_assert(cuopt_native_lp_algo(LPAlgo::default_algo) == LPAlgo::dual);
  static_assert(cuopt_native_lp_algo(LPAlgo::dual) == LPAlgo::dual);
  static_assert(cuopt_native_lp_algo(LPAlgo::primal) == LPAlgo::dual);
  static_assert(cuopt_native_lp_algo(LPAlgo::barrier) == LPAlgo::barrier);

  const auto cuopt = [](LPAlgo a) { return cuopt_native_lp_algo(a); };
  const auto walk = [&](LPAlgo start, int fallbacks)
  {
    std::vector<LPAlgo> ran {cuopt(start)};
    auto algo = start;
    for (int i = 0; i < fallbacks; ++i) {
      algo = next_distinct_fallback_algo(algo, cuopt);
      ran.push_back(cuopt(algo));
    }
    return ran;
  };

  SUBCASE("default: the first fallback is barrier")
  {
    CHECK(next_distinct_fallback_algo(LPAlgo::default_algo, cuopt)
          == LPAlgo::barrier);
    const auto ran = walk(LPAlgo::default_algo, 2);
    CHECK(ran
          == std::vector {
              LPAlgo::dual,
              LPAlgo::barrier,
              LPAlgo::dual,
          });
  }
  SUBCASE("dual and primal skip to barrier, barrier to dual")
  {
    CHECK(next_distinct_fallback_algo(LPAlgo::dual, cuopt) == LPAlgo::barrier);
    CHECK(next_distinct_fallback_algo(LPAlgo::primal, cuopt)
          == LPAlgo::barrier);
    CHECK(next_distinct_fallback_algo(LPAlgo::barrier, cuopt) == LPAlgo::dual);
  }
  SUBCASE("no two consecutive attempts run the same cuOpt method")
  {
    for (const auto start :
         {
             LPAlgo::default_algo,
             LPAlgo::dual,
             LPAlgo::primal,
             LPAlgo::barrier,
         })
    {
      CAPTURE(start);
      const auto ran = walk(start, 4);
      for (std::size_t i = 1; i < ran.size(); ++i) {
        CHECK(ran[i] != ran[i - 1]);
      }
    }
  }
  SUBCASE("a backend running every algorithm keeps the plain cycle")
  {
    const auto identity = [](LPAlgo a) { return a; };
    for (const auto a :
         {
             LPAlgo::default_algo,
             LPAlgo::dual,
             LPAlgo::primal,
             LPAlgo::barrier,
             LPAlgo::last_algo,
         })
    {
      CAPTURE(a);
      CHECK(next_distinct_fallback_algo(a, identity) == next_fallback_algo(a));
    }
  }
}
