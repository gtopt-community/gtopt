// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_aperture_order_wetness.cpp
 * @brief     Regression: `aperture_order_check` warns when Phase.apertures
 *            is not wetness-ordered while `num_apertures` sub-selection
 *            (`head` / `tail` / `stride`) relies on that order
 *
 * Invariant under test: `head` assumes the first entry of each phase's
 * aperture list is the wettest; `tail` assumes the last is the driest;
 * `stride` (N ≥ 2) assumes both.  An arbitrary-order list silently makes
 * `head` train on the driest opening (production incident gtopt_upme_e12:
 * warmup solved dry hydrology, cuts over-estimated, LB 3× UB).  The
 * validation check `aperture_order_wetness` scores every listed aperture
 * by its per-phase inflow energy (inline per-scenario arrays) and warns
 * per offending phase.  It is advisory only — the selection never
 * changes.
 *
 * All cases are synthetic: 1 phase × 1 stage × 2 blocks, two
 * hydrologies (wet 20 / dry 5 m³/s) carried by a 3-D per-scenario inflow
 * array or by a long Parquet discharge table (`scenario, stage, block,
 * uid, value`, the shape every converter writes) in a scratch input
 * directory, two apertures.
 */

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <tuple>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/aperture_data_cache.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/validate_planning.hpp>
#include <parquet/arrow/writer.h>

#include "json_parse_helpers.hpp"
#include "sddp_engine_test_options.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// Two apertures (uids 1, 2 → source scenarios 1, 2).  Scenario 1 is WET
/// (20 m³/s), scenario 2 is DRY (5 m³/s), constant over the phase's
/// 2 blocks.  `num_apertures < 0` omits the key (no truncation).
/// `aperture_order` defaults to `given` (the list as written is trusted,
/// so the safeguard judges it); empty omits the key (default `auto`).
[[nodiscard]] auto two_aperture_planning(
    const std::vector<int>& phase_apertures,
    int num_apertures,
    std::string_view mode,
    std::string_view order_check,
    bool file_backed_inflow = false,
    std::string_view aperture_order = "given") -> Planning
{
  const auto join = [](const std::vector<int>& uids)
  {
    std::string out;
    for (std::size_t i = 0; i < uids.size(); ++i) {
      out += std::format("{}{}", i == 0 ? "" : ", ", uids[i]);
    }
    return out;
  };
  const std::string num_json = num_apertures < 0
      ? std::string {}
      : std::format("\"num_apertures\": {},\n      ", num_apertures);
  const std::string check_json = order_check.empty()
      ? std::string {}
      : std::format("\"aperture_order_check\": \"{}\",\n      ", order_check);
  const std::string order_json = aperture_order.empty()
      ? std::string {}
      : std::format("\"aperture_order\": \"{}\",\n      ", aperture_order);

  auto planning = gtopt::test_json::planning_from_json(std::format(
      R"({{
  "options": {{
    "method": "sddp",
    "model_options": {{"use_single_bus": true, "demand_fail_cost": 1000.0}},
    "sddp_options": {{
      {2}{3}{5}"aperture_selection_mode": "{1}"
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1.0}}, {{"uid": 2, "duration": 1.0}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2}}],
    "scenario_array": [{{"uid": 1}}, {{"uid": 2}}, {{"uid": 3}}],
    "phase_array": [{{"uid": 1, "first_stage": 0, "count_stage": 1,
                      "apertures": [{0}]}}],
    "scene_array": [{{"uid": 1, "first_scenario": 0, "count_scenario": 1}}],
    "aperture_array": [
      {{"uid": 1, "source_scenario": 1, "probability_factor": 0.5}},
      {{"uid": 2, "source_scenario": 2, "probability_factor": 0.5}},
      {{"uid": 3, "source_scenario": 3, "probability_factor": 0.0}}
    ]
  }},
  "system": {{
    "name": "aperture_order",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "gcost": 10.0, "capacity": 50.0}}
    ],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1", "capacity": 40.0}}],
    "junction_array": [
      {{"uid": 1, "name": "j_up"}},
      {{"uid": 2, "name": "j_down", "drain": true}}
    ],
    "waterway_array": [
      {{"uid": 1, "name": "ww", "junction_a": 1, "junction_b": 2,
        "fmin": 0.0, "fmax": 100.0}}
    ],
    "reservoir_array": [
      {{"uid": 1, "name": "rsv1", "junction": 1, "capacity": 100.0,
        "emin": 0.0, "emax": 100.0, "eini": 50.0, "efin": 30.0,
        "efin_cost": 1000.0,
        "fmin": -1000.0, "fmax": 1000.0, "flow_conversion_rate": 1.0}}
    ],
    "flow_array": [
      {{"uid": 1, "name": "inflow", "direction": 1, "junction": 1,
        "discharge": {4}}}
    ],
    "turbine_array": [
      {{"uid": 1, "name": "tur1", "waterway": 1, "generator": 1,
        "production_factor": 1.0}}
    ]
  }}
}})",
      join(phase_apertures),
      mode,
      num_json,
      check_json,
      file_backed_inflow
          ? std::string {R"("inflow_tbl")"}
          : std::
                string {R"([[ [20.0, 20.0] ], [ [5.0, 5.0] ], [ [12.5, 12.5] ]])"},
      order_json));
  return planning;
}

/// One row of a long discharge table.
struct DischargeRow
{
  int32_t scenario {0};
  int32_t stage {0};
  int32_t block {0};
  int32_t uid {0};
  double value {0.0};
};

/// Write a long-layout discharge Parquet table at @p path; without
/// @p with_scenario the `scenario` column is left out.
void write_discharge_parquet(const std::filesystem::path& path,
                             const std::vector<DischargeRow>& rows,
                             bool with_scenario = true)
{
  std::filesystem::create_directories(path.parent_path());
  arrow::Int32Builder scen_b;
  arrow::Int32Builder stage_b;
  arrow::Int32Builder block_b;
  arrow::Int32Builder uid_b;
  arrow::DoubleBuilder value_b;
  for (const auto& r : rows) {
    REQUIRE(scen_b.Append(r.scenario).ok());
    REQUIRE(stage_b.Append(r.stage).ok());
    REQUIRE(block_b.Append(r.block).ok());
    REQUIRE(uid_b.Append(r.uid).ok());
    REQUIRE(value_b.Append(r.value).ok());
  }
  arrow::FieldVector fields;
  arrow::ArrayVector columns;
  const auto add = [&](const std::string& name,
                       const std::shared_ptr<arrow::DataType>& type,
                       arrow::ArrayBuilder& builder)
  {
    std::shared_ptr<arrow::Array> arr;
    REQUIRE(builder.Finish(&arr).ok());
    fields.push_back(arrow::field(name, type));
    columns.push_back(arr);
  };
  if (with_scenario) {
    add("scenario", arrow::int32(), scen_b);
  }
  add("stage", arrow::int32(), stage_b);
  add("block", arrow::int32(), block_b);
  add("uid", arrow::int32(), uid_b);
  add("value", arrow::float64(), value_b);
  const auto table = arrow::Table::Make(arrow::schema(fields), columns);
  auto out = arrow::io::FileOutputStream::Open(path.string());
  REQUIRE(out.ok());
  REQUIRE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), *out)
              .ok());
  REQUIRE((*out)->Close().ok());
}

/// Rows of flow @p uid: @p per_scenario[i] on both blocks of stage 1 for
/// scenario uid i + 1.
[[nodiscard]] std::vector<DischargeRow> flow_rows(
    int32_t uid, const std::vector<double>& per_scenario)
{
  std::vector<DischargeRow> rows;
  for (std::size_t i = 0; i < per_scenario.size(); ++i) {
    for (const int32_t block : {1, 2}) {
      rows.push_back(DischargeRow {
          .scenario = static_cast<int32_t>(i) + 1,
          .stage = 1,
          .block = block,
          .uid = uid,
          .value = per_scenario[i],
      });
    }
  }
  return rows;
}

/// Point @p planning at @p input_dir (Parquet) and make its inflow (uid
/// 1) read the table @p table_name.
void use_discharge_table(Planning& planning,
                         const std::filesystem::path& input_dir,
                         std::string_view table_name = "discharge")
{
  planning.options.input_directory = input_dir.string();
  planning.options.input_format = DataFormat::parquet;
  planning.system.flow_array.front().discharge = FileSched {table_name};
}

/// The "could not verify" warning, or empty.
[[nodiscard]] std::string unrankable_warning(const ValidationResult& result)
{
  for (const auto& w : result.warnings) {
    if (w.contains("could not verify Phase.apertures ordering")) {
      return w;
    }
  }
  return {};
}

bool has_unrankable_warning(const ValidationResult& result)
{
  for (const auto& w : result.warnings) {
    MESSAGE("validation warning: ", w);
  }
  return std::ranges::any_of(
      result.warnings,
      [](const std::string& w)
      { return w.contains("could not verify Phase.apertures ordering"); });
}

bool has_wetness_warning(const ValidationResult& result)
{
  for (const auto& w : result.errors) {
    MESSAGE("validation error: ", w);
  }
  for (const auto& w : result.warnings) {
    MESSAGE("validation warning: ", w);
  }
  return std::ranges::any_of(result.warnings,
                             [](const std::string& w)
                             { return w.contains("wettest→driest"); });
}

}  // namespace

TEST_CASE(
    "aperture_order_check warns on inverted Phase.apertures order")  // NOLINT
{
  // Wetness: aperture 1 (scenario 1, inflow 20×2) > aperture 2 (5×2).

  SUBCASE("head + dry-first warns and names the phase and the aperture")
  {
    auto planning = two_aperture_planning({2, 1}, 1, "head", "");
    const auto result = validate_planning(planning);
    REQUIRE(has_wetness_warning(result));
    const auto& w = *std::ranges::find_if(
        result.warnings,
        [](const std::string& x) { return x.contains("wettest→driest"); });
    CHECK(w.contains("Phase uid=1"));
    CHECK(w.contains("aperture uid=2"));  // the dry one head picks
    CHECK(w.contains("aperture_selection_mode='head'"));
  }

  SUBCASE("head + wettest-first is silent")
  {
    auto planning = two_aperture_planning({1, 2}, 1, "head", "");
    CHECK_FALSE(has_wetness_warning(validate_planning(planning)));
  }

  SUBCASE("tail + dry-last is silent (tail picks the driest, as written)")
  {
    auto planning = two_aperture_planning({1, 2}, 1, "tail", "");
    CHECK_FALSE(has_wetness_warning(validate_planning(planning)));
  }

  SUBCASE("tail + wet-last warns (tail expects the driest last)")
  {
    auto planning = two_aperture_planning({2, 1}, 1, "tail", "");
    const auto result = validate_planning(planning);
    REQUIRE(has_wetness_warning(result));
    const auto& w = *std::ranges::find_if(
        result.warnings,
        [](const std::string& x) { return x.contains("wettest→driest"); });
    CHECK(w.contains("aperture_selection_mode='tail'"));
    CHECK(w.contains("aperture uid=1"));  // the wet one tail picks
  }

  SUBCASE("stride N=2 over an inverted 3-aperture list warns on the ends")
  {
    // stride with N ≥ 2 picks BOTH ends: first = dry (uid 2) is not the
    // wettest, last = wet (uid 1) is not the driest.
    auto planning = two_aperture_planning({2, 1, 3}, 2, "stride", "");
    CHECK(has_wetness_warning(validate_planning(planning)));
  }

  SUBCASE("no truncation (num_apertures == list size) is silent")
  {
    auto planning = two_aperture_planning({2, 1}, 2, "head", "");
    CHECK_FALSE(has_wetness_warning(validate_planning(planning)));
  }

  SUBCASE("no truncation (num_apertures unset) is silent")
  {
    auto planning = two_aperture_planning({2, 1}, -1, "head", "");
    CHECK_FALSE(has_wetness_warning(validate_planning(planning)));
  }

  SUBCASE("aperture_order_check='off' silences the warning")
  {
    auto planning = two_aperture_planning({2, 1}, 1, "head", "off");
    CHECK_FALSE(has_wetness_warning(validate_planning(planning)));
  }
}

TEST_CASE(
    "aperture_order_check needs a per-scenario spread to speak")  // NOLINT
{
  // Scalar inflow: scenario-invariant → no ranking information → silent
  // even with an arbitrary aperture order.
  auto planning = two_aperture_planning({2, 1}, 1, "head", "");
  for (auto& flow : planning.system.flow_array) {
    flow.discharge = 12.0;  // scalar broadcast
  }
  CHECK_FALSE(has_wetness_warning(validate_planning(planning)));
}

TEST_CASE("aperture_order_check ranks file-backed discharge tables")  // NOLINT
{
  // internal #1124: converted cases carry file-backed inflows
  // (Flow/discharge.parquet).  The check reads the per-scenario table and
  // ranks it exactly as the inline arrays.  Scenario 1 wet (20), 2 dry
  // (5), 3 middle (12.5).
  const auto dir = gtopt::test::unique_test_dir("aperture_order_file");
  const auto input_dir = dir / "input";
  write_discharge_parquet(input_dir / "Flow" / "discharge.parquet",
                          flow_rows(1, {20.0, 5.0, 12.5}));

  SUBCASE("wettest-first is silent")
  {
    auto planning = two_aperture_planning(
        {1, 2}, 1, "head", "", /*file_backed_inflow=*/true);
    use_discharge_table(planning, input_dir);
    const auto result = validate_planning(planning);
    CHECK_FALSE(has_unrankable_warning(result));
    CHECK_FALSE(has_wetness_warning(result));
  }

  SUBCASE("dry-first warns and names the phase and the apertures")
  {
    auto planning = two_aperture_planning(
        {2, 1}, 1, "head", "", /*file_backed_inflow=*/true);
    use_discharge_table(planning, input_dir);
    const auto result = validate_planning(planning);
    CHECK_FALSE(has_unrankable_warning(result));
    REQUIRE(has_wetness_warning(result));
    const auto& w = *std::ranges::find_if(
        result.warnings,
        [](const std::string& x) { return x.contains("wettest→driest"); });
    CHECK(w.contains("Phase uid=1"));
    CHECK(w.contains("selects aperture uid=2"));  // the dry one head picks
    CHECK(w.contains("wettest aperture uid=1"));
  }

  SUBCASE("tail + stride read the same table")
  {
    auto tail = two_aperture_planning(
        {2, 1}, 1, "tail", "", /*file_backed_inflow=*/true);
    use_discharge_table(tail, input_dir);
    CHECK(has_wetness_warning(validate_planning(tail)));
    auto stride = two_aperture_planning(
        {1, 3, 2}, 2, "stride", "", /*file_backed_inflow=*/true);
    use_discharge_table(stride, input_dir);
    CHECK_FALSE(has_wetness_warning(validate_planning(stride)));
  }

  SUBCASE("check off: silent, even for an unreadable table")
  {
    auto planning = two_aperture_planning(
        {2, 1}, 1, "head", "off", /*file_backed_inflow=*/true);
    use_discharge_table(planning, input_dir);
    CHECK_FALSE(has_wetness_warning(validate_planning(planning)));
    use_discharge_table(planning, input_dir, "no_such_table");
    CHECK_FALSE(has_unrankable_warning(validate_planning(planning)));
  }

  gtopt::test::remove_test_path(dir);
}

TEST_CASE(
    "aperture_order_check ranks inline and file inflows together")  // NOLINT
{
  // Inline flow 1: wet 20 / dry 5 / 12.5.  File flow 2 (Flow/discharge):
  // 0 / 30 / 0.  Together aperture 2 (5 + 30) is the wettest, which
  // neither source alone says.
  const auto dir = gtopt::test::unique_test_dir("aperture_order_mixed");
  const auto input_dir = dir / "input";
  write_discharge_parquet(input_dir / "Flow" / "discharge.parquet",
                          flow_rows(2, {0.0, 30.0, 0.0}));
  const auto mixed = [&](const std::vector<int>& order)
  {
    auto planning = two_aperture_planning(order, 1, "head", "");
    planning.options.input_directory = input_dir.string();
    planning.options.input_format = DataFormat::parquet;
    auto second = planning.system.flow_array.front();
    second.uid = 2;
    second.name = "inflow_file";
    second.discharge = FileSched {"discharge"};
    planning.system.flow_array.push_back(std::move(second));
    return planning;
  };

  SUBCASE("inline-wettest first warns: the file inflow makes 2 the wettest")
  {
    auto planning = mixed({1, 2});
    const auto result = validate_planning(planning);
    CHECK_FALSE(has_unrankable_warning(result));
    REQUIRE(has_wetness_warning(result));
    const auto& w = *std::ranges::find_if(
        result.warnings,
        [](const std::string& x) { return x.contains("wettest→driest"); });
    CHECK(w.contains("selects aperture uid=1"));
    CHECK(w.contains("wettest aperture uid=2"));
  }

  SUBCASE("combined wettest first is silent")
  {
    auto planning = mixed({2, 1});
    const auto result = validate_planning(planning);
    CHECK_FALSE(has_unrankable_warning(result));
    CHECK_FALSE(has_wetness_warning(result));
  }

  gtopt::test::remove_test_path(dir);
}

TEST_CASE(
    "aperture_order_check reports why a file-backed case is "
    "unrankable")  // NOLINT
{
  // Only when the table cannot score the apertures: one warning naming
  // the specific reason, and no ranking.
  const auto dir = gtopt::test::unique_test_dir("aperture_order_unrankable");
  const auto input_dir = dir / "input";
  const auto check = [&](Planning planning, std::string_view reason)
  {
    const auto result = validate_planning(planning);
    const auto w = unrankable_warning(result);
    MESSAGE("warning: ", w);
    CHECK(w.contains(reason));
    CHECK_FALSE(has_wetness_warning(result));
  };

  SUBCASE("missing table")
  {
    auto planning = two_aperture_planning(
        {2, 1}, 1, "head", "", /*file_backed_inflow=*/true);
    use_discharge_table(planning, input_dir, "no_such_table");
    check(planning, "cannot read discharge table Flow/no_such_table");
  }

  SUBCASE("unreadable table")
  {
    std::filesystem::create_directories(input_dir / "Flow");
    std::ofstream(input_dir / "Flow" / "garbage.parquet") << "not parquet";
    auto planning = two_aperture_planning(
        {2, 1}, 1, "head", "", /*file_backed_inflow=*/true);
    use_discharge_table(planning, input_dir, "garbage");
    check(planning, "cannot read discharge table Flow/garbage");
  }

  SUBCASE("refused path")
  {
    auto planning = two_aperture_planning(
        {2, 1}, 1, "head", "", /*file_backed_inflow=*/true);
    use_discharge_table(planning, input_dir, "../outside");
    check(planning, "is refused");
  }

  SUBCASE("inflow uid not in the table")
  {
    write_discharge_parquet(input_dir / "Flow" / "other.parquet",
                            flow_rows(7, {20.0, 5.0, 12.5}));
    auto planning = two_aperture_planning(
        {2, 1}, 1, "head", "", /*file_backed_inflow=*/true);
    use_discharge_table(planning, input_dir, "other");
    check(planning, "has no rows in discharge table Flow/other");
  }

  SUBCASE("no scenario column")
  {
    write_discharge_parquet(input_dir / "Flow" / "flat.parquet",
                            flow_rows(1, {20.0}),
                            /*with_scenario=*/false);
    auto planning = two_aperture_planning(
        {2, 1}, 1, "head", "", /*file_backed_inflow=*/true);
    use_discharge_table(planning, input_dir, "flat");
    check(planning, "no active inflow varies by scenario");
  }

  SUBCASE("source scenario absent from the table")
  {
    write_discharge_parquet(input_dir / "Flow" / "short.parquet",
                            flow_rows(1, {20.0, 5.0}));
    auto planning = two_aperture_planning(
        {2, 1, 3}, 1, "head", "", /*file_backed_inflow=*/true);
    use_discharge_table(planning, input_dir, "short");
    check(planning, "Phase uid=1 aperture uid=3");
  }

  gtopt::test::remove_test_path(dir);
}

TEST_CASE("aperture_order_check reads aperture_directory sources")  // NOLINT
{
  // An aperture whose source scenario is not a forward scenario reads
  // the aperture_directory data (Flow/<flow name>.parquet, long layout,
  // `uid` = scenario uid), as the backward pass does.  Aperture 4 →
  // scenario 99 (40 m³/s) is the wettest.
  const auto dir = gtopt::test::unique_test_dir("aperture_order_apdir");
  const auto input_dir = dir / "input";
  write_discharge_parquet(input_dir / "Flow" / "discharge.parquet",
                          flow_rows(1, {20.0, 5.0, 12.5}));
  write_discharge_parquet(
      input_dir / "apdir" / "Flow" / "inflow.parquet",
      {
          {.stage = 1, .block = 1, .uid = 99, .value = 40.0},
          {.stage = 1, .block = 2, .uid = 99, .value = 40.0},
      },
      /*with_scenario=*/false);
  const auto with_apdir = [&](const std::vector<int>& order)
  {
    auto planning = two_aperture_planning(
        order, 1, "head", "", /*file_backed_inflow=*/true);
    use_discharge_table(planning, input_dir);
    planning.options.sddp_options.aperture_directory = "apdir";
    planning.simulation.aperture_array.push_back(Aperture {
        .uid = 4,
        .source_scenario = 99,
        .probability_factor = 0.5,
    });
    return planning;
  };

  SUBCASE("forward wettest first warns")
  {
    auto planning = with_apdir({1, 2, 4});
    const auto result = validate_planning(planning);
    CHECK_FALSE(has_unrankable_warning(result));
    REQUIRE(has_wetness_warning(result));
    CHECK(
        std::ranges::any_of(result.warnings,
                            [](const std::string& w)
                            { return w.contains("wettest aperture uid=4"); }));
  }

  SUBCASE("aperture-directory wettest first is silent")
  {
    auto planning = with_apdir({4, 1, 2});
    const auto result = validate_planning(planning);
    CHECK_FALSE(has_unrankable_warning(result));
    CHECK_FALSE(has_wetness_warning(result));
  }

  gtopt::test::remove_test_path(dir);
}

TEST_CASE(  // NOLINT
    "aperture_order_check skips inflows the aperture_directory lacks")
{
  // A second scenario-varying inflow ("allot", e.g. a gas allotment of a
  // daily case) has no file in the aperture directory: every aperture of
  // a scene keeps its forward value, so it carries no wetness.  It used
  // to make the whole phase unrankable; now it counts for no aperture.
  // If it counted, forward scenario 2 (5 + 100) would be the wettest.
  const auto dir = gtopt::test::unique_test_dir("aperture_order_absent");
  const auto input_dir = dir / "input";
  auto rows = flow_rows(1, {20.0, 5.0, 12.5});
  std::ranges::copy(flow_rows(2, {0.0, 100.0, 0.0}), std::back_inserter(rows));
  write_discharge_parquet(input_dir / "Flow" / "discharge.parquet", rows);
  write_discharge_parquet(
      input_dir / "apdir" / "Flow" / "inflow.parquet",
      {
          {.stage = 1, .block = 1, .uid = 99, .value = 40.0},
          {.stage = 1, .block = 2, .uid = 99, .value = 40.0},
      },
      /*with_scenario=*/false);
  const auto with_absent =
      [&](const std::vector<int>& order, std::string_view aperture_order)
  {
    auto planning = two_aperture_planning(order,
                                          1,
                                          "head",
                                          "",
                                          /*file_backed_inflow=*/true,
                                          aperture_order);
    use_discharge_table(planning, input_dir);
    auto allot = planning.system.flow_array.front();
    allot.uid = Uid {2};
    allot.name = "allot";
    planning.system.flow_array.push_back(allot);
    planning.options.sddp_options.aperture_directory = "apdir";
    planning.simulation.aperture_array.push_back(Aperture {
        .uid = 4,
        .source_scenario = 99,
        .probability_factor = 0.5,
    });
    return planning;
  };

  SUBCASE("given, wettest first: rankable and silent")
  {
    auto planning = with_absent({4, 1, 2}, "given");
    const auto result = validate_planning(planning);
    CHECK_FALSE(has_unrankable_warning(result));
    CHECK_FALSE(has_wetness_warning(result));
  }
  SUBCASE("given, the allotment-wet scenario first: warns")
  {
    auto planning = with_absent({2, 4, 1}, "given");
    const auto result = validate_planning(planning);
    CHECK_FALSE(has_unrankable_warning(result));
    CHECK(has_wetness_warning(result));
  }
  SUBCASE("auto ranks by the inflow alone")
  {
    using Idx = std::vector<std::size_t>;
    const auto wet = compute_aperture_wet_orders(with_absent({2, 1, 4}, ""));
    CHECK(wet.ranked == 1);
    REQUIRE(wet.orders.size() == 1);
    CHECK(wet.orders.front().second == Idx {2, 1, 0});  // uids 4, 1, 2
  }
  SUBCASE("only forward apertures: the allotment still ranks")
  {
    // No aperture reads the directory, so nothing is skipped: scenario 2
    // (5 + 100) is the wettest of the forward data.
    using Idx = std::vector<std::size_t>;
    const auto wet = compute_aperture_wet_orders(with_absent({1, 2}, ""));
    REQUIRE(wet.orders.size() == 1);
    CHECK(wet.orders.front().second == Idx {1, 0});
  }

  gtopt::test::remove_test_path(dir);
}

TEST_CASE(
    "aperture_order_check is silent without aperture sub-selection")  // NOLINT
{
  // The order only matters when an SDDP run keeps a prefix / suffix /
  // stride of the list (0 < num_apertures < list length).  Every other
  // run — the common case — must not hear about it, not even about the
  // unrankable file-backed inflows.
  SUBCASE("file-backed inflow, num_apertures unset")
  {
    auto planning = two_aperture_planning(
        {2, 1}, -1, "head", "", /*file_backed_inflow=*/true);
    const auto result = validate_planning(planning);
    CHECK_FALSE(has_unrankable_warning(result));
    CHECK_FALSE(has_wetness_warning(result));
  }
  SUBCASE("file-backed inflow, num_apertures == list length")
  {
    auto planning = two_aperture_planning(
        {2, 1}, 2, "head", "", /*file_backed_inflow=*/true);
    CHECK_FALSE(has_unrankable_warning(validate_planning(planning)));
  }
  SUBCASE("sub-selection under a monolithic run")
  {
    auto planning = two_aperture_planning(
        {2, 1}, 1, "head", "", /*file_backed_inflow=*/true);
    planning.options.method = MethodType::monolithic;
    CHECK_FALSE(has_unrankable_warning(validate_planning(planning)));
    auto inline_planning = two_aperture_planning({2, 1}, 1, "head", "");
    inline_planning.options.method = MethodType::monolithic;
    CHECK_FALSE(has_wetness_warning(validate_planning(inline_planning)));
  }
}

// ─── aperture_order = auto: gtopt ranks the list into an index ──────────────

TEST_CASE(  // NOLINT
    "compute_aperture_wet_orders ranks Phase.apertures, the list unchanged")
{
  using Idx = std::vector<std::size_t>;
  // Wetness: aperture 1 (20) > aperture 3 (12.5) > aperture 2 (5).

  SUBCASE("auto: a dry-first list gets the inverting index")
  {
    auto planning = two_aperture_planning({2, 1},
                                          1,
                                          "head",
                                          "",
                                          /*file_backed_inflow=*/false,
                                          /*aperture_order=*/"");
    const auto wet = compute_aperture_wet_orders(planning);
    CHECK(wet.ranked == 1);
    REQUIRE(wet.orders.size() == 1);
    CHECK(wet.orders.front().first == 1);  // phase uid
    CHECK(wet.orders.front().second == Idx {1, 0});
    // Nothing moved in the case itself.
    CHECK(planning.simulation.phase_array.front().apertures
          == Array<Uid> {Uid {2}, Uid {1}});
  }
  SUBCASE("auto: three apertures, any order")
  {
    auto planning = two_aperture_planning({3, 2, 1},
                                          1,
                                          "head",
                                          "",
                                          /*file_backed_inflow=*/false,
                                          /*aperture_order=*/"");
    const auto wet = compute_aperture_wet_orders(planning);
    REQUIRE(wet.orders.size() == 1);
    CHECK(wet.orders.front().second == Idx {2, 0, 1});  // uids 1, 3, 2
  }
  SUBCASE("auto: an already wettest-first list needs no index")
  {
    auto planning = two_aperture_planning({1, 3, 2},
                                          1,
                                          "head",
                                          "",
                                          /*file_backed_inflow=*/false,
                                          /*aperture_order=*/"");
    const auto wet = compute_aperture_wet_orders(planning);
    CHECK(wet.ranked == 1);
    CHECK(wet.orders.empty());
  }
  SUBCASE("given: the written order is trusted")
  {
    auto planning = two_aperture_planning({2, 1}, 1, "head", "");
    CHECK(compute_aperture_wet_orders(planning).orders.empty());
  }
  SUBCASE("a phase without scenario-varying inflow keeps its order")
  {
    auto planning = two_aperture_planning({2, 1},
                                          1,
                                          "head",
                                          "",
                                          /*file_backed_inflow=*/false,
                                          /*aperture_order=*/"");
    for (auto& flow : planning.system.flow_array) {
      flow.discharge = 12.0;
    }
    const auto wet = compute_aperture_wet_orders(planning);
    CHECK(wet.orders.empty());
    CHECK(wet.ranked == 0);
    CHECK_FALSE(wet.unverifiable.empty());
  }
  SUBCASE("file-backed inflow ranks the same")
  {
    const auto dir = gtopt::test::unique_test_dir("aperture_wet_order_file");
    const auto input_dir = dir / "input";
    write_discharge_parquet(input_dir / "Flow" / "discharge.parquet",
                            flow_rows(1, {20.0, 5.0, 12.5}));
    auto planning = two_aperture_planning({2, 1},
                                          1,
                                          "head",
                                          "",
                                          /*file_backed_inflow=*/true,
                                          /*aperture_order=*/"");
    use_discharge_table(planning, input_dir);
    const auto wet = compute_aperture_wet_orders(planning);
    REQUIRE(wet.orders.size() == 1);
    CHECK(wet.orders.front().second == Idx {1, 0});
  }
  SUBCASE("monolithic: no index")
  {
    auto planning = two_aperture_planning({2, 1},
                                          1,
                                          "head",
                                          "",
                                          /*file_backed_inflow=*/false,
                                          /*aperture_order=*/"");
    planning.options.method = MethodType::monolithic;
    CHECK(compute_aperture_wet_orders(planning).orders.empty());
  }
}

TEST_CASE(  // NOLINT
    "aperture_order=auto: the safeguard no longer warns for ranked lists")
{
  // head over a dry-first list: under `given` it warns (see above); under
  // `auto` gtopt selects through its own index, so there is nothing to
  // warn about.
  auto planning = two_aperture_planning({2, 1},
                                        1,
                                        "head",
                                        "",
                                        /*file_backed_inflow=*/false,
                                        /*aperture_order=*/"auto");
  CHECK_FALSE(has_wetness_warning(validate_planning(planning)));
  auto given = two_aperture_planning({2, 1},
                                     1,
                                     "head",
                                     "",
                                     /*file_backed_inflow=*/false,
                                     /*aperture_order=*/"given");
  CHECK(has_wetness_warning(validate_planning(given)));
}

TEST_CASE(  // NOLINT
    "aperture_directory data is loaded once for validation, ordering and SDDP")
{
  // `ApertureDataCache::shared`: the validation (aperture wetness), the
  // aperture ordering (`compute_aperture_wet_orders`) and the SDDP
  // backward pass read the same instance, loaded once.
  const auto dir = gtopt::test::unique_test_dir("aperture_shared_once");
  const auto input_dir = dir / "input";
  write_discharge_parquet(input_dir / "Flow" / "discharge.parquet",
                          flow_rows(1, {20.0, 5.0, 12.5}));
  write_discharge_parquet(
      input_dir / "apdir" / "Flow" / "inflow.parquet",
      {
          {.stage = 1, .block = 1, .uid = 99, .value = 40.0},
          {.stage = 1, .block = 2, .uid = 99, .value = 41.0},
      },
      /*with_scenario=*/false);
  auto planning = two_aperture_planning(
      {4, 1, 2}, 1, "head", "", /*file_backed_inflow=*/true);
  use_discharge_table(planning, input_dir);
  planning.options.sddp_options.aperture_directory = "apdir";
  planning.simulation.aperture_array.push_back(Aperture {
      .uid = 4,
      .source_scenario = 99,
      .probability_factor = 0.5,
  });

  ApertureDataCache::release_shared();
  const auto loads0 = ApertureDataCache::shared_load_count();

  // Consumer 1: validation.
  const auto result = validate_planning(planning);
  CHECK_FALSE(has_unrankable_warning(result));
  CHECK(ApertureDataCache::shared_load_count() == loads0 + 1);

  // Consumer 2: the aperture ordering reuses it.
  std::ignore = compute_aperture_wet_orders(planning);
  CHECK(ApertureDataCache::shared_load_count() == loads0 + 1);

  // Consumer 3: the SDDP path (`input_directory / aperture_directory`,
  // any spelling of the same directory) gets the same object and values.
  const auto a = ApertureDataCache::shared(input_dir / "apdir");
  const auto b = ApertureDataCache::shared(input_dir / "." / "apdir");
  const auto c = ApertureDataCache::shared(input_dir / "Flow" / ".." / "apdir");
  CHECK(ApertureDataCache::shared_load_count() == loads0 + 1);
  REQUIRE(a != nullptr);
  CHECK(a.get() == b.get());
  CHECK(a.get() == c.get());
  for (const auto& cache : {a, b, c}) {
    CHECK(cache
              ->lookup("Flow",
                       "inflow",
                       make_uid<Scenario>(99),
                       make_uid<Stage>(1),
                       make_uid<Block>(1))
              .value_or(-1.0)
          == doctest::Approx(40.0));
    CHECK(cache
              ->lookup("Flow",
                       "inflow",
                       make_uid<Scenario>(99),
                       make_uid<Stage>(1),
                       make_uid<Block>(2))
              .value_or(-1.0)
          == doctest::Approx(41.0));
    CHECK_FALSE(cache
                    ->lookup("Flow",
                             "inflow",
                             make_uid<Scenario>(98),
                             make_uid<Stage>(1),
                             make_uid<Block>(1))
                    .has_value());
  }

  // The SDDP method itself (its constructor loads the cache).
  {
    PlanningLP planning_lp(std::move(planning));
    SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
    sddp_opts.max_iterations = 1;
    sddp_opts.enable_api = false;
    const SDDPMethod sddp(planning_lp, sddp_opts);
    CHECK(ApertureDataCache::shared_load_count() == loads0 + 1);
  }

  // A changed file loads afresh, with the new values.
  write_discharge_parquet(input_dir / "apdir" / "Flow" / "inflow.parquet",
                          {
                              {.stage = 1, .block = 1, .uid = 99, .value = 7.0},
                              {.stage = 1, .block = 2, .uid = 99, .value = 8.0},
                              {.stage = 1, .block = 3, .uid = 99, .value = 9.0},
                          },
                          /*with_scenario=*/false);
  const auto fresh = ApertureDataCache::shared(input_dir / "apdir");
  CHECK(ApertureDataCache::shared_load_count() == loads0 + 2);
  CHECK(fresh.get() != a.get());
  CHECK(fresh
            ->lookup("Flow",
                     "inflow",
                     make_uid<Scenario>(99),
                     make_uid<Stage>(1),
                     make_uid<Block>(1))
            .value_or(-1.0)
        == doctest::Approx(7.0));
  // The previous holders keep their (unchanged) instance.
  CHECK(a->lookup("Flow",
                  "inflow",
                  make_uid<Scenario>(99),
                  make_uid<Stage>(1),
                  make_uid<Block>(1))
            .value_or(-1.0)
        == doctest::Approx(40.0));

  // release_shared: the next call loads again.
  ApertureDataCache::release_shared();
  const auto again = ApertureDataCache::shared(input_dir / "apdir");
  CHECK(ApertureDataCache::shared_load_count() == loads0 + 3);
  CHECK(again->num_entries() == fresh->num_entries());
  ApertureDataCache::release_shared();
  gtopt::test::remove_test_path(dir);
}
