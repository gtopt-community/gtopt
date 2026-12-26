// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_dedup.cpp
 * @brief     Tests for `sddp_options.aperture_dedup`
 * @date      2026-12-06
 *
 * Identical backward apertures (same values written into the aperture LP,
 * exact comparison) are solved once and enter the expected cut with the
 * summed weight of their copies.  The expected cut — and so the bounds —
 * must equal those of solving every copy, and those of one aperture with
 * the explicit summed probability.  Phases whose list repeats a hydrology
 * are reported (N listed, K distinct).
 */

#include <cmath>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double kDedupTol = 1e-6;

struct DedupAperture
{
  constexpr DedupAperture(int aperture_uid, int source_uid, double prob)
      : uid(aperture_uid)
      , source(source_uid)
      , probability(prob)
  {
  }

  int uid;
  int source;
  double probability;
};

struct DedupCase
{
  std::vector<DedupAperture> apertures {};
  std::vector<int> phase_list {};  ///< empty = every definition
  bool dedup {true};
  bool dependent_stages {false};
  /// A second, per-scenario "rain" Flow: 0 = none, 1 = present, 2 =
  /// present and flagged independent_hydrology.
  int rain {0};
  ApertureSolveMode solve {ApertureSolveMode::warm};
  CutSharingMode sharing {CutSharingMode::multicut};
  ApertureChunkMode chunk {ApertureChunkMode::per_scene};
  ApertureSolveOrder order {ApertureSolveOrder::given};
  std::optional<int> num_apertures {};
};

struct DedupRun
{
  double ub {};
  double lb {};
  std::optional<ApertureDedupReport> report {};  ///< phase uid 2
  std::string summary {};
};

/// 2-scene 3-phase hydro fixture with a wet (1) and a dry (2) scenario.
[[nodiscard]] auto dedup_planning(const DedupCase& c) -> Planning
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  // Dedup is about identical copies, not their order: keep the written
  // list (no wetness index), so `num_apertures` reads "the first N".
  planning.options.sddp_options.aperture_order = "given";
  const std::vector<double> wet(4, 14.0);
  const std::vector<double> dry(4, 3.0);
  planning.system.flow_array = {
      {
          .uid = Uid {1},
          .name = "inflow",
          .direction = 1,
          .junction = Uid {1},
          .discharge =
              std::vector<std::vector<std::vector<double>>> {
                  std::vector<std::vector<double>>(3, wet),
                  std::vector<std::vector<double>>(3, dry),
              },
      },
  };
  if (c.rain > 0) {
    const std::vector<double> rain_wet(4, 5.0);
    const std::vector<double> rain_dry(4, 1.0);
    planning.system.flow_array.push_back({
        .uid = Uid {2},
        .name = "rain",
        .direction = 1,
        .junction = Uid {1},
        .discharge =
            std::vector<std::vector<std::vector<double>>> {
                std::vector<std::vector<double>>(3, rain_wet),
                std::vector<std::vector<double>>(3, rain_dry),
            },
        .independent_hydrology = c.rain == 2 ? OptBool {true} : OptBool {},
    });
  }
  if (c.dependent_stages) {
    for (auto& stage : planning.simulation.stage_array) {
      stage.dependent_hydrology = true;
    }
  }
  Array<Aperture> defs;
  for (const auto& a : c.apertures) {
    defs.push_back(Aperture {
        .uid = Uid {a.uid},
        .source_scenario = Uid {a.source},
        .probability_factor = a.probability,
    });
  }
  planning.simulation.aperture_array = std::move(defs);
  if (!c.phase_list.empty()) {
    for (auto& phase : planning.simulation.phase_array) {
      phase.apertures.clear();
      for (const auto uid : c.phase_list) {
        phase.apertures.push_back(Uid {uid});
      }
    }
  }
  return planning;
}

[[nodiscard]] auto dedup_solve(const DedupCase& c) -> DedupRun
{
  PlanningLP planning_lp(dedup_planning(c));

  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 10;
  sddp_opts.convergence_tol = 1e-9;
  sddp_opts.stationary_tol = 0.0;
  sddp_opts.cut_sharing = c.sharing;
  sddp_opts.aperture_solve_mode = c.solve;
  sddp_opts.aperture_chunk_mode = c.chunk;
  sddp_opts.aperture_solve_order = c.order;
  sddp_opts.num_apertures = c.num_apertures;
  // `num_apertures` here means the first N of the list (`head`); the 1.5.0
  // default `stride` keeps the wettest and the driest instead.
  sddp_opts.aperture_selection_mode = ApertureSelectionMode::head;
  sddp_opts.enable_api = false;
  sddp_opts.aperture_dedup = c.dedup;
  // Pinned to the pre-1.4 `aperture_failure_value` (the default is now
  // `wettest`): these fixtures assert the drop accounting.
  sddp_opts.aperture_failure_value = ApertureFailureValue::drop_weighting;

  SDDPMethod sddp(planning_lp, sddp_opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return {
      .ub = results->back().upper_bound,
      .lb = results->back().lower_bound,
      .report = sddp.aperture_dedup_stats().report(make_uid<Phase>(2)),
      .summary = sddp.aperture_dedup_stats().summary(),
  };
}

void check_same(const DedupRun& a, const DedupRun& b)
{
  CHECK(a.ub == doctest::Approx(b.ub).epsilon(kDedupTol));
  CHECK(a.lb == doctest::Approx(b.lb).epsilon(kDedupTol));
}

}  // namespace

// ─── Signatures and grouping ───────────────────────────────────────────────

TEST_CASE("append_aperture_value keeps presence and the exact bits")  // NOLINT
{
  ApertureSignature none;
  append_aperture_value(none, std::nullopt);
  ApertureSignature zero;
  append_aperture_value(zero, 0.0);
  ApertureSignature neg_zero;
  append_aperture_value(neg_zero, -0.0);
  ApertureSignature value;
  append_aperture_value(value, 2.5);
  ApertureSignature next;
  append_aperture_value(next, std::nextafter(2.5, 3.0));

  CHECK(none.size() == 2);
  CHECK(none != zero);  // "no value" is not the value 0
  CHECK(zero != neg_zero);  // bit patterns, not ==
  CHECK(value != next);  // no tolerance: one ulp apart differs

  ApertureSignature again;
  append_aperture_value(again, 2.5);
  CHECK(value == again);
}

TEST_CASE(
    "group_identical_apertures maps every item to its first copy")  // NOLINT
{
  const std::vector<ApertureSignature> sigs {
      {1, 10, 1, 20},
      {1, 10, 1, 21},
      {1, 10, 1, 20},
      {1, 10},
      {1, 10, 1, 21},
      {1, 10, 1, 20},
  };
  const std::vector<std::size_t> expected {0, 1, 0, 3, 1, 0};
  CHECK(group_identical_apertures(sigs) == expected);
}

TEST_CASE("group_identical_apertures - empty, single, all equal")  // NOLINT
{
  CHECK(group_identical_apertures({}).empty());
  const std::vector<ApertureSignature> one {{7}};
  CHECK(group_identical_apertures(one) == std::vector<std::size_t> {0});
  const std::vector<ApertureSignature> same(4, ApertureSignature {3, 4});
  CHECK(group_identical_apertures(same)
        == std::vector<std::size_t> {0, 0, 0, 0});
  // Empty signatures (apertures that write nothing) are identical too.
  const std::vector<ApertureSignature> blank(2);
  CHECK(group_identical_apertures(blank) == std::vector<std::size_t> {0, 0});
}

// ─── Stats: the K < N and K == 1 reports ───────────────────────────────────

TEST_CASE("ApertureDedupStats counts repeated and collapsed phases")  // NOLINT
{
  ApertureDedupStats stats;
  CHECK(stats.summary().empty());

  // Phase 1: no repeats.
  stats.record(make_uid<Phase>(1), {.listed = 3, .distinct = 3});
  CHECK(stats.summary().empty());
  CHECK(stats.take_saved_solves() == 0);

  // Phase 2: 5 listed, 3 distinct (K < N).
  stats.record(make_uid<Phase>(2),
               {
                   .listed = 5,
                   .distinct = 3,
                   .max_multiplicity = 3,
                   .repeated = {Uid {4}, Uid {5}, Uid {6}},
               });
  // Phase 3: every aperture the same hydrology (K == 1).
  stats.record(make_uid<Phase>(3),
               {
                   .listed = 4,
                   .distinct = 1,
                   .max_multiplicity = 4,
                   .repeated = {Uid {1}, Uid {2}, Uid {3}, Uid {4}},
               });
  // A second cell of phase 2 (another scene): counted as saved solves,
  // the report of the phase stays.
  stats.record(make_uid<Phase>(2), {.listed = 5, .distinct = 3});

  const auto [repeated, collapsed] = stats.repeated_phase_counts();
  CHECK(repeated == 2);
  CHECK(collapsed == 1);
  CHECK(stats.take_saved_solves() == 2 + 3 + 2);
  CHECK(stats.take_saved_solves() == 0);  // taken

  const auto rep2 = stats.report(make_uid<Phase>(2));
  REQUIRE(rep2.has_value());
  CHECK(rep2.value_or(ApertureDedupReport {}).max_multiplicity == 3);
  CHECK(rep2.value_or(ApertureDedupReport {}).repeated.size() == 3);
  CHECK_FALSE(stats.report(make_uid<Phase>(9)).has_value());

  const auto note = stats.summary();
  CHECK(note.contains("2 phase(s) with repeated apertures"));
  CHECK(note.contains("1 collapse to one hydrology"));
  CHECK(note.contains("modelling problem"));
}

TEST_CASE("ApertureDedupStats saved solves follow the caller")  // NOLINT
{
  // A list that repeats a uid ([5, 5, 7]: listed 3, distinct 2) was one
  // solve per uid before the merge too: the caller says nothing was saved.
  ApertureDedupStats stats;
  stats.record(make_uid<Phase>(4), {.listed = 3, .distinct = 2}, 0);
  CHECK(stats.take_saved_solves() == 0);
  stats.record(make_uid<Phase>(4), {.listed = 3, .distinct = 2}, 1);
  CHECK(stats.take_saved_solves() == 1);
}

TEST_CASE("aperture_repeats.json of an earlier run is removed")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("aperture_repeats_stale");
  std::filesystem::create_directories(dir);
  const auto path = dir / "aperture_repeats.json";

  ApertureDedupStats repeats;
  repeats.record(make_uid<Phase>(2), {.listed = 5, .distinct = 3});
  CHECK(write_aperture_repeats_json(dir, repeats));
  CHECK(std::filesystem::exists(path));

  // A later run into the same directory with no repeated hydrology.
  const ApertureDedupStats clean;
  CHECK_FALSE(write_aperture_repeats_json(dir, clean));
  CHECK_FALSE(std::filesystem::exists(path));
  std::filesystem::remove_all(dir);
}

// ─── Option plumbing ───────────────────────────────────────────────────────

TEST_CASE("aperture_dedup defaults to true and merges")  // NOLINT
{
  const SddpOptions opts;
  CHECK_FALSE(opts.aperture_dedup.has_value());

  const PlanningLP plp(make_2scene_3phase_hydro_planning(0.5, 0.5));
  CHECK(plp.options().sddp_aperture_dedup());
  const SDDPOptions rt;
  CHECK(rt.aperture_dedup);

  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  planning.options.sddp_options.aperture_dedup = false;
  const PlanningLP plp_off(std::move(planning));
  CHECK_FALSE(plp_off.options().sddp_aperture_dedup());

  SddpOptions base;
  base.merge(SddpOptions {.aperture_dedup = false});
  CHECK_FALSE(base.aperture_dedup.value_or(true));
  base.merge(SddpOptions {});
  CHECK_FALSE(base.aperture_dedup.value_or(true));
}

// ─── Same cut as solving every copy ────────────────────────────────────────

TEST_CASE(  // NOLINT
    "aperture_dedup - identical apertures with different uids")
{
  // Apertures 2 and 3 are the same dry hydrology under two uids.
  const DedupCase c {
      .apertures = {{1, 1, 0.5}, {2, 2, 0.25}, {3, 2, 0.25}},
  };
  const auto merged = dedup_solve(c);

  SUBCASE("equals solving every copy (dedup off)")
  {
    auto off = c;
    off.dedup = false;
    const auto all = dedup_solve(off);
    check_same(merged, all);
    CHECK_FALSE(all.report.has_value());  // off reports nothing
    CHECK(all.summary.empty());
  }

  SUBCASE("equals one aperture with the explicit summed probability")
  {
    const auto explicit_run = dedup_solve({
        .apertures = {{1, 1, 0.5}, {2, 2, 0.5}},
    });
    check_same(merged, explicit_run);
    // No repeats there: nothing to report.
    REQUIRE(explicit_run.report.has_value());
    CHECK(explicit_run.report.value_or(ApertureDedupReport {}).listed == 2);
    CHECK(explicit_run.report.value_or(ApertureDedupReport {}).distinct == 2);
    CHECK(explicit_run.summary.empty());
  }

  SUBCASE("the phase is reported: 3 apertures, 2 distinct")
  {
    REQUIRE(merged.report.has_value());
    const auto rep = merged.report.value_or(ApertureDedupReport {});
    CHECK(rep.listed == 3);
    CHECK(rep.distinct == 2);
    CHECK(rep.max_multiplicity == 2);
    CHECK(rep.repeated == std::vector<Uid> {Uid {2}, Uid {3}});
    CHECK(merged.summary.contains("repeated apertures"));
    CHECK(merged.summary.contains("0 collapse"));
  }
}

TEST_CASE(  // NOLINT
    "aperture_dedup - unequal probabilities inside a group")
{
  // The dry hydrology under three uids with weights 0.1 + 0.2 + 0.3.
  const auto merged = dedup_solve({
      .apertures = {{1, 2, 0.1}, {2, 1, 0.4}, {3, 2, 0.2}, {4, 2, 0.3}},
  });
  const auto all = dedup_solve({
      .apertures = {{1, 2, 0.1}, {2, 1, 0.4}, {3, 2, 0.2}, {4, 2, 0.3}},
      .dedup = false,
  });
  const auto explicit_run = dedup_solve({
      .apertures = {{1, 2, 0.6}, {2, 1, 0.4}},
  });
  check_same(merged, all);
  check_same(merged, explicit_run);
  REQUIRE(merged.report.has_value());
  CHECK(merged.report.value_or(ApertureDedupReport {}).max_multiplicity == 3);
  CHECK(merged.report.value_or(ApertureDedupReport {}).distinct == 2);
}

TEST_CASE(  // NOLINT
    "aperture_dedup - an independent flow keeps dependent-stage apertures "
    "apart")
{
  // Dependent stages with an independent rain flow that differs between
  // the two hydrologies: the apertures still differ (K = N).
  const auto apart = dedup_solve({
      .apertures = {{1, 1, 0.5}, {2, 2, 0.5}},
      .dependent_stages = true,
      .rain = 2,
  });
  REQUIRE(apart.report.has_value());
  CHECK(apart.report.value_or(ApertureDedupReport {}).distinct == 2);
  CHECK(apart.summary.empty());

  // The same rain flow WITHOUT the flag keeps the scene's own value in a
  // dependent stage, so the apertures collapse again.
  const DedupCase c {
      .apertures = {{1, 1, 0.5}, {2, 2, 0.5}},
      .dependent_stages = true,
      .rain = 1,
  };
  const auto same = dedup_solve(c);
  REQUIRE(same.report.has_value());
  CHECK(same.report.value_or(ApertureDedupReport {}).distinct == 1);
  auto off = c;
  off.dedup = false;
  check_same(same, dedup_solve(off));
}

TEST_CASE(  // NOLINT
    "aperture_dedup - a non-positive probability in a merged copy")
{
  // probability_factor <= 0 falls back to 1.0 when the aperture is
  // solved; a merged copy must add the same fallback weight.
  const DedupCase c {
      .apertures = {{1, 1, 1.0}, {2, 2, 0.5}, {3, 2, 0.0}},
  };
  const auto merged = dedup_solve(c);
  auto off = c;
  off.dedup = false;
  check_same(merged, dedup_solve(off));
  check_same(merged,
             dedup_solve({
                 .apertures = {{1, 1, 1.0}, {2, 2, 1.5}},
             }));
  REQUIRE(merged.report.has_value());
  CHECK(merged.report.value_or(ApertureDedupReport {}).distinct == 2);
}

TEST_CASE("aperture_dedup - cold and dual_shared solve modes")  // NOLINT
{
  const DedupCase base {
      .apertures = {{1, 1, 0.4}, {2, 2, 0.2}, {3, 2, 0.2}, {4, 1, 0.2}},
  };
  for (const auto solve :
       {ApertureSolveMode::cold, ApertureSolveMode::dual_shared})
  {
    CAPTURE(enum_name(solve));
    auto c = base;
    c.solve = solve;
    const auto merged = dedup_solve(c);
    auto off = c;
    off.dedup = false;
    check_same(merged, dedup_solve(off));
    REQUIRE(merged.report.has_value());
    CHECK(merged.report.value_or(ApertureDedupReport {}).distinct == 2);
  }
}

TEST_CASE(  // NOLINT
    "aperture_dedup - a uid repeated in the phase list")
{
  // The dry aperture listed three times (reinforcing a condition).
  const DedupCase c {
      .apertures = {{1, 1, 1.0}, {2, 2, 1.0}},
      .phase_list = {1, 2, 2, 2},
  };
  const auto merged = dedup_solve(c);
  auto off = c;
  off.dedup = false;
  check_same(merged, dedup_solve(off));
  // Same as the dry aperture carrying three times the probability.
  check_same(merged,
             dedup_solve({
                 .apertures = {{1, 1, 1.0}, {2, 2, 3.0}},
             }));
  REQUIRE(merged.report.has_value());
  const auto rep = merged.report.value_or(ApertureDedupReport {});
  CHECK(rep.listed == 4);
  CHECK(rep.distinct == 2);
  CHECK(rep.max_multiplicity == 3);
}

TEST_CASE(  // NOLINT
    "aperture_dedup - every aperture the same hydrology (K == 1)")
{
  const DedupCase c {
      .apertures = {{1, 2, 0.5}, {2, 2, 0.3}, {3, 2, 0.2}},
  };
  const auto merged = dedup_solve(c);
  auto off = c;
  off.dedup = false;
  check_same(merged, dedup_solve(off));
  check_same(merged,
             dedup_solve({
                 .apertures = {{1, 2, 1.0}},
             }));
  REQUIRE(merged.report.has_value());
  const auto rep = merged.report.value_or(ApertureDedupReport {});
  CHECK(rep.listed == 3);
  CHECK(rep.distinct == 1);
  // Phases 2 and 3 both have an aperture pass: both collapse.
  CHECK(merged.summary.contains("2 phase(s) with repeated apertures"));
  CHECK(merged.summary.contains("2 collapse to one hydrology"));
}

TEST_CASE(  // NOLINT
    "aperture_dedup - dependent-hydrology stages make apertures identical")
{
  // Every stage dependent and no independent flow: after the rule both
  // apertures leave the scene's own inflow, so they are the same LP.
  const DedupCase c {
      .apertures = {{1, 1, 0.5}, {2, 2, 0.5}},
      .dependent_stages = true,
  };
  const auto merged = dedup_solve(c);
  auto off = c;
  off.dedup = false;
  check_same(merged, dedup_solve(off));
  REQUIRE(merged.report.has_value());
  const auto rep = merged.report.value_or(ApertureDedupReport {});
  CHECK(rep.listed == 2);
  CHECK(rep.distinct == 1);

  // Without the stage flag the two apertures differ.
  const auto plain = dedup_solve({
      .apertures = {{1, 1, 0.5}, {2, 2, 0.5}},
  });
  REQUIRE(plain.report.has_value());
  CHECK(plain.report.value_or(ApertureDedupReport {}).distinct == 2);
}

TEST_CASE(  // NOLINT
    "aperture_dedup - same bounds for every chunk mode, order and sharing")
{
  const DedupCase base {
      .apertures = {{1, 1, 0.4}, {2, 2, 0.2}, {3, 2, 0.2}, {4, 1, 0.2}},
  };
  for (const auto sharing : {CutSharingMode::multicut, CutSharingMode::none}) {
    auto ref_case = base;
    ref_case.sharing = sharing;
    ref_case.dedup = false;
    const auto ref = dedup_solve(ref_case);
    for (const auto chunk :
         {ApertureChunkMode::per_scene, ApertureChunkMode::per_aperture})
    {
      for (const auto order : {ApertureSolveOrder::given,
                               ApertureSolveOrder::reverse,
                               ApertureSolveOrder::uid})
      {
        CAPTURE(enum_name(sharing));
        CAPTURE(enum_name(chunk));
        CAPTURE(enum_name(order));
        auto c = base;
        c.sharing = sharing;
        c.chunk = chunk;
        c.order = order;
        const auto run = dedup_solve(c);
        check_same(run, ref);
        REQUIRE(run.report.has_value());
        CHECK(run.report.value_or(ApertureDedupReport {}).distinct == 2);
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "aperture_dedup - num_apertures selects before the merge")
{
  // List: wet, dry, dry, wet.  The first 3 are {wet, dry, dry}: merged to
  // 2 distinct with the dry weight doubled — not "2 distinct of the full
  // list", which would weight wet and dry 2 : 2.
  const DedupCase c {
      .apertures = {{1, 1, 1.0}, {2, 2, 1.0}, {3, 2, 1.0}, {4, 1, 1.0}},
      .phase_list = {1, 2, 3, 4},
      .num_apertures = 3,
  };
  const auto merged = dedup_solve(c);
  auto off = c;
  off.dedup = false;
  check_same(merged, dedup_solve(off));
  check_same(merged,
             dedup_solve({
                 .apertures = {{1, 1, 1.0}, {2, 2, 2.0}},
             }));
  REQUIRE(merged.report.has_value());
  const auto rep = merged.report.value_or(ApertureDedupReport {});
  CHECK(rep.listed == 3);
  CHECK(rep.distinct == 2);
}

namespace
{

struct HardEfinRun
{
  double ub {};
  double lb {};
  int dropped {};  ///< Σ apertures_dropped over the iterations
  int fcuts {};  ///< aperture feasibility cuts built (before sharing)
  int distinct {};  ///< distinct apertures of phase 2 (0 = dedup off)
  bool stats_logged {};  ///< per-iteration failure stats reached the log
};

/// Hard-efin fixture (issue #551): the dry aperture (scenario 3) is
/// infeasible at low-storage trial states.  It is listed twice, under
/// uids 3 and 5, so every infeasible cell has a duplicated infeasible
/// aperture.
[[nodiscard]] auto hard_efin_run(
    bool dedup,
    ApertureInfeasibilityMode infeasibility,
    ApertureSolveMode solve,
    ApertureSolveOrder order = ApertureSolveOrder::reverse,
    int max_iterations = 6) -> HardEfinRun
{
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/false);
  planning.simulation.aperture_array.push_back(Aperture {
      .uid = Uid {5},
      .source_scenario = Uid {3},
      .probability_factor = 0.25,
  });
  for (auto& phase : planning.simulation.phase_array) {
    phase.apertures = {
        Uid {1},
        Uid {2},
        Uid {3},
        Uid {4},
        Uid {5},
    };
  }
  PlanningLP planning_lp(std::move(planning));
  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = max_iterations;
  sddp_opts.convergence_tol = 1e-9;
  sddp_opts.stationary_tol = 0.0;
  sddp_opts.cut_sharing = CutSharingMode::multicut;
  sddp_opts.aperture_solve_mode = solve;
  sddp_opts.aperture_solve_order = order;
  sddp_opts.aperture_infeasibility = infeasibility;
  sddp_opts.enable_api = false;
  sddp_opts.aperture_dedup = dedup;
  sddp_opts.aperture_failure_value = ApertureFailureValue::drop_weighting;
  // No chain-start seed: under `backward_seed_source = auto` the first
  // solve of each cell's chain starts from the forward basis (43aaf731ba),
  // and dedup changes WHICH aperture is that first solve (reverse order:
  // 5 unmerged, 4 merged), so at a degenerate trial state the two runs
  // read another dual vertex and part.  Unseeded, a cold chain solves
  // every aperture from scratch and only dedup itself differs.
  sddp_opts.backward_seed_source = BackwardSeedSource::none;
  SDDPMethod sddp(planning_lp, sddp_opts);
  const gtopt::test::LogCapture logs(16384);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  HardEfinRun run {
      .ub = results->back().upper_bound,
      .lb = results->back().lower_bound,
      .fcuts = sddp.built_aperture_fcut_count(),
      .distinct = sddp.aperture_dedup_stats()
                      .report(make_uid<Phase>(2))
                      .value_or(ApertureDedupReport {})
                      .distinct,
  };
  for (const auto& ir : *results) {
    run.dropped += ir.apertures_dropped;
  }
  // The backward pass logs (and resets) the failure statistics the
  // aperture solver filled through its failure hooks, once per iteration.
  run.stats_logged =
      logs.contains("0 non-optimal, ") && logs.contains(" infeasible)");
  return run;
}

}  // namespace

// Why these compare COLD solves.  Merged copies carry the summed weight
// on every path (feasible, dropped, feasibility cut): the bounds below
// match to the last digit.  Under `aperture_solve_mode = warm` the
// apertures of a cell are solved one after another on one clone, each
// warm-started from the previous basis.  Merging removes solves from
// that chain, so the representative starts from another basis.  When
// the trial state sits on a kink of the cost-to-go (a storage bound of
// this fixture), the LP is dual degenerate and the warm dual simplex
// may return another dual vertex: the same objective at the trial
// state, another (equally valid) subgradient.  The cuts then differ,
// and so does the SDDP path.  Dedup OFF shows the same dependence on
// the aperture order: on this fixture (CPLEX, warm, 6 iterations) it
// ends at LB 6076.02 with order `given` and 7829.36 with `reverse`.
// A cold solve returns the same dual vertex for the same LP, so it
// isolates what dedup itself does.
//
// HiGHS re-optimizes off any valid resident basis, so `cold` used to
// chain the apertures like `warm` on HiGHS; the aperture solver now
// clears the basis between cold solves.  The remaining HiGHS path is
// still sensitive to the aperture order through the summation order of
// the expected cut (last-bit differences that HiGHS resolves at a
// degenerate forward solve): with dedup OFF alone, the order `given` vs
// `reverse` gives LB 564.29 vs 225.31 at iteration 2.  The feasibility-
// cut comparison therefore stops at iteration 3 on every solver but
// CPLEX, before the paths of dedup on / off part on HiGHS; CPLEX runs
// all 6 iterations (equal there).  Measured with HiGHS 1.16.1 (order
// `reverse`, dedup on | off): LB 225.31 | 225.31, 1528.69 | 1528.69,
// 5286.90 | 5286.90, then 5572.02 | 5513.53 at iteration 4 (the cut
// counts stay 40 | 80: same cuts, another dual vertex).

TEST_CASE(  // NOLINT
    "aperture_dedup - a duplicated infeasible aperture gives one "
    "feasibility cut, same bounds")
{
  // Default `aperture_infeasibility = feasibility_cut`: the dry copies
  // 3 and 5 are infeasible in the late phases.  Dedup off builds the
  // same elastic cut once per copy; dedup on builds it once per group.
  // HiGHS: 3 iterations.  The money-priced elastic slacks (2026-12)
  // moved the raw magnitudes of the feasibility-cut clones, and the two
  // HiGHS paths (dedup on / off, last-bit different expected cuts) part
  // at iteration 4 instead of 5 (LB 5572.02 vs 5513.53).
  const int iterations =
      SolverRegistry::instance().default_solver() == "cplex" ? 6 : 3;
  CAPTURE(iterations);
  const auto on = hard_efin_run(/*dedup=*/true,
                                ApertureInfeasibilityMode::feasibility_cut,
                                ApertureSolveMode::cold,
                                ApertureSolveOrder::reverse,
                                iterations);
  const auto off = hard_efin_run(/*dedup=*/false,
                                 ApertureInfeasibilityMode::feasibility_cut,
                                 ApertureSolveMode::cold,
                                 ApertureSolveOrder::reverse,
                                 iterations);
  CHECK(on.ub == doctest::Approx(off.ub).epsilon(kDedupTol));
  CHECK(on.lb == doctest::Approx(off.lb).epsilon(kDedupTol));
  // The cell's failed mass (both copies) is charged at the floor in both
  // runs, so the cell cut is the same; the fixture does reach the path.
  CHECK(on.fcuts > 0);
  CHECK(off.fcuts == 2 * on.fcuts);
  // Feasibility cuts are not drops.
  CHECK(on.dropped == 0);
  CHECK(off.dropped == 0);
  // 5 listed: {3, 5} merge (and the fixture's 1 and 2 coincide here).
  CHECK(on.distinct >= 1);
  CHECK(on.distinct <= 4);
  CHECK(off.distinct == 0);  // off records nothing
}

TEST_CASE(  // NOLINT
    "aperture_dedup - dropped apertures lose the weight of every copy")
{
  // `aperture_infeasibility = drop`: the infeasible dry group is dropped
  // and its mass charged per `aperture_drop_weighting`.  Merged, the
  // group's representative carries the weight of both copies, so the
  // expected cut — and the bounds — equal those of solving every copy.
  const auto on = hard_efin_run(
      /*dedup=*/true, ApertureInfeasibilityMode::drop, ApertureSolveMode::cold);
  const auto off = hard_efin_run(
      /*dedup=*/false,
      ApertureInfeasibilityMode::drop,
      ApertureSolveMode::cold);
  CHECK(on.ub == doctest::Approx(off.ub).epsilon(kDedupTol));
  CHECK(on.lb == doctest::Approx(off.lb).epsilon(kDedupTol));
  // Merged, the two dry copies count as one dropped solve where the
  // unmerged run counts two.
  CHECK(off.dropped > 0);
  CHECK(on.dropped > 0);
  CHECK(off.dropped == 2 * on.dropped);
  CHECK(on.fcuts == 0);
  CHECK(off.fcuts == 0);
  // The failure statistics reach the solver (the merge reordered the
  // aperture-solve parameters: failure hooks, drop-cut policy, dependent
  // hydrology, dedup stats): the drops are counted by kind.
  CHECK(on.stats_logged);
  CHECK(off.stats_logged);
}

TEST_CASE(  // NOLINT
    "aperture_dedup - warm solves stay valid bounds on the feasibility-cut "
    "path")
{
  // No LB <= UB check here: LB may legitimately exceed UB on this
  // fixture (owner rule: LB > UB is a warning, never a stop).  The
  // forward pass samples scenarios 1 and 2 only (the two scenes), while
  // the backward expectation runs over apertures 1-5 with the dry
  // scenario 3 listed twice (uids 3 and 5: 40 % dry mass), and since
  // e35924095c / bbb931c333 an aperture no feasibility cut can recover
  // is valued at its real cost (the elastic value cut, a valid lower
  // bound of its cost-to-go) instead of the alpha floor.  The LB thus
  // bounds a drier distribution than the one the UB samples.
  // Nor are the bounds of dedup on and off equal here: warm chains may
  // pick another dual vertex at a degenerate trial state (see above;
  // dedup off alone moves from LB 6076.02 to 7829.36 with the aperture
  // order).  Both runs must give finite bounds and build feasibility
  // cuts; the equality of on and off is checked on the cold path.
  const auto on = hard_efin_run(/*dedup=*/true,
                                ApertureInfeasibilityMode::feasibility_cut,
                                ApertureSolveMode::warm);
  const auto off = hard_efin_run(/*dedup=*/false,
                                 ApertureInfeasibilityMode::feasibility_cut,
                                 ApertureSolveMode::warm);
  CHECK(std::isfinite(on.lb));
  CHECK(std::isfinite(off.lb));
  CHECK(std::isfinite(on.ub));
  CHECK(std::isfinite(off.ub));
  CHECK(on.fcuts > 0);
  CHECK(off.fcuts > 0);
}
