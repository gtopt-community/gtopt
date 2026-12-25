// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_commitment_fixed_status_long.cpp
 * @brief     `Commitment.fixed_status` read from a long Parquet file
 * @date      2026-12-20
 *
 * The long format has ONE rule for an absent (scenario, stage, block)
 * row: it reads as 0 (the long writers drop exact zeros), and
 * `input_options.missing_rows` reports the holes.  For `fixed_status`
 * 0 means "pinned OFF", so a schedule that must leave some blocks free
 * writes them explicitly with a value outside [0, 1] (`-1`, the
 * converters' "free" sentinel); NaN / null cells are rejected by the
 * reader.  gtopt_daily used to write only the PCP-week rows, which
 * pinned every later block OFF.
 *
 * One bus, one stage of four 1 h blocks (load 10 / 20 / 30 / 40 MW), a
 * cheap committed unit g1 (10 $/MWh) and an uncommitted backup g2
 * (100 $/MWh).  The fixed_status file of g1 holds block 1 = 1 (on),
 * block 2 = 0 (off), block 3 = -1 (free) and no row for block 4:
 *   100 + 20*100 + 300 + 40*100 = 6400  (block 4 absent = pinned OFF)
 * A free block 4 (-1 row) gives 100 + 2000 + 300 + 400 = 2800.
 * Helpers are prefixed `cfsl_` for unity builds.
 */

#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <parquet/arrow/writer.h>

#include "json_parse_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] auto cfsl_i32(const std::vector<int32_t>& v) -> ArrowArray
{
  arrow::Int32Builder b;
  REQUIRE(b.AppendValues(v).ok());
  std::shared_ptr<arrow::Array> a;
  REQUIRE(b.Finish(&a).ok());
  return a;
}

[[nodiscard]] auto cfsl_f64(const std::vector<double>& v) -> ArrowArray
{
  arrow::DoubleBuilder b;
  REQUIRE(b.AppendValues(v).ok());
  std::shared_ptr<arrow::Array> a;
  REQUIRE(b.Finish(&a).ok());
  return a;
}

/// `<dir>/Commitment/fixed_status.parquet`: rows (stage 1, block, uid 1).
void cfsl_write(const std::filesystem::path& dir,
                const std::vector<int32_t>& blocks,
                const std::vector<double>& values)
{
  const auto cdir = dir / "Commitment";
  std::filesystem::create_directories(cdir);
  const std::vector<int32_t> stages(blocks.size(), 1);
  const std::vector<int32_t> uids(blocks.size(), 1);
  const auto schema = arrow::schema({
      arrow::field("stage", arrow::int32()),
      arrow::field("block", arrow::int32()),
      arrow::field("uid", arrow::int32()),
      arrow::field("value", arrow::float64()),
  });
  const auto table = arrow::Table::Make(
      schema,
      {cfsl_i32(stages), cfsl_i32(blocks), cfsl_i32(uids), cfsl_f64(values)});
  auto out = arrow::io::FileOutputStream::Open(
      (cdir / "fixed_status.parquet").string());
  REQUIRE(out.ok());
  REQUIRE(parquet::arrow::WriteTable(
              *table, arrow::default_memory_pool(), out.ValueOrDie(), 1024)
              .ok());
  REQUIRE(out.ValueOrDie()->Close().ok());
}

[[nodiscard]] auto cfsl_solve(const std::filesystem::path& dir,
                              const std::string& missing_rows,
                              bool relax) -> std::optional<double>
{
  auto planning = gtopt::test_json::planning_from_json(std::format(
      R"json(
{{
  "options": {{
    "annual_discount_rate": 0.0,
    "input_directory": "{}",
    "input_format": "parquet",
    "input_options": {{ "missing_rows": "{}" }},
    "model_options": {{
      "use_single_bus": true, "scale_objective": 1,
      "demand_fail_cost": 1000
    }}
  }},
  "simulation": {{
    "block_array": [ {{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}},
                     {{"uid": 3, "duration": 1}}, {{"uid": 4, "duration": 1}} ],
    "stage_array": [ {{"uid": 1, "first_block": 0, "count_block": 4,
                       "chronological": true}} ],
    "scenario_array": [ {{"uid": 1, "probability_factor": 1}} ]
  }},
  "system": {{
    "name": "fixed_status_long",
    "bus_array": [ {{"uid": 1, "name": "b1"}} ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "pmax": 200, "gcost": 10,
        "capacity": 200}},
      {{"uid": 2, "name": "g2", "bus": "b1", "pmax": 200, "gcost": 100,
        "capacity": 200}} ],
    "demand_array": [ {{"uid": 1, "name": "d1", "bus": "b1",
                        "lmax": [[10, 20, 30, 40]]}} ],
    "commitment_array": [ {{"uid": 1, "name": "g1_uc", "generator": "g1",
                            "relax": {}, "fixed_status": "fixed_status"}} ]
  }}
}}
)json",
      dir.generic_string(),
      missing_rows,
      relax ? "true" : "false"));
  PlanningLP planning_lp(std::move(planning));
  const auto result = planning_lp.resolve();
  if (!result.has_value()) {
    return std::nullopt;
  }
  return planning_lp.systems()
      .front()
      .front()
      .linear_interface()
      .get_obj_value();
}

}  // namespace

namespace
{

/// Objective of the case with the fixed_status rows @p blocks / @p values.
[[nodiscard]] auto cfsl_case(const char* tag,
                             const std::vector<int32_t>& blocks,
                             const std::vector<double>& values,
                             const std::string& missing_rows,
                             bool relax) -> double
{
  const auto dir = gtopt::test::unique_test_dir(tag);
  cfsl_write(dir, blocks, values);
  const auto obj = cfsl_solve(dir, missing_rows, relax);
  std::filesystem::remove_all(dir);
  REQUIRE(obj.has_value());
  return obj.value_or(0.0);
}

}  // namespace

TEST_CASE("Commitment fixed_status long file: 1 on, 0 off, -1 free")  // NOLINT
{
  const auto run = [](bool relax)
  {
    CAPTURE(relax);
    // absent block-4 row reads as 0: pinned off (format rule)
    CHECK(cfsl_case("cfsl_absent", {1, 2, 3}, {1.0, 0.0, -1.0}, "warn", relax)
          == doctest::Approx(6400.0));
    // a -1 row leaves u free; a dense file passes missing_rows = error
    CHECK(cfsl_case(
              "cfsl_free", {1, 2, 3, 4}, {1.0, 0.0, -1.0, -1.0}, "error", relax)
          == doctest::Approx(2800.0));
    // an explicit 0 row pins off exactly like the absent row
    CHECK(cfsl_case(
              "cfsl_zero", {1, 2, 3, 4}, {1.0, 0.0, -1.0, 0.0}, "error", relax)
          == doctest::Approx(6400.0));
  };

  SUBCASE("relaxed u")
  {
    run(/*relax=*/true);
  }
  SUBCASE("binary u")
  {
    run(/*relax=*/false);
  }
}
