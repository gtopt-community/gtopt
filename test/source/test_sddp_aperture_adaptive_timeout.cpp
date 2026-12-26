// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_adaptive_timeout.cpp
 * @brief     `sddp_options.aperture_timeout_barrier_factor`: the adaptive
 *            time-out of the warm aperture solves (k x the cell's cold
 *            barrier + crossover time, capped by `aperture_timeout`) —
 *            formula, barrier reference, thread safety, classification,
 *            option plumbing and forced adaptive stops end to end
 * @date      2026-12-20
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/file_io.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_sddp_failure_dump.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_failure_dump.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>

#include "fault_injection.hpp"
#include "json_parse_helpers.hpp"
#include "require_value.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

/// Forced aperture time-outs for the scope (reset on exit).
struct SataForcedTimeouts
{
  explicit SataForcedTimeouts(int n)
  {
    set_aperture_forced_timeouts_for_testing(n);
  }
  SataForcedTimeouts(const SataForcedTimeouts&) = delete;
  SataForcedTimeouts& operator=(const SataForcedTimeouts&) = delete;
  SataForcedTimeouts(SataForcedTimeouts&&) = delete;
  SataForcedTimeouts& operator=(SataForcedTimeouts&&) = delete;
  ~SataForcedTimeouts() { set_aperture_forced_timeouts_for_testing(0); }
};

/// Plenty of disk for the dump writer's free-space guard.
struct SataRoomGuard
{
  SataRoomGuard()
  {
    sddp_dump_detail::set_disk_space_override(fio::DiskSpace {
        .available_bytes = std::uint64_t {1} << 50U,
        .capacity_bytes = std::uint64_t {1} << 50U,
    });
  }
  SataRoomGuard(const SataRoomGuard&) = delete;
  SataRoomGuard& operator=(const SataRoomGuard&) = delete;
  SataRoomGuard(SataRoomGuard&&) = delete;
  SataRoomGuard& operator=(SataRoomGuard&&) = delete;
  ~SataRoomGuard() { sddp_dump_detail::set_disk_space_override(std::nullopt); }
};

struct SataRun
{
  std::vector<SDDPIterationResult> results {};
  int dumps {0};
  std::vector<ApertureFailureRecord> records {};
  /// Barrier reference of every (scene, phase) cell after the run.
  std::vector<double> refs {};
  /// Warm time-outs of every (scene, phase) cell after the run.
  std::vector<int> warm_timeouts {};
  [[nodiscard]] int dropped() const
  {
    int n = 0;
    for (const auto& r : results) {
      n += r.apertures_dropped;
    }
    return n;
  }
};

/// SDDP on the soft-efin 4-aperture fixture (every aperture feasible,
/// warm chains under full_cross) with @p forced aperture time-outs,
/// @p retry and barrier factor @p factor (nullopt = unset).
auto sata_run(const std::string& solver,
              ApertureTimeoutRetry retry,
              int forced,
              std::optional<double> factor,
              int barrier_after = 0,
              bool barrier_reset = false) -> SataRun
{
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
  planning.options.lp_matrix_options.solver_name = solver;
  PlanningLP plp(std::move(planning));
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = 2;
  o.convergence_tol = 1e-4;
  o.enable_api = false;
  o.apertures = std::nullopt;
  o.aperture_solve_mode = ApertureSolveMode::warm;
  o.basis_cross_mode = BasisCrossMode::full_cross;
  o.aperture_timeout = 30.0;
  o.aperture_timeout_retry = retry;
  if (factor.has_value()) {
    o.aperture_timeout_barrier_factor = *factor;
  }
  o.aperture_barrier_after_timeouts = barrier_after;
  o.aperture_barrier_reset = barrier_reset;
  if (retry == ApertureTimeoutRetry::none) {
    // The plain drop (see test_sddp_aperture_timeout_retry.cpp).
    o.aperture_infeasibility = ApertureInfeasibilityMode::drop;
    o.aperture_failure_value = ApertureFailureValue::drop_weighting;
  }
  o.aperture_failure_dump = ApertureFailureDump::timed_out;
  o.aperture_failure_dump_max = 1000;
  const auto log_dir = test::unique_test_dir("sata_run");
  o.log_directory = log_dir.string();

  const SataForcedTimeouts forced_guard {forced};
  SDDPMethod sddp(plp, o);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  SataRun run {
      .results = std::move(*results),
      .dumps = sddp.dump_writer().aperture_dumps(),
  };
  for (const auto& scene_states : sddp.all_scene_phase_states()) {
    for (const auto& st : scene_states) {
      run.refs.push_back(st.aperture_barrier_ref_s);
      run.warm_timeouts.push_back(st.aperture_warm_timeouts);
    }
  }
  const auto failures = log_dir / "aperture_failures";
  if (fs::exists(failures)) {
    for (const auto& e : fs::directory_iterator(failures)) {
      if (e.path().extension() == ".json") {
        run.records.push_back(daw::json::from_json<ApertureFailureRecord>(
            test::fi_slurp(e.path())));
      }
    }
  }
  fs::remove_all(log_dir);
  return run;
}

}  // namespace

TEST_CASE("aperture_adaptive_timeout_s - cap, floor, no reference")  // NOLINT
{
  SUBCASE("off or no reference: the fixed aperture_timeout")
  {
    CHECK(aperture_adaptive_timeout_s(30.0, 0.0, 3.2, 2.0)
          == doctest::Approx(30.0));
    CHECK(aperture_adaptive_timeout_s(30.0, -1.0, 3.2, 2.0)
          == doctest::Approx(30.0));
    CHECK(aperture_adaptive_timeout_s(30.0, 0.5, 0.0, 2.0)
          == doctest::Approx(30.0));
    CHECK(aperture_adaptive_timeout_s(30.0, 0.5, -1.0, 2.0)
          == doctest::Approx(30.0));
    CHECK(aperture_adaptive_timeout_s(0.0, 0.0, 3.2, 2.0)
          == doctest::Approx(0.0));
  }
  SUBCASE("k x T_ref between the floor and the cap")
  {
    // CEN i28_s4_p2_a67: barrier + crossover 3.2 s.
    CHECK(aperture_adaptive_timeout_s(30.0, 1.0, 3.2, 2.0)
          == doctest::Approx(3.2));
    CHECK(aperture_adaptive_timeout_s(30.0, 0.5, 8.0, 2.0)
          == doctest::Approx(4.0));
  }
  SUBCASE("floor: tiny LPs are not starved")
  {
    CHECK(double {default_sddp_aperture_timeout_floor} == doctest::Approx(2.0));
    // A shorter floor: the barrier's own time decides sooner.
    CHECK(aperture_adaptive_timeout_s(30.0, 1.0, 1.1, 1.2)
          == doctest::Approx(1.2));
    CHECK(aperture_adaptive_timeout_s(30.0, 1.0, 1.5, 1.2)
          == doctest::Approx(1.5));
    CHECK(aperture_adaptive_timeout_s(30.0, 0.5, 3.2, 2.0)
          == doctest::Approx(2.0));
    CHECK(aperture_adaptive_timeout_s(30.0, 1.0, 0.004, 2.0)
          == doctest::Approx(2.0));
  }
  SUBCASE("cap: never above aperture_timeout")
  {
    CHECK(aperture_adaptive_timeout_s(30.0, 1.0, 120.0, 2.0)
          == doctest::Approx(30.0));
    // The cap also wins over the floor.
    CHECK(aperture_adaptive_timeout_s(1.0, 1.0, 0.1, 2.0)
          == doctest::Approx(1.0));
  }
  SUBCASE("no aperture_timeout: uncapped")
  {
    CHECK(aperture_adaptive_timeout_s(0.0, 1.0, 120.0, 2.0)
          == doctest::Approx(120.0));
    CHECK(aperture_adaptive_timeout_s(0.0, 0.5, 1.0, 2.0)
          == doctest::Approx(2.0));
  }
}

TEST_CASE("aperture_barrier_ref_update - first sets, later halfway")  // NOLINT
{
  CHECK(aperture_barrier_ref_update(-1.0, 3.2) == doctest::Approx(3.2));
  CHECK(aperture_barrier_ref_update(0.0, 3.2) == doctest::Approx(3.2));
  CHECK(aperture_barrier_ref_update(3.2, 4.8) == doctest::Approx(4.0));
  CHECK(aperture_barrier_ref_update(4.0, 1.0) == doctest::Approx(2.5));
  // A non-positive time leaves the reference.
  CHECK(aperture_barrier_ref_update(3.2, 0.0) == doctest::Approx(3.2));
  CHECK(aperture_barrier_ref_update(-1.0, -2.0) == doctest::Approx(-1.0));

  SUBCASE("ApertureBarrierRef folds the same way")
  {
    ApertureBarrierRef ref {-1.0};
    CHECK(ref.load() == doctest::Approx(-1.0));
    ref.note(3.2);
    CHECK(ref.load() == doctest::Approx(3.2));
    ref.note(4.8);
    CHECK(ref.load() == doctest::Approx(4.0));
    ref.note(0.0);
    CHECK(ref.load() == doctest::Approx(4.0));
  }
  SUBCASE("a step is followed within a few measurements")
  {
    ApertureBarrierRef ref {1.0};
    for (int i = 0; i < 3; ++i) {
      ref.note(9.0);
    }
    CHECK(ref.load() == doctest::Approx(8.0));
  }
}

TEST_CASE("ApertureBarrierRef - concurrent notes are race-free")  // NOLINT
{
  constexpr int n_threads = 8;
  constexpr int n_notes = 2000;
  SUBCASE("identical times: exactly that time")
  {
    ApertureBarrierRef ref {-1.0};
    {
      std::vector<std::jthread> threads;
      threads.reserve(n_threads);
      for (int t = 0; t < n_threads; ++t) {
        threads.emplace_back(
            [&ref]
            {
              for (int i = 0; i < n_notes; ++i) {
                ref.note(2.5);
              }
            });
      }
    }
    CHECK(ref.load() == doctest::Approx(2.5));
  }
  SUBCASE("mixed times: a mean of them, inside their range")
  {
    ApertureBarrierRef ref {-1.0};
    {
      std::vector<std::jthread> threads;
      threads.reserve(n_threads);
      for (int t = 0; t < n_threads; ++t) {
        threads.emplace_back(
            [&ref, t]
            {
              for (int i = 0; i < n_notes; ++i) {
                ref.note(1.0 + static_cast<double>(t));
              }
            });
      }
    }
    CHECK(ref.load() >= 1.0);
    CHECK(ref.load() <= static_cast<double>(n_threads));
  }
}

TEST_CASE("classify_aperture_failure - against the adaptive limit")  // NOLINT
{
  // A warm solve stopped at its 2 s adaptive limit is a time-out ...
  CHECK(classify_aperture_failure(1, 1.95, 2.0)
        == ApertureFailureKind::timed_out);
  CHECK(classify_aperture_failure(3, 2.0, 2.0)
        == ApertureFailureKind::timed_out);
  // ... which the fixed 30 s window would have called abandoned /
  // non-optimal ("not the 30.0s timeout").
  CHECK(classify_aperture_failure(1, 1.95, 30.0)
        == ApertureFailureKind::abandoned);
  CHECK(classify_aperture_failure(3, 2.0, 30.0)
        == ApertureFailureKind::non_optimal);
  // A quick numerical abort stays abandoned under the adaptive limit.
  CHECK(classify_aperture_failure(1, 0.2, 2.0)
        == ApertureFailureKind::abandoned);
  // A proof of infeasibility is never a time-out.
  CHECK(classify_aperture_failure(2, 2.0, 2.0)
        == ApertureFailureKind::infeasible);
}

TEST_CASE("ApertureFailureStats - adaptive limit summary")  // NOLINT
{
  ApertureFailureStats st;
  CHECK(st.adaptive_limit_summary().cells == 0);
  st.note_adaptive_limit(4.0);
  st.note_adaptive_limit(2.0);
  st.note_adaptive_limit(30.0);
  auto s = st.adaptive_limit_summary();
  CHECK(s.cells == 3);
  CHECK(s.min_s == doctest::Approx(2.0));
  CHECK(s.median_s == doctest::Approx(4.0));
  CHECK(s.max_s == doctest::Approx(30.0));
  st.note_adaptive_limit(6.0);
  s = st.adaptive_limit_summary();
  CHECK(s.median_s == doctest::Approx(5.0));

  st.adaptive_stops.fetch_add(3);
  st.adaptive_rescued.fetch_add(2);
  st.adaptive_ref_solves.fetch_add(1);
  st.adaptive_no_ref.fetch_add(1);
  st.reset();
  CHECK(st.adaptive_limit_summary().cells == 0);
  CHECK(st.adaptive_stops.load() == 0);
  CHECK(st.adaptive_rescued.load() == 0);
  CHECK(st.adaptive_ref_solves.load() == 0);
  CHECK(st.adaptive_no_ref.load() == 0);

  SUBCASE("concurrent notes are all kept")
  {
    {
      std::vector<std::jthread> threads;
      threads.reserve(4);
      for (int t = 0; t < 4; ++t) {
        threads.emplace_back(
            [&st]
            {
              for (int i = 0; i < 250; ++i) {
                st.note_adaptive_limit(1.0);
              }
            });
      }
    }
    CHECK(st.adaptive_limit_summary().cells == 1000);
  }
}

TEST_CASE("ApertureFailureRecord - effective_limit_s in the sidecar")  // NOLINT
{
  const ApertureFailureRecord rec {
      .kind = "timed_out",
      .solve_s = 2.0,
      .limit_s = 30.0,
      .effective_limit_s = 2.0,
  };
  const auto text = daw::json::to_json(rec);
  CHECK(text.contains("\"effective_limit_s\":"));
  const auto back = daw::json::from_json<ApertureFailureRecord>(text);
  CHECK(back.limit_s == doctest::Approx(30.0));
  CHECK(back.effective_limit_s == doctest::Approx(2.0));
}

TEST_CASE("aperture_timeout_barrier_factor - JSON, defaults, merge")  // NOLINT
{
  const auto planning = daw::json::from_json<Planning>(R"({
    "options": {"sddp_options": {"aperture_timeout_barrier_factor": 0.5}},
    "system": {"name": "s"}
  })");
  const PlanningOptionsLP o {planning.options};
  CHECK(o.sddp_aperture_timeout_barrier_factor() == doctest::Approx(0.5));

  // Default 0 = off (the fixed aperture_timeout only).
  const PlanningOptionsLP d {PlanningOptions {}};
  CHECK(d.sddp_aperture_timeout_barrier_factor() == doctest::Approx(0.0));
  CHECK(SDDPOptions {}.aperture_timeout_barrier_factor == doctest::Approx(0.0));

  SUBCASE("JSON round-trip keeps the value")
  {
    const auto text = planning_options_to_json(planning.options);
    CHECK(text.contains("aperture_timeout_barrier_factor"));
    const auto back = daw::json::from_json<PlanningOptions>(text);
    CHECK(back.sddp_options.aperture_timeout_barrier_factor.value_or(-1.0)
          == doctest::Approx(0.5));
  }
  SUBCASE("merge: unset keeps, set wins")
  {
    SddpOptions base;
    base.aperture_timeout_barrier_factor = 1.0;
    base.merge(SddpOptions {});
    CHECK(base.aperture_timeout_barrier_factor.value_or(-1.0)
          == doctest::Approx(1.0));
    SddpOptions overlay;
    overlay.aperture_timeout_barrier_factor = 0.5;
    base.merge(std::move(overlay));
    CHECK(base.aperture_timeout_barrier_factor.value_or(-1.0)
          == doctest::Approx(0.5));
  }
  SUBCASE("--set sddp_options.aperture_timeout_barrier_factor")
  {
    Planning p;
    REQUIRE(apply_set_options(
        p, {"sddp_options.aperture_timeout_barrier_factor=1"}));
    CHECK(p.options.sddp_options.aperture_timeout_barrier_factor.value_or(-1.0)
          == doctest::Approx(1.0));
  }
  SUBCASE("per-level --set lands on that level only")
  {
    auto p = gtopt::test_json::planning_from_json_strict(R"({
      "options": {
        "method": "cascade",
        "cascade_options": {
          "level_array": [
            {"uid": 1, "name": "l0", "sddp_options": {"max_iterations": 1}},
            {"uid": 2, "name": "l1", "sddp_options": {"max_iterations": 2}}
          ]
        }
      },
      "system": {"name": "s"}
    })");
    REQUIRE(apply_set_options(
        p,
        {
            "cascade_options.level_array.1.sddp_options.aperture_timeout_"
            "barrier_factor=0.5",
        }));
    const auto& levels = p.options.cascade_options.level_array;
    REQUIRE(levels.size() == 2);
    const auto& l1 = test_support::require_value(levels[1].sddp_options);
    CHECK(l1.aperture_timeout_barrier_factor.value_or(-1.0)
          == doctest::Approx(0.5));
    const auto& l0 = test_support::require_value(levels[0].sddp_options);
    CHECK_FALSE(l0.aperture_timeout_barrier_factor.has_value());

    CascadeLevelMethod merged = l0;
    merged.merge(l1);
    CHECK(merged.aperture_timeout_barrier_factor.value_or(-1.0)
          == doctest::Approx(0.5));
  }
}

TEST_CASE(  // NOLINT
    "SDDPMethod - adaptive aperture time-out: forced warm stops are "
    "rescued, k = 0 is the fixed time-out")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const SataRoomGuard room;
  constexpr int all_forced = std::numeric_limits<int>::max() / 2;

  const auto fixed_unset =
      sata_run(solver, ApertureTimeoutRetry::elastic, all_forced, std::nullopt);
  const auto fixed_zero =
      sata_run(solver, ApertureTimeoutRetry::elastic, all_forced, 0.0);
  const auto adaptive =
      sata_run(solver, ApertureTimeoutRetry::elastic, all_forced, 0.5);
  const auto none_fixed =
      sata_run(solver, ApertureTimeoutRetry::none, all_forced, 0.0);
  const auto none_adaptive =
      sata_run(solver, ApertureTimeoutRetry::none, all_forced, 0.5);
  const auto unforced = sata_run(solver, ApertureTimeoutRetry::elastic, 0, 1.0);

  MESSAGE("dumps unset/zero/adaptive=",
          fixed_unset.dumps,
          "/",
          fixed_zero.dumps,
          "/",
          adaptive.dumps,
          " dropped none fixed/adaptive=",
          none_fixed.dropped(),
          "/",
          none_adaptive.dropped());

  SUBCASE("k = 0 is the fixed aperture_timeout, event for event")
  {
    CHECK(fixed_zero.dumps == fixed_unset.dumps);
    CHECK(fixed_zero.dropped() == fixed_unset.dropped());
    CHECK(fixed_zero.records.size() == fixed_unset.records.size());
    for (const auto& r : fixed_zero.records) {
      CHECK(r.effective_limit_s == doctest::Approx(r.limit_s));
      CHECK(r.limit_s == doctest::Approx(30.0));
    }
    // No measurement, no reference kept.
    for (const double ref : fixed_zero.refs) {
      CHECK(ref <= 0.0);
    }
    REQUIRE(fixed_zero.results.size() == fixed_unset.results.size());
    CHECK(fixed_zero.results.back().lower_bound
          == doctest::Approx(fixed_unset.results.back().lower_bound));
  }

  SUBCASE(
      "k > 0: forced warm stops at the adaptive limit are time-outs, "
      "rescued by the elastic retry")
  {
    CHECK(adaptive.dropped() == 0);
    REQUIRE_FALSE(adaptive.records.empty());
    int adaptive_stops = 0;
    for (const auto& r : adaptive.records) {
      CHECK(r.kind == "timed_out");
      CHECK(r.limit_s == doctest::Approx(30.0));
      if (r.effective_limit_s < r.limit_s) {
        ++adaptive_stops;
        // Tiny LP: k x T_ref is below the floor.
        CHECK(r.effective_limit_s
              == doctest::Approx(double {default_sddp_aperture_timeout_floor}));
        CHECK(r.solve_s >= r.effective_limit_s);
        CHECK((r.elastic_retry == "value_cut"
               || r.elastic_retry == "relaxed_value_cut"));
      }
    }
    CHECK(adaptive_stops > 0);
    // Every cell that ran apertures measured a barrier reference.
    int with_ref = 0;
    for (const double ref : adaptive.refs) {
      with_ref += ref > 0.0 ? 1 : 0;
    }
    CHECK(with_ref > 0);
  }

  SUBCASE(
      "k > 0 without the elastic retry: a cold barrier re-solve "
      "rescues the adaptive stop")
  {
    // The fixed time-out drops every forced aperture ...
    CHECK(none_fixed.dropped() > 0);
    // ... the adaptive one re-solves it cold in the rest of the window.
    CHECK(none_adaptive.dropped() == 0);
  }

  SUBCASE("unforced: nothing stops, references measured")
  {
    CHECK(unforced.dropped() == 0);
    CHECK(unforced.dumps == 0);
    int with_ref = 0;
    for (const double ref : unforced.refs) {
      with_ref += ref > 0.0 ? 1 : 0;
    }
    CHECK(with_ref > 0);
  }
}

TEST_CASE("aperture_barrier_after_timeouts - JSON, defaults, levels")  // NOLINT
{
  const auto planning = daw::json::from_json<Planning>(R"({
    "options": {"sddp_options": {"aperture_barrier_after_timeouts": 3,
                                 "aperture_timeout_floor": 1.2,
                                 "aperture_barrier_reset": false}},
    "system": {"name": "s"}
  })");
  CHECK(PlanningOptionsLP {planning.options}
            .sddp_aperture_barrier_after_timeouts()
        == 3);
  CHECK(PlanningOptionsLP {PlanningOptions {}}
            .sddp_aperture_barrier_after_timeouts()
        == 0);
  CHECK(SDDPOptions {}.aperture_barrier_after_timeouts == 0);
  CHECK(PlanningOptionsLP {planning.options}.sddp_aperture_timeout_floor()
        == doctest::Approx(1.2));
  CHECK(PlanningOptionsLP {PlanningOptions {}}.sddp_aperture_timeout_floor()
        == doctest::Approx(2.0));
  CHECK_FALSE(
      PlanningOptionsLP {planning.options}.sddp_aperture_barrier_reset());
  CHECK(PlanningOptionsLP {PlanningOptions {}}.sddp_aperture_barrier_reset());

  const auto back = daw::json::from_json<PlanningOptions>(
      planning_options_to_json(planning.options));
  CHECK(back.sddp_options.aperture_barrier_after_timeouts.value_or(-1) == 3);

  SddpOptions base;
  base.merge(SddpOptions {planning.options.sddp_options});
  base.merge(SddpOptions {});
  CHECK(base.aperture_barrier_after_timeouts.value_or(-1) == 3);

  auto p = gtopt::test_json::planning_from_json_strict(R"({
    "options": {
      "method": "cascade",
      "cascade_options": {
        "level_array": [
          {"uid": 1, "name": "l0", "sddp_options": {"max_iterations": 1}}
        ]
      }
    },
    "system": {"name": "s"}
  })");
  REQUIRE(apply_set_options(p,
                            {
                                "cascade_options.level_array.0.sddp_options."
                                "aperture_barrier_after_timeouts=4",
                                "cascade_options.level_array.0.sddp_options."
                                "aperture_timeout_floor=1.2",
                            }));
  const auto& l0 = test_support::require_value(
      p.options.cascade_options.level_array.front().sddp_options);
  CHECK(l0.aperture_barrier_after_timeouts.value_or(-1) == 4);
  CascadeLevelMethod merged;
  merged.merge(l0);
  CHECK(merged.aperture_barrier_after_timeouts.value_or(-1) == 4);
  CHECK(merged.aperture_timeout_floor.value_or(-1.0) == doctest::Approx(1.2));
}

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_barrier_after_timeouts: a cell stops trying the "
    "dual simplex after N time-outs")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const SataRoomGuard room;
  constexpr int all_forced = std::numeric_limits<int>::max() / 2;
  // Every warm solve is a forced time-out, rescued by the elastic retry.
  const auto off =
      sata_run(solver, ApertureTimeoutRetry::elastic, all_forced, 1.0);
  const auto on =
      sata_run(solver, ApertureTimeoutRetry::elastic, all_forced, 1.0, 2);
  const auto unforced =
      sata_run(solver, ApertureTimeoutRetry::elastic, 0, 1.0, 2);
  const auto plain = sata_run(solver, ApertureTimeoutRetry::elastic, 0, 1.0);

  // Off: the cells keep stalling (3 warm solves per 4-aperture chain).
  CHECK(std::ranges::max(off.warm_timeouts) > 2);
  // On: no cell tries again after its second time-out.
  CHECK(std::ranges::max(on.warm_timeouts) == 2);
  CHECK(on.dropped() == 0);
  CHECK(on.dumps < off.dumps);

  // With the reset a cell on barrier tries the dual simplex once per pass:
  // forced to stall, it counts one more time-out than without it, and the
  // rest of the pass is barrier again.
  const auto retried = sata_run(solver,
                                ApertureTimeoutRetry::elastic,
                                all_forced,
                                1.0,
                                1,
                                /*barrier_reset=*/true);
  const auto kept = sata_run(solver,
                             ApertureTimeoutRetry::elastic,
                             all_forced,
                             1.0,
                             1,
                             /*barrier_reset=*/false);
  CHECK(std::ranges::max(kept.warm_timeouts) == 1);
  CHECK(std::ranges::max(retried.warm_timeouts) == 2);
  CHECK(retried.dropped() == 0);
  // Only the first forced solves stall: the tries of the second pass are
  // optimal and clear every count.
  const auto cleared = sata_run(
      solver, ApertureTimeoutRetry::elastic, 6, 1.0, 1, /*barrier_reset=*/true);
  CHECK(std::ranges::max(cleared.warm_timeouts) == 0);
  const auto stuck = sata_run(solver,
                              ApertureTimeoutRetry::elastic,
                              6,
                              1.0,
                              1,
                              /*barrier_reset=*/false);
  CHECK(std::ranges::max(stuck.warm_timeouts) == 1);

  // Nothing stalls: the option changes nothing.
  CHECK(std::ranges::max(unforced.warm_timeouts) == 0);
  REQUIRE_FALSE(unforced.results.empty());
  CHECK(unforced.results.back().lower_bound
        == doctest::Approx(plain.results.back().lower_bound));
  CHECK(unforced.results.back().upper_bound
        == doctest::Approx(plain.results.back().upper_bound));

  // The first forward pass comes before any aperture: same upper bound.
  // Later iterations may differ (other dual vertices, other cuts), but the
  // lower bound stays below the best policy cost found by any run.
  REQUIRE_FALSE(on.results.empty());
  CHECK(on.results.front().upper_bound
        == doctest::Approx(off.results.front().upper_bound).epsilon(1e-6));
  double best_ub = std::numeric_limits<double>::infinity();
  for (const auto* run : {&off, &on, &unforced}) {
    for (const auto& r : run->results) {
      best_ub = std::min(best_ub, r.upper_bound);
    }
  }
  CHECK(on.results.back().lower_bound <= best_ub * (1.0 + 1e-9));
}
