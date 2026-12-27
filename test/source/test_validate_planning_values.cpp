// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Load-time value checks (`check_input_values`): impossible data, negative
// costs and an input price below zero, inline and from tables.  Helpers
// carry a `vpv_` prefix so unity builds do not collide.

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/validate_planning.hpp>
#include <gtopt/validation/input_schedules.hpp>
#include <gtopt/validation/input_values.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// Two buses, one line with losses, a thermal unit, a load, a battery and
/// one stage of two blocks: no finding.
[[nodiscard]] Planning vpv_base()
{
  Planning p;
  p.options.input_format = DataFormat::csv;
  p.simulation.block_array = {
      {
          .uid = Uid {1},
          .duration = 1.0,
      },
      {
          .uid = Uid {2},
          .duration = 1.0,
      },
  };
  p.simulation.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = 2,
      },
  };
  p.system.bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
      {
          .uid = Uid {2},
          .name = "b2",
      },
  };
  Generator g;
  g.uid = Uid {1};
  g.name = "g1";
  g.bus = Uid {1};
  g.pmax = 100.0;
  g.gcost = 50.0;
  p.system.generator_array = {g};
  Demand d;
  d.uid = Uid {1};
  d.name = "d1";
  d.bus = Uid {2};
  d.lmax = 40.0;
  p.system.demand_array = {d};
  Line l;
  l.uid = Uid {1};
  l.name = "l1";
  l.bus_a = Uid {1};
  l.bus_b = Uid {2};
  l.voltage = 220.0;
  l.reactance = 40.0;
  l.resistance = 4.0;
  l.tmax_ab = 200.0;
  l.tmax_ba = 200.0;
  l.line_losses_mode = "piecewise";
  p.system.line_array = {l};
  Battery b;
  b.uid = Uid {1};
  b.name = "bess";
  b.bus = Uid {2};
  b.emax = 100.0;
  b.input_efficiency = 0.9;
  b.output_efficiency = 0.9;
  p.system.battery_array = {b};
  return p;
}

[[nodiscard]] ValidationResult vpv_check(const Planning& p)
{
  ValidationResult r;
  input_sched::Resolver res(p);
  check_input_values(r, p, res);
  return r;
}

[[nodiscard]] std::size_t vpv_count(const std::vector<std::string>& v,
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

/// CSV `stage,block,uid,value` for uid 1, blocks 1 and 2 of stage 1.
void vpv_table(const std::filesystem::path& dir,
               std::string_view cls,
               const std::string& field,
               double first,
               double second)
{
  const auto sub = dir / cls;
  std::filesystem::create_directories(sub);
  std::ofstream(sub / (field + ".csv"))
      << "stage,block,uid,value\n1,1,1," << first << "\n1,2,1," << second
      << '\n';
}

}  // namespace

TEST_CASE("input values - a normal case has no finding")  // NOLINT
{
  const auto r = vpv_check(vpv_base());
  CHECK(r.errors.empty());
  CHECK(r.warnings.empty());
}

TEST_CASE("input values - impossible fractions are errors")  // NOLINT
{
  SUBCASE("battery efficiency in percent, and above one")
  {
    auto p = vpv_base();
    p.system.battery_array[0].input_efficiency = 95.0;
    p.system.battery_array[0].output_efficiency = 1.2;
    const auto r = vpv_check(p);
    CHECK(vpv_count(r.errors,
                    {
                        "2 battery efficiency value(s) outside [0, 1]",
                        "Battery 'bess' input_efficiency = 95",
                        "output_efficiency = 1.2",
                    })
          == 1);
    // Data errors do not depend on the advisory warnings.
    p.options.sanity_options.enable = false;
    CHECK_FALSE(vpv_check(p).ok());
    // An inactive battery is not used.
    p.system.battery_array[0].active = False;
    CHECK(vpv_check(p).ok());
  }

  SUBCASE("efficiency of exactly one, or one up to rounding")
  {
    auto p = vpv_base();
    p.system.battery_array[0].input_efficiency = 1.0;
    p.system.battery_array[0].output_efficiency = 1.0 + 1e-12;
    CHECK(vpv_check(p).ok());
  }

  SUBCASE("loss factor")
  {
    auto p = vpv_base();
    p.system.line_array[0].lossfactor = 1.5;
    p.system.demand_array[0].lossfactor = -0.1;
    const auto r = vpv_check(p);
    CHECK(vpv_count(r.errors,
                    {
                        "2 loss factor(s) outside [0, 1)",
                        "Line 'l1' lossfactor = 1.5",
                        "Demand 'd1' lossfactor = -0.1",
                    })
          == 1);
    p.system.line_array[0].lossfactor = 0.0;
    p.system.demand_array[0].lossfactor = 0.03;
    CHECK(vpv_check(p).ok());
  }

  SUBCASE("from a table")
  {
    const auto dir = gtopt::test::unique_test_dir("vpv_eff");
    vpv_table(dir, "Battery", "input_efficiency", 0.9, 5.35);
    auto p = vpv_base();
    p.options.input_directory = dir.string();
    p.system.battery_array[0].input_efficiency = FileSched {"input_efficiency"};
    CHECK(vpv_count(vpv_check(p).errors, {"'bess' input_efficiency = 5.35"})
          == 1);
  }
}

TEST_CASE("input values - suspicious data are warnings")  // NOLINT
{
  auto p = vpv_base();
  p.system.battery_array.clear();
  p.system.line_array[0].line_losses_mode = "none";
  p.system.generator_array[0].gcost = -7.0;
  p.system.line_array[0].tcost = -0.5;
  p.system.line_array[0].resistance = -2.0;
  p.system.line_array[0].bus_b = Name {"b1"};  // bus 1, by name
  p.system.demand_array[0].lmax = -5.0;
  const auto r = vpv_check(p);
  CHECK(r.ok());
  CHECK(vpv_count(r.warnings,
                  {
                      "2 negative cost(s)",
                      "Generator 'g1' gcost = -7 $/MWh",
                      "Line 'l1' tcost = -0.5 $/MWh",
                  })
        == 1);
  CHECK(vpv_count(r.warnings, {"both ends at the same bus", "Line 'l1'"}) == 1);
  CHECK(vpv_count(r.warnings, {"negative resistance", "Line 'l1' R = -2"})
        == 1);
  CHECK(vpv_count(r.warnings, {"negative lmax", "Demand 'd1' lmax = -5 MW"})
        == 1);
  CHECK(r.warnings.size() == 4);

  p.options.sanity_options.enable = false;
  CHECK(vpv_check(p).warnings.empty());
}

TEST_CASE("input values - negative gcost on top of a fuel cost")  // NOLINT
{
  auto p = vpv_base();
  p.system.battery_array.clear();
  p.system.line_array[0].line_losses_mode = "none";
  p.system.generator_array[0].gcost = -2.24;
  p.system.generator_array[0].fuel = Name {"gas"};
  p.system.generator_array[0].heat_rate = 0.25;
  Fuel fuel;
  fuel.uid = Uid {1};
  fuel.name = "gas";
  fuel.price = 512.0;
  p.system.fuel_array = {fuel};
  // 0.25 x 512 - 2.24 = 125.76 $/MWh: nobody is paid.
  CHECK(vpv_check(p).warnings.empty());

  p.system.fuel_array[0].price = 4.0;  // 0.25 x 4 - 2.24 = -1.24 $/MWh
  CHECK(vpv_count(vpv_check(p).warnings,
                  {"negative cost(s)", "Generator 'g1' gcost = -2.24 $/MWh"})
        == 1);

  // Fuel cost unknown: the negative adder is all there is.
  p.system.generator_array[0].heat_rate.reset();
  CHECK(vpv_count(vpv_check(p).warnings, {"negative cost(s)"}) == 1);
}

TEST_CASE("input values - table profiles and pmin")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("vpv_tables");
  vpv_table(dir, "GeneratorProfile", "profile", 0.4, 85.0);
  vpv_table(dir, "Generator", "pmin", -30.0, 0.0);
  auto p = vpv_base();
  p.options.input_directory = dir.string();
  GeneratorProfile gp;
  gp.uid = Uid {1};
  gp.name = "solar";
  gp.generator = Uid {1};
  gp.profile = FileSched {"profile"};
  p.system.generator_profile_array = {gp};
  p.system.generator_array[0].pmin = FileSched {"pmin"};
  const auto r = vpv_check(p);
  CHECK(r.ok());
  CHECK(
      vpv_count(r.warnings,
                {"outside [0, 1]", "GeneratorProfile 'solar' range [0.4, 85]"})
      == 1);
  CHECK(vpv_count(r.warnings, {"negative pmin", "Generator 'g1' pmin = -30 MW"})
        == 1);

  // The table of a CapacityProfile is in the folder of its owner's class.
  p.system.generator_profile_array.clear();
  CapacityProfile cp;
  cp.uid = Uid {1};
  cp.name = "wind";
  cp.owner_kind = ProfileOwnerKind::Generator;
  cp.owner = Uid {1};
  cp.profile = FileSched {"profile"};
  p.system.capacity_profile_array = {cp};
  ValidationResult all;
  check_input_data(all, p);
  CHECK(vpv_count(all.warnings,
                  {"outside [0, 1]", "GeneratorProfile 'wind' range [0.4, 85]"})
        == 1);
  CHECK(vpv_count(all.warnings, {"not checked"}) == 0);

  // Good tables; the inline values are left to `validate_planning`.
  vpv_table(dir, "GeneratorProfile", "profile", 0.4, 0.85);
  p.system.generator_array[0].pmin = -30.0;
  CHECK(vpv_check(p).warnings.empty());
}

TEST_CASE("input values - price source against loss cost")  // NOLINT
{
  auto p = vpv_base();
  p.system.generator_array[0].gcost = -20.0;
  const std::initializer_list<std::string_view> both {
      "1 input price(s) below 0",
      "Generator 'g1' at -20 $/MWh",
      "1 line(s) ('l1'; needs loss_thermal_cost >= 20 $/MWh)",
      // 20 (1 - 0.81) / (1 + 0.81)
      "1 battery(ies) ('bess'; needs battery_cost_eps >= 2.099 $/MWh)",
      "Not covered: negative prices from the angular coupling",
      "must-run surplus",
  };

  SUBCASE("lines and batteries are exposed")
  {
    CHECK(vpv_count(vpv_check(p).warnings, both) == 1);
  }

  SUBCASE("the costs of the message silence it")
  {
    p.system.line_array[0].loss_thermal_cost = 20.0;
    p.options.model_options.battery_cost_eps = 2.1;
    CHECK(vpv_count(vpv_check(p).warnings, {"fictitious losses"}) == 0);
  }

  SUBCASE("one bus has no line losses; a perfect battery has no loss")
  {
    p.options.model_options.use_single_bus = true;
    p.system.battery_array[0].input_efficiency = 1.0;
    p.system.battery_array[0].output_efficiency = 1.0;
    CHECK(vpv_count(vpv_check(p).warnings, {"fictitious losses"}) == 0);
  }

  SUBCASE("a fuel with a negative price")
  {
    p.system.generator_array[0].gcost = 2.0;
    p.system.generator_array[0].fuel = Uid {1};
    p.system.generator_array[0].heat_rate = 10.0;
    Fuel f;
    f.uid = Uid {1};
    f.name = "waste";
    f.price = -3.0;
    p.system.fuel_array = {f};
    CHECK(vpv_count(vpv_check(p).warnings,
                    {"fictitious losses", "Generator 'g1' at -28 $/MWh"})
          == 1);
  }

  SUBCASE("the flare of an LNG terminal, less the cost of the plant")
  {
    LngTerminal t;
    t.uid = Uid {1};
    t.name = "gnl";
    t.gas_node = Uid {1};
    t.surplus_mode = "flare";
    t.flare_cost = 5.0;  // $/km3 of gas
    t.regas_factor = 0.6;  // km3 of gas / m3 of LNG
    t.generators = {
        {
            .generator = Uid {1},
            .heat_rate = 0.5,
        },
    };
    p.system.lng_terminal_array = {t};
    p.system.generator_array[0].gcost = 0.0;
    CHECK(vpv_count(vpv_check(p).warnings,
                    {"LngTerminal 'gnl' gas flare at -1.5 $/MWh"})
          == 1);
    p.system.generator_array[0].gcost = 3.0;
    CHECK(vpv_check(p).warnings.empty());
  }

  SUBCASE("a price of zero is no source")
  {
    p.system.generator_array[0].gcost = 0.0;
    CHECK(vpv_check(p).warnings.empty());
  }
}

TEST_CASE("input data check reads bounds and values once")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("vpv_data");
  vpv_table(dir, "Generator", "pmin", 150.0, 0.0);
  auto p = vpv_base();
  p.options.input_directory = dir.string();
  p.system.generator_array[0].pmin = FileSched {"pmin"};
  p.system.battery_array[0].input_efficiency = 1.5;
  ValidationResult r;
  CHECK(check_input_data(r, p) == 1);
  CHECK(vpv_count(r.errors, {"Generator.pmin > Generator.pmax"}) == 1);
  CHECK(vpv_count(r.errors, {"battery efficiency"}) == 1);

  input_sched::Resolver res(p);
  const auto ext =
      res.extrema("Generator", Uid {1}, p.system.generator_array[0].pmin);
  REQUIRE(ext.has_value());
  CHECK(ext.value_or(input_sched::Extrema {}).max == doctest::Approx(150.0));
  CHECK(res.extrema("Generator", Uid {2}, p.system.generator_array[0].pmin)
        == std::nullopt);
  CHECK(res.tables_read() == 1);
}
