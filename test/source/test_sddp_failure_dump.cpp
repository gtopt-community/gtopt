// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_failure_dump.cpp
 * @brief     Aperture-failure and infeasibility-loop dumps
 *            (sddp_failure_dump.hpp): threshold, cadence, retention, caps,
 *            free-space guard, sidecars, option plumbing
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/file_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_failure_dump.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>

#include "fault_injection.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

/// x ≥ 2 with x ≤ 1: infeasible, two named columns.
auto sfdt_make_lp() -> LinearInterface
{
  LinearProblem lp("sfd_test");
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
      .lowb = 2.0,
      .uppb = LinearProblem::DblMax,
      .class_name = "Reservoir",
      .constraint_name = "need",
      .variable_uid = Uid {1},
      .context = ctx,
  });
  lp.set_coeff(row, x, 1.0);
  const auto flat =
      lp.flatten(make_lp_matrix_options(/*enable_names=*/true, std::nullopt));
  LinearInterface li;
  li.load_flat(flat);
  return li;
}

/// Directories directly below @p dir.
auto sfdt_subdirs(const fs::path& dir) -> std::vector<std::string>
{
  std::vector<std::string> out;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(dir, ec)) {
    if (e.is_directory()) {
      out.push_back(e.path().filename().string());
    }
  }
  std::ranges::sort(out);
  return out;
}

/// Plenty of space (the real volume may be smaller than the guard).
struct SfdtRoomGuard
{
  SfdtRoomGuard()
  {
    sddp_dump_detail::set_disk_space_override(fio::DiskSpace {
        .available_bytes = std::uint64_t {1} << 50U,
        .capacity_bytes = std::uint64_t {1} << 50U,
    });
  }
  SfdtRoomGuard(const SfdtRoomGuard&) = delete;
  SfdtRoomGuard& operator=(const SfdtRoomGuard&) = delete;
  SfdtRoomGuard(SfdtRoomGuard&&) = delete;
  SfdtRoomGuard& operator=(SfdtRoomGuard&&) = delete;
  ~SfdtRoomGuard() { sddp_dump_detail::set_disk_space_override(std::nullopt); }
};

/// Count events of one forward key up to @p n, dumping when due.
auto sfdt_run_events(SddpDumpWriter& w,
                     LinearInterface& li,
                     int n,
                     int m,
                     int scene = 1) -> std::vector<int>
{
  std::vector<int> due;
  for (int i = 0; i < n; ++i) {
    if (const auto c = w.loop_event("forward", i + 1, scene, 3, -1, m)) {
      due.push_back(*c);
      (void)w.dump_loop(
          InfeasibilityLoopRecord {
              .pass = "forward",
              .iteration = i + 1,
              .scene = scene,
              .phase = 3,
              .count = *c,
              .state_dimension = m,
              .threshold = w.loop_threshold(m),
          },
          LoopDumpContent {.li = &li});
    }
  }
  return due;
}

}  // namespace

TEST_CASE("SddpDumpWriter: the loop threshold follows M")  // NOLINT
{
  SddpDumpWriter w;
  SUBCASE("auto: T = ceil(k*M), at least 1")
  {
    w.configure({.log_directory = "x", .loop_after = -1});
    CHECK(w.loop_threshold(3) == 3);
    CHECK(w.loop_threshold(30) == 30);
    CHECK(w.loop_threshold(0) == 1);
  }
  SUBCASE("factor 2 doubles it, factor 0.5 rounds up")
  {
    w.configure({.log_directory = "x", .loop_after = -1, .loop_factor = 2.0});
    CHECK(w.loop_threshold(3) == 6);
    w.configure({.log_directory = "x", .loop_after = -1, .loop_factor = 0.5});
    CHECK(w.loop_threshold(3) == 2);
  }
  SUBCASE("an explicit threshold overrides auto")
  {
    w.configure({.log_directory = "x", .loop_after = 5, .loop_factor = 2.0});
    CHECK(w.loop_threshold(3) == 5);
    CHECK(w.loop_threshold(100) == 5);
  }
  SUBCASE("0 is off, and so is an empty log_directory")
  {
    w.configure({.log_directory = "x", .loop_after = 0});
    CHECK(w.loop_threshold(3) == 0);
    CHECK_FALSE(w.loop_event("forward", 1, 1, 2, -1, 3).has_value());
    w.configure({.loop_after = -1});
    CHECK(w.loop_threshold(3) == 0);
  }
}

TEST_CASE("SddpDumpWriter: cadence at T, 2T, 3T per key")  // NOLINT
{
  SddpDumpWriter w;
  w.configure({.log_directory = "x", .loop_after = -1});
  std::vector<int> due;
  for (int i = 1; i <= 10; ++i) {
    if (const auto c = w.loop_event("forward", i, 1, 2, -1, 3)) {
      due.push_back(*c);
    }
  }
  CHECK(due == std::vector<int> {3, 6, 9});
  // Keys are independent: another scene, an aperture, the aperture pass.
  CHECK_FALSE(w.loop_event("forward", 1, 2, 2, -1, 3).has_value());
  CHECK_FALSE(w.loop_event("aperture", 1, 1, 2, 7, 3).has_value());
  // Not before the threshold: M = 3 dumps at the 3rd event, not the 2nd.
  SddpDumpWriter w2;
  w2.configure({.log_directory = "x", .loop_after = -1});
  CHECK_FALSE(w2.loop_event("forward", 1, 1, 2, -1, 3).has_value());
  CHECK_FALSE(w2.loop_event("forward", 2, 1, 2, -1, 3).has_value());
  CHECK(w2.loop_event("forward", 3, 1, 2, -1, 3).value_or(0) == 3);
  // configure() resets the counters (a new solve / cascade level).
  w2.configure({.log_directory = "x", .loop_after = -1});
  CHECK_FALSE(w2.loop_event("forward", 1, 1, 2, -1, 3).has_value());
}

TEST_CASE("SddpDumpWriter: keeps the first and the latest K-1 dumps")  // NOLINT
{
  const SfdtRoomGuard room;
  const auto dir = test::unique_test_dir("sfd_ring");
  auto li = sfdt_make_lp();
  SddpDumpWriter w;
  w.configure({
      .log_directory = dir,
      .max_dumps = 100,
      .loop_after = -1,
      .loop_keep = 3,
      .loop_iis = false,
  });
  const auto due = sfdt_run_events(w, li, 15, 3);
  CHECK(due == std::vector<int> {3, 6, 9, 12, 15});
  CHECK(w.loop_dumps() == 5);
  const auto key = dir / "infeasibility_loops" / "forward_s1_p3";
  CHECK(sfdt_subdirs(key)
        == std::vector<std::string> {"n12_i12", "n15_i15", "n3_i3"});
  // A dump holds the compressed LP and the sidecar, nothing raw.
  const auto first = key / "n3_i3";
  CHECK(fs::exists(first / "lp.lp.zst"));
  CHECK(fs::exists(first / "dump.json"));
  CHECK(std::ranges::distance(fs::directory_iterator(first)) == 2);
  const auto text = test::fi_slurp(first / "dump.json");
  CHECK(text.contains("\"state_dimension\":3"));
  CHECK(text.contains("\"threshold\":3"));
  CHECK(text.contains("\"lp_file\":\"lp.lp.zst\""));
  fs::remove_all(dir);
}

TEST_CASE("SddpDumpWriter: count and byte caps stop the writing")  // NOLINT
{
  const SfdtRoomGuard room;
  auto li = sfdt_make_lp();
  SUBCASE("count cap")
  {
    const auto dir = test::unique_test_dir("sfd_count_cap");
    SddpDumpWriter w;
    w.configure({
        .log_directory = dir,
        .max_dumps = 2,
        .loop_after = 1,
        .loop_keep = 10,
        .loop_iis = false,
    });
    const auto due = sfdt_run_events(w, li, 5, 3);
    CHECK(due.size() == 5);  // still counted and logged
    CHECK(w.loop_dumps() == 2);
    fs::remove_all(dir);
  }
  SUBCASE("byte cap")
  {
    const auto dir = test::unique_test_dir("sfd_byte_cap");
    SddpDumpWriter w;
    w.configure({
        .log_directory = dir,
        .max_dumps = 100,
        .loop_after = 1,
        .loop_keep = 10,
        .loop_max_bytes = 1,
        .loop_iis = false,
    });
    (void)sfdt_run_events(w, li, 4, 3);
    CHECK(w.loop_dumps() == 1);  // the first one crosses the cap
    CHECK(w.loop_bytes() > 0);
    fs::remove_all(dir);
  }
}

TEST_CASE("SddpDumpWriter: the free-space guard skips the dump")  // NOLINT
{
  CHECK(dump_space_ok({.available_bytes = std::uint64_t {6} << 30U,
                       .capacity_bytes = std::uint64_t {100} << 30U}));
  CHECK_FALSE(dump_space_ok({.available_bytes = std::uint64_t {4} << 30U,
                             .capacity_bytes = std::uint64_t {10} << 30U}));
  // 5 % of a 1 TiB volume is more than 5 GiB.
  CHECK_FALSE(dump_space_ok({.available_bytes = std::uint64_t {40} << 30U,
                             .capacity_bytes = std::uint64_t {1} << 40U}));

  const auto dir = test::unique_test_dir("sfd_space");
  sddp_dump_detail::set_disk_space_override(fio::DiskSpace {
      .available_bytes = std::uint64_t {1} << 30U,
      .capacity_bytes = std::uint64_t {100} << 30U,
  });
  auto li = sfdt_make_lp();
  SddpDumpWriter w;
  w.configure({.log_directory = dir, .loop_after = 1, .loop_iis = false});
  (void)sfdt_run_events(w, li, 2, 3);
  CHECK(w.loop_dumps() == 0);
  CHECK_FALSE(
      fs::exists(dir / "infeasibility_loops" / "forward_s1_p3" / "n1_i1"));
  const auto ap = w.dump_aperture_failure(
      li, ApertureFailureRecord {.kind = "timed_out", .iteration = 1});
  CHECK_FALSE(ap.has_value());
  sddp_dump_detail::set_disk_space_override(std::nullopt);
  fs::remove_all(dir);
}

TEST_CASE("SddpDumpWriter: aperture-failure dumps, mode and cap")  // NOLINT
{
  const SfdtRoomGuard room;
  const auto dir = test::unique_test_dir("sfd_aperture");
  auto li = sfdt_make_lp();
  SddpDumpWriter w;
  SUBCASE("mode")
  {
    w.configure(
        {.log_directory = dir, .aperture_mode = ApertureFailureDump::none});
    CHECK_FALSE(w.wants_aperture_dump(true));
    w.configure(
        {.log_directory = dir, .aperture_mode = ApertureFailureDump::no_cut});
    CHECK(w.wants_aperture_dump(true));
    CHECK_FALSE(w.wants_aperture_dump(false));
    w.configure(
        {.log_directory = dir, .aperture_mode = ApertureFailureDump::all});
    CHECK(w.wants_aperture_dump(false));
    w.configure({.aperture_mode = ApertureFailureDump::all});
    CHECK_FALSE(w.wants_aperture_dump(true));  // no log_directory
  }
  SUBCASE("files, sidecar, parallel cap")
  {
    w.configure({.log_directory = dir, .max_dumps = 3});
    std::vector<std::jthread> threads;
    threads.reserve(8);
    for (int t = 0; t < 8; ++t) {
      threads.emplace_back(
          [&w, t]
          {
            auto mine = sfdt_make_lp();
            (void)w.dump_aperture_failure(mine,
                                          ApertureFailureRecord {
                                              .kind = "abandoned_after_rescue",
                                              .solver = "test",
                                              .status = 1,
                                              .solve_s = 1.5,
                                              .limit_s = 10.0,
                                              .iteration = 4,
                                              .scene = 1,
                                              .phase = 2,
                                              .aperture = t,
                                              .rescue = "numerics",
                                          });
          });
    }
    threads.clear();
    CHECK(w.aperture_dumps() == 3);
    const auto sub = dir / "aperture_failures";
    int lps = 0;
    int sides = 0;
    for (const auto& e : fs::directory_iterator(sub)) {
      const auto n = e.path().filename().string();
      lps += n.ends_with(".lp.zst") ? 1 : 0;
      sides += n.ends_with(".json") ? 1 : 0;
      CHECK((n.ends_with(".lp.zst") || n.ends_with(".json")));
    }
    CHECK(lps == 3);
    CHECK(sides == 3);
    const auto one = test::fi_slurp(*std::ranges::find_if(
        fs::directory_iterator(sub),
        fs::directory_iterator {},
        [](const auto& e) { return e.path().extension() == ".json"; }));
    CHECK(one.contains("\"kind\":\"abandoned_after_rescue\""));
    CHECK(one.contains("\"limit_s\":10"));
    CHECK(one.contains("\"solver_options\""));
  }
  fs::remove_all(dir);
}

TEST_CASE("SddpOptions: failure-dump options round-trip")  // NOLINT
{
  const auto planning = daw::json::from_json<Planning>(R"({
    "options": {"sddp_options": {
      "aperture_failure_dump": "all",
      "aperture_failure_dump_max": 7,
      "aperture_rescue": "none",
      "infeasibility_dump_after": 0,
      "infeasibility_dump_factor": 2.5,
      "infeasibility_dump_keep": 4,
      "infeasibility_dump_max_mb": 64,
      "infeasibility_dump_iis": false
    }},
    "system": {"name": "s"}
  })");
  const PlanningOptionsLP o {planning.options};
  CHECK(o.sddp_aperture_failure_dump() == ApertureFailureDump::all);
  CHECK(o.sddp_aperture_failure_dump_max() == 7);
  CHECK(o.sddp_aperture_rescue() == ApertureRescueMode::none);
  CHECK(o.sddp_infeasibility_dump_after() == 0);
  CHECK(o.sddp_infeasibility_dump_factor() == doctest::Approx(2.5));
  CHECK(o.sddp_infeasibility_dump_keep() == 4);
  CHECK(o.sddp_infeasibility_dump_max_mb() == 64);
  CHECK_FALSE(o.sddp_infeasibility_dump_iis());

  const PlanningOptionsLP d {PlanningOptions {}};
  CHECK(d.sddp_aperture_failure_dump() == ApertureFailureDump::no_cut);
  CHECK(d.sddp_aperture_failure_dump_max() == 20);
  CHECK(d.sddp_aperture_rescue() == ApertureRescueMode::numerics);
  CHECK(d.sddp_infeasibility_dump_after() == -1);
  CHECK(d.sddp_infeasibility_dump_factor() == doctest::Approx(1.0));
  CHECK(d.sddp_infeasibility_dump_keep() == 3);
  CHECK(d.sddp_infeasibility_dump_max_mb() == 2048);
  CHECK(d.sddp_infeasibility_dump_iis());
}

TEST_CASE(  // NOLINT
    "SDDP infeasibility loops: hard-efin apertures dump the cell with M")
{
  // The hard-efin 4-aperture fixture keeps proving apertures infeasible
  // (soft phase first, aperture_fcut_after_drops = 2).  With an explicit
  // threshold of 1 every proven-infeasible aperture event is dumped,
  // with the trial state of its M links; aperture failures go to
  // aperture_failures/ under `all`.
  const SfdtRoomGuard room;
  const auto dir = test::unique_test_dir("sfd_e2e");
  auto planning = make_4aperture_10phase_two_reservoir_planning(
      /*soft_efin=*/false);
  PlanningLP plp(std::move(planning));
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = 4;
  o.convergence_tol = 1e-4;
  o.enable_api = false;
  o.apertures = std::nullopt;
  o.aperture_solve_mode = ApertureSolveMode::warm;
  o.basis_cross_mode = BasisCrossMode::full_cross;
  o.log_directory = dir.string();
  o.aperture_failure_dump = ApertureFailureDump::all;
  o.aperture_failure_dump_max = 4;
  o.infeasibility_dump_after = 1;
  o.infeasibility_dump_keep = 2;
  o.infeasibility_dump_iis = false;
  SDDPMethod sddp(plp, o);
  auto results = sddp.solve();
  REQUIRE(results.has_value());

  const auto& w = sddp.dump_writer();
  MESSAGE("aperture dumps=",
          w.aperture_dumps(),
          " loop dumps=",
          w.loop_dumps(),
          " bytes=",
          w.loop_bytes());
  CHECK(w.aperture_dumps() <= 4);
  CHECK(w.loop_dumps() <= 4);  // the count cap is shared in value
  const auto loops = dir / "infeasibility_loops";
  if (w.loop_dumps() > 0) {
    REQUIRE(fs::exists(loops));
    for (const auto& key : fs::directory_iterator(loops)) {
      // keep = 2: at most the first and the latest
      CHECK(sfdt_subdirs(key.path()).size() <= 2);
      for (const auto& d : fs::directory_iterator(key.path())) {
        const auto side = test::fi_slurp(d.path() / "dump.json");
        CHECK(side.contains("\"threshold\":1"));
        CHECK(side.contains("\"trial_state\""));
        CHECK(fs::exists(d.path() / "lp.lp.zst"));
        if (key.path().filename().string().starts_with("forward")) {
          // the source elastic LP and the cut rows it produced
          CHECK(fs::exists(d.path() / "cuts.json"));
        }
      }
    }
  }
  // Nothing raw anywhere below the log directory.
  for (const auto& e : fs::recursive_directory_iterator(dir)) {
    const auto n = e.path().filename().string();
    CHECK_FALSE(n.ends_with(".lp"));
    CHECK_FALSE(n.contains(".tmp"));
  }
  fs::remove_all(dir);
}
