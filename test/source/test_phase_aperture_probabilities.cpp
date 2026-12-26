// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_phase_aperture_probabilities.cpp
 * @brief     Per-phase aperture weights (`Phase.aperture_probabilities`)
 * @date      2026-12-10
 *
 * `Phase.aperture_probabilities` is parallel to `Phase.apertures`: the
 * weight of an aperture in THAT phase's backward expectation is the sum
 * of the values listed for its uid, normalised over the phase's selected
 * entries.  Without the list the weight stays `probability_factor ×
 * multiplicity`.
 *
 * Hand-solved SDDP fixture (JSON below): 2 scenes (wet / dry, p = 0.5
 * each), 3 phases of 1 stage × 4 blocks of 1 h, demand 80 MW, hydro
 * 100 MW at 5 $/MWh (production factor 1 MW per m³/s, flow conversion 1,
 * so 1 hm³-unit of water = 1 MWh), thermal 50 $/MWh, reservoir 0..200
 * starting at 100, inflow 14 m³/s (wet, 56 units per phase) or
 * 3 m³/s (dry, 12 units per phase).  Hydro never hits its cap (at most
 * 200 + 56 = 256 MWh of water in a phase against 320 MWh of demand), so
 * every unit of water displaces 45 $ of thermal and every value function
 * is linear: the cost of a path is 48 000 − 45 × W $, W = 100 + the
 * inflows of the three phases.  The cuts are exact and
 *
 *   LB = 48 000 − 45 × (100 + E₁ + E₂ + E₃)  [$]
 *
 * with E₁ = 0.5 × 56 + 0.5 × 12 = 34 (forward hydrology of each scene,
 * weighted by the scene probability) and E₂, E₃ the inflow means of
 * phases 2 and 3 under THEIR aperture weights.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_phase.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"
#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

constexpr double kApwWet = 56.0;  ///< wet inflow per phase [MWh of water]
constexpr double kApwDry = 12.0;  ///< dry inflow per phase [MWh of water]

/// Hand LB of the fixture [$], from the phase-2 and phase-3 inflow means.
[[nodiscard]] constexpr double apw_hand_lb(double e2, double e3)
{
  constexpr double e1 = (0.5 * kApwWet) + (0.5 * kApwDry);  // 34
  return 48000.0 - (45.0 * (100.0 + e1 + e2 + e3));
}

/// Inflow mean of a phase for normalised weights (wet, dry).
[[nodiscard]] constexpr double apw_mean(double w_wet, double w_dry)
{
  return ((w_wet * kApwWet) + (w_dry * kApwDry)) / (w_wet + w_dry);
}

constexpr std::string_view kApwPlanningJson = R"({
  "options": {
    "model_options": {
      "demand_fail_cost": 1000,
      "use_single_bus": true,
      "scale_objective": 1
    }
  },
  "simulation": {
    "block_array": [
      {"uid": 1, "duration": 1}, {"uid": 2, "duration": 1},
      {"uid": 3, "duration": 1}, {"uid": 4, "duration": 1},
      {"uid": 5, "duration": 1}, {"uid": 6, "duration": 1},
      {"uid": 7, "duration": 1}, {"uid": 8, "duration": 1},
      {"uid": 9, "duration": 1}, {"uid": 10, "duration": 1},
      {"uid": 11, "duration": 1}, {"uid": 12, "duration": 1}
    ],
    "stage_array": [
      {"uid": 1, "first_block": 0, "count_block": 4},
      {"uid": 2, "first_block": 4, "count_block": 4},
      {"uid": 3, "first_block": 8, "count_block": 4}
    ],
    "scenario_array": [
      {"uid": 1, "probability_factor": 0.5},
      {"uid": 2, "probability_factor": 0.5}
    ],
    "phase_array": [
      {"uid": 1, "first_stage": 0, "count_stage": 1},
      {"uid": 2, "first_stage": 1, "count_stage": 1},
      {"uid": 3, "first_stage": 2, "count_stage": 1}
    ],
    "scene_array": [
      {"uid": 1, "name": "wet", "first_scenario": 0, "count_scenario": 1},
      {"uid": 2, "name": "dry", "first_scenario": 1, "count_scenario": 1}
    ],
    "aperture_array": [
      {"uid": 1, "source_scenario": 1, "probability_factor": 0.5},
      {"uid": 2, "source_scenario": 2, "probability_factor": 0.5}
    ]
  },
  "system": {
    "name": "phase_aperture_probabilities",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "generator_array": [
      {"uid": 1, "name": "hydro_gen", "bus": 1, "gcost": 5,
       "capacity": 100},
      {"uid": 2, "name": "thermal_gen", "bus": 1, "gcost": 50,
       "capacity": 200}
    ],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 80}],
    "junction_array": [
      {"uid": 1, "name": "j_up"},
      {"uid": 2, "name": "j_down", "drain": true}
    ],
    "waterway_array": [
      {"uid": 1, "name": "ww1", "junction_a": 1, "junction_b": 2,
       "fmin": 0, "fmax": 100}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "rsv1", "junction": 1, "capacity": 200,
       "emin": 0, "emax": 200, "eini": 100, "fmin": -1000, "fmax": 1000,
       "flow_conversion_rate": 1}
    ],
    "turbine_array": [
      {"uid": 1, "name": "tur1", "waterway": 1, "generator": 1,
       "production_factor": 1}
    ],
    "flow_array": [
      {"uid": 1, "name": "inflow", "direction": 1, "junction": 1,
       "discharge": [
         [[14, 14, 14, 14], [14, 14, 14, 14], [14, 14, 14, 14]],
         [[3, 3, 3, 3], [3, 3, 3, 3], [3, 3, 3, 3]]
       ]}
    ]
  }
})";

/// The per-phase list of one phase: uids and (optional) weights.
struct ApwPhaseList
{
  std::vector<int> uids {};
  std::vector<double> probabilities {};
};

struct ApwRun
{
  double lb {};
  double ub {};
};

[[nodiscard]] auto apw_planning(const ApwPhaseList& phase2,
                                const ApwPhaseList& phase3) -> Planning
{
  auto planning = test_json::planning_from_json_strict(kApwPlanningJson);
  const auto set_phase = [&](std::size_t idx, const ApwPhaseList& list)
  {
    auto& phase = planning.simulation.phase_array.at(idx);
    phase.apertures.clear();
    for (const int uid : list.uids) {
      phase.apertures.push_back(Uid {uid});
    }
    phase.aperture_probabilities = list.probabilities;
  };
  set_phase(1, phase2);
  set_phase(2, phase3);
  return planning;
}

[[nodiscard]] auto apw_solve(
    const ApwPhaseList& phase2,
    const ApwPhaseList& phase3,
    std::optional<int> num_apertures = {},
    ApertureSolveOrder order = ApertureSolveOrder::given) -> ApwRun
{
  auto planning = apw_planning(phase2, phase3);
  REQUIRE(validate_planning(planning).ok());
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 12;
  sddp_opts.convergence_tol = 1e-12;
  sddp_opts.stationary_tol = 0.0;
  sddp_opts.cut_sharing = CutSharingMode::none;
  sddp_opts.aperture_solve_mode = ApertureSolveMode::warm;
  sddp_opts.aperture_solve_order = order;
  sddp_opts.num_apertures = num_apertures;
  // These cases test that the weights follow their entries through the
  // selection, written for "the first N" (`head`).  The default became
  // `stride` in 1.5.0 (wettest and driest kept): on [2, 1, 2] it keeps
  // positions 0 and 2, both the dry uid 2, which is a different subject.
  sddp_opts.aperture_selection_mode = ApertureSelectionMode::head;
  sddp_opts.enable_api = false;

  SDDPMethod sddp(planning_lp, sddp_opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return {
      .lb = results->back().lower_bound,
      .ub = results->back().upper_bound,
  };
}

[[nodiscard]] auto apw_defs() -> std::vector<Aperture>
{
  return {
      {
          .uid = Uid {1},
          .source_scenario = Uid {1},
          .probability_factor = 0.5,
      },
      {
          .uid = Uid {2},
          .source_scenario = Uid {2},
          .probability_factor = 0.25,
      },
      {
          .uid = Uid {3},
          .source_scenario = Uid {3},
          .probability_factor = 0.25,
      },
  };
}

[[nodiscard]] auto apw_validation_errors(Planning& p) -> std::size_t
{
  const auto result = validate_planning(p);
  return static_cast<std::size_t>(std::ranges::count_if(
      result.errors,
      [](const auto& e) { return e.contains("aperture_probabilities"); }));
}

}  // namespace

// ─── JSON contract ─────────────────────────────────────────────────────────

TEST_CASE("Phase.aperture_probabilities JSON round-trip")  // NOLINT
{
  SUBCASE("parsed, written and read back")
  {
    const std::string_view js =
        R"({"uid": 2, "first_stage": 1, "count_stage": 1,
            "apertures": [1, 2, 2], "aperture_probabilities": [0.5, 0.2, 0.3]})";
    const auto ph = daw::json::from_json<Phase>(js);
    REQUIRE(ph.aperture_probabilities.size() == 3);
    CHECK(ph.has_aperture_probabilities());
    CHECK(ph.aperture_probabilities[0] == doctest::Approx(0.5));
    CHECK(ph.aperture_probabilities[2] == doctest::Approx(0.3));

    const std::string round = daw::json::to_json(ph);
    CHECK(round.contains("aperture_probabilities"));
    const auto rt = daw::json::from_json<Phase>(std::string_view {round});
    CHECK(rt.aperture_probabilities == ph.aperture_probabilities);
    CHECK(rt.apertures == ph.apertures);
  }

  SUBCASE("absent list stays empty")
  {
    const auto ph = daw::json::from_json<Phase>(
        std::string_view {R"({"uid": 1, "first_stage": 0, "count_stage": 1,
                            "apertures": [1, 2]})"});
    CHECK(ph.aperture_probabilities.empty());
    CHECK_FALSE(ph.has_aperture_probabilities());
  }

  SUBCASE("PhaseLP exposes the list")
  {
    auto planning = apw_planning(
        {
            .uids = {1, 2},
            .probabilities = {0.25, 0.75},
        },
        {});
    const PlanningLP planning_lp(std::move(planning));
    const auto& phases = planning_lp.simulation().phases();
    CHECK(phases[PhaseIndex {1}].aperture_probabilities()
          == std::vector<double> {0.25, 0.75});
    CHECK(phases[PhaseIndex {2}].aperture_probabilities().empty());
  }
}

// ─── Weights of the effective list ─────────────────────────────────────────

TEST_CASE("build_effective_apertures with per-phase weights")  // NOLINT
{
  const auto defs = apw_defs();

  SUBCASE("absent list: count x probability_factor (unchanged)")
  {
    const std::vector<Uid> list {Uid {1}, Uid {2}, Uid {2}, Uid {2}};
    const auto out = build_effective_apertures(defs, list);
    REQUIRE(out.size() == 2);
    CHECK_FALSE(out[0].probability.has_value());
    CHECK(out[0].count == 1);
    CHECK(out[1].count == 3);
    CHECK(out[0].weight() == doctest::Approx(0.5));
    CHECK(out[1].weight() == doctest::Approx(0.75));
  }

  SUBCASE("weights replace probability_factor and sum per uid")
  {
    const std::vector<Uid> list {Uid {1}, Uid {2}, Uid {1}, Uid {3}};
    const std::vector<double> w {0.1, 0.2, 0.3, 0.4};
    const auto out = build_effective_apertures(defs, list, w);
    REQUIRE(out.size() == 3);
    CHECK(out[0].aperture.get().uid == Uid {1});
    CHECK(out[0].count == 2);
    CHECK(out[0].weight() == doctest::Approx(0.4));  // 0.1 + 0.3
    CHECK(out[1].weight() == doctest::Approx(0.2));
    CHECK(out[2].weight() == doctest::Approx(0.4));
  }

  SUBCASE("weight equal to the multiplicity: same weights as repeats")
  {
    const std::vector<Uid> repeated {Uid {1}, Uid {2}, Uid {2}, Uid {2}};
    const std::vector<Uid> once {Uid {1}, Uid {2}};
    const std::vector<double> w {0.5, 3.0 * 0.25};
    const auto a = build_effective_apertures(defs, repeated);
    const auto b = build_effective_apertures(defs, once, w);
    REQUIRE(a.size() == b.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
      CHECK(a[i].aperture.get().uid == b[i].aperture.get().uid);
      CHECK(a[i].weight() == doctest::Approx(b[i].weight()));
    }
  }

  SUBCASE("a zero weight leaves the aperture out")
  {
    const std::vector<Uid> list {Uid {1}, Uid {2}, Uid {3}};
    const std::vector<double> w {0.0, 1.0, 2.0};
    const auto out = build_effective_apertures(defs, list, w);
    REQUIRE(out.size() == 2);
    CHECK(out[0].aperture.get().uid == Uid {2});
    CHECK(out[1].aperture.get().uid == Uid {3});
  }

  SUBCASE("a list of another length is ignored")
  {
    const std::vector<Uid> list {Uid {1}, Uid {2}};
    const std::vector<double> w {0.9};
    const auto out = build_effective_apertures(defs, list, w);
    REQUIRE(out.size() == 2);
    CHECK_FALSE(out[0].probability.has_value());
    CHECK(out[0].weight() == doctest::Approx(0.5));
  }
}

// ─── Selection and order keep each weight with its entry ───────────────────

TEST_CASE("select_aperture_indices matches select_apertures")  // NOLINT
{
  const std::vector<Uid> list {
      Uid {10},
      Uid {20},
      Uid {30},
      Uid {40},
      Uid {50},
  };
  for (const auto mode : {ApertureSelectionMode::head,
                          ApertureSelectionMode::stride,
                          ApertureSelectionMode::tail})
  {
    for (const auto n : {std::optional<int> {},
                         std::optional<int> {0},
                         std::optional<int> {1},
                         std::optional<int> {3},
                         std::optional<int> {9}})
    {
      const auto idx = select_aperture_indices(list.size(), n, mode);
      std::vector<Uid> via_idx;
      via_idx.reserve(idx.size());
      for (const auto i : idx) {
        via_idx.push_back(list[i]);
      }
      CHECK(via_idx == select_apertures(list, n, mode));
    }
  }
}

TEST_CASE("ordered_phase_aperture_list carries the weights")  // NOLINT
{
  const auto defs = apw_defs();
  const std::vector<Uid> list {Uid {3}, Uid {1}, Uid {2}, Uid {1}};
  const std::vector<double> w {0.4, 0.1, 0.2, 0.3};

  SUBCASE("no weights: same uids as ordered_phase_apertures")
  {
    for (const auto order : {ApertureSolveOrder::given,
                             ApertureSolveOrder::reverse,
                             ApertureSolveOrder::uid})
    {
      const auto out = ordered_phase_aperture_list(
          list, {}, std::nullopt, ApertureSelectionMode::head, order, defs);
      CHECK(out.uids
            == ordered_phase_apertures(
                list, std::nullopt, ApertureSelectionMode::head, order, defs));
      CHECK(out.probabilities.empty());
    }
  }

  SUBCASE("head N keeps the first N entries with their weights")
  {
    const auto out = ordered_phase_aperture_list(list,
                                                 w,
                                                 std::optional<int> {2},
                                                 ApertureSelectionMode::head,
                                                 ApertureSolveOrder::given,
                                                 defs);
    CHECK(out.uids == std::vector<Uid> {Uid {3}, Uid {1}});
    CHECK(out.probabilities == std::vector<double> {0.4, 0.1});
  }

  SUBCASE("tail N keeps the last N entries with their weights")
  {
    const auto out = ordered_phase_aperture_list(list,
                                                 w,
                                                 std::optional<int> {2},
                                                 ApertureSelectionMode::tail,
                                                 ApertureSolveOrder::given,
                                                 defs);
    CHECK(out.uids == std::vector<Uid> {Uid {2}, Uid {1}});
    CHECK(out.probabilities == std::vector<double> {0.2, 0.3});
  }

  SUBCASE("reverse and uid orders move the weights along")
  {
    const auto rev = ordered_phase_aperture_list(list,
                                                 w,
                                                 std::nullopt,
                                                 ApertureSelectionMode::head,
                                                 ApertureSolveOrder::reverse,
                                                 defs);
    CHECK(rev.uids == std::vector<Uid> {Uid {1}, Uid {2}, Uid {1}, Uid {3}});
    CHECK(rev.probabilities == std::vector<double> {0.3, 0.2, 0.1, 0.4});

    const auto by_uid = ordered_phase_aperture_list(list,
                                                    w,
                                                    std::nullopt,
                                                    ApertureSelectionMode::head,
                                                    ApertureSolveOrder::uid,
                                                    defs);
    CHECK(by_uid.uids == std::vector<Uid> {Uid {1}, Uid {1}, Uid {2}, Uid {3}});
    CHECK(by_uid.probabilities == std::vector<double> {0.1, 0.3, 0.2, 0.4});
  }

  SUBCASE("truncation renormalises: the kept weights are the new total")
  {
    const auto out = ordered_phase_aperture_list(list,
                                                 w,
                                                 std::optional<int> {3},
                                                 ApertureSelectionMode::head,
                                                 ApertureSolveOrder::given,
                                                 defs);
    const auto eff =
        build_effective_apertures(defs, out.uids, out.probabilities);
    double total = 0.0;
    for (const auto& e : eff) {
      total += e.weight();
    }
    REQUIRE(total == doctest::Approx(0.7));  // 0.4 + 0.1 + 0.2
    REQUIRE(eff.size() == 3);
    CHECK(eff[0].weight() / total == doctest::Approx(0.4 / 0.7));
    CHECK(eff[1].weight() / total == doctest::Approx(0.1 / 0.7));
    CHECK(eff[2].weight() / total == doctest::Approx(0.2 / 0.7));
  }
}

// ─── Validation ────────────────────────────────────────────────────────────

TEST_CASE("validate_planning - Phase.aperture_probabilities")  // NOLINT
{
  auto p = apw_planning({.uids = {1, 2}}, {.uids = {1, 2}});

  SUBCASE("absent list and a valid list pass")
  {
    CHECK(apw_validation_errors(p) == 0);
    p.simulation.phase_array[1].aperture_probabilities = {0.0, 2.0};
    CHECK(apw_validation_errors(p) == 0);
  }

  SUBCASE("length mismatch")
  {
    p.simulation.phase_array[1].aperture_probabilities = {1.0};
    CHECK(apw_validation_errors(p) == 1);
    CHECK_FALSE(validate_planning(p).ok());
  }

  SUBCASE("list without apertures")
  {
    p.simulation.phase_array[0].aperture_probabilities = {1.0};
    CHECK(apw_validation_errors(p) == 1);
  }

  SUBCASE("negative and non-finite values")
  {
    p.simulation.phase_array[1].aperture_probabilities = {-0.1, 1.0};
    CHECK(apw_validation_errors(p) == 1);
    p.simulation.phase_array[2].aperture_probabilities = {
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
    };
    CHECK(apw_validation_errors(p) == 3);
  }

  SUBCASE("zero sum")
  {
    p.simulation.phase_array[2].aperture_probabilities = {0.0, 0.0};
    CHECK(apw_validation_errors(p) == 1);
    CHECK_FALSE(validate_planning(p).ok());
  }
}

// ─── SDDP: the lower bound follows the per-phase weights ───────────────────

TEST_CASE("SDDP lower bound follows Phase.aperture_probabilities")  // NOLINT
{
  constexpr double tol = 1e-6;

  SUBCASE("absent list: probability_factor weights, as before")
  {
    const auto run = apw_solve({.uids = {1, 2}}, {.uids = {1, 2}});
    // E₂ = E₃ = 34 → LB = 48 000 − 45 × 202 = 38 910 $
    CHECK(run.lb == doctest::Approx(38910.0).epsilon(tol));
    CHECK(run.lb == doctest::Approx(apw_hand_lb(34.0, 34.0)).epsilon(tol));
  }

  SUBCASE("weights equal to probability_factor: same bounds, exactly")
  {
    const auto base = apw_solve({.uids = {1, 2}}, {.uids = {1, 2}});
    const auto with = apw_solve({.uids = {1, 2}, .probabilities = {0.5, 0.5}},
                                {.uids = {1, 2}, .probabilities = {0.5, 0.5}});
    CHECK(with.lb == base.lb);
    CHECK(with.ub == base.ub);
  }

  SUBCASE("different weights per phase change the expectation")
  {
    // Phase 2: wet 0.25 / dry 0.75 → E₂ = 23; phase 3: wet 0.9 / dry 0.1
    // → E₃ = 51.6.  LB = 48 000 − 45 × (100 + 34 + 23 + 51.6) = 38 613 $.
    const auto run = apw_solve({.uids = {1, 2}, .probabilities = {0.25, 0.75}},
                               {.uids = {1, 2}, .probabilities = {0.9, 0.1}});
    CHECK(apw_mean(0.25, 0.75) == doctest::Approx(23.0));
    CHECK(apw_mean(0.9, 0.1) == doctest::Approx(51.6));
    CHECK(run.lb == doctest::Approx(38613.0).epsilon(tol));

    // Swapping the two phases' weights gives the same total (linear),
    // and unnormalised weights give the same normalised expectation.
    const auto swapped =
        apw_solve({.uids = {1, 2}, .probabilities = {9.0, 1.0}},
                  {.uids = {1, 2}, .probabilities = {1.0, 3.0}});
    CHECK(swapped.lb == doctest::Approx(38613.0).epsilon(tol));
  }

  SUBCASE("weights equal to the multiplicity = the duplicate-uid list")
  {
    // [1, 2, 2, 2] with probability_factor 0.5 each: wet 1/4, dry 3/4.
    const auto dup = apw_solve({.uids = {1, 2, 2, 2}}, {.uids = {1, 2, 2, 2}});
    const auto weighted =
        apw_solve({.uids = {1, 2}, .probabilities = {1.0, 3.0}},
                  {.uids = {1, 2}, .probabilities = {1.0, 3.0}});
    const double e = apw_mean(1.0, 3.0);  // 23
    CHECK(dup.lb == doctest::Approx(apw_hand_lb(e, e)).epsilon(tol));
    CHECK(weighted.lb == doctest::Approx(dup.lb).epsilon(tol));
    CHECK(weighted.ub == doctest::Approx(dup.ub).epsilon(tol));
  }

  SUBCASE("num_apertures keeps the first N with their weights, renormalised")
  {
    // Lists [2, 1, 2] with weights [0.2, 0.5, 0.3]; num_apertures = 2
    // keeps [2 → 0.2, 1 → 0.5]: wet 5/7, dry 2/7 →
    // E = (5 × 56 + 2 × 12) / 7 = 304/7.
    const ApwPhaseList list {
        .uids = {2, 1, 2},
        .probabilities = {0.2, 0.5, 0.3},
    };
    const auto run = apw_solve(list, list, 2);
    const double e = apw_mean(0.5, 0.2);
    CHECK(e == doctest::Approx(304.0 / 7.0));
    CHECK(run.lb == doctest::Approx(apw_hand_lb(e, e)).epsilon(tol));

    // The full list: wet 0.5, dry 0.5 → back to 38 910 $.
    const auto full = apw_solve(list, list);
    CHECK(full.lb == doctest::Approx(38910.0).epsilon(tol));
  }

  SUBCASE("the solve order does not change the weights")
  {
    const ApwPhaseList list {
        .uids = {2, 1},
        .probabilities = {0.75, 0.25},
    };
    const auto given = apw_solve(list, list);
    const auto by_uid =
        apw_solve(list, list, std::nullopt, ApertureSolveOrder::uid);
    const auto rev =
        apw_solve(list, list, std::nullopt, ApertureSolveOrder::reverse);
    const double e = apw_mean(0.25, 0.75);
    CHECK(given.lb == doctest::Approx(apw_hand_lb(e, e)).epsilon(tol));
    CHECK(by_uid.lb == doctest::Approx(given.lb).epsilon(tol));
    CHECK(rev.lb == doctest::Approx(given.lb).epsilon(tol));
  }
}
