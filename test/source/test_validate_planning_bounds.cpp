// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Load-time bound-consistency check: every check with scalar,
// inline and file-backed schedules, in the three modes.  Helpers carry a
// `vpb_` prefix so unity builds do not collide.

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/arrow_types.hpp>
#include <gtopt/json/json_options.hpp>
#include <gtopt/validate_planning.hpp>
#include <parquet/arrow/writer.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// 1 bus, two chronological stages of two 1-h blocks (block uids 1..4).
[[nodiscard]] Planning vpb_base()
{
  Planning p;
  p.system.bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };
  p.simulation.block_array = {
      {
          .uid = Uid {1},
          .duration = 1.0,
      },
      {
          .uid = Uid {2},
          .duration = 1.0,
      },
      {
          .uid = Uid {3},
          .duration = 1.0,
      },
      {
          .uid = Uid {4},
          .duration = 1.0,
      },
  };
  p.simulation.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = 2,
          .chronological = true,
      },
      {
          .uid = Uid {2},
          .first_block = 2,
          .count_block = 2,
          .chronological = true,
      },
  };
  return p;
}

[[nodiscard]] ValidationResult vpb_check(const Planning& p)
{
  ValidationResult r;
  check_bound_consistency(r, p);
  return r;
}

[[nodiscard]] std::size_t vpb_count(const std::vector<std::string>& v,
                                    std::initializer_list<std::string_view> n)
{
  return static_cast<std::size_t>(std::ranges::count_if(
      v,
      [&n](const std::string& s)
      {
        return std::ranges::all_of(
            n, [&s](std::string_view x) { return s.contains(x); });
      }));
}

[[nodiscard]] Generator vpb_gen(Uid uid, std::string name)
{
  Generator g;
  g.uid = uid;
  g.name = std::move(name);
  g.bus = Uid {1};
  return g;
}

[[nodiscard]] TBRealFieldSched vpb_tb(std::vector<std::vector<double>> v)
{
  return TBRealFieldSched {std::move(v)};
}

[[nodiscard]] ArrowArray vpb_i32(const std::vector<int32_t>& v)
{
  arrow::Int32Builder b;
  REQUIRE(b.AppendValues(v).ok());
  std::shared_ptr<arrow::Array> a;
  REQUIRE(b.Finish(&a).ok());
  return a;
}

[[nodiscard]] ArrowArray vpb_f64(const std::vector<double>& v)
{
  arrow::DoubleBuilder b;
  REQUIRE(b.AppendValues(v).ok());
  std::shared_ptr<arrow::Array> a;
  REQUIRE(b.Finish(&a).ok());
  return a;
}

/// Long `stage, block, uid, value` parquet at <dir>/<cls>/<field>.parquet.
void vpb_write(const std::filesystem::path& dir,
               std::string_view cls,
               std::string_view field,
               const std::vector<int32_t>& stage,
               const std::vector<int32_t>& block,
               const std::vector<int32_t>& uid,
               const std::vector<double>& value)
{
  const auto sub = dir / cls;
  std::filesystem::create_directories(sub);
  auto table = arrow::Table::Make(arrow::schema({
                                      arrow::field("stage", arrow::int32()),
                                      arrow::field("block", arrow::int32()),
                                      arrow::field("uid", arrow::int32()),
                                      arrow::field("value", arrow::float64()),
                                  }),
                                  {
                                      vpb_i32(stage),
                                      vpb_i32(block),
                                      vpb_i32(uid),
                                      vpb_f64(value),
                                  });
  const auto fname = (sub / field).string() + ".parquet";
  auto os = arrow::io::FileOutputStream::Open(fname);
  REQUIRE(os.ok());
  REQUIRE(parquet::arrow::WriteTable(
              *table, arrow::default_memory_pool(), os.ValueOrDie(), 1024)
              .ok());
  REQUIRE(os.ValueOrDie()->Close().ok());
}

[[nodiscard]] Planning vpb_with_dir(const std::filesystem::path& dir)
{
  auto p = vpb_base();
  p.options.input_directory = dir.string();
  p.options.input_format = DataFormat::parquet;
  return p;
}

}  // namespace

TEST_CASE("bound check - clean planning has no finding")  // NOLINT
{
  auto p = vpb_base();
  auto g = vpb_gen(Uid {1}, "g1");
  g.capacity = 100.0;
  g.pmin = 10.0;
  g.pmax = 80.0;
  p.system.generator_array = {g};
  const auto r = vpb_check(p);
  CHECK(r.errors.empty());
  CHECK(r.warnings.empty());
}

TEST_CASE("bound check - generator pmin above pmax")  // NOLINT
{
  SUBCASE("scalar pmin above scalar capacity: strict error")
  {
    auto p = vpb_base();
    auto g = vpb_gen(Uid {7}, "g_thermal_2");
    g.capacity = 25.0;
    g.pmin = 26.0;
    p.system.generator_array = {g};
    const auto r = vpb_check(p);
    REQUIRE_FALSE(r.ok());
    CHECK(vpb_count(r.errors,
                    {
                        "Generator 'g_thermal_2' (uid 7)",
                        "Generator.pmin > Generator.capacity",
                        "Generator.pmin 26 [scalar]",
                        "Generator.capacity 25 [scalar]",
                        "stage 1 block 1",
                        "4 block(s)",
                    })
          == 1);
    CHECK(vpb_count(r.errors, {"1 element bound inversion(s)"}) == 1);
  }

  SUBCASE("inline per-block pmax: only the inverted block")
  {
    auto p = vpb_base();
    auto g = vpb_gen(Uid {1}, "g1");
    g.pmin = 5.0;
    g.pmax = vpb_tb({{10.0, 10.0}, {10.0, 4.0}});
    p.system.generator_array = {g};
    const auto r = vpb_check(p);
    CHECK(vpb_count(
              r.errors,
              {"Generator.pmin > Generator.pmax", "stage 2 block 4", "inline"})
          == 1);
    CHECK(vpb_count(r.errors, {"block(s) in total"}) == 0);
  }

  SUBCASE("soft pmin (pmin_fcost > 0) is never an inversion")
  {
    auto p = vpb_base();
    auto g = vpb_gen(Uid {1}, "g1");
    g.pmin = 5.0;
    g.pmax = 0.0;
    g.pmin_fcost = 100.0;
    p.system.generator_array = {g};
    CHECK(vpb_check(p).ok());
  }

  SUBCASE("warn mode: same finding as a warning")
  {
    auto p = vpb_base();
    p.options.sanity_options.bound_check = BoundCheckMode::warn;
    auto g = vpb_gen(Uid {1}, "g1");
    g.pmin = 5.0;
    g.pmax = 1.0;
    p.system.generator_array = {g};
    const auto r = vpb_check(p);
    CHECK(r.ok());
    CHECK(vpb_count(r.warnings,
                    {"Generator 'g1'", "Generator.pmin > Generator.pmax"})
          == 1);
    CHECK(vpb_count(r.warnings, {"bound inversion(s)"}) == 1);
  }

  SUBCASE("off mode: nothing")
  {
    auto p = vpb_base();
    p.options.sanity_options.bound_check = BoundCheckMode::off;
    auto g = vpb_gen(Uid {1}, "g1");
    g.pmin = 5.0;
    g.pmax = 1.0;
    p.system.generator_array = {g};
    const auto r = vpb_check(p);
    CHECK(r.errors.empty());
    CHECK(r.warnings.empty());
  }

  SUBCASE("inactive generator and inactive stage are skipped")
  {
    auto p = vpb_base();
    auto g = vpb_gen(Uid {1}, "g1");
    g.pmin = 5.0;
    g.pmax = vpb_tb({{10.0, 10.0}, {1.0, 1.0}});
    g.active = Active {std::vector<IntBool> {1, 0}};
    p.system.generator_array = {g};
    CHECK(vpb_check(p).ok());

    g.active = Active {IntBool {0}};
    g.pmax = 1.0;
    p.system.generator_array = {g};
    CHECK(vpb_check(p).ok());

    g.active.reset();
    p.system.generator_array = {g};
    p.simulation.stage_array[0].active = false;
    p.simulation.stage_array[1].active = false;
    CHECK(vpb_check(p).ok());
  }

  SUBCASE("pmax above capacity is a warning only")
  {
    auto p = vpb_base();
    auto g = vpb_gen(Uid {1}, "g1");
    g.capacity = 240.0;
    g.pmax = 260.0;
    p.system.generator_array = {g};
    const auto r = vpb_check(p);
    CHECK(r.ok());
    CHECK(
        vpb_count(r.warnings, {"Generator.pmax above Generator.capacity", "g1"})
        == 1);
  }

  SUBCASE("expansion capacity is not a fixed bound")
  {
    auto p = vpb_base();
    auto g = vpb_gen(Uid {1}, "g1");
    g.capacity = 0.0;
    g.expcap = 50.0;
    g.expmod = 1.0;
    g.pmin = 10.0;
    p.system.generator_array = {g};
    CHECK(vpb_check(p).ok());
  }

  SUBCASE("max_lines caps the listed inversions")
  {
    auto p = vpb_base();
    p.options.sanity_options.bound_check_max_lines = 2;
    for (int i = 1; i <= 3; ++i) {
      auto g = vpb_gen(Uid {i}, std::format("g{}", i));
      g.pmin = 5.0;
      g.pmax = 1.0;
      p.system.generator_array.push_back(g);
    }
    const auto r = vpb_check(p);
    CHECK(vpb_count(r.errors, {"Generator.pmin > Generator.pmax"}) == 2);
    CHECK(vpb_count(r.errors, {"1 more inversion(s) not listed"}) == 1);
    CHECK(vpb_count(r.errors, {"3 element bound inversion(s)"}) == 1);
  }
}

TEST_CASE("bound check - file-backed generator schedules")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("vpb_gen_file");

  SUBCASE("out-of-service unit: pmin schedule against a zero pmax schedule")
  {
    // pmax: block 3 explicit 0, block 4 absent (sparse zero)
    vpb_write(dir,
              "Generator",
              "pmax",
              {1, 1, 2},
              {1, 2, 3},
              {3, 3, 3},
              {240.0, 240.0, 0.0});
    vpb_write(dir,
              "Generator",
              "pmin",
              {1, 1, 2, 2},
              {1, 2, 3, 4},
              {3, 3, 3, 3},
              {30.0, 30.0, 30.0, 30.0});
    auto p = vpb_with_dir(dir);
    auto g = vpb_gen(Uid {3}, "g_thermal_1");
    g.capacity = 240.0;
    g.pmin = FileSched {"pmin"};
    g.pmax = FileSched {"pmax"};
    p.system.generator_array = {g};
    const auto r = vpb_check(p);
    REQUIRE_FALSE(r.ok());
    CHECK(vpb_count(r.errors,
                    {
                        "Generator 'g_thermal_1' (uid 3)",
                        "Generator.pmin 30 [file Generator/pmin]",
                        "Generator.pmax 0 [file Generator/pmax]",
                        "stage 2 block 3",
                        "2 block(s) in total",
                    })
          == 1);
  }

  SUBCASE("uid override and class redirect")
  {
    vpb_write(dir, "Other", "cap", {1}, {1}, {9}, {2.0});
    auto p = vpb_with_dir(dir);
    auto g = vpb_gen(Uid {1}, "g1");
    g.pmin = 3.0;
    g.pmax = FileSched {"Other@cap#9"};
    p.system.generator_array = {g};
    const auto r = vpb_check(p);
    // block 1 = 2.0, blocks 2..4 sparse zero → all four inverted
    CHECK(vpb_count(r.errors, {"file Other/cap", "4 block(s) in total"}) == 1);
  }

  SUBCASE("missing file or uid leaves the bound unknown")
  {
    auto p = vpb_with_dir(dir);
    auto g = vpb_gen(Uid {1}, "g1");
    g.pmin = 3.0;
    g.pmax = FileSched {"no_such_table"};
    auto g2 = vpb_gen(Uid {2}, "g2");
    vpb_write(dir, "Generator", "pmax_other", {1}, {1}, {77}, {1.0});
    g2.pmin = 3.0;
    g2.pmax = FileSched {"pmax_other"};
    p.system.generator_array = {g, g2};
    const auto r = vpb_check(p);
    CHECK(r.ok());
    // The missing table is named, not silently skipped.
    CHECK(vpb_count(r.warnings,
                    {
                        "1 input table(s) not checked",
                        "Generator/no_such_table (cannot be read)",
                    })
          == 1);
  }

  SUBCASE("a scenario column does not hide the table")
  {
    const auto sub = dir / "Generator";
    std::filesystem::create_directories(sub);
    std::ofstream(sub / "pmax_scen.csv")
        << "scenario,stage,block,uid,value\n1,1,1,5,1.5\n1,1,2,5,9\n"
           "1,2,3,5,9\n1,2,4,5,9\n";
    std::ofstream(sub / "pmax_two.csv")
        << "scenario,stage,block,uid,value\n1,1,1,5,1.5\n2,1,1,5,9\n";
    auto p = vpb_with_dir(dir);
    p.options.input_format = DataFormat::csv;
    auto g = vpb_gen(Uid {5}, "g5");
    g.pmin = 2.0;
    g.pmax = FileSched {"pmax_scen"};
    p.system.generator_array = {g};
    const auto r = vpb_check(p);
    CHECK(vpb_count(r.errors, {"g5", "stage 1 block 1", "1.5"}) == 1);
    CHECK(r.warnings.empty());

    // Two scenarios in a field that has none: the LP build refuses it.
    p.system.generator_array[0].pmax = FileSched {"pmax_two"};
    const auto two = vpb_check(p);
    CHECK(two.ok());
    CHECK(vpb_count(two.warnings,
                    {"Generator/pmax_two", "more than one row for the same"})
          == 1);
  }

  SUBCASE("CSV table")
  {
    const auto sub = dir / "Generator";
    std::filesystem::create_directories(sub);
    {
      std::ofstream f(sub / "pmax_csv.csv");
      f << "stage,block,uid,value\n1,1,5,1.5\n1,2,5,9\n2,3,5,9\n2,4,5,9\n";
    }
    auto p = vpb_with_dir(dir);
    p.options.input_format = DataFormat::csv;
    auto g = vpb_gen(Uid {5}, "g5");
    g.pmin = 2.0;
    g.pmax = FileSched {"pmax_csv"};
    p.system.generator_array = {g};
    const auto r = vpb_check(p);
    CHECK(vpb_count(r.errors, {"g5", "stage 1 block 1", "1.5"}) == 1);
  }

  SUBCASE("non-integer or out-of-range uid cells are skipped, not cast")
  {
    // uid 5.5 used to truncate onto element 5 (and 3e9 / -3e9 were UB):
    // those rows must not bind to any element, so g5's pmax stays unknown.
    const auto sub = dir / "Generator";
    std::filesystem::create_directories(sub);
    {
      std::ofstream f(sub / "pmax_bad_uid.csv");
      f << "stage,block,uid,value\n1,1,5.5,1.5\n1,2,3e9,1.5\n"
           "2,3,-3e9,1.5\n";
    }
    auto p = vpb_with_dir(dir);
    p.options.input_format = DataFormat::csv;
    auto g = vpb_gen(Uid {5}, "g5");
    g.pmin = 2.0;
    g.pmax = FileSched {"pmax_bad_uid"};
    p.system.generator_array = {g};
    CHECK(vpb_check(p).ok());
  }
}

TEST_CASE("bound check - commitment")  // NOLINT
{
  auto p = vpb_base();
  auto g = vpb_gen(Uid {4}, "g_thermal_2");
  g.capacity = 25.0;
  p.system.generator_array = {g};
  Commitment c;
  c.uid = Uid {2};
  c.name = "uc_g_thermal_2";
  c.generator = Uid {4};
  c.pmin = 26.0;

  SUBCASE("must_run floor above capacity is an error")
  {
    c.must_run = true;
    c.initial_status = 1.0;
    c.initial_power = 27.0;
    p.system.commitment_array = {c};
    const auto r = vpb_check(p);
    REQUIRE_FALSE(r.ok());
    CHECK(
        vpb_count(r.errors,
                  {
                      "Commitment 'uc_g_thermal_2' (uid 2)",
                      "Commitment.pmin > effective Generator pmax (forced on)",
                      "Commitment.pmin 26 [scalar] > effective Generator pmax "
                      "25 of 'g_thermal_2' (Generator.capacity [scalar])",
                      "must_run",
                  })
        == 1);
    // initial_power above pmax, no ramp_down: a warning
    CHECK(vpb_count(
              r.warnings,
              {"Commitment.initial_power above effective Generator pmax", "27"})
          == 1);
  }

  SUBCASE("unforced floor above pmax: unit cannot start (warning)")
  {
    p.system.commitment_array = {c};
    const auto r = vpb_check(p);
    CHECK(r.ok());
    CHECK(vpb_count(r.warnings, {"cannot start", "uc_g_thermal_2"}) == 1);
  }

  SUBCASE("generator referenced by name")
  {
    c.generator = Name {"g_thermal_2"};
    c.must_run = true;
    p.system.commitment_array = {c};
    CHECK_FALSE(vpb_check(p).ok());
  }

  SUBCASE("fixed_status file pins the unit on in one block")
  {
    const auto dir = gtopt::test::unique_test_dir("vpb_fixed");
    vpb_write(dir, "Commitment", "fixed_status", {2}, {4}, {2}, {1.0});
    p.options.input_directory = dir.string();
    c.fixed_status = FileSched {"fixed_status"};
    p.system.commitment_array = {c};
    const auto r = vpb_check(p);
    CHECK(vpb_count(r.errors,
                    {"Commitment.pmin > effective Generator pmax (forced on)",
                     "stage 2 block 4",
                     "fixed_status file Commitment/fixed_status"})
          == 1);
  }

  SUBCASE("fixed_status 0 overrides must_run")
  {
    c.must_run = true;
    c.fixed_status = 0.0;
    p.system.commitment_array = {c};
    CHECK(vpb_check(p).ok());
  }

  SUBCASE("must_run with pmax = 0 and no floor is a warning")
  {
    auto g0 = vpb_gen(Uid {4}, "g_thermal_2");
    g0.pmax = 0.0;
    p.system.generator_array = {g0};
    c.pmin.reset();
    c.must_run = true;
    p.system.commitment_array = {c};
    const auto r = vpb_check(p);
    CHECK(r.ok());
    CHECK(vpb_count(r.warnings, {"forced on with Generator pmax = 0"}) == 1);
  }

  SUBCASE("initial_power negative is an error")
  {
    c.pmin = 1.0;
    c.initial_power = -3.0;
    p.system.commitment_array = {c};
    CHECK(vpb_count(vpb_check(p).errors, {"Commitment.initial_power < 0"})
          == 1);
  }

  SUBCASE("initial_power beyond ramp_down of a forced-on unit is an error")
  {
    c.pmin = 1.0;
    c.must_run = true;
    c.initial_status = 1.0;
    c.initial_power = 40.0;
    c.ramp_down = 5.0;
    p.system.commitment_array = {c};
    const auto r = vpb_check(p);
    CHECK(vpb_count(r.errors, {"beyond Commitment.ramp_down"}) == 1);

    c.ramp_down = 20.0;  // 40 - 20 <= 25: reachable
    p.system.commitment_array = {c};
    const auto r2 = vpb_check(p);
    CHECK(r2.ok());
    CHECK(vpb_count(r2.warnings,
                    {"Commitment.initial_power above effective Generator pmax"})
          == 1);
  }

  SUBCASE("Generator.pmin on a committed unit: hidden must-run warning")
  {
    auto g1 = vpb_gen(Uid {4}, "g_thermal_2");
    g1.capacity = 25.0;
    g1.pmin = 10.0;  // unconditional: forces u = 1
    p.system.generator_array = {g1};
    c.pmin = 5.0;  // conditional floor, consistent
    p.system.commitment_array = {c};
    const auto r = vpb_check(p);
    CHECK(r.ok());
    CHECK(vpb_count(r.warnings,
                    {"Generator.pmin forces the unit on (hidden must-run)",
                     "use Commitment.pmin for a conditional minimum",
                     "Generator.pmin 10 [scalar] of 'g_thermal_2'"})
          == 1);
    CHECK(vpb_count(r.warnings, {"Commitment.pmin >"}) == 0);
  }

  SUBCASE("Generator.pmin on a committed hydro unit: no warning")
  {
    auto g1 = vpb_gen(Uid {4}, "g_thermal_2");
    g1.capacity = 25.0;
    g1.pmin = 10.0;  // hydro: minimum downstream flow, legitimate
    p.system.generator_array = {g1};
    Turbine tb;
    tb.uid = Uid {1};
    tb.name = "t1";
    tb.generator = Uid {4};
    p.system.turbine_array = {tb};
    c.pmin = 5.0;
    p.system.commitment_array = {c};
    const auto r = vpb_check(p);
    CHECK(r.ok());
    CHECK(vpb_count(r.warnings, {"hidden must-run"}) == 0);

    g1.pmin = 30.0;  // still an error above the effective pmax
    p.system.generator_array = {g1};
    CHECK(
        vpb_count(vpb_check(p).errors, {"Generator.pmin > Generator.capacity"})
        == 1);
  }

  SUBCASE("Generator.pmin on a block the commitment fixes off is an error")
  {
    auto g1 = vpb_gen(Uid {4}, "g_thermal_2");
    g1.capacity = 25.0;
    g1.pmin = 10.0;
    p.system.generator_array = {g1};
    c.pmin.reset();
    c.fixed_status = vpb_tb({{1.0, 0.0}, {-1.0, -1.0}});
    p.system.commitment_array = {c};
    const auto r = vpb_check(p);
    CHECK(vpb_count(r.errors,
                    {"Generator.pmin > 0 while the commitment is fixed off",
                     "stage 1 block 2",
                     "Commitment.fixed_status 0 [inline]"})
          == 1);
    // the other blocks (pinned on / free) only carry the warning
    CHECK(vpb_count(r.warnings, {"hidden must-run", "3 block(s)"}) == 1);
  }

  SUBCASE("Generator.pmin and Commitment.pmin are reported separately")
  {
    auto g1 = vpb_gen(Uid {4}, "g_thermal_2");
    g1.capacity = 25.0;
    g1.pmin = 30.0;  // Generator.pmin > Generator.capacity
    p.system.generator_array = {g1};
    c.pmin = 26.0;
    c.must_run = true;
    p.system.commitment_array = {c};
    const auto r = vpb_check(p);
    CHECK(vpb_count(r.errors,
                    {"Generator 'g_thermal_2'",
                     "Generator.pmin > Generator.capacity",
                     "Generator.pmin 30 [scalar]"})
          == 1);
    CHECK(vpb_count(r.errors,
                    {"Commitment 'uc_g_thermal_2'",
                     "Commitment.pmin > effective Generator pmax (forced on)",
                     "Commitment.pmin 26 [scalar]"})
          == 1);
  }

  SUBCASE("block-1 floor out of ramp reach is a warning")
  {
    c.pmin = 20.0;
    c.must_run = true;
    c.initial_status = 1.0;
    c.initial_power = 5.0;
    c.ramp_up = 3.0;
    p.system.commitment_array = {c};
    const auto r = vpb_check(p);
    CHECK(r.ok());
    CHECK(vpb_count(r.warnings,
                    {"out of Commitment.ramp_up reach",
                     "20 > Commitment.initial_power 5"})
          == 1);
  }
}

TEST_CASE("bound check - demand, line, waterway, reserve")  // NOLINT
{
  auto p = vpb_base();

  SUBCASE("demand lmin above lmax; zero lmax ignored")
  {
    Demand d;
    d.uid = Uid {1};
    d.name = "d1";
    d.bus = Uid {1};
    d.lmax = vpb_tb({{10.0, 0.0}, {10.0, 10.0}});
    d.lmin = 12.0;
    p.system.demand_array = {d};
    const auto r = vpb_check(p);
    CHECK(vpb_count(r.errors,
                    {"Demand 'd1'", "Demand.lmin > Demand.lmax", "3 block(s)"})
          == 1);
  }

  SUBCASE("line direction pair and signed min/max pairs")
  {
    Line l;
    l.uid = Uid {1};
    l.name = "l1";
    l.bus_a = Uid {1};
    l.bus_b = Uid {1};
    l.tmax_ab = 10.0;
    l.tmax_ba = -20.0;  // flow >= 20 but <= 10
    l.min_flow = 5.0;
    l.max_flow = 3.0;
    p.system.line_array = {l};
    const auto r = vpb_check(p);
    CHECK(vpb_count(r.errors, {"Line 'l1'", "-Line.tmax_ba > Line.tmax_ab"})
          == 1);
    CHECK(vpb_count(r.errors, {"Line.min_flow > Line.max_flow"}) == 1);

    l.in_service = TBIntBoolFieldSched {IntBool {0}};
    p.system.line_array = {l};
    CHECK(vpb_check(p).ok());
  }

  SUBCASE("waterway hard and soft fmin")
  {
    Waterway w;
    w.uid = Uid {1};
    w.name = "w1";
    w.fmin = 10.0;
    w.capacity = 8.0;
    p.system.waterway_array = {w};
    CHECK(vpb_count(vpb_check(p).errors,
                    {"Waterway 'w1'", "Waterway.fmin > Waterway.capacity"})
          == 1);
    w.fmin_fcost = 50.0;
    p.system.waterway_array = {w};
    CHECK(vpb_check(p).ok());
  }

  SUBCASE("reserve provision urmin above urmax")
  {
    ReserveProvision rp;
    rp.uid = Uid {1};
    rp.name = "rp1";
    rp.urmin = 10.0;
    rp.urmax = 5.0;
    rp.drmin = 1.0;
    rp.drmax = 5.0;
    p.system.reserve_provision_array = {rp};
    const auto r = vpb_check(p);
    CHECK(vpb_count(r.errors,
                    {"ReserveProvision 'rp1'",
                     "ReserveProvision.urmin > ReserveProvision.urmax"})
          == 1);
    CHECK(vpb_count(r.errors, {"drmin"}) == 0);
  }
}

TEST_CASE("bound check - storage")  // NOLINT
{
  auto p = vpb_base();

  SUBCASE("reservoir emin / eini / efin / fmin")
  {
    Reservoir res;
    res.uid = Uid {1};
    res.name = "r1";
    res.capacity = 100.0;
    res.emin = vpb_tb({{10.0, 10.0}, {10.0, 120.0}});
    res.eini = 150.0;
    res.efin = 110.0;
    res.fmin = 5.0;
    res.fmax = 1.0;
    p.system.reservoir_array = {res};
    const auto r = vpb_check(p);
    CHECK(vpb_count(r.errors,
                    {"Reservoir 'r1'", "Reservoir.emin > Reservoir.capacity"})
          == 1);
    CHECK(vpb_count(r.warnings, {"Reservoir.eini > Reservoir.capacity"}) == 1);
    CHECK(vpb_count(r.errors,
                    {"Reservoir.efin > Reservoir.capacity", "stage 2 block 4"})
          == 1);
    CHECK(vpb_count(r.errors, {"Reservoir.fmin > Reservoir.fmax"}) == 1);

    res.efin_cost = 1000.0;  // soft efin
    res.eini = 5.0;  // below emin: warning
    p.system.reservoir_array = {res};
    const auto r2 = vpb_check(p);
    CHECK(vpb_count(r2.errors, {"Reservoir.efin >"}) == 0);
    CHECK(vpb_count(r2.warnings, {"soft efin"}) == 1);
    CHECK(vpb_count(r2.warnings, {"Reservoir.eini < Reservoir.emin"}) == 1);
  }

  SUBCASE("battery power and energy pairs")
  {
    Battery bat;
    bat.uid = Uid {3};
    bat.name = "bess";
    bat.capacity = 50.0;
    bat.emin = 60.0;
    bat.pmin_charge = 4.0;
    bat.pmax_charge = 2.0;
    bat.pmin_discharge = 1.0;
    bat.pmax_discharge = 2.0;
    p.system.battery_array = {bat};
    const auto r = vpb_check(p);
    CHECK(
        vpb_count(r.errors,
                  {"Battery 'bess' (uid 3)", "Battery.emin > Battery.capacity"})
        == 1);
    CHECK(vpb_count(r.errors, {"Battery.pmin_charge > Battery.pmax_charge"})
          == 1);
    CHECK(vpb_count(r.errors, {"pmin_discharge"}) == 0);

    bat.expcap = 10.0;  // expandable energy capacity: not a fixed bound
    bat.pmin_charge.reset();
    p.system.battery_array = {bat};
    CHECK(vpb_check(p).ok());
  }
}

TEST_CASE("bound check - sanity_options JSON and merge")  // NOLINT
{
  using daw::json::from_json;
  const auto opts = from_json<PlanningOptions>(
      R"({"sanity_options": {"bound_check": "warn",
          "bound_check_max_lines": 7}})");
  CHECK(opts.sanity_options.effective_bound_check() == BoundCheckMode::warn);
  CHECK(opts.sanity_options.effective_bound_check_max_lines() == 7);

  const auto dflt = from_json<PlanningOptions>(R"({})");
  CHECK(dflt.sanity_options.effective_bound_check() == BoundCheckMode::strict);
  CHECK(dflt.sanity_options.effective_bound_check_max_lines() == 20);

  CHECK_THROWS((void)from_json<PlanningOptions>(
      R"({"sanity_options": {"bound_check": "strikt"}})"));

  SanityOptions a;
  SanityOptions b;
  b.bound_check = BoundCheckMode::off;
  a.merge(b);
  CHECK(a.effective_bound_check() == BoundCheckMode::off);

  const auto json = daw::json::to_json(opts);
  CHECK(json.contains(R"("bound_check":"warn")"));
}

TEST_CASE("bound check - negative pmax")  // NOLINT
{
  auto p = vpb_base();
  auto g = vpb_gen(Uid {1}, "g1");
  g.pmax = vpb_tb({{10.0, 0.0}, {-5.0, 10.0}});
  p.system.generator_array = {g};
  const auto r = vpb_check(p);
  CHECK(vpb_count(r.errors,
                  {"Generator 'g1'", "Generator.pmax -5 MW", "stage 2 block 3"})
        == 1);

  SUBCASE("zero and rounding are fine")
  {
    p.system.generator_array[0].pmax = vpb_tb({{0.0, -1e-9}, {0.0, 0.0}});
    CHECK(vpb_check(p).ok());
  }
  SUBCASE("inactive unit")
  {
    p.system.generator_array[0].active = False;
    CHECK(vpb_check(p).ok());
  }
}

TEST_CASE("bound check - battery close above emax")  // NOLINT
{
  // eini 40 MWh is carried to the end of every stage; emax is 0 in stage 2
  // (the battery retires).  No charge limit is given.
  const auto dir = gtopt::test::unique_test_dir("vpb_close_emax");
  vpb_write(dir,
            "Battery",
            "emax",
            {1, 1, 2, 2},
            {1, 2, 3, 4},
            {7, 7, 7, 7},
            {100.0, 100.0, 0.0, 0.0});
  const auto check = [&dir](bool from_file, const auto& change)
  {
    auto p = vpb_with_dir(dir);
    Battery bat;
    bat.uid = Uid {7};
    bat.name = "bess";
    bat.bus = Uid {1};
    bat.eini = 40.0;
    if (from_file) {
      bat.emax = FileSched {"emax"};
    } else {
      bat.emax = vpb_tb({{100.0, 100.0}, {0.0, 0.0}});
    }
    change(bat);
    p.system.battery_array = {bat};
    return vpb_check(p);
  };

  // The same verdict for inline and table data.
  for (const bool from_file : {false, true}) {
    CAPTURE(from_file);
    const auto bad = check(from_file, [](Battery&) {});
    CHECK(vpb_count(bad.errors,
                    {
                        "Battery 'bess' (uid 7)",
                        "storage_close efin == eini above Battery.emax",
                        "Battery.eini 40 MWh",
                        "stage 2",
                    })
          == 1);
    CHECK(check(from_file, [](Battery& b) { b.active = False; }).ok());
    CHECK(check(from_file,
                [](Battery& b) { b.active = std::vector<IntBool> {1, 0}; })
              .ok());
    CHECK(check(from_file,
                [](Battery& b)
                { b.cycle_close = CycleCloseSched {Name {"le"}}; })
              .ok());
    CHECK(check(from_file, [](Battery& b) { b.eini = 0.0; }).ok());
  }
}

TEST_CASE("bound check - unchargeable battery close")  // NOLINT
{
  // Daily-cycle battery (default: no state variable, efin == eini every
  // stage) starting at eini 40 that cannot charge in stage 1.
  const auto make = []
  {
    auto p = vpb_base();
    Battery bat;
    bat.uid = Uid {7};
    bat.name = "BAT_CHACA";
    bat.bus = Uid {1};
    bat.emax = 100.0;
    bat.eini = 40.0;
    bat.pmax_charge = vpb_tb({{0.0, 0.0}, {5.0, 5.0}});
    bat.pmax_discharge = 5.0;
    p.system.battery_array = {bat};
    return p;
  };
  const std::initializer_list<std::string_view> finding {
      "Battery 'BAT_CHACA' (uid 7)",
      "storage_close efin == eini infeasible at stage 1",
      "Battery.eini 40",
      "model_options.battery_annual_standing_loss (default) 0.24",
      std::string_view {"no charging capability (Battery.pmax_charge "
                        "[inline] = 0) on all 2 block(s) of stage 1"},
  };

  SUBCASE("strict: an error naming battery, stage, eini, loss and fields")
  {
    const auto p = make();
    const auto r = vpb_check(p);
    CHECK_FALSE(r.ok());
    CHECK(vpb_count(r.errors, finding) == 1);
    CHECK(vpb_count(r.errors, {"at stage 2"}) == 0);  // stage 2 can charge
  }

  SUBCASE("warn: the same finding as a warning")
  {
    auto p = make();
    p.options.sanity_options.bound_check = BoundCheckMode::warn;
    const auto r = vpb_check(p);
    CHECK(r.ok());
    CHECK(vpb_count(r.warnings, finding) == 1);
  }

  SUBCASE("auto_relax_unchargeable_close relaxes it: no finding")
  {
    auto p = make();
    p.options.model_options.auto_relax_unchargeable_close = true;
    const auto r = vpb_check(p);
    CHECK(r.ok());
    CHECK(vpb_count(r.warnings, {"storage_close"}) == 0);
  }

  SUBCASE("explicit cycle_close le / none: no finding")
  {
    for (const auto* name : {"le", "none"}) {
      auto p = make();
      p.system.battery_array[0].cycle_close =
          CycleCloseSched {std::vector<Name> {name}};
      CHECK(vpb_check(p).ok());
    }
  }

  SUBCASE("explicit cycle_close equal beats auto relax")
  {
    auto p = make();
    p.options.model_options.auto_relax_unchargeable_close = true;
    p.system.battery_array[0].cycle_close = CycleCloseSched {Name {"equal"}};
    const auto r = vpb_check(p);
    CHECK(vpb_count(r.errors, {"storage_close efin == eini", "stage 1"}) == 1);
  }

  SUBCASE("no finding without a loss, without eini, or with charging")
  {
    auto p = make();
    p.system.battery_array[0].annual_standing_loss = 0.0;
    CHECK(vpb_check(p).ok());

    p = make();
    p.options.model_options.battery_annual_standing_loss = 0.0;
    CHECK(vpb_check(p).ok());

    p = make();
    p.system.battery_array[0].eini = 0.0;
    CHECK(vpb_check(p).ok());

    p = make();
    p.system.battery_array[0].pmax_charge = vpb_tb({{0.0, 1.0}, {5.0, 5.0}});
    CHECK(vpb_check(p).ok());

    p = make();
    p.system.battery_array[0].pmax_charge.reset();  // unlimited charge
    CHECK(vpb_check(p).ok());
  }

  SUBCASE("explicit standing loss is named with its source")
  {
    auto p = make();
    p.system.battery_array[0].annual_standing_loss = 0.2;
    const auto r = vpb_check(p);
    CHECK(vpb_count(r.errors, {"Battery.annual_standing_loss [scalar] 0.2"})
          == 1);
  }

  SUBCASE("state battery: no close row, no finding")
  {
    auto p = make();
    p.system.battery_array[0].daily_cycle = false;
    p.system.battery_array[0].use_state_variable = true;
    CHECK(vpb_check(p).ok());
  }

  SUBCASE("later stage after a relaxed stage is not pinned at eini")
  {
    auto p = make();
    // Stage 1 can charge but is relaxed (le); stage 2 cannot charge.
    p.system.battery_array[0].pmax_charge = vpb_tb({{5.0, 5.0}, {0.0, 0.0}});
    p.system.battery_array[0].cycle_close =
        CycleCloseSched {std::vector<Name> {"le"}};
    CHECK(vpb_check(p).ok());

    // With the default equal close in stage 1, stage 2 starts at eini.
    p.system.battery_array[0].cycle_close.reset();
    CHECK(vpb_count(vpb_check(p).errors, {"infeasible at stage 2"}) == 1);
  }

  SUBCASE("stages after the first phase start free: no finding")
  {
    auto p = make();
    p.system.battery_array[0].pmax_charge = vpb_tb({{5.0, 5.0}, {0.0, 0.0}});
    p.simulation.phase_array = {
        {
            .uid = Uid {1},
            .first_stage = 0,
            .count_stage = 1,
        },
        {
            .uid = Uid {2},
            .first_stage = 1,
            .count_stage = 1,
        },
    };
    CHECK(vpb_check(p).ok());
  }
}

TEST_CASE(
    "bound check - unchargeable close: charge source and full "
    "start")  // NOLINT
{
  // Battery with pmax_charge 340 coupled to plant CRISTALES_FV, which is
  // off in stage 1 (pmax 0): it cannot charge there.
  const auto make = [](std::string expr)
  {
    auto p = vpb_base();
    auto g = vpb_gen(Uid {5}, "CRISTALES_FV");
    g.pmax = vpb_tb({{0.0, 0.0}, {50.0, 50.0}});
    p.system.generator_array = {g};
    Battery bat;
    bat.uid = Uid {8};
    bat.name = "BAT_CRISTALES_FV";
    bat.bus = Uid {1};
    bat.emax = 500.0;
    bat.eini = 100.0;
    bat.pmax_charge = 340.0;
    bat.pmax_discharge = 340.0;
    p.system.battery_array = {bat};
    if (!expr.empty()) {
      p.system.user_constraint_array = {
          UserConstraint {
              .uid = Uid {1},
              .name = "BAT_CRISTALES_FV_charge_source",
              .expression = std::move(expr),
          },
      };
    }
    return p;
  };
  const std::string plp_expr =
      "demand('BAT_CRISTALES_FV_dem').load - "
      "generator('CRISTALES_FV').generation <= 0";

  SUBCASE("plp2gtopt charge_source user constraint")
  {
    const auto r = vpb_check(make(plp_expr));
    CHECK(vpb_count(r.errors,
                    {"Battery 'BAT_CRISTALES_FV'",
                     "infeasible at stage 1",
                     "charge source Generator 'CRISTALES_FV' pmax [inline]"})
          == 1);
    CHECK(vpb_count(r.errors, {"at stage 2"}) == 0);
  }
  SUBCASE("coupling limited to other blocks: no finding")
  {
    CHECK(vpb_check(make(plp_expr + ", for(block in {3, 4})")).ok());
  }
  SUBCASE("plexos2gtopt form")
  {
    const auto r = vpb_check(make(
        R"(1 * battery("BAT_CRISTALES_FV").charge - 1 * generator("CRISTALES_FV").generation <= 0)"));
    CHECK(vpb_count(r.errors, {"charge source Generator 'CRISTALES_FV'"}) == 1);
  }
  SUBCASE("source_generator")
  {
    auto p = make({});
    p.system.battery_array[0].source_generator = Name {"CRISTALES_FV"};
    CHECK(vpb_count(vpb_check(p).errors, {"infeasible at stage 1"}) == 1);
  }
  SUBCASE("no coupling: pmax_charge 340 can charge")
  {
    CHECK(vpb_check(make({})).ok());
  }
  SUBCASE("auto relax covers it")
  {
    auto p = make(plp_expr);
    p.options.model_options.auto_relax_unchargeable_close = true;
    CHECK(vpb_check(p).ok());
  }

  // Full start: eini == emax, no charge capability in the last block.
  const auto full = [](double eini)
  {
    auto p = vpb_base();
    Battery bat;
    bat.uid = Uid {9};
    bat.name = "BAT_DESIERTO_DE_ATACAMA_FV";
    bat.bus = Uid {1};
    bat.emax = 234.6;
    bat.eini = eini;
    bat.pmax_charge = vpb_tb({{5.0, 0.0}, {5.0, 5.0}});
    bat.pmax_discharge = 5.0;
    p.system.battery_array = {bat};
    return p;
  };
  SUBCASE("full start: error naming the emax")
  {
    const auto r = vpb_check(full(234.6));
    CHECK(vpb_count(r.errors,
                    {"Battery 'BAT_DESIERTO_DE_ATACAMA_FV'",
                     "infeasible at stage 1",
                     "full start",
                     "last 1 block(s) of stage 1",
                     "above Battery.emax [scalar] 234.6"})
          == 1);
  }
  SUBCASE("full start below the threshold: no finding")
  {
    CHECK(vpb_check(full(200.0)).ok());
  }
  SUBCASE("full start relaxed by le or auto")
  {
    auto p = full(234.6);
    p.system.battery_array[0].cycle_close = CycleCloseSched {Name {"le"}};
    CHECK(vpb_check(p).ok());
    p = full(234.6);
    p.options.model_options.auto_relax_unchargeable_close = true;
    CHECK(vpb_check(p).ok());
  }
}
