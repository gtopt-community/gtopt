// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/// @file test_battery_commitment_opt_in.cpp
/// @brief Battery unit commitment is opt-in.
///
/// A bus-form battery gets its discharge Commitment `uc_<bat>_gen` only
/// when the modeller asks for battery commitment: `Battery.commitment =
/// true`, an explicit battery-mode Commitment, or the legacy option
/// `model_options.battery_commitment_synthetic` (monolithic only).  The
/// legacy always-on relaxed u was free in [0, 1] at zero cost, so the
/// optimum is the same with or without it; it only added a u column and
/// gate rows per block.  Under SDDP / cascade the legacy option is
/// ignored with a warning.

#include <array>
#include <exception>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/battery.hpp>
#include <gtopt/commitment.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/user_constraint.hpp>

#include "log_capture.hpp"
#include "sddp_helpers.hpp"
#include "solver_test_helpers.hpp"

using namespace gtopt;

// Named outer namespace: the test suite is a unity build.
namespace bat_uc_opt_in_test
{
namespace
{

using Vec = std::vector<double>;

/// Cheap night, dear evening: the battery arbitrages.
constexpr std::array k_prices {10.0, 10.0, 100.0, 100.0};

Simulation make_sim()
{
  Simulation sim;
  for (std::size_t i = 0; i < k_prices.size(); ++i) {
    sim.block_array.push_back(Block {
        .uid = Uid {static_cast<int>(i) + 1},
        .duration = 1.0,
    });
  }
  sim.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = k_prices.size(),
      },
  };
  sim.scenario_array = {
      {
          .uid = Uid {0},
      },
  };
  return sim;
}

System make_system()
{
  return System {
      .name = "BatUcOptIn",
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
                  .lmax = 50.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost =
                      std::vector<Vec> {
                          Vec(k_prices.begin(), k_prices.end()),
                      },
                  .capacity = 1000.0,
              },
          },
      .battery_array =
          {
              {
                  .uid = Uid {1},
                  .name = "bess",
                  .bus = Uid {1},
                  .input_efficiency = 0.9,
                  .output_efficiency = 0.9,
                  .emin = 0.0,
                  .emax = 20.0,
                  .eini = 0.0,
                  .pmax_charge = 10.0,
                  .pmax_discharge = 10.0,
                  .capacity = 20.0,
              },
          },
  };
}

struct Built
{
  double obj {};
  Index ncols {};
  Index nrows {};
  std::size_t ncommit {};
  bool optimal {false};
};

/// Expand @p system (legacy option @p synthetic), build and solve it.
Built build_and_solve(System system,
                      bool synthetic,
                      const std::string& solver = {})
{
  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 1000.0;
  opts.model_options.scale_objective = 1.0;
  if (synthetic) {
    opts.model_options.battery_commitment_synthetic = true;
  }
  if (!solver.empty()) {
    opts.lp_matrix_options.solver_name = solver;
  }
  const PlanningOptionsLP options {opts};
  system.expand_batteries(options.battery_commitment_uniform(),
                          options.model_options().battery_flow_mode,
                          options.battery_commitment_synthetic());
  const Simulation sim = make_sim();
  SimulationLP sim_lp(sim, options);
  SystemLP sys_lp(system, sim_lp);
  auto& li = sys_lp.linear_interface();
  Built out {
      .ncols = li.get_numcols(),
      .nrows = li.get_numrows(),
      .ncommit = sys_lp.elements<CommitmentLP>().size(),
  };
  const auto rc = li.resolve();
  out.optimal = rc.has_value() && li.is_optimal();
  out.obj = li.get_obj_value();
  return out;
}

/// The LP solver of the objective comparisons: HiGHS when loaded.
std::string lp_solver()
{
  return SolverRegistry::instance().has_solver("highs") ? std::string {"highs"}
                                                        : std::string {};
}

/// Build error text of @p system with one user constraint @p expr.
std::string uc_build_error(std::string_view expr, bool synthetic)
{
  System system = make_system();
  system.user_constraint_array = {
      {
          .uid = Uid {1},
          .name = "uc_ref",
          .expression = std::string {expr},
      },
  };
  try {
    std::ignore = build_and_solve(std::move(system), synthetic, lp_solver());
  } catch (const std::exception& e) {
    return e.what();
  }
  return {};
}

}  // namespace
}  // namespace bat_uc_opt_in_test

using namespace bat_uc_opt_in_test;

TEST_CASE("Battery UC opt-in - default battery has no commitment")  // NOLINT
{
  const auto solver = lp_solver();
  const auto plain =
      build_and_solve(make_system(), /*synthetic=*/false, solver);
  const auto legacy =
      build_and_solve(make_system(), /*synthetic=*/true, solver);
  REQUIRE(plain.optimal);
  REQUIRE(legacy.optimal);

  SUBCASE("default: no uc_bess_gen, no u columns, no gate rows")
  {
    CHECK(plain.ncommit == 0);
    CHECK(legacy.ncommit == 1);
    // The legacy relaxed u: one status column per block, plus its
    // gen_upper / gen_lower rows.
    CHECK(legacy.ncols >= plain.ncols + static_cast<Index>(k_prices.size()));
    CHECK(legacy.nrows > plain.nrows);
  }
  SUBCASE("same optimum: the relaxed u was free in [0, 1] at zero cost")
  {
    CHECK(plain.obj == doctest::Approx(legacy.obj).epsilon(1e-9));
    // The battery arbitrages (the objective is below all-at-g1 cost).
    CHECK(plain.obj < (50.0 * 10.0 * 2.0) + (50.0 * 100.0 * 2.0));
  }
}

TEST_CASE("Battery UC opt-in - legacy option restores uc_<bat>_gen")  // NOLINT
{
  System system = make_system();
  system.expand_batteries(/*uniform_commitment=*/false,
                          /*default_flow_mode=*/ {},
                          /*synthetic_commitment=*/true);
  REQUIRE(system.commitment_array.size() == 1);
  const auto& c = system.commitment_array.front();
  CHECK(c.name == "uc_bess_gen");
  CHECK(c.relax.value_or(false));
  CHECK_FALSE(c.pmin.has_value());

  SUBCASE("JSON round trip of the model option")
  {
    PlanningOptions opts;
    opts.model_options.battery_commitment_synthetic = true;
    const PlanningOptionsLP options {opts};
    CHECK(options.battery_commitment_synthetic_requested());
    CHECK(options.battery_commitment_synthetic());
    const PlanningOptionsLP dflt {PlanningOptions {}};
    CHECK_FALSE(dflt.battery_commitment_synthetic_requested());
    CHECK_FALSE(dflt.battery_commitment_synthetic());
  }
}

TEST_CASE(  // NOLINT
    "Battery UC opt-in - legacy option is monolithic only")
{
  for (const auto method :
       {MethodType::monolithic, MethodType::sddp, MethodType::cascade})
  {
    CAPTURE(static_cast<int>(method));
    PlanningOptions opts;
    opts.method = method;
    opts.model_options.battery_commitment_synthetic = true;
    const PlanningOptionsLP options {opts};
    CHECK(options.battery_commitment_synthetic_requested());
    CHECK(options.battery_commitment_synthetic()
          == (method == MethodType::monolithic));
  }
}

TEST_CASE(  // NOLINT
    "Battery UC opt-in - SDDP ignores the legacy option with a warning")
{
  auto planning = make_2phase_linear_planning();
  planning.options.method = MethodType::sddp;
  planning.options.model_options.battery_commitment_synthetic = true;
  planning.system.battery_array = {
      {
          .uid = Uid {1},
          .name = "bess",
          .bus = Uid {1},
          .input_efficiency = 0.9,
          .output_efficiency = 0.9,
          .emin = 0.0,
          .emax = 20.0,
          .eini = 0.0,
          .pmax_charge = 10.0,
          .pmax_discharge = 10.0,
          .capacity = 20.0,
      },
  };

  // Room for the DEBUG / TRACE lines of the build (live since the lazy
  // SPDLOG_* macros) ahead of the warning.
  const gtopt::test::LogCapture logs {1U << 16U};
  PlanningLP planning_lp(std::move(planning));
  CHECK(logs.contains("battery_commitment_synthetic = true is ignored"));
  CHECK(logs.contains("method = sddp"));
  // SDDP drops the disposable element collections (CommitmentLP among
  // them) after the build, so check the expanded System the cells were
  // built from: no synthetic uc_bess_gen.
  CHECK(planning_lp.planning().system.commitment_array.empty());
}

TEST_CASE(  // NOLINT
    "Battery UC opt-in - SDDP keeps Battery.commitment, with a warning")
{
  const auto mip = solver_test::first_mip_solver();
  if (mip.empty()) {
    return;  // no MIP-capable solver loaded
  }
  auto planning = make_2phase_linear_planning();
  planning.options.method = MethodType::sddp;
  planning.options.lp_matrix_options.solver_name = mip;
  planning.system.battery_array = {
      {
          .uid = Uid {1},
          .name = "bess",
          .bus = Uid {1},
          .input_efficiency = 0.9,
          .output_efficiency = 0.9,
          .emin = 0.0,
          .emax = 20.0,
          .eini = 0.0,
          .pmax_charge = 10.0,
          .pmax_discharge = 10.0,
          .capacity = 20.0,
          .commitment = true,
      },
  };

  // Room for the DEBUG / TRACE lines of the build (live since the lazy
  // SPDLOG_* macros) ahead of the warning.
  const gtopt::test::LogCapture logs {1U << 16U};
  PlanningLP planning_lp(std::move(planning));
  CHECK(logs.contains("carry unit commitment"));
  CHECK_FALSE(logs.contains("is ignored"));
  // SDDP drops the disposable element collections (CommitmentLP among
  // them) after the build, so check the expanded System the cells were
  // built from: the requested binary uc_bess_gen is kept.
  const auto& cmts = planning_lp.planning().system.commitment_array;
  REQUIRE(cmts.size() == 1);
  CHECK(cmts.front().name == "uc_bess_gen");
  CHECK_FALSE(cmts.front().relax.value_or(true));
  const auto& convs = planning_lp.planning().system.converter_array;
  REQUIRE(convs.size() == 1);
  CHECK(convs.front().commitment.value_or(false));
}

TEST_CASE("Battery UC opt-in - Battery.commitment = true is a MIP")  // NOLINT
{
  const auto mip = solver_test::first_mip_solver();
  if (mip.empty()) {
    return;  // no MIP-capable solver loaded
  }
  System system = make_system();
  system.battery_array.front().commitment = true;
  system.battery_array.front().pmin_discharge = 4.0;
  const auto r = build_and_solve(std::move(system), /*synthetic=*/false, mip);
  REQUIRE(r.optimal);
  CHECK(r.ncommit == 1);
  // The floor is gated by the binary u (no hard floor in the cheap
  // blocks), so the battery still arbitrages like the plain LP.
  const auto plain = build_and_solve(make_system(), /*synthetic=*/false, mip);
  REQUIRE(plain.optimal);
  CHECK(r.obj == doctest::Approx(plain.obj).epsilon(1e-6));
}

TEST_CASE(  // NOLINT
    "Battery UC opt-in - explicit user Commitment on the battery")
{
  System system = make_system();
  system.commitment_array = {
      {
          .uid = Uid {1},
          .name = "uc_bess_gen",
          .battery = SingleId {Name {"bess"}},
          .mode = Name {"discharge"},
          .relax = true,
      },
  };
  // A user constraint on its status resolves (the explicit commitment).
  system.user_constraint_array = {
      {
          .uid = Uid {1},
          .name = "uc_ref",
          .expression = std::string {"commitment('uc_bess_gen').status <= 1"},
      },
  };
  const auto solver = lp_solver();
  const auto r =
      build_and_solve(std::move(system), /*synthetic=*/false, solver);
  REQUIRE(r.optimal);
  CHECK(r.ncommit == 1);
  const auto plain =
      build_and_solve(make_system(), /*synthetic=*/false, solver);
  REQUIRE(plain.optimal);
  CHECK(r.obj == doctest::Approx(plain.obj).epsilon(1e-9));
}

TEST_CASE(  // NOLINT
    "Battery UC opt-in - reference to the absent uc_<bat>_gen is an error")
{
  constexpr std::string_view expr = "commitment('uc_bess_gen').status <= 1";
  const auto err = uc_build_error(expr, /*synthetic=*/false);
  CHECK(err.contains("uc_ref"));
  CHECK(err.contains("Battery 'bess'"));
  CHECK(err.contains("Battery.commitment"));
  CHECK(err.contains("battery_commitment_synthetic"));
  // With the legacy option the reference resolves.
  CHECK(uc_build_error(expr, /*synthetic=*/true).empty());

  SUBCASE("inside a sum")
  {
    const auto sum_err = uc_build_error(
        "sum(commitment('uc_bess_gen').status) <= 1", /*synthetic=*/false);
    CHECK(sum_err.contains("battery_commitment_synthetic"));
  }
}
