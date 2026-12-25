// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Single charge/discharge mode binary (`Battery.mode_binary`,
// `model_options.battery_mode_binary`): one per-block integer z with
//
//   p_discharge ≤ Pd·z          (Converter/mode_discharge)
//   p_charge    ≤ Pc·(1 − z)    (Converter/mode_charge)
//
// Literature case — Prat, Lusby & Pinson (2025), arXiv:2508.12999,
// Corollary 2 (see test_battery_simultaneity.cpp): one 4 h block at
// −10 $/MWh, P = 10 MW, E = 20 MWh, η = 0.9.  The LP relaxation charges
// and discharges at once (p_c = 8.011, p_d = 1.989); the exclusive
// optimum is p_c = E/(η·Δ) = 5.556 MW, p_d = 0, at a higher (worse)
// objective — the same optimum as `Battery.commitment` (two binaries),
// with half the integers.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/battery.hpp>
#include <gtopt/battery_lp.hpp>
#include <gtopt/converter_lp.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "solver_test_helpers.hpp"

using namespace gtopt;

namespace bat_mode_binary_test
{
namespace
{

using Vec = std::vector<double>;

constexpr double k_eta = 0.9;
constexpr double k_p = 10.0;
constexpr double k_e = 20.0;
constexpr double k_dem = 50.0;

Simulation make_sim(const Vec& durations, bool continuous)
{
  Simulation sim;
  for (std::size_t i = 0; i < durations.size(); ++i) {
    sim.block_array.push_back(Block {
        .uid = Uid {static_cast<int>(i) + 1},
        .duration = durations[i],
    });
  }
  sim.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = durations.size(),
      },
  };
  sim.scenario_array = {
      {
          .uid = Uid {0},
      },
  };
  if (continuous) {
    sim.phase_array = {
        {
            .uid = Uid {1},
            .first_stage = 0,
            .count_stage = 1,
            .continuous = true,
        },
    };
  }
  return sim;
}

struct Opts
{
  Vec hours {4.0};
  Vec prices {-10.0};
  OptBool mode_binary {};  ///< Battery.mode_binary
  OptBool global {};  ///< model_options.battery_mode_binary
  bool commitment {false};
  OptBool lossless {};
  OptBool skip_commitment {};
  bool continuous {false};
  double eini {0.0};
  bool duals {false};
};

struct Run
{
  double obj {0.0};
  std::size_t numrows {0};
  std::size_t numcols {0};
  std::size_t integers {0};  ///< integer columns of the LP
  std::size_t mode_cols {0};  ///< Converter mode columns
  Vec c {};
  Vec d {};
  Vec z {};
  Vec dis_dual {};  ///< dual of mode_discharge per block (0 if absent)
  Vec chg_dual {};  ///< dual of mode_charge per block (0 if absent)
};

Battery make_battery(const Opts& o)
{
  Battery bat {
      .uid = Uid {1},
      .name = "bess",
      .bus = Uid {1},
      .input_efficiency = k_eta,
      .output_efficiency = k_eta,
      .annual_standing_loss = 0.0,
      .emin = 0.0,
      .emax = k_e,
      .eini = o.eini,
      .pmax_charge = k_p,
      .pmax_discharge = k_p,
      .capacity = k_e,
      .use_state_variable = true,
      .daily_cycle = false,
  };
  bat.mode_binary = o.mode_binary;
  if (o.commitment) {
    bat.commitment = true;
  }
  return bat;
}

System make_system(const Opts& o)
{
  System system = {
      .name = "BatModeBinary",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
          },
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .lmax = k_dem,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g_price",
                  .bus = Uid {1},
                  .gcost = std::vector<Vec> {o.prices},
                  .capacity = 1000.0,
              },
          },
      .battery_array = {make_battery(o)},
  };
  return system;
}

PlanningOptions make_options(const Opts& o)
{
  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 1.0e4;
  opts.model_options.use_single_bus = true;
  opts.model_options.battery_mode_binary = o.global;
  opts.model_options.lossless = o.lossless;
  opts.model_options.skip_commitment = o.skip_commitment;
  opts.lp_matrix_options.solver_name = solver_test::first_mip_solver();
  if (o.duals) {
    // Request duals: SystemLP::resolve then runs the fixed-integer
    // dual-recovery LP after the MIP (pricing_mode = fixed).
    opts.write_out =
        OutputSelection {OutputFlags::solution | OutputFlags::dual};
  }
  return opts;
}

Run solve(const Opts& o)
{
  System system = make_system(o);
  system.expand_batteries();

  const PlanningOptionsLP options {make_options(o)};
  const Simulation sim = make_sim(o.hours, o.continuous);
  SimulationLP sim_lp(sim, options);
  SystemLP sys_lp(system, sim_lp);

  auto& li = sys_lp.linear_interface();
  Run out;
  out.numrows = static_cast<std::size_t>(li.get_numrows());
  out.numcols = static_cast<std::size_t>(li.get_numcols());
  for (int i = 0; i < li.get_numcols(); ++i) {
    if (li.is_integer(ColIndex {i})) {
      ++out.integers;
    }
  }

  const auto result = sys_lp.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value() == 0);

  out.obj = li.get_obj_value();
  const auto& bat_lp = sys_lp.elements<BatteryLP>().front();
  const auto& conv = sys_lp.elements<ConverterLP>().front();
  const auto& sc0 = sys_lp.scene().scenarios().front();
  const auto& stg0 = sys_lp.phase().stages().front();
  const auto key = std::tuple {sc0.uid(), stg0.uid()};
  const auto& sol = li.get_col_sol();
  const auto& finp = bat_lp.finp_cols_at(sc0, stg0);
  const auto& fout = bat_lp.fout_cols_at(sc0, stg0);
  const auto zit = conv.mode_cols().find(key);
  const auto dit = conv.mode_discharge_rows().find(key);
  const auto cit = conv.mode_charge_rows().find(key);
  Vec duals;
  if (o.duals) {
    const auto rd = li.get_row_dual();
    duals.assign(rd.begin(), rd.end());
  }
  for (const auto& block : stg0.blocks()) {
    const auto buid = block.uid();
    out.c.push_back(sol[finp.at(buid)]);
    out.d.push_back(sol[fout.at(buid)]);
    double z = -1.0;
    if (zit != conv.mode_cols().end()) {
      if (const auto it = zit->second.find(buid); it != zit->second.end()) {
        z = sol[it->second];
        ++out.mode_cols;
      }
    }
    out.z.push_back(z);
    const auto row_dual = [&](const auto& holder_it, const auto& holder)
    {
      if (duals.empty() || holder_it == holder.end()) {
        return 0.0;
      }
      const auto it = holder_it->second.find(buid);
      return it == holder_it->second.end()
          ? 0.0
          : duals[static_cast<std::size_t>(it->second)];
    };
    out.dis_dual.push_back(row_dual(dit, conv.mode_discharge_rows()));
    out.chg_dual.push_back(row_dual(cit, conv.mode_charge_rows()));
  }
  return out;
}

bool have_mip()
{
  if (solver_test::first_mip_solver().empty()) {
    MESSAGE("no MIP solver plugin: skipped");
    return false;
  }
  return true;
}

bool has_error(const ValidationResult& r, std::string_view needle)
{
  return std::ranges::any_of(
      r.errors, [&](const std::string& e) { return e.contains(needle); });
}

}  // namespace
}  // namespace bat_mode_binary_test

using bat_mode_binary_test::Opts;
using bat_mode_binary_test::solve;

TEST_CASE("Battery mode_binary - Prat 2025 negative price")  // NOLINT
{
  if (!bat_mode_binary_test::have_mip()) {
    return;
  }
  constexpr double dt = 4.0;
  constexpr double a = bat_mode_binary_test::k_eta * dt;
  constexpr double price = -10.0;
  const double pc_mip = bat_mode_binary_test::k_e / a;

  const auto lp = solve({});
  const auto mb = solve({
      .mode_binary = true,
  });

  SUBCASE("LP relaxation cycles, the mode binary removes it")
  {
    CHECK(lp.d[0] > 1.0);  // simultaneous charge + discharge
    CHECK(lp.integers == 0);
    CHECK(mb.c[0] == doctest::Approx(pc_mip).epsilon(1e-6));
    CHECK(mb.d[0] == doctest::Approx(0.0).epsilon(1e-6));
    CHECK(mb.z[0] == doctest::Approx(0.0).epsilon(1e-6));
    CHECK(
        mb.obj
        == doctest::Approx(price * (bat_mode_binary_test::k_dem + pc_mip) * dt)
               .epsilon(1e-6));
    // Exclusivity costs objective: the MIP optimum is worse (higher).
    CHECK(mb.obj > lp.obj + 1.0);
  }

  SUBCASE("exactly one integer column per battery-block")
  {
    CHECK(mb.integers == 1);
    CHECK(mb.mode_cols == 1);
    // Two rows per block.
    CHECK(mb.numrows == lp.numrows + 2);
    CHECK(mb.numcols == lp.numcols + 1);
  }

  SUBCASE("same optimum as the two-binary commitment form")
  {
    const auto cm = solve({
        .commitment = true,
    });
    CHECK(cm.obj == doctest::Approx(mb.obj).epsilon(1e-6));
    CHECK(cm.integers >= 2);
    CHECK(cm.mode_cols == 0);
  }

  SUBCASE("three blocks: one integer per block")
  {
    const auto r = solve({
        .hours = {1.0, 1.0, 1.0},
        .prices = {-10.0, -10.0, 20.0},
        .mode_binary = true,
    });
    CHECK(r.integers == 3);
    CHECK(r.mode_cols == 3);
    for (std::size_t i = 0; i < 3; ++i) {
      CHECK(std::min(r.c[i], r.d[i]) == doctest::Approx(0.0).epsilon(1e-6));
    }
  }
}

TEST_CASE("Battery mode_binary - idle and relaxation rules")  // NOLINT
{
  if (!bat_mode_binary_test::have_mip()) {
    return;
  }

  SUBCASE("idle is feasible (positive price, empty store)")
  {
    const auto r = solve({
        .prices = {10.0},
        .mode_binary = true,
    });
    CHECK(r.c[0] == doctest::Approx(0.0));
    CHECK(r.d[0] == doctest::Approx(0.0));
    CHECK(r.mode_cols == 1);
  }

  SUBCASE("continuous phase: the mode column is relaxed")
  {
    const auto r = solve({
        .mode_binary = true,
        .continuous = true,
    });
    CHECK(r.mode_cols == 1);
    CHECK(r.integers == 0);
  }

  SUBCASE("skip_commitment: no mode column")
  {
    const auto r = solve({
        .mode_binary = true,
        .skip_commitment = true,
    });
    CHECK(r.mode_cols == 0);
    CHECK(r.integers == 0);
  }

  SUBCASE("lossless (one signed flow): no-op")
  {
    const auto ref = solve({
        .lossless = true,
    });
    const auto r = solve({
        .mode_binary = true,
        .lossless = true,
    });
    CHECK(r.mode_cols == 0);
    CHECK(r.integers == 0);
    CHECK(r.numrows == ref.numrows);
    CHECK(r.numcols == ref.numcols);
    CHECK(r.obj == doctest::Approx(ref.obj));
  }
}

TEST_CASE("Battery mode_binary - global option and override")  // NOLINT
{
  if (!bat_mode_binary_test::have_mip()) {
    return;
  }
  const auto base = solve({});

  SUBCASE("global option applies to an unset battery")
  {
    const auto r = solve({
        .global = true,
    });
    CHECK(r.mode_cols == 1);
    CHECK(r.integers == 1);
    CHECK(r.d[0] == doctest::Approx(0.0).epsilon(1e-6));
  }

  SUBCASE("per-battery false wins over the global option")
  {
    const auto r = solve({
        .mode_binary = false,
        .global = true,
    });
    CHECK(r.mode_cols == 0);
    CHECK(r.numrows == base.numrows);
    CHECK(r.numcols == base.numcols);
  }

  SUBCASE("global option leaves the commitment form unchanged")
  {
    const auto cm = solve({
        .commitment = true,
    });
    const auto cmg = solve({
        .global = true,
        .commitment = true,
    });
    CHECK(cmg.mode_cols == 0);
    CHECK(cmg.numrows == cm.numrows);
    CHECK(cmg.numcols == cm.numcols);
    CHECK(cmg.integers == cm.integers);
    CHECK(cmg.obj == doctest::Approx(cm.obj));
  }
}

TEST_CASE("Battery mode_binary - post-MIP mode duals")  // NOLINT
{
  if (!bat_mode_binary_test::have_mip()) {
    return;
  }

  SUBCASE("negative price: the fixed mode blocks discharge (rent > 0)")
  {
    // z = 0 (charging); the LP would also discharge to burn energy at
    // −10 $/MWh, so `p_discharge ≤ Pd·z` binds with a nonzero dual.
    const auto r = solve({
        .mode_binary = true,
        .duals = true,
    });
    CHECK(r.z[0] == doctest::Approx(0.0).epsilon(1e-6));
    CAPTURE(r.dis_dual[0]);
    CAPTURE(r.chg_dual[0]);
    CHECK(std::abs(r.dis_dual[0]) > 1e-6);
    CHECK(r.chg_dual[0] == doctest::Approx(0.0).epsilon(1e-9));
  }

  SUBCASE("positive price: no rent on either mode bound")
  {
    // A full-ish store sells at +10 $/MWh: z = 1, discharge limited by
    // the stored energy (not by Pd), charging unprofitable.
    const auto r = solve({
        .prices = {10.0},
        .mode_binary = true,
        .eini = 10.0,
        .duals = true,
    });
    CHECK(r.z[0] == doctest::Approx(1.0).epsilon(1e-6));
    CHECK(r.d[0] > 1.0);
    CHECK(r.dis_dual[0] == doctest::Approx(0.0).epsilon(1e-9));
    CHECK(r.chg_dual[0] == doctest::Approx(0.0).epsilon(1e-9));
  }
}

TEST_CASE("Battery mode_binary - validation")  // NOLINT
{
  const auto check = [](const Opts& o, auto&& tweak)
  {
    Planning planning {
        .options = bat_mode_binary_test::make_options(o),
        .simulation =
            bat_mode_binary_test::make_sim(o.hours, /*continuous=*/false),
        .system = bat_mode_binary_test::make_system(o),
    };
    tweak(planning.system.battery_array.front());
    return validate_planning(planning);
  };
  const Opts on {
      .mode_binary = true,
  };

  SUBCASE("plain mode binary is valid")
  {
    const auto r = check(on, [](Battery&) {});
    CHECK_FALSE(bat_mode_binary_test::has_error(r, "mode_binary"));
  }
  SUBCASE("with commitment = true is an error")
  {
    const auto r = check(on, [](Battery& b) { b.commitment = true; });
    CHECK(bat_mode_binary_test::has_error(
        r, "mode_binary = true and commitment = true"));
  }
  SUBCASE("with a positive pmin_charge is an error")
  {
    const auto r = check(on, [](Battery& b) { b.pmin_charge = 2.0; });
    CHECK(bat_mode_binary_test::has_error(r, "positive pmin_charge"));
  }
  SUBCASE("with a positive pmin_discharge is an error")
  {
    const auto r = check(on, [](Battery& b) { b.pmin_discharge = 2.0; });
    CHECK(bat_mode_binary_test::has_error(r, "positive pmin_discharge"));
  }
  SUBCASE("a zero pmin is fine")
  {
    const auto r = check(on, [](Battery& b) { b.pmin_charge = 0.0; });
    CHECK_FALSE(bat_mode_binary_test::has_error(r, "mode_binary"));
  }
  SUBCASE("contradicts exclusive_charge_discharge = false")
  {
    const auto r =
        check(on, [](Battery& b) { b.exclusive_charge_discharge = false; });
    CHECK(bat_mode_binary_test::has_error(
        r, "exclusive_charge_discharge = false"));
  }
  SUBCASE("needs a finite charge rating")
  {
    const auto r = check(on, [](Battery& b) { b.pmax_charge.reset(); });
    CHECK(bat_mode_binary_test::has_error(
        r, "finite charge and discharge rating"));
  }
}
