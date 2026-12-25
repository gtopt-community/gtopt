// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cuopt_prm_presolve.cpp
 * @brief     A cuopt.cfg/.prm `presolve` must not undo the version policy
 *            (no GPU).
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The tuning-file pairs are applied after the plugin's defaults, so
 * `presolve 2` on cuOpt < 26.12 brought back PSLP's infeasible-reported-
 * OPTIMAL LPs (#1082), `presolve 1` PAPILO's PDLP + crossover
 * crash, and on >= 26.12 any presolve broke the lone barrier's vertex
 * (#1093).  cuopt_prm_presolve_decision() refuses those for LPs.
 */

#include <string>

#include <doctest/doctest.h>
#include <gtopt/cuopt_presolve_default.hpp>

using namespace gtopt;

namespace
{
constexpr int dual = k_cuopt_method_dual_simplex;
constexpr int barrier = k_cuopt_method_barrier;
constexpr int concurrent = k_cuopt_method_concurrent;
}  // namespace

TEST_CASE("cuOpt prm presolve - cuOpt < 26.12 LPs refuse presolve")  // NOLINT
{
  for (const char* value : {"1", "2", "-1"}) {  // PAPILO, PSLP, default
    CAPTURE(value);
    for (const int method : {dual, barrier, concurrent}) {
      CAPTURE(method);
      CHECK(cuopt_prm_presolve_decision(value, false, method, 26, 10)
            == CuOptPrmPresolve::refused_pslp_unfixed);
      // a 26.12.0 pre-release gates as 26.11
      CHECK(cuopt_prm_presolve_decision(value, false, method, 26, 11)
            == CuOptPrmPresolve::refused_pslp_unfixed);
    }
  }
  SUBCASE("presolve 0 and MIPs pass")
  {
    CHECK(cuopt_prm_presolve_decision("0", false, dual, 26, 10)
          == CuOptPrmPresolve::keep);
    CHECK(cuopt_prm_presolve_decision("2", true, dual, 26, 10)
          == CuOptPrmPresolve::keep);
    CHECK(cuopt_prm_presolve_decision("1", true, barrier, 26, 12)
          == CuOptPrmPresolve::keep);
  }
}

TEST_CASE("cuOpt prm presolve - cuOpt >= 26.12")  // NOLINT
{
  SUBCASE("lone-barrier LP: presolve refused (vertex needs it off)")
  {
    CHECK(cuopt_prm_presolve_decision("2", false, barrier, 26, 12)
          == CuOptPrmPresolve::refused_barrier_vertex);
    CHECK(cuopt_prm_presolve_decision("1", false, barrier, 27, 0)
          == CuOptPrmPresolve::refused_barrier_vertex);
    CHECK(cuopt_prm_presolve_decision("0", false, barrier, 26, 12)
          == CuOptPrmPresolve::keep);
  }
  SUBCASE("other methods: the user's presolve is honoured")
  {
    CHECK(cuopt_prm_presolve_decision("2", false, dual, 26, 12)
          == CuOptPrmPresolve::keep);
    CHECK(cuopt_prm_presolve_decision("1", false, concurrent, 26, 12)
          == CuOptPrmPresolve::keep);
  }
  static_assert(cuopt_prm_presolve_decision("2", false, barrier, 26, 12)
                == CuOptPrmPresolve::refused_barrier_vertex);
}

TEST_CASE("cuOpt prm presolve - refusal messages")  // NOLINT
{
  CHECK(cuopt_prm_presolve_message(CuOptPrmPresolve::keep, "2", "26.12.0")
            .empty());
  const auto unfixed = cuopt_prm_presolve_message(
      CuOptPrmPresolve::refused_pslp_unfixed, "2", "26.10.1");
  CHECK(unfixed.find("presolve 2") != std::string::npos);
  CHECK(unfixed.find("26.10.1") != std::string::npos);
  CHECK(unfixed.find("#1082") != std::string::npos);
  const auto vertex = cuopt_prm_presolve_message(
      CuOptPrmPresolve::refused_barrier_vertex, "1", "26.12.0");
  CHECK(vertex.find("presolve 1") != std::string::npos);
  CHECK(vertex.find("#1093") != std::string::npos);
}
