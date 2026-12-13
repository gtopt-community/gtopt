// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_generator_gcost_scenario.cpp
 * @brief     Scenario-indexed `Generator.gcost` (scenario × stage × block)
 *
 * `Generator.gcost` accepts the TB forms (scalar, `[stage][block]` array,
 * long file) and, in addition, a `[scenario][stage][block]` array or a
 * long file with a `scenario` column.  These tests pin:
 *   - JSON parsing of every form, round-trip, and the mixed-depth error;
 *   - the objective coefficient of each generation column per scenario
 *     (probability × duration × gcost, i.e. gcost relative to a unit-cost
 *     reference generator);
 *   - TB and scenario-constant STB inputs building identical objectives;
 *   - per-scene systems (SDDP / cascade layout) reading their own row;
 *   - validation of the 3-D shape and the AMPL `generator.gcost` param.
 */
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/generator_lp.hpp>
#include <gtopt/json/json_generator.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>
#include <parquet/arrow/writer.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

using Vec2 = std::vector<std::vector<Real>>;
using Vec3 = std::vector<std::vector<std::vector<Real>>>;

/// Alternative `T` of an engaged gcost (callers REQUIRE has_value first).
template<typename T>
[[nodiscard]] T gsc_alt(const OptTBSTBRealFieldSched& opt)
{
  return std::get<T>(opt.value_or(TBSTBRealFieldSched {}));
}

[[nodiscard]] Generator gsc_parse(std::string_view gcost_json)
{
  const auto json = std::format(
      R"({{"uid": 1, "name": "g1", "bus": 1, "gcost": {}}})", gcost_json);
  return daw::json::from_json<Generator>(json);
}

/// 2 scenarios (p = 0.25 / 0.75), 1 stage, 2 blocks (1 h, 2 h).
[[nodiscard]] Simulation gsc_sim(bool two_scenes = false)
{
  Simulation sim {
      .block_array =
          {
              {.uid = Uid {1}, .duration = 1.0},
              {.uid = Uid {2}, .duration = 2.0},
          },
      .stage_array =
          {
              {.uid = Uid {1}, .first_block = 0, .count_block = 2},
          },
      .scenario_array =
          {
              {.uid = Uid {1}, .probability_factor = 0.25},
              {.uid = Uid {2}, .probability_factor = 0.75},
          },
  };
  if (two_scenes) {
    sim.scene_array = {
        {
            .uid = Uid {1},
            .name = "s1",
            .active = true,
            .first_scenario = 0,
            .count_scenario = 1,
        },
        {
            .uid = Uid {2},
            .name = "s2",
            .active = true,
            .first_scenario = 1,
            .count_scenario = 1,
        },
    };
  }
  return sim;
}

/// One bus, 50 MW load; `g1` carries the gcost under test, `ref` costs
/// 1 $/MWh so its column cost is the per-(scenario, block) weight.
[[nodiscard]] System gsc_system(OptTBSTBRealFieldSched gcost)
{
  return System {
      .name = "GcostScenario",
      .bus_array =
          {
              {.uid = Uid {1}, .name = "b1"},
          },
      .demand_array =
          {
              {.uid = Uid {1}, .name = "d1", .bus = Uid {1}, .capacity = 50.0},
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost = std::move(gcost),
                  .capacity = 100.0,
              },
              {
                  .uid = Uid {2},
                  .name = "ref",
                  .bus = Uid {1},
                  .gcost = 1.0,
                  .capacity = 100.0,
              },
          },
  };
}

[[nodiscard]] PlanningOptions gsc_opts()
{
  PlanningOptions opts;
  opts.model_options.use_single_bus = true;
  opts.model_options.scale_objective = 1.0;
  opts.model_options.demand_fail_cost = 10000.0;
  return opts;
}

/// gcost(s, b) seen by the LP = cost(g1 col) / cost(ref col), per
/// [scenario][block] of the systems' scenarios.
[[nodiscard]] Vec2 gsc_effective_gcost(const SystemLP& system_lp)
{
  const auto& lp = system_lp.linear_interface();
  const auto obj = lp.get_obj_coeff();
  const auto& gens = system_lp.elements<GeneratorLP>();
  REQUIRE(gens.size() == 2);
  const auto& g1 = gens[0].generator().uid == Uid {1} ? gens[0] : gens[1];
  const auto& ref = gens[0].generator().uid == Uid {1} ? gens[1] : gens[0];
  Vec2 out;
  for (const auto& scenario : system_lp.scene().scenarios()) {
    auto& row = out.emplace_back();
    for (const auto& stage : system_lp.phase().stages()) {
      const auto& c1 = g1.generation_cols_at(scenario, stage);
      const auto& c2 = ref.generation_cols_at(scenario, stage);
      for (const auto& block : stage.blocks()) {
        row.push_back(obj[c1.at(block.uid())] / obj[c2.at(block.uid())]);
      }
    }
  }
  return out;
}

/// Full objective coefficient vector of a single-scene build.
[[nodiscard]] std::vector<double> gsc_obj(OptTBSTBRealFieldSched gcost,
                                          const PlanningOptions& opts)
{
  const PlanningOptionsLP options {opts};
  const auto simulation = gsc_sim();
  SimulationLP simulation_lp(simulation, options);
  const auto system = gsc_system(std::move(gcost));
  const SystemLP system_lp(system, simulation_lp);
  const auto obj = system_lp.linear_interface().get_obj_coeff();
  return {obj.begin(), obj.end()};
}

[[nodiscard]] Vec2 gsc_effective(OptTBSTBRealFieldSched gcost,
                                 const PlanningOptions& opts)
{
  const PlanningOptionsLP options {opts};
  const auto simulation = gsc_sim();
  SimulationLP simulation_lp(simulation, options);
  const auto system = gsc_system(std::move(gcost));
  const SystemLP system_lp(system, simulation_lp);
  return gsc_effective_gcost(system_lp);
}

[[nodiscard]] auto gsc_i32(const std::vector<int32_t>& v) -> ArrowArray
{
  arrow::Int32Builder b;
  REQUIRE(b.AppendValues(v).ok());
  std::shared_ptr<arrow::Array> a;
  REQUIRE(b.Finish(&a).ok());
  return a;
}

[[nodiscard]] auto gsc_f64(const std::vector<double>& v) -> ArrowArray
{
  arrow::DoubleBuilder b;
  REQUIRE(b.AppendValues(v).ok());
  std::shared_ptr<arrow::Array> a;
  REQUIRE(b.Finish(&a).ok());
  return a;
}

/// Long table <input_dir>/Generator/<field>.parquet with uid 1 rows.
void gsc_write_long(
    const std::filesystem::path& input_dir,
    std::string_view field,
    const std::vector<std::pair<std::string, std::vector<int32_t>>>& idx_cols,
    const std::vector<double>& values)
{
  arrow::FieldVector fields;
  arrow::ArrayVector arrays;
  for (const auto& [name, vals] : idx_cols) {
    fields.push_back(arrow::field(name, arrow::int32()));
    arrays.push_back(gsc_i32(vals));
  }
  fields.push_back(arrow::field("uid", arrow::int32()));
  arrays.push_back(gsc_i32(std::vector<int32_t>(values.size(), 1)));
  fields.push_back(arrow::field("value", arrow::float64()));
  arrays.push_back(gsc_f64(values));

  const auto dir = input_dir / "Generator";
  std::filesystem::create_directories(dir);
  auto table = arrow::Table::Make(arrow::schema(fields), arrays);
  const auto fname = (dir / field).string() + ".parquet";
  auto ostream = arrow::io::FileOutputStream::Open(fname);
  REQUIRE(ostream.ok());
  REQUIRE(parquet::arrow::WriteTable(
              *table, arrow::default_memory_pool(), ostream.ValueOrDie(), 1024)
              .ok());
  REQUIRE(ostream.ValueOrDie()->Close().ok());
}

[[nodiscard]] bool gsc_has_gcost_error(const ValidationResult& r)
{
  return std::ranges::any_of(r.errors,
                             [](const std::string& e)
                             { return e.contains("gcost inline array"); });
}

}  // namespace

TEST_CASE("Generator.gcost JSON — every input form")  // NOLINT
{
  SUBCASE("scalar")
  {
    const auto g = gsc_parse("20.5");
    REQUIRE(g.gcost.has_value());
    CHECK(gsc_alt<Real>(g.gcost) == doctest::Approx(20.5));
    CHECK_FALSE(is_scenario_indexed(g.gcost));
  }
  SUBCASE("TB [stage][block] array")
  {
    const auto g = gsc_parse("[[10, 20], [30]]");
    REQUIRE(g.gcost.has_value());
    const auto v = gsc_alt<Vec2>(g.gcost);
    REQUIRE(v.size() == 2);
    REQUIRE(v[0].size() == 2);
    REQUIRE(v[1].size() == 1);
    CHECK(v[0][1] == doctest::Approx(20.0));
    CHECK(v[1][0] == doctest::Approx(30.0));
    CHECK_FALSE(is_scenario_indexed(g.gcost));
  }
  SUBCASE("file name")
  {
    const auto g = gsc_parse(R"("gcost")");
    REQUIRE(g.gcost.has_value());
    CHECK(gsc_alt<FileSched>(g.gcost) == "gcost");
  }
  SUBCASE("STB [scenario][stage][block] array")
  {
    const auto g = gsc_parse("[[[10, 20]], [[30, 40]], [[50, 60]]]");
    REQUIRE(g.gcost.has_value());
    CHECK(is_scenario_indexed(g.gcost));
    const auto v = gsc_alt<Vec3>(g.gcost);
    REQUIRE(v.size() == 3);
    REQUIRE(v[2].size() == 1);
    REQUIRE(v[2][0].size() == 2);
    CHECK(v[1][0][0] == doctest::Approx(30.0));
    CHECK(v[2][0][1] == doctest::Approx(60.0));
  }
  SUBCASE("null and missing")
  {
    CHECK_FALSE(gsc_parse("null").gcost.has_value());
    const auto g = daw::json::from_json<Generator>(
        R"({"uid": 1, "name": "g1", "bus": 1})");
    CHECK_FALSE(g.gcost.has_value());
  }
}

TEST_CASE("Generator.gcost JSON — round trip keeps the shape")  // NOLINT
{
  for (const std::string_view form :
       {std::string_view {"7.5"},
        std::string_view {"[[1, 2], [3]]"},
        std::string_view {R"("gcost")"},
        std::string_view {"[[[1, 2], [3]], [[4, 5], [6]]]"}})
  {
    CAPTURE(form);
    const auto g = gsc_parse(form);
    const auto back = daw::json::from_json<Generator>(daw::json::to_json(g));
    REQUIRE(back.gcost.has_value());
    REQUIRE(g.gcost.has_value());
    CHECK(back.gcost.value_or(TBSTBRealFieldSched {})
          == g.gcost.value_or(TBSTBRealFieldSched {}));
  }
}

TEST_CASE("Generator.gcost JSON — mixed array depth is rejected")  // NOLINT
{
  CHECK_THROWS((void)gsc_parse("[[1, [2, 3]]]"));
  CHECK_THROWS((void)gsc_parse("[[1, 2], [[3]]]"));
}

TEST_CASE("GeneratorAttrs.gcost JSON — STB form")  // NOLINT
{
  const auto attrs = daw::json::from_json<GeneratorAttrs>(
      R"({"bus": 1, "gcost": [[[1]], [[2]]]})");
  REQUIRE(attrs.gcost.has_value());
  CHECK(is_scenario_indexed(attrs.gcost));
  Generator g {.uid = Uid {1}, .name = "g1"};
  auto moved = attrs;
  g.set_attrs(moved);
  CHECK(gsc_alt<Vec3>(g.gcost)[1][0][0] == doctest::Approx(2.0));
}

TEST_CASE("TBSTBRealFieldSched — C++ construction from TB forms")  // NOLINT
{
  const TBRealFieldSched tb {Vec2 {{1.0, 2.0}}};
  const Generator g {.uid = Uid {1}, .name = "g", .gcost = tb};
  CHECK(gsc_alt<Vec2>(g.gcost)[0][1] == doctest::Approx(2.0));

  const OptTBRealFieldSched opt_file {TBRealFieldSched {FileSched {"f"}}};
  const auto widened = to_tbstb_field_sched(opt_file);
  CHECK(gsc_alt<FileSched>(widened) == "f");
  CHECK_FALSE(to_tbstb_field_sched(std::nullopt).has_value());

  // value_or with a TB fallback still compiles and converts.
  const OptTBSTBRealFieldSched none;
  CHECK(std::get<Real>(none.value_or(RealFieldSched2 {-1.0}))
        == doctest::Approx(-1.0));
}

TEST_CASE("Generator.gcost LP — objective coefficient per scenario")  // NOLINT
{
  const auto opts = gsc_opts();

  SUBCASE("STB array: each scenario reads its own row")
  {
    const auto eff = gsc_effective(Vec3 {{{10.0, 20.0}}, {{30.0, 40.0}}}, opts);
    REQUIRE(eff.size() == 2);
    CHECK(eff[0][0] == doctest::Approx(10.0));
    CHECK(eff[0][1] == doctest::Approx(20.0));
    CHECK(eff[1][0] == doctest::Approx(30.0));
    CHECK(eff[1][1] == doctest::Approx(40.0));
  }

  SUBCASE("absolute coefficient = probability x duration x gcost")
  {
    const auto obj = gsc_obj(Vec3 {{{10.0, 20.0}}, {{30.0, 40.0}}}, opts);
    const PlanningOptionsLP options {opts};
    const auto simulation = gsc_sim();
    SimulationLP simulation_lp(simulation, options);
    const auto system = gsc_system(Vec3 {{{10.0, 20.0}}, {{30.0, 40.0}}});
    const SystemLP system_lp(system, simulation_lp);
    const auto& g1 = system_lp.elements<GeneratorLP>().front();
    REQUIRE(g1.generator().uid == Uid {1});
    const auto& stage = system_lp.phase().stages().front();
    std::vector<const ScenarioLP*> sc;
    for (const auto& scenario : system_lp.scene().scenarios()) {
      sc.push_back(&scenario);
    }
    REQUIRE(sc.size() == 2);
    const auto col = [&](std::size_t s, int b)
    { return g1.generation_cols_at(*sc[s], stage).at(make_uid<Block>(b)); };
    CHECK(obj[col(0, 1)] == doctest::Approx(0.25 * 1.0 * 10.0));
    CHECK(obj[col(0, 2)] == doctest::Approx(0.25 * 2.0 * 20.0));
    CHECK(obj[col(1, 1)] == doctest::Approx(0.75 * 1.0 * 30.0));
    CHECK(obj[col(1, 2)] == doctest::Approx(0.75 * 2.0 * 40.0));
  }

  SUBCASE("TB array == scenario-constant STB array, coefficient by coeff")
  {
    const auto tb = gsc_obj(Vec2 {{12.0, 34.0}}, opts);
    const auto stb = gsc_obj(Vec3 {{{12.0, 34.0}}, {{12.0, 34.0}}}, opts);
    REQUIRE(tb.size() == stb.size());
    for (std::size_t i = 0; i < tb.size(); ++i) {
      CAPTURE(i);
      CHECK(tb[i] == stb[i]);  // bit-identical, not just approx
    }
  }

  SUBCASE("scalar == TB array broadcast")
  {
    const auto scalar = gsc_obj(TBSTBRealFieldSched {17.0}, opts);
    const auto tb = gsc_obj(Vec2 {{17.0, 17.0}}, opts);
    CHECK(scalar == tb);
  }
}

TEST_CASE("Generator.gcost LP — file forms")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("gcost_scenario_file");
  const auto input_dir = root / "input";
  // TB file (no scenario column) and STB file (scenario column).
  gsc_write_long(input_dir,
                 "gcost_tb",
                 {{"stage", {1, 1}}, {"block", {1, 2}}},
                 {11.0, 22.0});
  gsc_write_long(input_dir,
                 "gcost_stb",
                 {{"scenario", {1, 1, 2, 2}},
                  {"stage", {1, 1, 1, 1}},
                  {"block", {1, 2, 1, 2}}},
                 {11.0, 22.0, 33.0, 44.0});

  auto opts = gsc_opts();
  opts.input_directory = input_dir.string();
  opts.input_format = DataFormat::parquet;

  SUBCASE("TB file broadcasts over scenarios, same LP as the TB array")
  {
    const auto eff = gsc_effective(TBSTBRealFieldSched {"gcost_tb"}, opts);
    REQUIRE(eff.size() == 2);
    CHECK(eff[0][0] == doctest::Approx(11.0));
    CHECK(eff[1][1] == doctest::Approx(22.0));
    CHECK(gsc_obj(TBSTBRealFieldSched {"gcost_tb"}, opts)
          == gsc_obj(Vec2 {{11.0, 22.0}}, opts));
  }

  SUBCASE("file with a scenario column is scenario-indexed")
  {
    const auto eff = gsc_effective(TBSTBRealFieldSched {"gcost_stb"}, opts);
    REQUIRE(eff.size() == 2);
    CHECK(eff[0][0] == doctest::Approx(11.0));
    CHECK(eff[0][1] == doctest::Approx(22.0));
    CHECK(eff[1][0] == doctest::Approx(33.0));
    CHECK(eff[1][1] == doctest::Approx(44.0));
    CHECK(gsc_obj(TBSTBRealFieldSched {"gcost_stb"}, opts)
          == gsc_obj(Vec3 {{{11.0, 22.0}}, {{33.0, 44.0}}}, opts));
  }

  std::filesystem::remove_all(root);
}

TEST_CASE(
    "Generator.gcost LP — one scene per scenario (SDDP layout)")  // NOLINT
{
  Planning planning {
      .options = gsc_opts(),
      .simulation = gsc_sim(/*two_scenes=*/true),
      .system = gsc_system(Vec3 {{{10.0, 20.0}}, {{30.0, 40.0}}}),
  };
  PlanningLP planning_lp(std::move(planning));

  const auto eff0 =
      gsc_effective_gcost(planning_lp.system(SceneIndex {0}, PhaseIndex {0}));
  const auto eff1 =
      gsc_effective_gcost(planning_lp.system(SceneIndex {1}, PhaseIndex {0}));
  REQUIRE(eff0.size() == 1);
  REQUIRE(eff1.size() == 1);
  CHECK(eff0[0][0] == doctest::Approx(10.0));
  CHECK(eff0[0][1] == doctest::Approx(20.0));
  CHECK(eff1[0][0] == doctest::Approx(30.0));
  CHECK(eff1[0][1] == doctest::Approx(40.0));
}

TEST_CASE("Generator.gcost validation — 3-D shape must match")  // NOLINT
{
  const auto check = [](OptTBSTBRealFieldSched gcost)
  {
    Planning p {
        .options = gsc_opts(),
        .simulation = gsc_sim(),
        .system = gsc_system(std::move(gcost)),
    };
    return gsc_has_gcost_error(validate_planning(p));
  };
  CHECK_FALSE(check(Vec3 {{{1.0, 2.0}}, {{3.0, 4.0}}}));
  CHECK(check(Vec3 {{{1.0, 2.0}}}));  // 1 scenario row, 2 expected
  CHECK(check(Vec3 {{{1.0, 2.0}, {5.0}}, {{3.0, 4.0}}}));  // 2 stages
  CHECK(check(Vec3 {{{1.0}}, {{3.0, 4.0}}}));  // 1 block, 2 expected
  // TB forms are never checked against the scenario axis.
  CHECK_FALSE(check(Vec2 {{1.0, 2.0}}));
  CHECK_FALSE(check(TBSTBRealFieldSched {5.0}));
}

TEST_CASE("Generator.gcost AMPL param — per scenario")  // NOLINT
{
  const PlanningOptionsLP options {gsc_opts()};
  const auto simulation = gsc_sim();
  SimulationLP simulation_lp(simulation, options);
  const auto system = gsc_system(Vec3 {{{10.0, 20.0}}, {{30.0, 40.0}}});
  const SystemLP system_lp(system, simulation_lp);
  const auto& sc = system_lp.system_context();
  const auto fn = sc.find_ampl_param("generator", "gcost");
  REQUIRE(fn != nullptr);
  const auto s1 = make_uid<Stage>(1);
  CHECK(fn(sc, Uid {1}, make_uid<Scenario>(1), s1, make_uid<Block>(2))
            .value_or(-1.0)
        == doctest::Approx(20.0));
  CHECK(fn(sc, Uid {1}, make_uid<Scenario>(2), s1, make_uid<Block>(1))
            .value_or(-1.0)
        == doctest::Approx(30.0));
  // TB generator ignores the scenario.
  CHECK(fn(sc, Uid {2}, make_uid<Scenario>(2), s1, make_uid<Block>(1))
            .value_or(-1.0)
        == doctest::Approx(1.0));
}
