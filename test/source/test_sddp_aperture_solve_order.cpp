// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_solve_order.cpp
 * @brief     Tests for `sddp_options.aperture_solve_order`
 * @date      2026-12-06
 *
 * The option orders the apertures of a (scene, phase) for the backward
 * warm chain.  It changes neither the aperture set nor the weights, so the
 * expected cut — and with it the bounds — must not depend on it.
 */

#include <algorithm>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

TEST_CASE("SddpOptions::aperture_solve_order defaults to reverse")  // NOLINT
{
  const SddpOptions opts;
  CHECK_FALSE(opts.aperture_solve_order.has_value());

  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  const PlanningLP plp(std::move(planning));
  CHECK(plp.options().sddp_aperture_solve_order()
        == ApertureSolveOrder::reverse);

  const SDDPOptions rt;
  CHECK(rt.aperture_solve_order == ApertureSolveOrder::reverse);
}

TEST_CASE(
    "PlanningOptionsLP resolves an explicit aperture_solve_order")  // NOLINT
{
  for (const auto& [name, order] :
       {std::pair {"given", ApertureSolveOrder::given},
        std::pair {"reverse", ApertureSolveOrder::reverse},
        std::pair {"uid", ApertureSolveOrder::uid}})
  {
    CAPTURE(name);
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.options.sddp_options.aperture_solve_order = name;
    const PlanningLP plp(std::move(planning));
    CHECK(plp.options().sddp_aperture_solve_order() == order);
  }
}

TEST_CASE("SddpOptions::merge propagates aperture_solve_order")  // NOLINT
{
  SddpOptions base;
  base.merge(SddpOptions {.aperture_solve_order = "uid"});
  CHECK(base.aperture_solve_order.value_or("") == "uid");

  // An unset overlay keeps the base value.
  base.merge(SddpOptions {});
  CHECK(base.aperture_solve_order.value_or("") == "uid");
}

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_solve_order does not change the bounds")
{
  constexpr int kIters = 8;
  constexpr double kParityTol = 1e-6;

  const auto run_with_order =
      [&](ApertureSolveOrder order,
          ApertureSolveMode mode) -> std::pair<double, double>
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    PlanningLP planning_lp(std::move(planning));

    SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
    sddp_opts.max_iterations = kIters;
    sddp_opts.convergence_tol = 1e-9;
    sddp_opts.stationary_tol = 0.0;
    sddp_opts.cut_sharing = CutSharingMode::multicut;
    sddp_opts.apertures = std::vector<Uid> {
        Uid {1},
        Uid {2},
    };
    sddp_opts.aperture_solve_mode = mode;
    sddp_opts.enable_api = false;
    sddp_opts.aperture_solve_order = order;

    SDDPMethod sddp(planning_lp, sddp_opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    const auto& last = results->back();
    return {last.upper_bound, last.lower_bound};
  };

  for (const auto mode : {ApertureSolveMode::warm, ApertureSolveMode::cold}) {
    CAPTURE(enum_name(mode));
    const auto [ub0, lb0] = run_with_order(ApertureSolveOrder::given, mode);
    for (const auto order :
         {ApertureSolveOrder::reverse, ApertureSolveOrder::uid})
    {
      CAPTURE(enum_name(order));
      const auto [ub, lb] = run_with_order(order, mode);
      CHECK(ub == doctest::Approx(ub0).epsilon(kParityTol));
      CHECK(lb == doctest::Approx(lb0).epsilon(kParityTol));
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_solve_order under cut_sharing none and an "
    "implicit aperture list")
{
  // `cut_sharing = none` runs the non-synchronized backward pass (the
  // second call site), and without `sddp_options.apertures` the phase
  // has no list of its own: the order applies to the active definitions.
  const auto run_with_order =
      [](ApertureSolveOrder order) -> std::pair<double, double>
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.simulation.aperture_array = Array<Aperture> {
        Aperture {
            .uid = Uid {2},
            .source_scenario = Uid {2},
            .probability_factor = 0.5,
        },
        Aperture {
            .uid = Uid {1},
            .source_scenario = Uid {1},
            .probability_factor = 0.5,
        },
    };
    PlanningLP planning_lp(std::move(planning));

    SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
    sddp_opts.max_iterations = 8;
    sddp_opts.convergence_tol = 1e-9;
    sddp_opts.stationary_tol = 0.0;
    sddp_opts.cut_sharing = CutSharingMode::none;
    sddp_opts.aperture_solve_mode = ApertureSolveMode::warm;
    sddp_opts.enable_api = false;
    sddp_opts.aperture_solve_order = order;

    SDDPMethod sddp(planning_lp, sddp_opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    return {results->back().upper_bound, results->back().lower_bound};
  };

  const auto [ub0, lb0] = run_with_order(ApertureSolveOrder::given);
  for (const auto order :
       {ApertureSolveOrder::reverse, ApertureSolveOrder::uid})
  {
    CAPTURE(enum_name(order));
    const auto [ub, lb] = run_with_order(order);
    CHECK(ub == doctest::Approx(ub0).epsilon(1e-6));
    CHECK(lb == doctest::Approx(lb0).epsilon(1e-6));
  }
}

TEST_CASE("An unknown aperture_solve_order is rejected")  // NOLINT
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  planning.options.sddp_options.aperture_solve_order = "driest";
  const PlanningLP plp(std::move(planning));
  CHECK_THROWS(std::ignore = plp.options().sddp_aperture_solve_order());
}

// ─── sddp_options.aperture_order: the per-phase wetness index ───────────────
//
// gtopt never reorders `Phase.apertures`: under `aperture_order = auto`
// it ranks each phase list by inflow energy and keeps a permutation index
// (`PhaseLP::aperture_wet_order`) that the selection, the backward solve
// order and the `wettest` failure rank read through.

TEST_CASE(  // NOLINT
    "aperture_order defaults to auto, aperture_selection_mode to strata")
{
  const SddpOptions opts;
  CHECK_FALSE(opts.aperture_order.has_value());
  CHECK(SDDPOptions {}.aperture_selection_mode
        == ApertureSelectionMode::strata);
  {
    const PlanningLP plp(make_2scene_3phase_hydro_planning(0.5, 0.5));
    CHECK(plp.options().sddp_aperture_order() == ApertureOrder::automatic);
    CHECK(plp.options().sddp_aperture_selection_mode()
          == ApertureSelectionMode::strata);
  }
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.options.sddp_options.aperture_order = "given";
    const PlanningLP plp(std::move(planning));
    CHECK(plp.options().sddp_aperture_order() == ApertureOrder::given);
  }
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.options.sddp_options.aperture_order = "wettest";
    const PlanningLP plp(std::move(planning));
    CHECK_THROWS(std::ignore = plp.options().sddp_aperture_order());
  }
  SddpOptions base;
  base.merge(SddpOptions {.aperture_order = "given"});
  CHECK(base.aperture_order.value_or("") == "given");
}

TEST_CASE("aperture_wet_order: wettest first, ties by uid, stable")  // NOLINT
{
  using Idx = std::vector<std::size_t>;
  // Energies 5, 20, 20, 12.5 at positions 0..3 (uids 4, 9, 3, 7): the two
  // 20s tie and go by ascending uid (3 before 9).
  const std::vector<double> energy {5.0, 20.0, 20.0, 12.5};
  const std::vector<Uid> uids {Uid {4}, Uid {9}, Uid {3}, Uid {7}};
  CHECK(aperture_wet_order(energy, uids) == Idx {2, 1, 3, 0});
  // A repeated uid with the same energy keeps its list position.
  CHECK(aperture_wet_order(std::vector {1.0, 1.0},
                           std::vector<Uid> {Uid {5}, Uid {5}})
        == Idx {0, 1});
  // Not parallel: the identity.
  CHECK(aperture_wet_order(std::vector {1.0, 2.0}, std::vector<Uid> {Uid {1}})
        == Idx {0, 1});
  CHECK(is_identity_order(Idx {}));
  CHECK(is_identity_order(Idx {0, 1, 2}));
  CHECK_FALSE(is_identity_order(Idx {1, 0}));
}

TEST_CASE(  // NOLINT
    "ordered_phase_aperture_list selects and orders through the index")
{
  // The list as written: uids 2, 1, 3.  Wetness: uid 1 > uid 3 > uid 2,
  // i.e. ranks → positions {1, 2, 0}.
  const std::vector<Uid> list {Uid {2}, Uid {1}, Uid {3}};
  const std::vector<std::size_t> wet {1, 2, 0};
  const std::vector<Aperture> defs {
      {.uid = Uid {1}},
      {.uid = Uid {2}},
      {.uid = Uid {3}},
  };
  const auto pick = [&](std::optional<int> n,
                        ApertureSelectionMode mode,
                        ApertureSolveOrder order,
                        std::span<const std::size_t> index)
  {
    return ordered_phase_aperture_list(
               list, {}, n, mode, order, defs, std::nullopt, index)
        .uids;
  };
  using U = std::vector<Uid>;
  constexpr auto head = ApertureSelectionMode::head;
  constexpr auto tail = ApertureSelectionMode::tail;
  constexpr auto stride = ApertureSelectionMode::stride;
  constexpr auto given = ApertureSolveOrder::given;
  constexpr auto reverse = ApertureSolveOrder::reverse;

  SUBCASE("head picks the wettest, tail the driest, stride both ends")
  {
    CHECK(pick(1, head, given, wet) == U {Uid {1}});
    CHECK(pick(1, tail, given, wet) == U {Uid {2}});
    CHECK(pick(2, stride, given, wet) == U {Uid {1}, Uid {2}});
    // Without the index the list as written decides.
    CHECK(pick(1, head, given, {}) == U {Uid {2}});
  }
  SUBCASE("the solve order is a monotone walk of the index")
  {
    CHECK(pick(std::nullopt, head, given, wet)
          == U {Uid {1}, Uid {3}, Uid {2}});
    CHECK(pick(std::nullopt, head, reverse, wet)
          == U {Uid {2}, Uid {3}, Uid {1}});
    CHECK(pick(std::nullopt, head, ApertureSolveOrder::uid, wet)
          == U {Uid {1}, Uid {2}, Uid {3}});
    // The spread subset keeps the index order too.
    CHECK(pick(2, stride, reverse, wet) == U {Uid {2}, Uid {1}});
  }
  SUBCASE("probabilities follow their entries")
  {
    // Parallel to the list: uid 2 → 0.2, uid 1 → 0.5, uid 3 → 0.3.
    const std::vector<double> probs {0.2, 0.5, 0.3};
    const auto out = ordered_phase_aperture_list(
        list, probs, std::nullopt, head, given, defs, std::nullopt, wet);
    CHECK(out.uids == U {Uid {1}, Uid {3}, Uid {2}});
    CHECK(out.probabilities == std::vector {0.5, 0.3, 0.2});
    // Quantile 0 (the wettest) reads the ranks as well.
    const auto q0 = ordered_phase_aperture_list(
        list, probs, 1, head, given, defs, 0.0, wet);
    CHECK(q0.uids == U {Uid {1}});
  }
  SUBCASE("an index that does not cover the list is ignored")
  {
    const std::vector<std::size_t> bad {0, 1};
    CHECK(pick(1, head, given, bad) == U {Uid {2}});
    const std::vector<std::size_t> out_of_range {0, 1, 7};
    CHECK(pick(1, head, given, out_of_range) == U {Uid {2}});
  }
  SUBCASE("parallel chunks are contiguous slices of the index order")
  {
    const auto solved = pick(std::nullopt, head, given, wet);
    const auto entries = build_effective_apertures(defs, solved);
    const auto chunks = partition_apertures(entries, 2);
    REQUIRE(chunks.size() == 2);
    U flat;
    for (const auto& chunk : chunks) {
      for (const auto& e : chunk) {
        flat.push_back(e.aperture.get().uid);
      }
    }
    CHECK(flat == solved);
    CHECK(chunks[0].size() == 2);
    CHECK(chunks[0][0].aperture.get().uid == Uid {1});
    CHECK(chunks[0][1].aperture.get().uid == Uid {3});
  }
  SUBCASE("draw table / oracle: the index selects, the list orders")
  {
    // stride N=2 keeps the wettest (uid 1) and the driest (uid 2); the
    // forward draw table walks them in the list order (2, 1).
    const auto picked = ordered_phase_aperture_list(
        list, {}, 2, stride, given, defs, std::nullopt, wet);
    CHECK(picked.uids == U {Uid {1}, Uid {2}});
    CHECK(in_phase_list_order(picked, list).uids == U {Uid {2}, Uid {1}});
    const std::vector<double> probs {0.2, 0.5, 0.3};
    const auto weighted = in_phase_list_order(
        ordered_phase_aperture_list(
            list, probs, std::nullopt, head, given, defs, std::nullopt, wet),
        list);
    CHECK(weighted.uids == list);
    CHECK(weighted.probabilities == probs);
  }
  SUBCASE("the wettest rank reads the index, not the list position")
  {
    CHECK(aperture_wetness_position(list, defs, Uid {1}, wet) == 0);
    CHECK(aperture_wetness_position(list, defs, Uid {3}, wet) == 1);
    CHECK(aperture_wetness_position(list, defs, Uid {2}, wet) == 2);
    CHECK(aperture_wetness_position(list, defs, Uid {2}) == 0);
  }
}

namespace
{
/// `make_2scene_3phase_hydro_planning` with a scenario-varying inflow
/// (scenario 1 wet 12, scenario 2 dry 4, every block) and two apertures
/// listed DRY FIRST in every phase.
[[nodiscard]] auto make_dry_first_aperture_planning(std::string_view order)
    -> Planning
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  planning.options.method = MethodType::sddp;
  if (!order.empty()) {
    planning.options.sddp_options.aperture_order = std::string {order};
  }
  const auto nstages = planning.simulation.stage_array.size();
  std::vector<std::vector<std::vector<Real>>> discharge(2);
  for (std::size_t s = 0; s < 2; ++s) {
    for (std::size_t t = 0; t < nstages; ++t) {
      const auto nb = planning.simulation.stage_array[t].count_block;
      discharge[s].emplace_back(nb, s == 0 ? 12.0 : 4.0);
    }
  }
  planning.system.flow_array.front().discharge = discharge;
  planning.simulation.aperture_array = Array<Aperture> {
      Aperture {
          .uid = Uid {1},
          .source_scenario = Uid {1},
          .probability_factor = 0.5,
      },
      Aperture {
          .uid = Uid {2},
          .source_scenario = Uid {2},
          .probability_factor = 0.5,
      },
  };
  for (auto& phase : planning.simulation.phase_array) {
    phase.apertures = {Uid {2}, Uid {1}};
  }
  return planning;
}
}  // namespace

TEST_CASE(  // NOLINT
    "aperture_order=auto installs an index, Phase.apertures is unchanged")
{
  SUBCASE("auto (default) ranks the dry-first list")
  {
    const PlanningLP plp(make_dry_first_aperture_planning(""));
    CHECK(plp.options().sddp_aperture_order() == ApertureOrder::automatic);
    for (const auto& phase : plp.simulation().phases()) {
      CHECK(phase.apertures() == Array<Uid> {Uid {2}, Uid {1}});
      CHECK(std::ranges::equal(phase.aperture_wet_order(),
                               std::vector<std::size_t> {1, 0}));
      // `head` keeps the wettest through the index.
      const auto head =
          ordered_phase_aperture_list(phase.apertures(),
                                      phase.aperture_probabilities(),
                                      1,
                                      ApertureSelectionMode::head,
                                      ApertureSolveOrder::given,
                                      plp.simulation().apertures(),
                                      std::nullopt,
                                      phase.aperture_wet_order());
      CHECK(head.uids == std::vector<Uid> {Uid {1}});
    }
  }
  SUBCASE("given keeps the written order (identity index)")
  {
    const PlanningLP plp(make_dry_first_aperture_planning("given"));
    for (const auto& phase : plp.simulation().phases()) {
      CHECK(phase.apertures() == Array<Uid> {Uid {2}, Uid {1}});
      CHECK(phase.aperture_wet_order().empty());
    }
  }
  SUBCASE("a phase without inflow spread keeps its order")
  {
    auto planning = make_dry_first_aperture_planning("");
    planning.system.flow_array.front().discharge = 8.0;
    const PlanningLP plp(std::move(planning));
    for (const auto& phase : plp.simulation().phases()) {
      CHECK(phase.aperture_wet_order().empty());
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDPMethod - the backward warm chain walks the wetness index")
{
  // Same aperture set and weights whatever the index: the bounds match
  // `given` (the written order); in `auto` every aperture after a chain's
  // first is a warm (advanced-basis, dual simplex) re-solve.
  //
  // The warm-start counters are drained by the solver itself at the end of
  // every backward pass (`sddp_iteration.cpp`, the "aperture chains" INFO
  // line), so a `take_sddp_warm_start_stats()` after `solve()` reads zero:
  // the per-iteration INFO lines are the observable.
  struct WarmRun
  {
    double ub {};
    double lb {};
    std::size_t chains {};
    std::size_t warm_solves {};
    bool driest_first {};  ///< a chain started at uid 2 (the dry one)
    bool wettest_first {};  ///< a chain started at uid 1 (the wet one)
  };
  const auto count_after = [](const std::string& msg, std::string_view key)
  {
    const auto pos = msg.find(key);
    if (pos == std::string::npos) {
      return std::size_t {0};
    }
    std::size_t n = 0;
    for (auto i = pos + key.size();
         i < msg.size() && msg[i] >= '0' && msg[i] <= '9';
         ++i)
    {
      n = (n * 10) + static_cast<std::size_t>(msg[i] - '0');
    }
    return n;
  };
  const auto run = [&](std::string_view order)
  {
    PlanningLP plp(make_dry_first_aperture_planning(order));
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 3;
    opts.min_iterations = 3;
    opts.convergence_tol = 0.0;
    opts.stationary_tol = 0.0;
    opts.cut_sharing = CutSharingMode::multicut;
    opts.aperture_solve_mode = ApertureSolveMode::warm;
    opts.aperture_chunk_mode = ApertureChunkMode::per_scene;
    opts.enable_api = false;
    WarmRun out;
    {
      const test::LogCapture logs;
      SDDPMethod sddp(plp, opts);
      auto results = sddp.solve();
      REQUIRE(results.has_value());
      REQUIRE_FALSE(results->empty());
      out.ub = results->back().upper_bound;
      out.lb = results->back().lower_bound;
      for (const auto& msg : logs.messages()) {
        out.chains += count_after(msg, "aperture chains ");
        out.warm_solves += count_after(msg, "aperture solves warm ");
        out.driest_first = out.driest_first || msg.contains("a2]: chain start");
        out.wettest_first =
            out.wettest_first || msg.contains("a1]: chain start");
      }
    }
    return out;
  };
  const auto w_auto = run("");
  const auto w_given = run("given");
  CHECK(w_auto.ub == doctest::Approx(w_given.ub).epsilon(1e-6));
  CHECK(w_auto.lb == doctest::Approx(w_given.lb).epsilon(1e-6));
  // Two apertures per (scene, phase) chain: one first solve, then one
  // warm re-solve per chain.
  REQUIRE(w_auto.chains >= 1);
  CHECK(w_auto.warm_solves >= w_auto.chains);
  // The default `reverse` solve order sweeps the index driest -> wettest:
  // under `auto` every chain starts at uid 2 (the dry one, written first
  // but ranked last); under `given` the written list {2, 1} reversed
  // starts at uid 1.
  // (DEBUG lines: only when compiled in, `GTOPT_LOG_ACTIVE_LEVEL`.)
  if constexpr (SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG) {
    CHECK(w_auto.driest_first);
    CHECK_FALSE(w_auto.wettest_first);
    CHECK(w_given.wettest_first);
    CHECK_FALSE(w_given.driest_first);
  }
}
