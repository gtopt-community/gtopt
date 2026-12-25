// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_mip_start_seed_commitment_uid.cpp
 * @brief     MIP-start seed keyed by commitment uid (`commitment_uid`)
 * @date      2026-12-20
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `mip_start.seed_solution_file` accepts rows `commitment_uid,block_uid,u`
 * next to the original `generator_uid,block_uid,u`.  A commitment row seeds
 * that commitment's own integer status — for a configuration commitment
 * (`Commitment.members`) its y, never the continuous member shares u_k.
 * Rows of unknown uids / non-integer commitments are counted and reported
 * once; a seeded value never overrides a fixed column bound (fixed_status,
 * the initial carry-over window, must-run).
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/domain_rules.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/mip_start.hpp>
#include <gtopt/monolithic_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "log_capture.hpp"
#include "test_csv_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace seed_commitment_uid_test  // NOLINT(misc-use-anonymous-namespace)
{
namespace
{

/// A configuration (commitment uid 10, y at cols 0, 1) with one member
/// share (generator 4, synthetic commitment uid 12, cols 2, 3) and a plain
/// commitment (commitment uid 20 on generator 7, cols 4, 5); blocks 1, 2.
[[nodiscard]] std::array<CommitmentRunInfo, 3> config_units()
{
  return {
      CommitmentRunInfo {
          .uid = Uid {4},
          .status_cols = {2, 3},
          .block_uids = {Uid {1}, Uid {2}},
          .commitment_uid = Uid {12},
          .is_member = true,
          .is_integer = false,
      },
      CommitmentRunInfo {
          .status_cols = {0, 1},
          .block_uids = {Uid {1}, Uid {2}},
          .commitment_uid = Uid {10},
      },
      CommitmentRunInfo {
          .uid = Uid {7},
          .status_cols = {4, 5},
          .block_uids = {Uid {1}, Uid {2}},
          .commitment_uid = Uid {20},
      },
  };
}

void write_text(const std::filesystem::path& path, std::string_view text)
{
  std::ofstream out(path);
  out << text;
}

}  // namespace
}  // namespace seed_commitment_uid_test

using namespace seed_commitment_uid_test;

TEST_CASE("SeedCommitmentRule: commitment uid seeds y, never member shares")
// NOLINT
{
  std::vector<double> values {0.0, 0.0, 0.3, 0.6, 0.0, 0.0};
  const auto units = config_units();
  CommitmentSeed seed;
  seed.by_commitment[seed_commitment_key(Uid {10}, Uid {1})] = 1.0;
  seed.by_commitment[seed_commitment_key(Uid {10}, Uid {2})] = 1.0;
  // the member's synthetic commitment uid and its generator: never seeded
  seed.by_commitment[seed_commitment_key(Uid {12}, Uid {1})] = 1.0;
  seed.by_generator[seed_commitment_key(Uid {4}, Uid {2})] = 1.0;
  const SeedCommitmentRule rule {seed};
  const DomainRuleContext ctx {.commitments = units};
  CHECK(rule.apply(values, ctx) == 2);
  CHECK(values[0] == doctest::Approx(1.0));  // y block 1
  CHECK(values[1] == doctest::Approx(1.0));  // y block 2
  CHECK(values[2] == doctest::Approx(0.3));  // member share untouched
  CHECK(values[3] == doctest::Approx(0.6));
  const auto st = rule.stats(ctx);
  CHECK(st.commitment_matched == 2);
  CHECK(st.non_integer == 1);  // the member row
  CHECK(st.commitment_unknown == 0);
  CHECK(st.generator_matched == 0);
  CHECK(st.generator_unmatched == 1);  // the member generator row
}

TEST_CASE("SeedCommitmentRule: plain commitment by uid, key precedence")
// NOLINT
{
  const auto units = config_units();
  SUBCASE("a plain commitment is seeded by its commitment uid")
  {
    std::vector<double> values(6, 0.0);
    CommitmentSeed seed;
    seed.by_commitment[seed_commitment_key(Uid {20}, Uid {2})] = 1.0;
    const SeedCommitmentRule rule {seed};
    CHECK(rule.apply(values, DomainRuleContext {.commitments = units}) == 1);
    CHECK(values[4] == doctest::Approx(0.0));
    CHECK(values[5] == doctest::Approx(1.0));
  }
  SUBCASE("commitment key wins over generator key on the same unit")
  {
    std::vector<double> values(6, 0.0);
    CommitmentSeed seed;
    seed.by_generator[seed_commitment_key(Uid {7}, Uid {1})] = 1.0;
    seed.by_generator[seed_commitment_key(Uid {7}, Uid {2})] = 1.0;
    seed.by_commitment[seed_commitment_key(Uid {20}, Uid {2})] = 0.0;
    const SeedCommitmentRule rule {seed};
    const DomainRuleContext ctx {.commitments = units};
    CHECK(rule.apply(values, ctx) == 1);
    CHECK(values[4] == doctest::Approx(1.0));  // generator row
    CHECK(values[5] == doctest::Approx(0.0));  // commitment row wins
    const auto st = rule.stats(ctx);
    CHECK(st.generator_matched == 2);
    CHECK(st.commitment_matched == 1);
  }
  SUBCASE("the generator form alone is unchanged")
  {
    std::vector<double> values(6, 0.0);
    SeedCommitmentMap gen;
    gen[seed_commitment_key(Uid {7}, Uid {1})] = 1.0;
    const SeedCommitmentRule rule {gen};
    CHECK(rule.apply(values, DomainRuleContext {.commitments = units}) == 1);
    CHECK(values[4] == doctest::Approx(1.0));
    CHECK(values[0] == doctest::Approx(0.0));  // y untouched
  }
}

TEST_CASE("SeedCommitmentRule: cells, unknown and non-integer rows")  // NOLINT
{
  // A unit on two commitment cells {1, 2} and {3, 4}: its status columns
  // are keyed by the cells' first blocks (1 and 3).
  const std::array<CommitmentRunInfo, 2> units {
      CommitmentRunInfo {
          .status_cols = {0, 1},
          .block_uids = {Uid {1}, Uid {3}},
          .commitment_uid = Uid {30},
      },
      CommitmentRunInfo {
          .uid = Uid {5},
          .status_cols = {2},
          .block_uids = {Uid {1}},
          .commitment_uid = Uid {31},
          .is_integer = false,  // relax = true
      },
  };
  std::vector<double> values {0.0, 0.0, 0.25};
  CommitmentSeed seed;
  seed.by_commitment[seed_commitment_key(Uid {30}, Uid {1})] = 1.0;
  seed.by_commitment[seed_commitment_key(Uid {30}, Uid {3})] = 1.0;
  // block 2 is inside cell 1, not a cell start: no column → unknown
  seed.by_commitment[seed_commitment_key(Uid {30}, Uid {2})] = 0.0;
  seed.by_commitment[seed_commitment_key(Uid {99}, Uid {1})] = 1.0;
  seed.by_commitment[seed_commitment_key(Uid {31}, Uid {1})] = 1.0;
  const SeedCommitmentRule rule {seed};
  const DomainRuleContext ctx {.commitments = units};
  CHECK(rule.apply(values, ctx) == 2);
  CHECK(values[0] == doctest::Approx(1.0));
  CHECK(values[1] == doctest::Approx(1.0));
  CHECK(values[2] == doctest::Approx(0.25));  // relaxed: not seeded
  const auto st = rule.stats(ctx);
  CHECK(st.commitment_matched == 2);
  CHECK(st.commitment_unknown == 2);
  CHECK(st.non_integer == 1);
}

TEST_CASE("SeedCommitmentRule: a fixed column bound wins over the seed")
// NOLINT
{
  const std::array<CommitmentRunInfo, 1> units {CommitmentRunInfo {
      .uid = Uid {7},
      .status_cols = {0, 1, 2},
      .block_uids = {Uid {1}, Uid {2}, Uid {3}},
      .commitment_uid = Uid {20},
  }};
  // block 1 fixed off (fixed_status 0), block 2 fixed on (carry-over
  // window / must-run), block 3 free
  const std::vector<double> lower {0.0, 1.0, 0.0};
  const std::vector<double> upper {0.0, 1.0, 1.0};
  std::vector<double> values {0.0, 1.0, 0.0};
  const DomainRuleContext ctx {
      .commitments = units,
      .col_lower = lower,
      .col_upper = upper,
  };
  SUBCASE("commitment-keyed")
  {
    CommitmentSeed seed;
    seed.by_commitment[seed_commitment_key(Uid {20}, Uid {1})] = 1.0;
    seed.by_commitment[seed_commitment_key(Uid {20}, Uid {2})] = 0.0;
    seed.by_commitment[seed_commitment_key(Uid {20}, Uid {3})] = 1.0;
    CHECK(SeedCommitmentRule {seed}.apply(values, ctx) == 1);
  }
  SUBCASE("generator-keyed: the same precedence")
  {
    SeedCommitmentMap seed;
    seed[seed_commitment_key(Uid {7}, Uid {1})] = 1.0;
    seed[seed_commitment_key(Uid {7}, Uid {2})] = 0.0;
    seed[seed_commitment_key(Uid {7}, Uid {3})] = 1.0;
    CHECK(SeedCommitmentRule {seed}.apply(values, ctx) == 1);
  }
  CHECK(values[0] == doctest::Approx(0.0));  // fixed off stays off
  CHECK(values[1] == doctest::Approx(1.0));  // fixed on stays on
  CHECK(values[2] == doctest::Approx(1.0));  // free: seeded
}

TEST_CASE("MinUpDownRule never extends a run across a fixed bound")  // NOLINT
{
  // min up 3 h: the 1-block run at block 1 would be extended into block 2,
  // but block 2 is fixed off (fixed_status 0) — the bound wins.
  const std::array<CommitmentRunInfo, 1> units {CommitmentRunInfo {
      .min_up_hours = 3.0,
      .status_cols = {0, 1, 2},
      .durations = {1.0, 1.0, 1.0},
  }};
  const std::vector<double> lower {0.0, 0.0, 0.0};
  const std::vector<double> upper {1.0, 0.0, 1.0};
  std::vector<double> values {1.0, 0.0, 0.0};
  const MinUpDownRule rule;
  CHECK(rule.apply(values,
                   DomainRuleContext {
                       .commitments = units,
                       .col_lower = lower,
                       .col_upper = upper,
                   })
        == 0);
  CHECK(values[1] == doctest::Approx(0.0));
  // without bounds the run is extended as before
  std::vector<double> free_values {1.0, 0.0, 0.0};
  CHECK(rule.apply(free_values, DomainRuleContext {.commitments = units}) == 2);
  CHECK(free_values[1] == doctest::Approx(1.0));
}

TEST_CASE("load_seed_commitment: commitment_uid and mixed forms")  // NOLINT
{
  const auto dir = test::unique_test_dir("seed_commitment_uid");
  SUBCASE("commitment_uid only")
  {
    write_text(dir / "c.csv", "commitment_uid,block_uid,u\n10,1,1\n10,2,0\n");
    const auto seed = load_seed_commitment((dir / "c.csv").string());
    REQUIRE(seed.has_value());
    CHECK(seed->by_generator.empty());
    CHECK(seed->by_commitment.size() == 2);
    CHECK(seed->by_commitment.contains(seed_commitment_key(Uid {10}, Uid {2})));
  }
  SUBCASE("both key columns: empty cell = the other key, both = commitment")
  {
    write_text(dir / "m.csv",
               "generator_uid,commitment_uid,block_uid,u\n"
               "7,,1,1\n"  // generator row
               ",10,1,1\n"  // commitment row
               "7,20,2,0\n"  // both set: commitment row
               ",,3,1\n");  // neither: dropped
    const auto seed = load_seed_commitment((dir / "m.csv").string());
    REQUIRE(seed.has_value());
    CHECK(seed->by_generator.size() == 1);
    CHECK(seed->by_generator.contains(seed_commitment_key(Uid {7}, Uid {1})));
    CHECK(seed->by_commitment.size() == 2);
    CHECK(seed->by_commitment.contains(seed_commitment_key(Uid {20}, Uid {2})));
    CHECK(seed->size() == 3);
  }
  SUBCASE("no key column is an input error")
  {
    write_text(dir / "bad.csv", "block_uid,u\n1,1\n");
    const auto seed = load_seed_commitment((dir / "bad.csv").string());
    REQUIRE_FALSE(seed.has_value());
    CHECK(seed.error().code == ErrorCode::InvalidInput);
  }
  SUBCASE("header only: an empty seed")
  {
    write_text(dir / "h.csv", "commitment_uid,block_uid,u\n");
    const auto seed = load_seed_commitment((dir / "h.csv").string());
    REQUIRE(seed.has_value());
    CHECK(seed->empty());
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

namespace seed_commitment_uid_test
{
namespace
{

/// One bus, three 1 h blocks, demand 80 MW.  Configuration "A" (uid 10)
/// over A_DIE (100 $/MWh, member pmin 40) / A_GNL (90 $/MWh, member pmin
/// 60); a cheap peaker P (10 $/MWh) makes y = 0 optimal.  "B_uc" (uid 20)
/// on B (200 $/MWh) is held off by `fixed_status` 0.
[[nodiscard]] std::string seed_case_json(std::string_view options)
{
  return std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0, {}
               "model_options": {{"use_single_bus": true,
                                  "demand_fail_cost": 10000,
                                  "scale_objective": 1}}}},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}},
                    {{"uid": 3, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 3,
                     "chronological": true}}],
    "scenario_array": [{{"uid": 1}}]}},
  "system": {{"name": "seed_cuid",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1, "capacity": 80}}],
    "generator_array": [
      {{"uid": 1, "name": "A_DIE", "bus": 1, "gcost": 100, "capacity": 100}},
      {{"uid": 2, "name": "A_GNL", "bus": 1, "gcost": 90, "capacity": 100}},
      {{"uid": 3, "name": "P", "bus": 1, "gcost": 10, "capacity": 500}},
      {{"uid": 4, "name": "B", "bus": 1, "gcost": 200, "capacity": 100}}],
    "commitment_array": [
      {{"uid": 10, "name": "A",
        "members": [{{"generator": "A_DIE", "pmin": 40}},
                    {{"generator": "A_GNL", "pmin": 60}}]}},
      {{"uid": 20, "name": "B_uc", "generator": "B", "pmin": 10,
        "fixed_status": 0}}]}}
}})",
      options);
}

/// Seed: y = 1 in every block (commitment rows), a member-generator row
/// (ignored), B_uc ON (clamped by fixed_status 0) and an unknown uid.
constexpr std::string_view kSeedCsv =
    "generator_uid,commitment_uid,block_uid,u\n"
    ",10,1,1\n"
    ",10,2,1\n"
    ",10,3,1\n"
    "1,,1,1\n"
    ",20,1,1\n"
    ",99,1,1\n";

[[nodiscard]] const CommitmentLP& cmt_named(const SystemLP& sys,
                                            std::string_view name)
{
  const auto& all = sys.elements<CommitmentLP>();
  const auto it = std::ranges::find_if(
      all, [&](const CommitmentLP& c) { return c.commitment().name == name; });
  REQUIRE(it != all.end());
  return *it;
}

}  // namespace
}  // namespace seed_commitment_uid_test

TEST_CASE(  // NOLINT
    "MIP-start seed by commitment uid: a configuration's y end to end")
{
  const auto dir = test::unique_test_dir("seed_cuid_sys");
  const auto seed_path = dir / "seed.csv";
  write_text(seed_path, kSeedCsv);

  const auto planning = parse_planning_json(seed_case_json(""));
  PlanningOptions poptions = planning.options;
  poptions.monolithic_options.mip_start.emplace();
  auto& ms = *poptions.monolithic_options.mip_start;
  ms.enabled = true;
  ms.seed_solution_file = seed_path.string();
  ms.skip_proven.enabled = true;
  ms.skip_proven.gap_factor = 1.0;
  PlanningOptionsLP options(std::move(poptions));
  SimulationLP simulation_lp(planning.simulation, options);
  SystemLP system_lp(planning.system, simulation_lp, LpMatrixOptions {});

  const test::LogCapture logs;
  SolverOptions so;
  so.log_level = 0;
  // An absolute gap wide enough to accept the (sub-optimal) seeded start:
  // the MIP is skipped and the final LP is the start's fixed-integer LP,
  // so the solution shows exactly what the seed set.
  so.mip_gap_abs = 1.0e9;
  const auto result = system_lp.resolve(so);
  REQUIRE(result.has_value());

  CHECK(
      logs.contains("MIP-start seed: loaded 6 statuses (1 by generator, "
                    "5 by commitment), overrode 3 targets"));
  CHECK(logs.contains("ignored 1 generator-keyed rows"));
  CHECK(logs.contains("1 commitment-keyed rows of an unknown commitment"));

  const auto& rep = system_lp.last_mip_start_report();
  REQUIRE(rep.has_value());
  CHECK(rep.value_or(MipStartReport {}).injected);
  if (rep.value_or(MipStartReport {}).mip_skipped) {
    const auto& li = system_lp.linear_interface();
    const auto sol = li.get_col_sol();
    const auto& scen = system_lp.scene().scenarios().front();
    const auto& stage = system_lp.phase().stages().front();
    const auto& cfg = cmt_named(system_lp, "A");
    const auto& die = cmt_named(system_lp, "A:A_DIE");
    const auto& gnl = cmt_named(system_lp, "A:A_GNL");
    const auto& b_uc = cmt_named(system_lp, "B_uc");
    const auto val = [&](std::optional<ColIndex> col)
    { return col ? sol[value_of(*col)] : -1.0; };
    for (const auto& block : stage.blocks()) {
      const auto buid = block.uid();
      CAPTURE(buid);
      // the seeded y holds; the member shares follow it continuously
      CHECK(val(cfg.lookup_status_col(scen, stage, buid))
            == doctest::Approx(1.0));
      CHECK(val(die.lookup_status_col(scen, stage, buid))
                + val(gnl.lookup_status_col(scen, stage, buid))
            == doctest::Approx(1.0));
      // fixed_status 0 wins over the seed
      CHECK(val(b_uc.lookup_status_col(scen, stage, buid))
            == doctest::Approx(0.0));
    }
  } else {
    MESSAGE("MIP not skipped by this backend: only the seed log is checked");
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE("gtopt_main: commitment-uid MIP-start seed end to end")  // NOLINT
{
  const auto dir = test::unique_test_dir("seed_cuid_main");
  const auto out = dir / "out";
  write_text(dir / "seed.csv", kSeedCsv);
  write_text(dir / "case.json",
             seed_case_json(std::format(
                 R"("output_directory": "{}", "output_format": "csv",
                    "output_compression": "uncompressed",
                    "monolithic_options": {{"mip_start": {{
                      "enabled": true, "seed_solution_file": "{}"}}}},)",
                 out.generic_string(),
                 (dir / "seed.csv").generic_string())));
  const test::LogCapture logs;
  const auto rc = gtopt_main(MainOptions {
      .planning_files = {(dir / "case").string()},
  });
  REQUIRE(rc.has_value());
  CHECK(rc.value_or(-1) == 0);
  CHECK(logs.contains("by commitment), overrode 3 targets"));
  auto table = read_csv_table_file(out / "solution.csv");
  REQUIRE(table.has_value());
  const auto tbl = table.value_or(nullptr);
  REQUIRE(tbl != nullptr);
  const auto obj = tbl->GetColumnByName("obj_value");
  REQUIRE(obj != nullptr);
  // the MIP re-optimises from the seed: P serves all, 3 × 80 MW × 10 $/MWh
  CHECK(test_helpers::chunk_value_at(obj->chunk(0), 0)
        == doctest::Approx(2400.0));
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}
