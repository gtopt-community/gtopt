// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_timeout_retry.cpp
 * @brief     `sddp_options.aperture_timeout_retry`: a timed-out backward
 *            aperture goes to the elastic filter (barrier + crossover)
 *            instead of being dropped; option plumbing, solver options,
 *            forced time-outs end to end, and the time-out LP dumps
 * @date      2026-12-19
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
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
struct SatrForcedTimeouts
{
  explicit SatrForcedTimeouts(int n)
  {
    set_aperture_forced_timeouts_for_testing(n);
  }
  SatrForcedTimeouts(const SatrForcedTimeouts&) = delete;
  SatrForcedTimeouts& operator=(const SatrForcedTimeouts&) = delete;
  SatrForcedTimeouts(SatrForcedTimeouts&&) = delete;
  SatrForcedTimeouts& operator=(SatrForcedTimeouts&&) = delete;
  ~SatrForcedTimeouts() { set_aperture_forced_timeouts_for_testing(0); }
};

/// Plenty of disk for the dump writer's free-space guard.
struct SatrRoomGuard
{
  SatrRoomGuard()
  {
    sddp_dump_detail::set_disk_space_override(fio::DiskSpace {
        .available_bytes = std::uint64_t {1} << 50U,
        .capacity_bytes = std::uint64_t {1} << 50U,
    });
  }
  SatrRoomGuard(const SatrRoomGuard&) = delete;
  SatrRoomGuard& operator=(const SatrRoomGuard&) = delete;
  SatrRoomGuard(SatrRoomGuard&&) = delete;
  SatrRoomGuard& operator=(SatrRoomGuard&&) = delete;
  ~SatrRoomGuard() { sddp_dump_detail::set_disk_space_override(std::nullopt); }
};

struct SatrRun
{
  std::vector<SDDPIterationResult> results {};
  int dumps {0};
  /// Sidecars of the aperture-failure dumps (JSON text).
  std::vector<std::string> sidecars {};
  [[nodiscard]] int dropped() const
  {
    int n = 0;
    for (const auto& r : results) {
      n += r.apertures_dropped;
    }
    return n;
  }
  [[nodiscard]] int sidecars_with(std::string_view needle) const
  {
    int n = 0;
    for (const auto& s : sidecars) {
      n += s.contains(needle) ? 1 : 0;
    }
    return n;
  }
};

/// SDDP on the soft-efin 4-aperture fixture (every aperture feasible)
/// with @p forced aperture time-outs, @p retry and dump mode @p dump.
auto satr_run(const std::string& solver,
              ApertureTimeoutRetry retry,
              int forced,
              ApertureFailureDump dump = ApertureFailureDump::no_cut) -> SatrRun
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
  if (retry == ApertureTimeoutRetry::none) {
    // The legacy drop.  Without the elastic retry a timed-out aperture is
    // still valued under the defaults: with feasibility cuts active it is
    // unrecoverable and takes its real-cost elastic value cut
    // (e35924095c), and `aperture_failure_value = wettest` fills the
    // rest.  `drop` + `drop_weighting` keep the plain drop.
    o.aperture_infeasibility = ApertureInfeasibilityMode::drop;
    o.aperture_failure_value = ApertureFailureValue::drop_weighting;
  }
  o.aperture_failure_dump = dump;
  o.aperture_failure_dump_max = 1000;
  const auto log_dir = test::unique_test_dir("satr_run");
  o.log_directory = log_dir.string();

  const SatrForcedTimeouts forced_guard {forced};
  SDDPMethod sddp(plp, o);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  SatrRun run {
      .results = std::move(*results),
      .dumps = sddp.dump_writer().aperture_dumps(),
  };
  const auto failures = log_dir / "aperture_failures";
  if (fs::exists(failures)) {
    for (const auto& e : fs::directory_iterator(failures)) {
      if (e.path().extension() == ".json") {
        run.sidecars.push_back(test::fi_slurp(e.path()));
      }
    }
  }
  fs::remove_all(log_dir);
  return run;
}

}  // namespace

TEST_CASE("aperture_timeout_retry - enum, JSON, defaults")  // NOLINT
{
  CHECK(enum_from_name<ApertureTimeoutRetry>("none").value_or(
            ApertureTimeoutRetry::elastic)
        == ApertureTimeoutRetry::none);
  CHECK(enum_from_name<ApertureTimeoutRetry>("elastic").value_or(
            ApertureTimeoutRetry::none)
        == ApertureTimeoutRetry::elastic);
  CHECK_FALSE(enum_from_name<ApertureTimeoutRetry>("barrier").has_value());
  CHECK(enum_name(ApertureTimeoutRetry::elastic) == "elastic");

  const auto planning = daw::json::from_json<Planning>(R"({
    "options": {"sddp_options": {"aperture_timeout_retry": "none"}},
    "system": {"name": "s"}
  })");
  const PlanningOptionsLP o {planning.options};
  CHECK(o.sddp_aperture_timeout_retry() == ApertureTimeoutRetry::none);

  // Default: the elastic retry (owner request, 2026-12-19).
  const PlanningOptionsLP d {PlanningOptions {}};
  CHECK(d.sddp_aperture_timeout_retry() == ApertureTimeoutRetry::elastic);
  CHECK(SDDPOptions {}.aperture_timeout_retry == ApertureTimeoutRetry::elastic);

  SUBCASE("an unknown name is rejected")
  {
    CHECK_THROWS((void)daw::json::from_json<Planning>(R"({
      "options": {"sddp_options": {"aperture_timeout_retry": "barrier"}},
      "system": {"name": "s"}
    })"));
  }

  SUBCASE("JSON round-trip keeps the value")
  {
    const auto text = planning_options_to_json(planning.options);
    CHECK(text.contains("aperture_timeout_retry"));
    const auto back = daw::json::from_json<PlanningOptions>(text);
    CHECK(back.sddp_options.aperture_timeout_retry.value_or(
              ApertureTimeoutRetry::elastic)
          == ApertureTimeoutRetry::none);
  }
}

TEST_CASE("aperture_timeout_retry - merge keeps / overrides")  // NOLINT
{
  SddpOptions base;
  base.aperture_timeout_retry = ApertureTimeoutRetry::none;
  SUBCASE("unset overlay keeps the base")
  {
    base.merge(SddpOptions {});
    CHECK(base.aperture_timeout_retry.value_or(ApertureTimeoutRetry::elastic)
          == ApertureTimeoutRetry::none);
  }
  SUBCASE("set overlay wins")
  {
    SddpOptions overlay;
    overlay.aperture_timeout_retry = ApertureTimeoutRetry::elastic;
    base.merge(std::move(overlay));
    CHECK(base.aperture_timeout_retry.value_or(ApertureTimeoutRetry::none)
          == ApertureTimeoutRetry::elastic);
  }
}

TEST_CASE("aperture_timeout_retry - CLI shorthand and --set")  // NOLINT
{
  SUBCASE("--aperture-timeout-retry parses and applies")
  {
    const auto desc = make_options_description();
    po::variables_map vm;
    auto parser = po::command_line_parser(std::vector<std::string> {
                                              "--aperture-timeout-retry",
                                              "none",
                                          })
                      .options(desc)
                      .allow_unregistered();
    po::store(parser, vm);
    po::notify(vm);
    const auto opts = parse_main_options(vm, {});
    CHECK(opts.sddp_aperture_timeout_retry.value_or("?") == "none");
    Planning planning;
    apply_cli_options(planning, opts);
    CHECK(planning.options.sddp_options.aperture_timeout_retry.value_or(
              ApertureTimeoutRetry::elastic)
          == ApertureTimeoutRetry::none);
  }

  SUBCASE("a bad CLI value is rejected")
  {
    Planning planning;
    CHECK_THROWS(apply_cli_options(planning,
                                   MainOptions {
                                       .sddp_aperture_timeout_retry = "barrier",
                                   }));
  }

  SUBCASE("--set sddp_options.aperture_timeout_retry")
  {
    Planning planning;
    REQUIRE(apply_set_options(planning,
                              {"sddp_options.aperture_timeout_retry=none"}));
    CHECK(planning.options.sddp_options.aperture_timeout_retry.value_or(
              ApertureTimeoutRetry::elastic)
          == ApertureTimeoutRetry::none);
  }

  SUBCASE("per-level --set lands on that level only")
  {
    auto planning = gtopt::test_json::planning_from_json_strict(R"({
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
        planning,
        {
            "cascade_options.level_array.1.sddp_options.aperture_timeout_"
            "retry=none",
        }));
    const auto& levels = planning.options.cascade_options.level_array;
    REQUIRE(levels.size() == 2);
    const auto& l1 = test_support::require_value(levels[1].sddp_options);
    CHECK(l1.aperture_timeout_retry.value_or("?") == "none");
    CHECK(l1.max_iterations.value_or(-1) == 2);
    const auto& l0 = test_support::require_value(levels[0].sddp_options);
    CHECK_FALSE(l0.aperture_timeout_retry.has_value());
  }
}

TEST_CASE(
    "aperture_timeout_elastic_options - cold barrier + crossover")  // NOLINT
{
  SolverOptions base;
  base.algorithm = LPAlgo::dual;
  base.presolve = false;
  base.crossover = CrossoverMode::none;
  base.advanced_basis = true;
  base.time_limit = 3.0;
  const auto o = aperture_timeout_elastic_options(base, 120.0);
  CHECK(o.algorithm == LPAlgo::barrier);
  CHECK(o.crossover == CrossoverMode::primal);
  CHECK(o.force_barrier_crossover);
  CHECK(o.presolve);
  CHECK_FALSE(o.advanced_basis);
  // A fresh window of the full aperture_timeout.
  CHECK(o.time_limit.value_or(0.0) == doctest::Approx(120.0));
  // No timeout configured: the caller's limit is kept.
  CHECK(aperture_timeout_elastic_options(base, 0.0).time_limit.value_or(0.0)
        == doctest::Approx(3.0));
}

TEST_CASE("aperture forced time-outs - test hook counts down")  // NOLINT
{
  const SatrForcedTimeouts guard {2};
  CHECK(consume_aperture_forced_timeout());
  CHECK(consume_aperture_forced_timeout());
  CHECK_FALSE(consume_aperture_forced_timeout());
  set_aperture_forced_timeouts_for_testing(-5);
  CHECK_FALSE(consume_aperture_forced_timeout());
}

TEST_CASE(  // NOLINT
    "SDDPMethod - timed-out apertures: elastic retry gives the cut, none "
    "drops")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const SatrRoomGuard room;
  constexpr int all_forced = std::numeric_limits<int>::max() / 2;

  const auto base = satr_run(solver, ApertureTimeoutRetry::elastic, 0);
  const auto elastic =
      satr_run(solver, ApertureTimeoutRetry::elastic, all_forced);
  const auto elastic_to = satr_run(solver,
                                   ApertureTimeoutRetry::elastic,
                                   all_forced,
                                   ApertureFailureDump::timed_out);
  const auto none = satr_run(solver, ApertureTimeoutRetry::none, all_forced);

  MESSAGE("LB base=",
          base.results.back().lower_bound,
          " elastic=",
          elastic.results.back().lower_bound,
          " none=",
          none.results.back().lower_bound,
          " dropped base/elastic/none=",
          base.dropped(),
          "/",
          elastic.dropped(),
          "/",
          none.dropped(),
          " dumps elastic/elastic_timed_out/none=",
          elastic.dumps,
          "/",
          elastic_to.dumps,
          "/",
          none.dumps);

  SUBCASE("no forcing: nothing times out, nothing dumped")
  {
    CHECK(base.dropped() == 0);
    CHECK(base.dumps == 0);
  }

  SUBCASE("elastic: every time-out decided, none dropped")
  {
    CHECK(elastic.dropped() == 0);
    // The value cut is a valid cut of the aperture (exact value at the
    // trial; its slope may be another subgradient at a degenerate
    // vertex), so the bound stays finite and usable.
    CHECK(std::isfinite(elastic.results.back().lower_bound));
  }

  SUBCASE("elastic + no_cut (default): resolved time-outs not saved")
  {
    CHECK(elastic.dumps == 0);
    CHECK(elastic.sidecars.empty());
  }

  SUBCASE("elastic + timed_out: every time-out saved with its outcome")
  {
    CHECK(elastic_to.dropped() == 0);
    REQUIRE(elastic_to.dumps > 0);
    CHECK(elastic_to.sidecars_with(R"("kind":"timed_out")")
          == static_cast<int>(elastic_to.sidecars.size()));
    CHECK(
        elastic_to.sidecars_with(R"("elastic_retry":"value_cut")")
            + elastic_to.sidecars_with(R"("elastic_retry":"relaxed_value_cut")")
        > 0);
    CHECK(elastic_to.sidecars_with(R"("elastic_retry":"failed")") == 0);
    CHECK(elastic_to.sidecars_with(R"("elastic_retry_s":)")
          == static_cast<int>(elastic_to.sidecars.size()));
    // Exactly ONE re-solve per time-out: the cold barrier + crossover
    // of the elastic clone, no `elastic_second_pass` re-solve.
    CHECK(elastic_to.sidecars_with(R"("elastic_retry_solves":1,)")
          == static_cast<int>(elastic_to.sidecars.size()));
  }

  SUBCASE("none: the legacy drop, dumped under no_cut")
  {
    CHECK(none.dropped() > 0);
    REQUIRE(none.dumps > 0);
    CHECK(none.sidecars_with(R"("kind":"timed_out")")
          == static_cast<int>(none.sidecars.size()));
    CHECK(none.sidecars_with(R"("elastic_retry":"")")
          == static_cast<int>(none.sidecars.size()));
  }
}

TEST_CASE("SddpDumpWriter - aperture_failure_dump selection")  // NOLINT
{
  const auto dir = test::unique_test_dir("satr_sel");
  SddpDumpWriter w;
  const auto with_mode = [&](ApertureFailureDump mode)
  {
    w.configure({
        .log_directory = dir,
        .aperture_mode = mode,
    });
  };
  // (no_valid_cut, timed_out) of: a resolved time-out, a dropped
  // time-out, an fcut-fixed infeasibility, an abandoned solve.
  SUBCASE("timed_out: time-outs only, rescued or not")
  {
    with_mode(ApertureFailureDump::timed_out);
    CHECK(w.wants_aperture_dump(false, true));
    CHECK(w.wants_aperture_dump(true, true));
    CHECK_FALSE(w.wants_aperture_dump(false, false));
    CHECK_FALSE(w.wants_aperture_dump(true, false));
    CHECK_FALSE(w.wants_repeat_dump());
  }
  SUBCASE("no_cut: the apertures left without a cut")
  {
    with_mode(ApertureFailureDump::no_cut);
    CHECK_FALSE(w.wants_aperture_dump(false, true));
    CHECK(w.wants_aperture_dump(true, true));
    CHECK_FALSE(w.wants_aperture_dump(false, false));
    CHECK(w.wants_aperture_dump(true, false));
    CHECK(w.wants_repeat_dump());
  }
  SUBCASE("all and none")
  {
    with_mode(ApertureFailureDump::all);
    CHECK(w.wants_aperture_dump(false, true));
    CHECK(w.wants_aperture_dump(false, false));
    with_mode(ApertureFailureDump::none);
    CHECK_FALSE(w.wants_aperture_dump(true, true));
    CHECK_FALSE(w.wants_aperture_dump(true, false));
  }
  SUBCASE("no log directory: nothing")
  {
    w.configure({.aperture_mode = ApertureFailureDump::timed_out});
    CHECK_FALSE(w.wants_aperture_dump(true, true));
  }
}

TEST_CASE("aperture_failure_dump = timed_out - parse")  // NOLINT
{
  CHECK(enum_from_name<ApertureFailureDump>("timed_out")
            .value_or(ApertureFailureDump::none)
        == ApertureFailureDump::timed_out);
  Planning planning;
  REQUIRE(apply_set_options(planning,
                            {"sddp_options.aperture_failure_dump=timed_out"}));
  const PlanningOptionsLP o {planning.options};
  CHECK(o.sddp_aperture_failure_dump() == ApertureFailureDump::timed_out);
  // The default stays no_cut.
  const PlanningOptionsLP d {PlanningOptions {}};
  CHECK(d.sddp_aperture_failure_dump() == ApertureFailureDump::no_cut);
}

TEST_CASE(  // NOLINT
    "SddpDumpWriter - a timed-out aperture is never dumped in confidential "
    "mode")
{
  const SatrRoomGuard room;
  const auto dir = test::unique_test_dir("satr_conf");
  SddpDumpWriter w;
  w.configure({
      .log_directory = dir,
      .aperture_mode = ApertureFailureDump::timed_out,
      .max_dumps = 10,
  });
  REQUIRE(w.wants_aperture_dump(false, true));

  // Named column / row: the dump writes the LP file, whose labels are
  // generated from this metadata.
  LinearProblem lp("satr_conf");
  const auto ctx = make_block_context(
      make_uid<Scenario>(0), make_uid<Stage>(0), make_uid<Block>(0));
  const auto x = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1.0,
      .cost = 1.0,
      .class_name = "Reservoir",
      .variable_name = "efin",
      .variable_uid = Uid {1},
      .context = ctx,
  });
  const auto row = lp.add_row(SparseRow {
      .lowb = 0.5,
      .uppb = LinearProblem::DblMax,
      .class_name = "Reservoir",
      .constraint_name = "need",
      .variable_uid = Uid {1},
      .context = ctx,
  });
  lp.set_coeff(row, x, 1.0);
  LinearInterface li;
  li.load_flat(
      lp.flatten(make_lp_matrix_options(/*enable_names=*/true, std::nullopt)));

  const auto record = ApertureFailureRecord {
      .kind = "timed_out",
      .solver = "test",
      .status = 1,
      .solve_s = 120.0,
      .limit_s = 120.0,
      .elastic_retry = "value_cut",
      .elastic_retry_s = 4.4,
  };

  auto& mode = ConfidentialMode::instance();
  mode.reset();
  const auto entered = mode.enter();
  if (!entered.has_value()) {
    MESSAGE("Skipping — confidential mode refused here: ", entered.error());
    fs::remove_all(dir);
    return;
  }
  const auto refused = w.dump_aperture_failure(li, record);
  mode.reset();
  CHECK_FALSE(refused.has_value());
  CHECK(w.aperture_dumps() == 0);
  CHECK_FALSE(fs::exists(dir / "aperture_failures"));

  // Out of confidential mode the same record is written, with the outcome.
  REQUIRE(w.dump_aperture_failure(li, record).has_value());
  int sidecars = 0;
  for (const auto& e : fs::directory_iterator(dir / "aperture_failures")) {
    if (e.path().extension() == ".json") {
      ++sidecars;
      const auto text = test::fi_slurp(e.path());
      CHECK(text.contains(R"("kind":"timed_out")"));
      CHECK(text.contains(R"("elastic_retry":"value_cut")"));
    }
  }
  CHECK(sidecars == 1);
  fs::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "classify_aperture_failure - a time-limit stop is a time-out whatever "
    "the status code")
{
  SUBCASE("slack: 5 % of the window, at least two retry slices")
  {
    CHECK(aperture_timeout_slack_s(30.0) == doctest::Approx(2.0));
    CHECK(aperture_timeout_slack_s(120.0) == doctest::Approx(6.0));
    CHECK(aperture_timeout_slack_s(1800.0) == doctest::Approx(90.0));
    // Never more than half the window.
    CHECK(aperture_timeout_slack_s(1.0) == doctest::Approx(0.5));
  }
  SUBCASE("production: CPLEX status 1 stops near a 30 s window")
  {
    // The fallback cycle of resolve() stops with < 1 s left: the stop
    // lands short of the limit with the last attempt's status 1.
    for (const double s : {28.0, 28.4, 29.0, 29.9, 30.0, 30.1}) {
      CAPTURE(s);
      CHECK(classify_aperture_failure(1, s, 30.0)
            == ApertureFailureKind::timed_out);
      CHECK(classify_aperture_failure(3, s, 30.0)
            == ApertureFailureKind::timed_out);
    }
  }
  SUBCASE("a real early stop stays abandoned / non-optimal")
  {
    CHECK(classify_aperture_failure(1, 27.9, 30.0)
          == ApertureFailureKind::abandoned);
    CHECK(classify_aperture_failure(1, 15.0, 30.0)
          == ApertureFailureKind::abandoned);
    CHECK(classify_aperture_failure(3, 1709.0, 1800.0)
          == ApertureFailureKind::non_optimal);
    CHECK(classify_aperture_failure(3, 1710.0, 1800.0)
          == ApertureFailureKind::timed_out);
  }
  SUBCASE("a proof of infeasibility wins over the clock")
  {
    CHECK(classify_aperture_failure(2, 30.0, 30.0)
          == ApertureFailureKind::infeasible);
  }
  SUBCASE("no window: never a time-out")
  {
    CHECK(classify_aperture_failure(1, 1.0e6, 0.0)
          == ApertureFailureKind::abandoned);
  }
}

TEST_CASE(  // NOLINT
    "aperture_retry_timed_out - an abandoned solve plus a rescue that "
    "used up the window is a time-out")
{
  SUBCASE("production: 27 s status 1 + 3 s rescue at its limit = 30.0 s")
  {
    // Before: logged "abandoned after 30.0s (status 1 ... not the 30.0s
    // timeout)", dropped without the elastic retry.
    CHECK(aperture_retry_timed_out(1, 3.0, 3.0, 30.0, 30.0));
    // The rescue stopped short of its own limit but the aperture's
    // window is spent: still a time-out.
    CHECK(aperture_retry_timed_out(1, 1.5, 3.0, 29.0, 30.0));
    CHECK(aperture_retry_timed_out(3, 1.5, 3.0, 29.0, 30.0));
  }
  SUBCASE("a quick failed rescue early in the window stays abandoned")
  {
    CHECK_FALSE(aperture_retry_timed_out(1, 0.4, 15.0, 10.4, 30.0));
  }
  SUBCASE("a proven infeasibility is never a time-out")
  {
    CHECK_FALSE(aperture_retry_timed_out(2, 3.0, 3.0, 30.0, 30.0));
  }
  SUBCASE("no window: never a time-out")
  {
    CHECK_FALSE(aperture_retry_timed_out(1, 1.0e6, 0.0, 1.0e6, 0.0));
  }
}

TEST_CASE(  // NOLINT
    "aperture time-outs never count toward aperture_fcut_after_drops")
{
  ApertureDropTracker tracker;
  tracker.set_hard_after_drops(1);
  const auto scene = make_uid<Scene>(1);
  const auto phase = make_uid<Phase>(2);
  // A timed-out aperture is never proven infeasible ...
  CHECK_FALSE(sddp_aperture_proven_infeasible(ApertureCutResult {
      .ap_uid = make_uid<Scenario>(Uid {7}),
      .status = 1,
      .failure_kind = "timed_out",
  }));
  CHECK_FALSE(sddp_aperture_proven_infeasible(ApertureCutResult {
      .ap_uid = make_uid<Scenario>(Uid {7}),
      .status = 1,
      .failure_kind = "timed_out_after_rescue",
  }));
  CHECK_FALSE(sddp_aperture_proven_infeasible(ApertureCutResult {
      .ap_uid = make_uid<Scenario>(Uid {7}),
      .status = 1,
      .failure_kind = "timed_out_after_elastic",
  }));
  // ... so its drop (infeasible = false), dropped or valued, in every
  // iteration, never switches the triple to feasibility cuts.
  for (int it = 0; it < 5; ++it) {
    const std::vector<ApertureDrop> drops {
        ApertureDrop {
            .aperture_uid = Uid {7},
            .infeasible = false,
        },
        ApertureDrop {
            .aperture_uid = Uid {8},
            .infeasible = false,
            .valued_elastic = true,
        },
    };
    const auto rec =
        tracker.record(scene, phase, IterationIndex {it}, 4, drops);
    CHECK(rec.newly_hard.empty());
  }
  CHECK(tracker.hard_apertures(scene, phase).empty());
  // A proven infeasibility does switch it (control).
  const std::vector<ApertureDrop> inf {
      ApertureDrop {
          .aperture_uid = Uid {7},
          .infeasible = true,
      },
  };
  const auto rec = tracker.record(scene, phase, IterationIndex {9}, 4, inf);
  CHECK(rec.newly_hard.size() == 1);
}

namespace
{

/// One-state aperture: release h ≤ y + f, thermal g at 10 $/MWh covers
/// the rest of a 100 MWh demand, optional minimum release h ≥ @p hmin.
/// Q(y) = 10·max(0, 90 − y) for y ≥ hmin − 10, +inf below.
struct SatrValueAperture
{
  static constexpr ColIndex source {99};
  static constexpr ColIndex alpha {98};

  LinearInterface li {};
  ColIndex y {unknown_index};
  StateVariable svar {
      StateVariable::LPKey {
          .scene_index = first_scene_index(),
          .phase_index = PhaseIndex {0},
      },
      source,
      /*var_scale=*/1.0,
      LpContext {},
  };
  std::vector<StateVarLink> links {};

  SatrValueAperture(double trial, double hmin)
  {
    y = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 200.0,
    });
    const auto f = li.add_col(SparseCol {
        .lowb = 10.0,
        .uppb = 10.0,
    });
    const auto h = li.add_col(SparseCol {
        .lowb = hmin,
        .uppb = 1000.0,
    });
    const auto g = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 1000.0,
        .cost = 10.0,
    });
    SparseRow release;
    release[h] = 1.0;
    release[y] = -1.0;
    release[f] = -1.0;
    release.lowb = -LinearProblem::DblMax;
    release.uppb = 0.0;
    (void)li.add_row(release);  // NOLINT
    SparseRow demand;
    demand[g] = 1.0;
    demand[h] = 1.0;
    demand.lowb = 100.0;
    demand.uppb = 100.0;
    (void)li.add_row(demand);  // NOLINT
    li.set_col(y, 150.0);
    REQUIRE(li.initial_solve().has_value());
    li.set_col(y, trial);
    svar.set_col_sol(trial);
    links = {
        {
            .source_col = source,
            .dependent_col = y,
            .target_phase_index = PhaseIndex {1},
            .trial_value = trial,
            .source_low = 0.0,
            .source_upp = 200.0,
            .state_var = &svar,
        },
    };
  }
};

}  // namespace

TEST_CASE(  // NOLINT
    "timed-out aperture - the elastic value clone (original costs + slack "
    "costs) gives the LP's own cut")
{
  constexpr double kPrice = 50.0;
  const auto opts = aperture_timeout_elastic_options(SolverOptions {}, 30.0);

  SUBCASE("zero slack: exact, the original LP's value cut")
  {
    // Trial y = 40: Q = 10·(90 − 40) = 500, dQ/dy = −10, so the LP's
    // own Benders cut is α ≥ 500 − 10·(x − 40), i.e. α + 10x ≥ 900.
    SatrValueAperture fx {/*trial=*/40.0, /*hmin=*/0.0};
    REQUIRE(fx.li.resolve().has_value());
    REQUIRE(fx.li.is_optimal());
    CHECK(fx.li.get_obj_value() == doctest::Approx(500.0));

    auto sol = elastic_accept_solve(fx.li, fx.links, kPrice, opts);
    REQUIRE(sol.has_value());
    if (!sol.has_value()) {
      return;
    }
    CHECK(elastic_accept_max_slack_raw(*sol) == doctest::Approx(0.0));
    // The original objective is kept: the clone's value is Q itself.
    CHECK(sol->value == doctest::Approx(500.0));
    CHECK(sol->repair_cost == doctest::Approx(0.0));
    const auto cut = aperture_elastic_value_cut_from(
        *sol, fx.links, SatrValueAperture::alpha, 1e-12);
    REQUIRE(cut.has_value());
    const SparseRow c = cut.value_or(SparseRow {});
    CHECK(c.get_coeff(SatrValueAperture::alpha) == doctest::Approx(1.0));
    CHECK(c.get_coeff(SatrValueAperture::source) == doctest::Approx(10.0));
    CHECK(c.lowb == doctest::Approx(900.0));
    // Exact at the trial: α ≥ 900 − 10·40 = Q(40).
    CHECK(c.lowb - (10.0 * 40.0) == doctest::Approx(500.0));
  }

  SUBCASE("positive slack: a valid under-estimate (a relaxation)")
  {
    // h ≥ 30 needs y ≥ 20: the trial y = 5 is infeasible, the clone
    // repairs it by 15 at the slack price.
    SatrValueAperture fx {/*trial=*/5.0, /*hmin=*/30.0};
    auto sol = elastic_accept_solve(fx.li, fx.links, kPrice, opts);
    REQUIRE(sol.has_value());
    if (!sol.has_value()) {
      return;
    }
    CHECK(elastic_accept_max_slack_raw(*sol) > 1.0);
    CHECK(sol->repair_cost > 0.0);
    const auto cut = aperture_elastic_value_cut_from(
        *sol, fx.links, SatrValueAperture::alpha, 1e-12);
    REQUIRE(cut.has_value());
    const SparseRow c = cut.value_or(SparseRow {});
    const double pi = c.get_coeff(SatrValueAperture::source);
    // Q(x) = 10·max(0, 90 − x) on the feasible states x ≥ 20.
    for (const double x : {20.0, 40.0, 90.0, 150.0, 200.0}) {
      CAPTURE(x);
      const double q = 10.0 * std::max(0.0, 90.0 - x);
      CHECK(c.lowb - (pi * x) <= q + 1e-6);
    }
  }
}
