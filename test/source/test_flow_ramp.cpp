// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_flow_ramp.cpp
 * @brief     Hydro outflow ramp / daily band (`flow_ramp`) LP rows
 *
 * Test system (one bus, hand-computed optima, block = 1 h unless stated,
 * scale_objective = 1, no discounting):
 *
 *   inflow 1000 m³/s → j1 (drain) ── turbine `tur` (pf = 1) ──▶ out
 *
 * The hydro generator is free (gcost 0), a thermal unit costs
 * 100 $/MWh and the demand of each block is prescribed (`lmax`), so the
 * turbined flow q_b [m³/s] equals the hydro output [MW] and every MW the
 * ramp keeps the turbine from following the load costs 100 $.
 */

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/flow_ramp.hpp>
#include <gtopt/flow_ramp_lp.hpp>
#include <gtopt/json/json_turbine.hpp>
#include <gtopt/json/json_waterway.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/turbine_lp.hpp>
#include <gtopt/validate_planning.hpp>
#include <gtopt/waterway_lp.hpp>

using namespace gtopt;

namespace
{

struct RampCase
{
  /// Demand [MW] per stage and block.
  std::vector<std::vector<double>> demand {{0.0, 100.0, 0.0, 100.0}};
  /// Block duration [h] (all blocks).
  double duration {1.0};
  std::optional<FlowRamp> ramp {};
  /// Owner of the ramp: "turbine" (built-in waterway turbine),
  /// "waterway" (Waterway.flow_ramp of a waterway-connected turbine) or
  /// "turbine_ww" (Turbine.flow_ramp of a waterway-connected turbine).
  std::string owner {"turbine"};
  OptBool chronological {true};
  OptBool periodic {};
  OptBool use_flow_ramp {};
  /// Hydro pmax [MW] per stage and block (unset: the 1000 MW capacity).
  OptTBRealFieldSched hydro_pmax {};
};

struct RampResult
{
  double obj {0.0};
  std::vector<double> flow;  ///< turbined flow per block [m³/s]
  std::size_t up_rows {0};
  std::size_t dn_rows {0};
  std::size_t band_rows {0};
  std::size_t slack_cols {0};
  /// Dual of the ramp_up row of each block (0 when no row).
  std::vector<double> up_dual;
};

[[nodiscard]] std::size_t count_inner(const auto& holder)
{
  std::size_t n = 0;
  for (const auto& [key, inner] : holder) {
    std::ignore = key;
    n += inner.size();
  }
  return n;
}

[[nodiscard]] RampResult solve_ramp(const RampCase& rc)
{
  Array<Block> block_array;
  Array<Stage> stage_array;
  Size first = 0;
  for (std::size_t s = 0; s < rc.demand.size(); ++s) {
    const auto nb = rc.demand[s].size();
    for (std::size_t b = 0; b < nb; ++b) {
      block_array.push_back({
          .uid = Uid {static_cast<int>(first + b + 1)},
          .duration = rc.duration,
      });
    }
    stage_array.push_back({
        .uid = Uid {static_cast<int>(s + 1)},
        .first_block = first,
        .count_block = nb,
        .chronological = rc.chronological,
        .periodic = rc.periodic,
    });
    first += nb;
  }
  const Simulation simulation = {
      .block_array = block_array,
      .stage_array = stage_array,
      .scenario_array =
          {
              {
                  .uid = Uid {0},
              },
          },
  };

  const bool builtin = rc.owner == "turbine";
  Turbine tur {
      .uid = Uid {1},
      .name = "tur",
      .generator = Uid {1},
      .production_factor = 1.0,
  };
  Array<Waterway> waterway_array;
  Array<Junction> junction_array {
      {
          .uid = Uid {1},
          .name = "j1",
          .drain = true,
      },
  };
  if (builtin) {
    tur.junction_a = Uid {1};
    tur.flow_ramp = rc.ramp;
  } else {
    junction_array.push_back({
        .uid = Uid {2},
        .name = "j_out",
        .drain = true,
    });
    Waterway ww {
        .uid = Uid {1},
        .name = "ww",
        .junction_a = Uid {1},
        .junction_b = Uid {2},
        .fmin = 0.0,
        .fmax = 10000.0,
    };
    if (rc.owner == "waterway") {
      ww.flow_ramp = rc.ramp;
    } else {
      tur.flow_ramp = rc.ramp;
    }
    tur.waterway = Uid {1};
    waterway_array.push_back(std::move(ww));
  }

  const System system = {
      .name = "FlowRamp",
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
                  .lmax = rc.demand,
                  .capacity = 1000.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "hydro",
                  .bus = Uid {1},
                  .pmax = rc.hydro_pmax,
                  .gcost = 0.0,
                  .capacity = 1000.0,
              },
              {
                  .uid = Uid {2},
                  .name = "thermal",
                  .bus = Uid {1},
                  .gcost = 100.0,
                  .capacity = 1000.0,
              },
          },
      .junction_array = junction_array,
      .waterway_array = waterway_array,
      .flow_array =
          {
              {
                  .uid = Uid {1},
                  .name = "inflow",
                  .junction = Uid {1},
                  .discharge = 1000.0,
              },
          },
      .turbine_array = {tur},
  };

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 1000.0;
  opts.model_options.scale_objective = 1.0;
  opts.model_options.use_single_bus = true;
  opts.model_options.use_flow_ramp = rc.use_flow_ramp;
  const PlanningOptionsLP options {opts};
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);

  auto& lp = system_lp.linear_interface();
  const auto status = lp.resolve();
  REQUIRE(status.has_value());
  REQUIRE(status.value() == 0);

  RampResult res;
  res.obj = lp.get_obj_value();
  const auto col_sol = lp.get_col_sol();
  const auto row_dual = lp.get_row_dual();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& tlp = system_lp.elements<TurbineLP>().front();
  const WaterwayLP* wlp =
      builtin ? nullptr : &system_lp.elements<WaterwayLP>().front();
  const auto& rows =
      rc.owner == "waterway" ? wlp->flow_ramp_rows() : tlp.flow_ramp_rows();
  res.up_rows = count_inner(rows.ramp_up_rows());
  res.dn_rows = count_inner(rows.ramp_down_rows());
  res.band_rows = count_inner(rows.band_rows());
  res.slack_cols = count_inner(rows.ramp_up_slack_cols())
      + count_inner(rows.ramp_down_slack_cols())
      + count_inner(rows.band_slack_cols());

  for (const auto& stage : simulation_lp.stages()) {
    const auto& fcols = builtin ? tlp.flow_cols_at(scenario, stage)
                                : wlp->flow_cols_at(scenario, stage);
    const auto key = std::tuple {scenario.uid(), stage.uid()};
    const auto up_it = rows.ramp_up_rows().find(key);
    for (const auto& block : stage.blocks()) {
      const auto fit = fcols.find(block.uid());
      res.flow.push_back(fit != fcols.end() ? col_sol[fit->second] : 0.0);
      double dual = 0.0;
      if (up_it != rows.ramp_up_rows().end()) {
        if (const auto r = up_it->second.find(block.uid());
            r != up_it->second.end())
        {
          dual = row_dual[r->second];
        }
      }
      res.up_dual.push_back(dual);
    }
  }
  return res;
}

void check_flow(const std::vector<double>& got,
                const std::vector<double>& expected)
{
  REQUIRE(got.size() == expected.size());
  for (std::size_t i = 0; i < got.size(); ++i) {
    INFO("block index " << i);
    CHECK(got[i] == doctest::Approx(expected[i]).epsilon(1e-7));
  }
}

[[nodiscard]] FlowRamp up_ramp(double r)
{
  return FlowRamp {
      .ramp_up = r,
  };
}

}  // namespace

TEST_CASE("FlowRamp - no ramp: the turbine follows the load")  // NOLINT
{
  const auto res = solve_ramp({});
  CHECK(res.obj == doctest::Approx(0.0));
  check_flow(res.flow, {0.0, 100.0, 0.0, 100.0});
  CHECK(res.up_rows == 0);
}

TEST_CASE("FlowRamp - ramp_up binds with a negative dual")  // NOLINT
{
  // q ≤ demand and q_b − q_{b−1} ≤ 30: q = [0, 30, 0, 30], thermal
  // covers 70 + 70 MWh at 100 $/MWh.
  const auto res = solve_ramp({.ramp = up_ramp(30.0)});
  CHECK(res.obj == doctest::Approx(14000.0));
  check_flow(res.flow, {0.0, 30.0, 0.0, 30.0});
  // Blocks 2..4 have a predecessor; block 1 has none (no initial_flow).
  CHECK(res.up_rows == 3);
  CHECK(res.dn_rows == 0);
  // ∂obj/∂R of a binding `≤` ramp row: one more m³/s/h of ramp saves
  // 100 $ (pf = 1) → dual −100 on blocks 2 and 4, 0 on block 3.
  CHECK(res.up_dual[1] == doctest::Approx(-100.0));
  CHECK(res.up_dual[2] == doctest::Approx(0.0));
  CHECK(res.up_dual[3] == doctest::Approx(-100.0));
}

TEST_CASE("FlowRamp - ramp_down limits the decrease")  // NOLINT
{
  // Demand [100, 0, 100, 0]: q_{b−1} − q_b ≤ 40 with q ≤ demand
  // (q1 = q3 = 0) forces q0, q2 ≤ 40 → thermal 60 + 60 MWh.
  const auto res = solve_ramp({
      .demand = {{100.0, 0.0, 100.0, 0.0}},
      .ramp =
          FlowRamp {
              .ramp_down = 40.0,
          },
  });
  CHECK(res.obj == doctest::Approx(12000.0));
  check_flow(res.flow, {40.0, 0.0, 40.0, 0.0});
  CHECK(res.dn_rows == 3);
}

TEST_CASE("FlowRamp - first block ramps from initial_flow")  // NOLINT
{
  // Flat demand 100: from q_{−1} = 0 at 30 m³/s/h the turbine reaches
  // 30, 60, 90, 100 → thermal 70 + 40 + 10 MWh.
  RampCase rc {
      .demand = {{100.0, 100.0, 100.0, 100.0}},
      .ramp = up_ramp(30.0),
  };
  rc.ramp->initial_flow = 0.0;
  const auto res = solve_ramp(rc);
  CHECK(res.obj == doctest::Approx(12000.0));
  check_flow(res.flow, {30.0, 60.0, 90.0, 100.0});
  CHECK(res.up_rows == 4);

  SUBCASE("without initial_flow the first block is free")
  {
    rc.ramp->initial_flow.reset();
    const auto free_res = solve_ramp(rc);
    CHECK(free_res.obj == doctest::Approx(0.0));
    CHECK(free_res.up_rows == 3);
  }
}

TEST_CASE("FlowRamp - periodic stage wraps the first block")  // NOLINT
{
  // Demand [100, 100, 0, 0].  Open stage: q = [100, 100, 0, 0], cost 0.
  // Periodic: q_0 − q_3 ≤ 30 → q_0 ≤ 30, q_1 ≤ 60 → thermal 70 + 40.
  RampCase rc {
      .demand = {{100.0, 100.0, 0.0, 0.0}},
      .ramp = up_ramp(30.0),
  };
  const auto open = solve_ramp(rc);
  CHECK(open.obj == doctest::Approx(0.0));
  CHECK(open.up_rows == 3);

  rc.periodic = true;
  const auto cyc = solve_ramp(rc);
  CHECK(cyc.obj == doctest::Approx(11000.0));
  check_flow(cyc.flow, {30.0, 60.0, 0.0, 0.0});
  CHECK(cyc.up_rows == 4);
}

TEST_CASE("FlowRamp - consecutive stages of one LP are linked")  // NOLINT
{
  // Stage 1 demand 0, stage 2 demand 100: the first block of stage 2
  // ramps from the last block of stage 1 (q = 0) → 30, 60.
  const auto res = solve_ramp({
      .demand = {{0.0, 0.0}, {100.0, 100.0}},
      .ramp = up_ramp(30.0),
  });
  CHECK(res.obj == doctest::Approx(11000.0));
  check_flow(res.flow, {0.0, 0.0, 30.0, 60.0});
  CHECK(res.up_rows == 3);
}

TEST_CASE("FlowRamp - daily band per 24 h day")  // NOLINT
{
  // Four 12 h blocks = two days; demand [100, 0, 100, 0].  The band
  // max − min ≤ 40 per day with min = 0 caps q0 and q2 at 40 →
  // thermal 60 MW × 12 h twice.
  const auto res = solve_ramp({
      .demand = {{100.0, 0.0, 100.0, 0.0}},
      .duration = 12.0,
      .ramp =
          FlowRamp {
              .daily_band = 40.0,
          },
  });
  CHECK(res.obj == doctest::Approx(2.0 * 60.0 * 12.0 * 100.0));
  check_flow(res.flow, {40.0, 0.0, 40.0, 0.0});
  CHECK(res.band_rows == 2);
  CHECK(res.up_rows == 0);
}

TEST_CASE("FlowRamp - a block out of service is a zero flow")  // NOLINT
{
  // No capacity in block 1 (its flow column may be elided): the next
  // blocks ramp from 0 → 30, 60, 90; thermal 100 + 70 + 40 + 10 MWh.
  const auto res = solve_ramp({
      .demand = {{100.0, 100.0, 100.0, 100.0}},
      .ramp = up_ramp(30.0),
      .hydro_pmax = std::vector<std::vector<double>> {{0.0, 1e3, 1e3, 1e3}},
  });
  CHECK(res.obj == doctest::Approx(22000.0));
  check_flow(res.flow, {0.0, 30.0, 60.0, 90.0});
  CHECK(res.up_rows == 3);
}

TEST_CASE("FlowRamp - soft rows with a penalty")  // NOLINT
{
  SUBCASE("explicit penalty cheaper than thermal: the ramp is violated")
  {
    RampCase rc {.ramp = up_ramp(30.0)};
    rc.ramp->penalty = 10.0;
    const auto res = solve_ramp(rc);
    // Two violations of 70 m³/s for 1 h at 10 $/(m³/s·h).
    CHECK(res.obj == doctest::Approx(1400.0));
    check_flow(res.flow, {0.0, 100.0, 0.0, 100.0});
    CHECK(res.slack_cols == 3);
  }
  SUBCASE("soft = true without penalty: priced at VOLL × energy factor")
  {
    RampCase rc {.ramp = up_ramp(30.0)};
    rc.ramp->soft = true;
    const auto res = solve_ramp(rc);
    // 1000 $/MWh × pf 1 > thermal 100: the thermal unit is used.
    CHECK(res.obj == doctest::Approx(14000.0));
    CHECK(res.slack_cols == 3);
  }
}

TEST_CASE("FlowRamp - option off builds no row")  // NOLINT
{
  const auto res = solve_ramp({
      .ramp = up_ramp(30.0),
      .use_flow_ramp = false,
  });
  CHECK(res.obj == doctest::Approx(0.0));
  CHECK(res.up_rows == 0);
}

TEST_CASE("FlowRamp - no rows on a non-chronological stage")  // NOLINT
{
  const auto res = solve_ramp({
      .ramp = up_ramp(30.0),
      .chronological = false,
  });
  CHECK(res.obj == doctest::Approx(0.0));
  CHECK(res.up_rows == 0);
}

TEST_CASE(
    "FlowRamp - Waterway and waterway-connected Turbine owners")  // NOLINT
{
  for (const std::string_view owner : {"waterway", "turbine_ww"}) {
    INFO("owner " << owner);
    const auto res = solve_ramp({
        .ramp = up_ramp(30.0),
        .owner = std::string {owner},
    });
    CHECK(res.obj == doctest::Approx(14000.0));
    check_flow(res.flow, {0.0, 30.0, 0.0, 30.0});
    CHECK(res.up_rows == 3);
  }
}

TEST_CASE("FlowRamp - JSON round-trip on Turbine and Waterway")  // NOLINT
{
  constexpr std::string_view tur_json = R"({
    "uid": 1, "name": "RALCO", "junction_a": 1, "generator": 1,
    "flow_ramp": {"ramp_up": 40.0, "ramp_down": 25.0, "daily_band": 120.0,
                  "initial_flow": 80.0, "soft": true, "penalty": 5.0,
                  "energy_factor": 1.5}
  })";
  const auto tur = daw::json::from_json<Turbine>(tur_json);
  REQUIRE(tur.flow_ramp.has_value());
  const auto& r = tur.flow_ramp.value_or(FlowRamp {});
  CHECK(r.ramp_up.value_or(-1.0) == doctest::Approx(40.0));
  CHECK(r.ramp_down.value_or(-1.0) == doctest::Approx(25.0));
  CHECK(r.daily_band.value_or(-1.0) == doctest::Approx(120.0));
  CHECK(r.initial_flow.value_or(-1.0) == doctest::Approx(80.0));
  CHECK(r.soft.value_or(false));
  CHECK(r.penalty.value_or(-1.0) == doctest::Approx(5.0));
  CHECK(r.energy_factor.value_or(-1.0) == doctest::Approx(1.5));

  const auto text = daw::json::to_json(tur);
  const auto back = daw::json::from_json<Turbine>(text);
  REQUIRE(back.flow_ramp.has_value());
  CHECK(back.flow_ramp.value_or(FlowRamp {}).ramp_down.value_or(-1.0)
        == doctest::Approx(25.0));

  constexpr std::string_view ww_json = R"({
    "uid": 2, "name": "ww", "junction_a": 1,
    "flow_ramp": {"ramp_down": 10.0}
  })";
  const auto ww = daw::json::from_json<Waterway>(ww_json);
  REQUIRE(ww.flow_ramp.has_value());
  const auto& wr = ww.flow_ramp.value_or(FlowRamp {});
  CHECK(wr.ramp_down.value_or(-1.0) == doctest::Approx(10.0));
  CHECK_FALSE(wr.ramp_up.has_value());
  CHECK_FALSE(wr.is_soft());

  const auto plain = daw::json::from_json<Waterway>(
      R"({"uid": 3, "name": "plain", "junction_a": 1})");
  CHECK_FALSE(plain.flow_ramp.has_value());
}

TEST_CASE("FlowRamp - helpers and validation")  // NOLINT
{
  CHECK_FALSE(FlowRamp {}.has_limits());
  CHECK(up_ramp(1.0).has_limits());
  CHECK(FlowRamp {.daily_band = 1.0}.has_limits());
  CHECK_FALSE(up_ramp(1.0).is_soft());
  CHECK(FlowRamp {.penalty = 1.0}.is_soft());
  CHECK_FALSE(FlowRamp {.soft = false, .penalty = 1.0}.is_soft());

  CHECK(flow_ramp_error("Turbine 't'", up_ramp(1.0)).empty());
  CHECK_FALSE(flow_ramp_error("Turbine 't'", up_ramp(-1.0)).empty());
  CHECK_FALSE(
      flow_ramp_error("Waterway 'w'", FlowRamp {.daily_band = -2.0}).empty());
  CHECK_FALSE(
      flow_ramp_error("Waterway 'w'", FlowRamp {.energy_factor = 0.0}).empty());
}

TEST_CASE("FlowRamp - validate_planning reports bad and unused ramps")
{
  Planning planning;
  planning.system.turbine_array = {
      {
          .uid = Uid {1},
          .name = "bad_tur",
          .flow_ramp = up_ramp(-1.0),
      },
      {
          .uid = Uid {2},
          .name = "ror_tur",
          .flow = OptSingleId {Uid {1}},
          .flow_ramp = up_ramp(1.0),
      },
  };
  planning.system.waterway_array = {
      {
          .uid = Uid {1},
          .name = "bad_ww",
          .flow_ramp =
              FlowRamp {
                  .daily_band = -1.0,
              },
      },
  };
  const auto result = validate_planning(planning);
  const auto mentions = [](const auto& messages, std::string_view text)
  {
    return std::ranges::any_of(
        messages, [text](const std::string& m) { return m.contains(text); });
  };
  CHECK(mentions(result.errors, "Turbine 'bad_tur' flow_ramp"));
  CHECK(mentions(result.errors, "Waterway 'bad_ww' flow_ramp"));
  CHECK_FALSE(mentions(result.errors, "'ror_tur' flow_ramp"));
  CHECK(mentions(result.warnings, "'ror_tur': flow_ramp is ignored"));
}
