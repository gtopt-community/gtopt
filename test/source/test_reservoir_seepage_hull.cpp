// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reservoir_seepage_hull.cpp
 * @brief     Seepage without a free outlet: `convex_hull` and `exact_mip`
 *
 * `seepage_mode = max_of_lines` (default) writes `q >= c_k + s_k·efin`
 * for every segment plus one chord cap.  Two ways the seepage leaves
 * the curve are reproduced here:
 *
 * - bypass: the seepage outlet feeds a downstream turbine and the main
 *   turbine is capped, so the water is worth more through the outlet;
 *   q climbs to the chord cap, above the curve (fictitious seepage,
 *   bounded by the chord gap);
 * - non-convex curve (the CEN CIPRESES curve: concave, then convex):
 *   the max of the lines forces more seepage than the curve whenever
 *   the water has value.
 *
 * `convex_hull` writes the convex hull of the curve's graph over the
 * efin range (tightest LP form; gaps logged), `exact_mip` adds one
 * binary per piece and keeps q on the curve.
 */

#include <algorithm>
#include <cmath>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_seepage_hull.hpp>
#include <gtopt/reservoir_seepage_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

// Unique helper names: the test suite is a unity build.
namespace
{

constexpr Real seep_hull_cip_emin = 4.71636;
constexpr Real seep_hull_cip_emax = 176.91392;

/// CEN CIPRESES seepage (cl_base, plpfilemb.dat): concave at 70 hm³,
/// convex at 98 hm³, continuous.
std::vector<ReservoirSeepageSegment> seep_hull_cipreses()
{
  return {
      {.volume = 0.0,
       .slope = 0.2065027092086164,
       .constant = -0.97394111760315},
      {.volume = 70.0, .slope = 0.019689188, .constant = 12.10300518},
      {.volume = 98.0, .slope = 0.077987072, .constant = 6.389812555},
  };
}

/// CEN 2026-10 Colbún curve (convex, one jump at 660.6 hm³).
std::vector<ReservoirSeepageSegment> seep_hull_colbun()
{
  return {
      {.volume = 0.0, .slope = 0.0, .constant = 0.0},
      {.volume = 660.6, .slope = 0.004061368, .constant = -1.868229129},
      {.volume = 750.0, .slope = 0.011517246, .constant = -7.605085852},
      {.volume = 979.5, .slope = 0.011894884, .constant = -7.924137075},
  };
}

/// The PLP curve max(0, line of the segment selected at V).
Real seep_hull_plp_q(const std::vector<ReservoirSeepageSegment>& segs, Real v)
{
  const auto c = select_seepage_coeffs(segs, v);
  return std::max(0.0, c.intercept + (c.slope * v));
}

/// One reservoir, a free hydro unit and a seepage waterway, one 720 h
/// block.
///
/// - `bypass = false`: the seepage drains; `efin` has a 1e6 $/hm³ target
///   at emax, so every hm³ of seepage costs and q is as small as the
///   rows allow (the water has value);
/// - `bypass = true`: the seepage feeds a downstream turbine and the
///   main turbine waterway is capped at 1 m³/s, so q is as large as the
///   rows allow (the water is worth more through the outlet).
System seep_hull_system(std::string name,
                        std::vector<ReservoirSeepageSegment> segments,
                        Real emin,
                        Real emax,
                        Real eini,
                        bool bypass)
{
  System sys {
      .name = "seepage_hull",
      .bus_array = {{.uid = Uid {1}, .name = "b1"}},
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .capacity = 4000.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "hydro",
                  .bus = Uid {1},
                  .gcost = 0.0,
                  .capacity = 10000.0,
              },
              {
                  .uid = Uid {2},
                  .name = "thermal",
                  .bus = Uid {1},
                  .gcost = 100.0,
                  .capacity = 10000.0,
              },
          },
      .junction_array =
          {
              {.uid = Uid {1}, .name = "j_rsv"},
              {.uid = Uid {2}, .name = "j_drain", .drain = true},
          },
      .waterway_array =
          {
              {
                  .uid = Uid {1},
                  .name = "ww_turb",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .fmin = 0.0,
                  .fmax = bypass ? 1.0 : 0.0,
              },
              {
                  .uid = Uid {2},
                  .name = "ww_filt",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .fmin = 0.0,
                  .fmax = 1000.0,
              },
          },
      .reservoir_array =
          {
              {
                  .uid = Uid {1},
                  .name = "rsv",
                  .junction = Uid {1},
                  .capacity = emax,
                  .emin = emin,
                  .emax = emax,
                  .eini = eini,
              },
          },
      .reservoir_seepage_array =
          {
              {
                  .uid = Uid {1},
                  .name = std::move(name),
                  .waterway = Uid {2},
                  .reservoir = Uid {1},
                  .segments = std::move(segments),
              },
          },
      .turbine_array =
          {
              {
                  .uid = Uid {1},
                  .name = "tur",
                  .waterway = Uid {1},
                  .generator = Uid {1},
                  .production_factor = 1.0,
              },
          },
  };
  if (bypass) {
    sys.junction_array.push_back({.uid = Uid {3}, .name = "j_down"});
    sys.waterway_array[1].junction_b = Uid {3};
    sys.waterway_array.push_back({
        .uid = Uid {3},
        .name = "ww_down",
        .junction_a = Uid {3},
        .junction_b = Uid {2},
        .fmin = 0.0,
        .fmax = 10000.0,
    });
    sys.generator_array.push_back({
        .uid = Uid {3},
        .name = "hydro_down",
        .bus = Uid {1},
        .gcost = 0.0,
        .capacity = 10000.0,
    });
    sys.turbine_array.push_back({
        .uid = Uid {2},
        .name = "tur_down",
        .waterway = Uid {3},
        .generator = Uid {3},
        .production_factor = 1.0,
    });
  } else {
    sys.reservoir_array[0].efin = emax;
    sys.reservoir_array[0].efin_cost = 1.0e6;
  }
  return sys;
}

Simulation seep_hull_month()
{
  return {
      .block_array = {{.uid = Uid {1}, .duration = 720}},
      .stage_array = {{.uid = Uid {1}, .first_block = 0, .count_block = 1}},
      .scenario_array = {{.uid = Uid {0}}},
  };
}

PlanningOptionsLP seep_hull_options(OptName mode)
{
  PlanningOptions po;
  po.model_options.scale_objective = OptReal {1.0};
  po.model_options.seepage_mode = std::move(mode);
  return PlanningOptionsLP {std::move(po)};
}

struct SeepHullSolved
{
  Real efin {0.0};
  Real q {0.0};
  std::size_t curve_rows {0};
  std::size_t integer_cols {0};
};

SeepHullSolved seep_hull_solve(const System& system,
                               const PlanningOptionsLP& options)
{
  const auto simulation = seep_hull_month();
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  const auto result = lp.resolve();
  REQUIRE(result.has_value());
  REQUIRE(lp.is_optimal());
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto& rsv = system_lp.elements<ReservoirLP>().front();
  const auto& seep = system_lp.elements<ReservoirSeepageLP>().front();
  const auto sol = lp.get_col_sol();
  SeepHullSolved out;
  out.efin = sol[static_cast<std::size_t>(rsv.efin_col_at(scenario, stage))];
  const auto& cols = seep.seepage_cols_at(scenario, stage);
  REQUIRE(cols.size() == 1);
  out.q = sol[static_cast<std::size_t>(cols.begin()->second)];
  for (const auto& [buid, rows] :
       seep.seepage_segment_rows_at_or_empty(scenario, stage))
  {
    out.curve_rows += rows.size();
  }
  out.integer_cols =
      simulation_lp.integer_variables(SceneIndex {0}, PhaseIndex {0}).size();
  return out;
}

}  // namespace

TEST_CASE("SeepageMode convex_hull / exact_mip names")  // NOLINT
{
  CHECK(enum_from_name<SeepageMode>("convex_hull") == SeepageMode::convex_hull);
  CHECK(enum_from_name<SeepageMode>("exact_mip") == SeepageMode::exact_mip);
  CHECK(enum_name(SeepageMode::convex_hull) == "convex_hull");
  CHECK(enum_name(SeepageMode::exact_mip) == "exact_mip");
  CHECK(seep_hull_options("convex_hull").seepage_mode()
        == SeepageMode::convex_hull);
  CHECK(seep_hull_options("exact_mip").seepage_mode()
        == SeepageMode::exact_mip);
  CHECK(seepage_mode_uses_curve_at_efin(SeepageMode::convex_hull));
  CHECK(seepage_mode_uses_curve_at_efin(SeepageMode::exact_mip));
  CHECK(seepage_mode_uses_curve_at_efin(SeepageMode::max_of_lines));
  CHECK_FALSE(seepage_mode_uses_curve_at_efin(SeepageMode::segment_at_start));
}

TEST_CASE("seepage hull geometry")  // NOLINT
{
  SUBCASE("single segment through the origin: exact, no gap")
  {
    const std::vector<ReservoirSeepageSegment> segs {
        {.volume = 0.0, .slope = 0.02, .constant = 0.0},
    };
    const auto pieces = seepage_curve_pieces(segs, 0.0, 10.0, 500.0);
    REQUIRE(pieces.size() == 1);
    CHECK(seepage_curvature(pieces, 1e-6) == SeepageCurvature::linear);
    const auto hull = seepage_convex_hull(pieces);
    REQUIRE(hull.lower.size() == 1);
    REQUIRE(hull.upper.size() == 1);
    CHECK(hull.lower[0].slope == doctest::Approx(0.02));
    CHECK(hull.upper[0].slope == doctest::Approx(0.02));
    CHECK(hull.lower[0].constant == doctest::Approx(0.0));
    CHECK(hull.above_gap == doctest::Approx(0.0));
    CHECK(hull.below_gap == doctest::Approx(0.0));
  }

  SUBCASE("negative constant is clipped at fmin: convex kink")
  {
    const std::vector<ReservoirSeepageSegment> segs {
        {.volume = 0.0, .slope = 0.01, .constant = -2.0},
    };
    const auto pieces = seepage_curve_pieces(segs, 0.0, 0.0, 400.0);
    REQUIRE(pieces.size() == 2);
    CHECK(pieces[0].v1 == doctest::Approx(200.0));
    CHECK(pieces[0].slope == doctest::Approx(0.0));
    CHECK(seepage_curvature(pieces, 1e-6) == SeepageCurvature::convex);
    const auto hull = seepage_convex_hull(pieces);
    // Chord (0, 0) – (400, 2): 0.005·V, 1 m³/s above the curve at 200.
    REQUIRE(hull.upper.size() == 1);
    CHECK(hull.upper[0].slope == doctest::Approx(0.005));
    CHECK(hull.above_gap == doctest::Approx(1.0));
    CHECK(hull.above_volume == doctest::Approx(200.0));
    CHECK(hull.below_gap == doctest::Approx(0.0));
  }

  SUBCASE("concave curve: chord below, the lines above")
  {
    const std::vector<ReservoirSeepageSegment> segs {
        {.volume = 0.0, .slope = 0.2, .constant = 0.0},
        {.volume = 50.0, .slope = 0.05, .constant = 7.5},
    };
    const auto pieces = seepage_curve_pieces(segs, 0.0, 0.0, 100.0);
    CHECK(seepage_curvature(pieces, 1e-6) == SeepageCurvature::concave);
    const auto hull = seepage_convex_hull(pieces);
    REQUIRE(hull.lower.size() == 1);
    CHECK(hull.lower[0].slope == doctest::Approx(0.125));  // (0,0)–(100,12.5)
    CHECK(hull.upper.size() == 2);
    CHECK(hull.above_gap == doctest::Approx(0.0));
    // Chord at 50: 6.25 vs the curve 10.
    CHECK(hull.below_gap == doctest::Approx(3.75));
    CHECK(hull.below_volume == doctest::Approx(50.0));
  }

  SUBCASE("CIPRESES (mixed): hull gaps")
  {
    const auto pieces = seepage_curve_pieces(
        seep_hull_cipreses(), 0.0, seep_hull_cip_emin, seep_hull_cip_emax);
    CHECK(seepage_curvature(pieces, 1e-3) == SeepageCurvature::mixed);
    const auto hull = seepage_convex_hull(pieces);
    CHECK(hull.lower.size() == 1);  // the chord
    CHECK(hull.upper.size() == 2);  // (4.7, 0)–(70, 13.48)–(176.9, 20.19)
    CHECK(hull.below_gap == doctest::Approx(5.828012642).epsilon(1e-6));
    CHECK(hull.below_volume == doctest::Approx(70.0));
    CHECK(hull.above_gap == doctest::Approx(1.204842241).epsilon(1e-6));
    CHECK(hull.above_volume == doctest::Approx(98.0));
    for (const Real v : {seep_hull_cip_emin, 30.0, 70.0, 98.0, 150.0}) {
      CAPTURE(v);
      CHECK(seepage_curve_value(pieces, v)
            == doctest::Approx(seep_hull_plp_q(seep_hull_cipreses(), v)));
    }
  }

  SUBCASE("Colbún: convex with a jump at 660.6 hm³")
  {
    const auto pieces =
        seepage_curve_pieces(seep_hull_colbun(), 0.0, 381.6243, 1553.2459);
    // The jump (0 → 0.815 m³/s) makes the shape mixed; the hull's lower
    // side passes through the foot of the jump, so the only gap below
    // the curve is the jump itself, at the break-point.
    CHECK(seepage_curvature(pieces, 1e-3) == SeepageCurvature::mixed);
    const auto hull = seepage_convex_hull(pieces);
    CHECK(hull.upper.size() == 1);
    CHECK(hull.below_gap
          == doctest::Approx(-1.868229129 + (0.004061368 * 660.6)));
    CHECK(hull.below_volume == doctest::Approx(660.6));
    CHECK(hull.above_gap > 2.0);
  }

  SUBCASE("big-M covers the curve")
  {
    const auto pieces = seepage_curve_pieces(
        seep_hull_cipreses(), 0.0, seep_hull_cip_emin, seep_hull_cip_emax);
    for (std::size_t p = 0; p < pieces.size(); ++p) {
      const auto [above, below] = seepage_piece_big_m(pieces, p);
      for (int i = 0; i <= 344; ++i) {
        const Real v = seep_hull_cip_emin + (0.5 * i);
        const Real d = seepage_curve_value(pieces, v) - pieces[p].at(v);
        CHECK(d <= above + 1e-9);
        CHECK(-d <= below + 1e-9);
      }
    }
  }

  SUBCASE("degenerate ranges")
  {
    CHECK(seepage_curve_pieces({}, 0.0, 0.0, 1.0).empty());
    CHECK(seepage_curve_pieces(seep_hull_cipreses(), 0.0, 2.0, 1.0).empty());
    const auto one =
        seepage_curve_pieces(seep_hull_cipreses(), 0.0, 80.0, 80.0);
    REQUIRE(one.size() == 1);
    const auto hull = seepage_convex_hull(one);
    REQUIRE(hull.lower.size() == 1);
    CHECK(hull.lower[0].constant
          == doctest::Approx(seep_hull_plp_q(seep_hull_cipreses(), 80.0)));
  }
}

TEST_CASE("seepage rows without roundoff residuals")  // NOLINT
{
  // CEN PET 2027 Colbún: 0.0118 · 660.7033898305084 − 7.7963 cancels to
  // ~1e-15 instead of 0, and the hull edge (381.6, 0)–(660.7, 1e-15) had a
  // slope of 3e-18.
  const std::vector<ReservoirSeepageSegment> colbun {
      {.volume = 0.0, .slope = 0.0, .constant = 0.0},
      {.volume = 381.6, .slope = 0.0, .constant = 0.0},
      {.volume = 660.7033898305084, .slope = 0.0118, .constant = -7.7963},
  };
  // Zero, or a real coefficient: nothing in between.
  const auto clean = [](Real x) { return x == 0.0 || std::abs(x) > 1e-9; };

  SUBCASE("hull of the Colbún curve")
  {
    const auto pieces = seepage_curve_pieces(colbun, 0.0, 381.6243, 1553.2459);
    const auto hull = seepage_convex_hull(pieces);
    for (const auto* lines : {&hull.lower, &hull.upper}) {
      for (const auto& line : *lines) {
        CAPTURE(line.slope);
        CAPTURE(line.constant);
        CHECK(clean(line.slope));
        CHECK(clean(line.constant));
      }
    }
    // The flat part once, then the sloped line, on the curve.
    REQUIRE(hull.lower.size() == 2);
    CHECK(hull.lower[0].slope == 0.0);
    CHECK(hull.lower[0].constant == 0.0);
    CHECK(hull.lower[1].slope == doctest::Approx(0.0118));
    CHECK(hull.lower[1].constant == doctest::Approx(-7.7963));
    CHECK(hull.below_gap == doctest::Approx(0.0));
    for (std::size_t p = 0; p < pieces.size(); ++p) {
      const auto [above, below] = seepage_piece_big_m(pieces, p);
      CHECK(clean(above));
      CHECK(clean(below));
    }
  }

  SUBCASE("the rows of every mode")
  {
    for (const auto* mode : {"convex_hull", "max_of_lines", "exact_mip"}) {
      CAPTURE(mode);
      const auto system = seep_hull_system(
          "colbun", colbun, 381.6243, 1553.2459, 700.0, /*bypass=*/false);
      const auto simulation = seep_hull_month();
      const auto options = seep_hull_options(OptName {mode});
      SimulationLP simulation_lp(simulation, options);
      SystemLP system_lp(system, simulation_lp);
      auto&& lp = system_lp.linear_interface();
      const auto& scenario = simulation_lp.scenarios().front();
      const auto& stage = simulation_lp.stages().front();
      const auto efin = system_lp.elements<ReservoirLP>().front().efin_col_at(
          scenario, stage);
      const auto& seep = system_lp.elements<ReservoirSeepageLP>().front();
      std::size_t nrows = 0;
      for (const auto& [buid, rows] :
           seep.seepage_segment_rows_at_or_empty(scenario, stage))
      {
        for (const auto& row : rows) {
          CHECK(clean(lp.get_coeff(row, efin)));
          ++nrows;
        }
      }
      CHECK(nrows > 0);
    }
  }

  SUBCASE("residuals in the input data are dropped, small values are kept")
  {
    const auto residual =
        seepage_drop_residual({.slope = 2e-19, .constant = -1.2e-15}, colbun);
    CHECK(residual.slope == 0.0);
    CHECK(residual.constant == 0.0);
    // Per-stage slope / constant, no segments.
    const auto stage_line =
        seepage_drop_residual({.slope = 2e-19, .constant = 5.0},
                              std::span<const ReservoirSeepageSegment> {});
    CHECK(stage_line.slope == 0.0);
    CHECK(stage_line.constant == 5.0);
    // 1e-9 m³/s per hm³ is 1e-6 m³/s over 1000 hm³: data, not roundoff.
    const auto small =
        seepage_drop_residual({.slope = 1e-9, .constant = 1e-6}, colbun);
    CHECK(small.slope == 1e-9);
    CHECK(small.constant == 1e-6);
    // The lines of the curve itself pass unchanged.
    const auto kept =
        seepage_drop_residual({.slope = 0.0118, .constant = -7.7963}, colbun);
    CHECK(kept.slope == 0.0118);
    CHECK(kept.constant == -7.7963);
  }
}

TEST_CASE("Seepage bypass reproducer: Colbún, convex")  // NOLINT
{
  // The seepage outlet feeds a downstream turbine and the main turbine is
  // capped: the water is worth more through the outlet.
  const auto curve_at = [](Real v)
  { return seep_hull_plp_q(seep_hull_colbun(), v); };
  const auto pieces =
      seepage_curve_pieces(seep_hull_colbun(), 0.0, 381.6243, 1553.2459);
  const auto hull = seepage_convex_hull(pieces);

  SUBCASE("max_of_lines (default): fictitious seepage up to the chord")
  {
    const auto got = seep_hull_solve(seep_hull_system("colbun_mol",
                                                      seep_hull_colbun(),
                                                      381.6243,
                                                      1553.2459,
                                                      1059.0,
                                                      /*bypass=*/true),
                                     seep_hull_options("max_of_lines"));
    const Real fictitious = got.q - curve_at(got.efin);
    CAPTURE(got.efin);
    CAPTURE(got.q);
    CHECK(fictitious > 0.1);
    CHECK(fictitious <= hull.above_gap + 1e-6);
  }

  SUBCASE("convex_hull: same chord, same bound")
  {
    const auto got = seep_hull_solve(seep_hull_system("colbun_hull",
                                                      seep_hull_colbun(),
                                                      381.6243,
                                                      1553.2459,
                                                      1059.0,
                                                      /*bypass=*/true),
                                     seep_hull_options("convex_hull"));
    CHECK(got.q - curve_at(got.efin) <= hull.above_gap + 1e-6);
    CHECK(got.q - curve_at(got.efin) > 0.1);
    CHECK(got.integer_cols == 0);
  }

  SUBCASE("exact_mip: on the curve")
  {
    const auto got = seep_hull_solve(seep_hull_system("colbun_mip",
                                                      seep_hull_colbun(),
                                                      381.6243,
                                                      1553.2459,
                                                      1059.0,
                                                      /*bypass=*/true),
                                     seep_hull_options("exact_mip"));
    CAPTURE(got.efin);
    CHECK(got.q == doctest::Approx(curve_at(got.efin)).epsilon(1e-6));
    CHECK(got.integer_cols == pieces.size());
  }

  SUBCASE("segment_at_start: on the frozen line")
  {
    const auto got = seep_hull_solve(seep_hull_system("colbun_sas",
                                                      seep_hull_colbun(),
                                                      381.6243,
                                                      1553.2459,
                                                      1059.0,
                                                      /*bypass=*/true),
                                     seep_hull_options("segment_at_start"));
    CHECK(got.q
          == doctest::Approx(-7.924137075 + (0.011894884 * got.efin))
                 .epsilon(1e-6));
  }
}

TEST_CASE("Seepage non-convex reproducer: CIPRESES")  // NOLINT
{
  // Water has value (efin target at emax, 1e6 $/hm³): q is as small as
  // the rows allow.  Main turbine closed, so efin = eini − 2.592·q.
  const auto curve_at = [](Real v)
  { return seep_hull_plp_q(seep_hull_cipreses(), v); };
  const auto pieces = seepage_curve_pieces(
      seep_hull_cipreses(), 0.0, seep_hull_cip_emin, seep_hull_cip_emax);
  const auto hull = seepage_convex_hull(pieces);
  const auto system = [](std::string name)
  {
    return seep_hull_system(std::move(name),
                            seep_hull_cipreses(),
                            seep_hull_cip_emin,
                            seep_hull_cip_emax,
                            60.0,
                            /*bypass=*/false);
  };

  SUBCASE("max_of_lines: the max of the lines forces extra seepage")
  {
    const auto got =
        seep_hull_solve(system("cip_mol"), seep_hull_options("max_of_lines"));
    CAPTURE(got.efin);
    // The segment-2 line (12.1 + 0.0197·V) is above the curve below 70.
    CHECK(got.q - curve_at(got.efin) > 1.0);
  }

  SUBCASE("convex_hull: below the curve by at most the hull gap")
  {
    const auto got =
        seep_hull_solve(system("cip_hull"), seep_hull_options("convex_hull"));
    CAPTURE(got.efin);
    const Real hidden = curve_at(got.efin) - got.q;
    CHECK(hidden > 1.0);
    CHECK(hidden <= hull.below_gap + 1e-6);
    CHECK(got.curve_rows == hull.lower.size() + hull.upper.size());
  }

  SUBCASE("exact_mip: on the curve")
  {
    const auto got =
        seep_hull_solve(system("cip_mip"), seep_hull_options("exact_mip"));
    CAPTURE(got.efin);
    CHECK(got.q == doctest::Approx(curve_at(got.efin)).epsilon(1e-6));
    CHECK(got.efin == doctest::Approx(60.0 - (2.592 * got.q)).epsilon(1e-6));
  }

  SUBCASE("segment_at_start: the segment of eini")
  {
    const auto got = seep_hull_solve(system("cip_sas"),
                                     seep_hull_options("segment_at_start"));
    CHECK(
        got.q
        == doctest::Approx(-0.97394111760315 + (0.2065027092086164 * got.efin))
               .epsilon(1e-6));
  }

  SUBCASE("convex_hull logs its gaps once")
  {
    const gtopt::test::LogCapture logs;
    std::ignore = seep_hull_solve(system("cip_hull_log"),
                                  seep_hull_options("convex_hull"));
    CHECK(logs.contains("'cip_hull_log'"));
    CHECK(logs.contains("mixed curve"));
    CHECK(logs.contains("5.828 m³/s below it"));
  }

  SUBCASE("max_of_lines logs the chord gap once")
  {
    const gtopt::test::LogCapture logs;
    std::ignore = seep_hull_solve(seep_hull_system("colbun_chord_log",
                                                   seep_hull_colbun(),
                                                   381.6243,
                                                   1553.2459,
                                                   1059.0,
                                                   /*bypass=*/true),
                                  seep_hull_options("max_of_lines"));
    CHECK(logs.contains("'colbun_chord_log'"));
    CHECK(logs.contains("chord cap"));
  }
}

TEST_CASE("Seepage exact_mip needs the monolithic method")  // NOLINT
{
  Planning planning;
  planning.system = seep_hull_system("cip_gate",
                                     seep_hull_cipreses(),
                                     seep_hull_cip_emin,
                                     seep_hull_cip_emax,
                                     60.0,
                                     /*bypass=*/false);
  planning.simulation = seep_hull_month();
  planning.options.model_options.seepage_mode = "exact_mip";
  const auto has = [](const std::vector<std::string>& v, std::string_view s)
  {
    return std::ranges::any_of(
        v, [&](const auto& m) { return m.find(s) != std::string::npos; });
  };

  SUBCASE("monolithic: accepted")
  {
    const auto r = validate_planning(planning);
    CHECK_FALSE(has(r.errors, "exact_mip"));
  }
  SUBCASE("sddp: rejected")
  {
    planning.options.method = MethodType::sddp;
    const auto r = validate_planning(planning);
    CHECK(has(r.errors, "model_options.seepage_mode = exact_mip adds integer"));
    CHECK(has(r.errors, "method = 'sddp'"));
  }
  SUBCASE("cascade, global exact_mip: rejected")
  {
    planning.options.method = MethodType::cascade;
    const auto r = validate_planning(planning);
    CHECK(has(r.errors, "model_options.seepage_mode = exact_mip adds integer"));
  }
  SUBCASE("cascade, exact_mip only on a level: rejected")
  {
    planning.options.method = MethodType::cascade;
    planning.options.model_options.seepage_mode = "convex_hull";
    ModelOptions level_mo;
    level_mo.seepage_mode = OptName {"exact_mip"};
    planning.options.cascade_options.level_array = {
        CascadeLevel {},
        CascadeLevel {.model_options = level_mo},
    };
    const auto r = validate_planning(planning);
    CHECK(has(r.errors,
              "cascade_options.level_array.1.model_options.seepage_mode"));
    CHECK_FALSE(has(r.errors, "level_array.0"));
  }
  SUBCASE("cascade, exact_mip on the cascade base: rejected")
  {
    planning.options.method = MethodType::cascade;
    planning.options.model_options.seepage_mode = "convex_hull";
    planning.options.cascade_options.model_options.seepage_mode =
        OptName {"exact_mip"};
    const auto r = validate_planning(planning);
    CHECK(has(r.errors, "cascade_options.model_options.seepage_mode"));
  }
  SUBCASE("monolithic ignores cascade levels")
  {
    ModelOptions level_mo;
    level_mo.seepage_mode = OptName {"exact_mip"};
    planning.options.cascade_options.level_array = {
        CascadeLevel {.model_options = level_mo},
    };
    const auto r = validate_planning(planning);
    CHECK_FALSE(has(r.errors, "exact_mip"));
  }
  SUBCASE("sddp, scoped to another reservoir: accepted")
  {
    planning.options.method = MethodType::sddp;
    planning.options.model_options.seepage_mode_reservoirs =
        std::vector<SingleId> {
            Name {"other"},
        };
    const auto r = validate_planning(planning);
    CHECK_FALSE(has(r.errors, "exact_mip"));
  }
  SUBCASE("convex_hull under sddp: no convexity warning, no error")
  {
    planning.options.method = MethodType::sddp;
    planning.options.model_options.seepage_mode = "convex_hull";
    const auto r = validate_planning(planning);
    CHECK_FALSE(has(r.errors, "seepage"));
    CHECK_FALSE(has(r.warnings, "not convex"));
  }
}

TEST_CASE("SDDP with convex_hull seepage: cuts stay valid")  // NOLINT
{
  // Mixed curve on the 5-phase fixture (0..500 hm³): concave at 200,
  // convex at 350, continuous.  The hull rows are fixed, so the phase
  // LPs do not depend on the trial state: LB ≤ monolithic ≤ UB and
  // SDDP converges to the monolithic optimum.
  const auto add_seepage = [](Planning& planning)
  {
    auto& sys = planning.system;
    sys.waterway_array.push_back({
        .uid = Uid {2},
        .name = "ww_filt",
        .junction_a = Uid {1},
        .junction_b = Uid {2},
        .fmin = 0.0,
        .fmax = 100.0,
    });
    sys.reservoir_seepage_array = {
        {
            .uid = Uid {1},
            .name = "filt_hull",
            .waterway = Uid {2},
            .reservoir = Uid {1},
            .segments =
                {
                    {.volume = 0.0, .slope = 0.04, .constant = 0.0},
                    {.volume = 200.0, .slope = 0.01, .constant = 6.0},
                    {.volume = 350.0, .slope = 0.05, .constant = -8.0},
                },
        },
    };
    planning.options.model_options.seepage_mode = "convex_hull";
  };

  auto mono_planning = make_5phase_reservoir_planning();
  add_seepage(mono_planning);
  PlanningLP mono(std::move(mono_planning));
  const auto mono_result = mono.resolve();
  REQUIRE(mono_result.has_value());
  double mono_total = 0.0;
  for (int p = 0; p < 5; ++p) {
    mono_total += mono.system(first_scene_index(), PhaseIndex {p})
                      .linear_interface()
                      .get_obj_value_raw();
  }
  CHECK(mono_total > 0.0);

  auto sddp_planning = make_5phase_reservoir_planning();
  add_seepage(sddp_planning);
  PlanningLP plp(std::move(sddp_planning));
  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 50;
  sddp_opts.convergence_tol = 1e-4;
  SDDPMethod sddp(plp, sddp_opts);
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  const auto& last = results->back();
  CHECK(last.converged);
  for (const auto& it : *results) {
    CAPTURE(it.iteration_index);
    CHECK(it.lower_bound <= (mono_total * (1.0 + 1e-6)) + 1e-6);
  }
  CHECK(last.upper_bound == doctest::Approx(mono_total).epsilon(0.01));
  CHECK(last.lower_bound == doctest::Approx(mono_total).epsilon(0.01));

  // The update_lp hook is a no-op for the hull rows.
  auto& sys0 = plp.system(first_scene_index(), PhaseIndex {0});
  auto& seep = sys0.elements<ReservoirSeepageLP>().front();
  const auto& sim = plp.simulation();
  CHECK(seep.update_lp(sys0, sim.scenarios().front(), sim.stages().front())
        == 0);
}

namespace
{

/// Three 720 h stages in one phase.
Simulation seep_hull_three_months()
{
  return {
      .block_array =
          {
              {.uid = Uid {1}, .duration = 720},
              {.uid = Uid {2}, .duration = 720},
              {.uid = Uid {3}, .duration = 720},
          },
      .stage_array =
          {
              {.uid = Uid {1}, .first_block = 0, .count_block = 1},
              {.uid = Uid {2}, .first_block = 1, .count_block = 1},
              {.uid = Uid {3}, .first_block = 2, .count_block = 1},
          },
      .scenario_array = {{.uid = Uid {0}}},
  };
}

struct SeepHullStageSol
{
  Real efin {0.0};
  Real q {0.0};
};

std::vector<SeepHullStageSol> seep_hull_solve_stages(
    const System& system, const PlanningOptionsLP& options)
{
  const auto simulation = seep_hull_three_months();
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  REQUIRE(lp.resolve().has_value());
  REQUIRE(lp.is_optimal());
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& rsv = system_lp.elements<ReservoirLP>().front();
  const auto& seep = system_lp.elements<ReservoirSeepageLP>().front();
  const auto sol = lp.get_col_sol();
  std::vector<SeepHullStageSol> out;
  for (const auto& stage : system_lp.phase().stages()) {
    const auto& cols = seep.seepage_cols_at(scenario, stage);
    REQUIRE(cols.size() == 1);
    out.push_back({
        .efin = sol[static_cast<std::size_t>(rsv.efin_col_at(scenario, stage))],
        .q = sol[static_cast<std::size_t>(cols.begin()->second)],
    });
  }
  return out;
}

}  // namespace

TEST_CASE("Seepage segment_at_start in a one-phase monolithic run")  // NOLINT
{
  // CIPRESES from eini 115.8 hm³ (segment 3), main turbine closed, water
  // valued: the reservoir drains through the seepage across 98 and 70 hm³
  // over three stages of one phase.  Nothing re-selects the segment of a
  // later stage in a one-phase monolithic LP.
  const auto curve_at = [](Real v)
  { return seep_hull_plp_q(seep_hull_cipreses(), v); };
  const auto pieces = seepage_curve_pieces(
      seep_hull_cipreses(), 0.0, seep_hull_cip_emin, seep_hull_cip_emax);
  const auto hull = seepage_convex_hull(pieces);
  const auto system = [](std::string name)
  {
    return seep_hull_system(std::move(name),
                            seep_hull_cipreses(),
                            seep_hull_cip_emin,
                            seep_hull_cip_emax,
                            115.8,
                            /*bypass=*/false);
  };
  const auto seg3 = [](Real v) { return 6.389812555 + (0.077987072 * v); };

  SUBCASE("segment_at_start: segment 3 frozen for every stage")
  {
    const auto got = seep_hull_solve_stages(
        system("cip_sas_3st"), seep_hull_options("segment_at_start"));
    REQUIRE(got.size() == 3);
    for (const auto& s : got) {
      CAPTURE(s.efin);
      CHECK(s.q == doctest::Approx(seg3(s.efin)).epsilon(1e-6));
    }
    // The last stage ends below 98 hm³, where segment 3 overstates the
    // curve.
    CHECK(got.back().efin < 98.0);
    CHECK(got.back().q - curve_at(got.back().efin) > 0.5);
  }

  SUBCASE("segment_at_start_hull: PLP line on stage 1, hull later")
  {
    const auto got = seep_hull_solve_stages(
        system("cip_sash_3st"), seep_hull_options("segment_at_start_hull"));
    REQUIRE(got.size() == 3);
    CHECK(got[0].q == doctest::Approx(seg3(got[0].efin)).epsilon(1e-6));
    for (std::size_t t = 1; t < got.size(); ++t) {
      CAPTURE(t);
      CAPTURE(got[t].efin);
      const Real d = got[t].q - curve_at(got[t].efin);
      CHECK(d <= hull.above_gap + 1e-6);
      CHECK(-d <= hull.below_gap + 1e-6);
    }
    CHECK(got.back().efin < 98.0);
  }

  SUBCASE("exact_mip: on the curve in every stage")
  {
    const auto got = seep_hull_solve_stages(system("cip_mip_3st"),
                                            seep_hull_options("exact_mip"));
    REQUIRE(got.size() == 3);
    for (const auto& s : got) {
      CAPTURE(s.efin);
      CHECK(s.q == doctest::Approx(curve_at(s.efin)).epsilon(1e-6));
    }
    CHECK(got.back().efin < 70.0);  // crosses both break-points
  }
}

TEST_CASE("Seepage exact_mip refused at LP build under SDDP")  // NOLINT
{
  // A path that skips validation (an LP built directly with method sddp)
  // still never gets the binaries.
  PlanningOptions po;
  po.model_options.scale_objective = OptReal {1.0};
  po.model_options.seepage_mode = OptName {"exact_mip"};
  po.method = MethodType::sddp;
  const PlanningOptionsLP options {std::move(po)};
  const auto simulation = seep_hull_month();
  SimulationLP simulation_lp(simulation, options);
  const auto system = seep_hull_system("cip_build_gate",
                                       seep_hull_cipreses(),
                                       seep_hull_cip_emin,
                                       seep_hull_cip_emax,
                                       60.0,
                                       /*bypass=*/false);
  const auto build = [&] { const SystemLP system_lp(system, simulation_lp); };
  CHECK_THROWS_WITH_AS(
      build(), doctest::Contains("integer variables"), LpBuildError);
}
