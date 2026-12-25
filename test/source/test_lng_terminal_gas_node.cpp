// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lng_terminal_gas_node.cpp
 * @brief     LngTerminal attached to a gas network (`gas_node`): the
 *            regasified send-out is a GasNode injection and drains the
 *            tank
 *
 * Synthetic system: one bus with a tank-fed CCGT `gas` (its fuel comes
 * from the GasNode `TERM` through a GasTurbine, heat rate 0.6 km³/MWh)
 * and a cheaper or dearer `backup` unit; the LNG terminal `gnl` feeds
 * `TERM` with `regas_factor` 0.6 km³/m³, so one m³ of LNG makes one MWh.
 */
#include <algorithm>
#include <cmath>
#include <optional>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/gas_node_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/lng_terminal.hpp>
#include <gtopt/lng_terminal_lp.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/user_constraint.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

/// 1 bus, demand `demand`; `gas` (uid 1, a 30 MW plant, gcost = its
/// non-fuel VOM 3 $/MWh: the tank gas is paid on the ship) burns network
/// gas at `gas_hr` km³/MWh from GasNode TERM; `backup` (uid 2, 50 $/MWh)
/// is not linked.
/// The tank `gnl` is attached to TERM when `attach` (else it has no
/// consumer unless a test adds a generator link).
struct GasNodeCase
{
  Real demand {100.0};
  Real gas_cost {3.0};
  Real gas_capacity {30.0};
  Real backup_cost {50.0};
  Real backup_capacity {70.0};
  Real gas_hr {0.6};  ///< [km³/MWh]
  Real regas_factor {0.6};  ///< [km³/m³]
  Real eini {900.0};
  Real emax {1000.0};
  int nstages {2};
  int nblocks {1};
  Real hours {10.0};
  bool attach {true};
  /// Gas-side flare at TERM (``surplus_mode = "flare"``, 600 km³/h =
  /// 1 000 m³_LNG/h, so it never binds here); off by default.
  bool flare {false};

  System system;
  Simulation simulation;

  void build()
  {
    system = System {
        .name = "lng_gas_node",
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
                    .lmax = demand,
                },
            },
        .generator_array =
            {
                {
                    .uid = Uid {1},
                    .name = "gas",
                    .bus = Uid {1},
                    .gcost = gas_cost,
                    .capacity = gas_capacity,
                },
                {
                    .uid = Uid {2},
                    .name = "backup",
                    .bus = Uid {1},
                    .gcost = backup_cost,
                    .capacity = backup_capacity,
                },
            },
    };
    system.gas_node_array = {
        {
            .uid = Uid {1},
            .name = "TERM",
        },
    };
    system.gas_turbine_array = {
        {
            .uid = Uid {1},
            .name = "gas_gt",
            .generator = Uid {1},
            .gas_node = Uid {1},
            .heat_rate = gas_hr,
        },
    };
    LngTerminal tank;
    tank.uid = Uid {1};
    tank.name = "gnl";
    tank.emin = 0.0;
    tank.emax = emax;
    tank.eini = eini;
    tank.annual_standing_loss = 0.0;
    tank.use_state_variable = true;
    if (flare) {
      tank.surplus_mode = "flare";
      tank.flare_capacity = 600.0;
    }
    if (attach) {
      tank.gas_node = SingleId {Name {"TERM"}};
      tank.regas_factor = regas_factor;
    }
    system.lng_terminal_array = {tank};

    simulation = Simulation {};
    for (int t = 0; t < nstages; ++t) {
      for (int k = 0; k < nblocks; ++k) {
        simulation.block_array.push_back(Block {
            .uid = Uid {(t * nblocks) + k + 1},
            .duration = hours,
        });
      }
      simulation.stage_array.push_back(Stage {
          .uid = Uid {t + 1},
          .first_block = static_cast<Size>(t * nblocks),
          .count_block = static_cast<Size>(nblocks),
      });
    }
    simulation.scenario_array = {
        {
            .uid = Uid {0},
        },
    };
  }

  [[nodiscard]] LngTerminal& tank()
  {
    return system.lng_terminal_array.front();
  }
};

struct GasNodeSolved
{
  PlanningOptionsLP options;
  SimulationLP simulation_lp;
  SystemLP system_lp;

  explicit GasNodeSolved(GasNodeCase& c)
      : options(make_options())
      , simulation_lp(c.simulation, options)
      , system_lp(c.system, simulation_lp)
  {
  }

  static PlanningOptionsLP make_options()
  {
    PlanningOptions opts;
    opts.model_options.demand_fail_cost = 10'000.0;
    opts.model_options.scale_objective = 1.0;
    return PlanningOptionsLP {opts};
  }

  [[nodiscard]] auto& li() { return system_lp.linear_interface(); }
  [[nodiscard]] const auto& lng() const
  {
    return system_lp.elements<LngTerminalLP>().front();
  }
  [[nodiscard]] const auto& node() const
  {
    return system_lp.elements<GasNodeLP>().front();
  }
  [[nodiscard]] auto sol(ColIndex c) { return li().get_col_sol()[c]; }
  [[nodiscard]] const auto& stage(int t) const
  {
    return simulation_lp.stages()[static_cast<size_t>(t)];
  }
  [[nodiscard]] const auto& scenario() const
  {
    return simulation_lp.scenarios().front();
  }
  [[nodiscard]] BlockUid first_block(int t) const
  {
    return stage(t).blocks().front().uid();
  }

  /// Gas-side flare column [km³/h] of the first block of stage `t`.
  [[nodiscard]] std::optional<ColIndex> flare(int t) const
  {
    const auto it = lng().flare_cols().find({scenario().uid(), stage(t).uid()});
    if (it == lng().flare_cols().end()) {
      return std::nullopt;
    }
    const auto bit = it->second.find(first_block(t));
    if (bit == it->second.end()) {
      return std::nullopt;
    }
    return bit->second;
  }

  /// Send-out column of the first block of stage `t`.
  [[nodiscard]] std::optional<ColIndex> regas(int t) const
  {
    const auto it = lng().regas_cols().find({scenario().uid(), stage(t).uid()});
    if (it == lng().regas_cols().end()) {
      return std::nullopt;
    }
    const auto bit = it->second.find(first_block(t));
    if (bit == it->second.end()) {
      return std::nullopt;
    }
    return bit->second;
  }

  [[nodiscard]] RowIndex node_row(int t) const
  {
    return node().balance_rows_at(scenario(), stage(t)).at(first_block(t));
  }

  [[nodiscard]] RowIndex tank_row(int t) const
  {
    return lng().energy_rows_at(scenario(), stage(t)).at(first_block(t));
  }

  /// Generation [MW] of generator `g` in the first block of stage `t`.
  [[nodiscard]] double gen(Uid g, int t)
  {
    for (const auto& glp : system_lp.elements<GeneratorLP>()) {
      if (glp.uid() == g) {
        const auto& s = stage(t);
        const auto& cols = glp.lookup_generation_cols(scenario(), s);
        const auto it = cols.find(s.blocks().front().uid());
        return it == cols.end() ? 0.0 : sol(it->second);
      }
    }
    return -1.0;
  }

  /// End-of-stage tank level [m³].
  [[nodiscard]] double vend(int t)
  {
    const auto& s = stage(t);
    return sol(lng().energy_cols_at(scenario(), s).at(s.blocks().back().uid()))
        * lng().energy_scale();
  }

  [[nodiscard]] std::optional<RowIndex> room(int t) const
  {
    const auto it = lng().room_rows().find({scenario().uid(), stage(t).uid()});
    if (it == lng().room_rows().end()) {
      return std::nullopt;
    }
    return it->second;
  }

  bool solve()
  {
    const auto r = li().resolve();
    return r.has_value() && r.value() == 0;
  }
};

}  // namespace

TEST_CASE("LngTerminal gas_node: JSON fields and defaults")  // NOLINT
{
  LngTerminal t;
  CHECK_FALSE(t.gas_node.has_value());
  CHECK_FALSE(t.regas_factor.has_value());
  CHECK(LngTerminal::default_regas_factor == doctest::Approx(0.6));

  const auto sys = test_json::system_from_json(R"({
    "name": "j",
    "gas_node_array": [{"uid": 7, "name": "TERM"}],
    "lng_terminal_array": [
      {"uid": 1, "name": "gnl", "emax": 1000, "gas_node": "TERM",
       "regas_factor": 0.58},
      {"uid": 2, "name": "plain", "emax": 1000}
    ]})");
  REQUIRE(sys.lng_terminal_array.size() == 2);
  const auto& a = sys.lng_terminal_array[0];
  REQUIRE(a.gas_node.has_value());
  CHECK(std::get<Name>(a.gas_node.value_or(SingleId {Name {}})) == "TERM");
  CHECK(a.regas_factor.value_or(0.0) == doctest::Approx(0.58));
  CHECK_FALSE(sys.lng_terminal_array[1].gas_node.has_value());
}

TEST_CASE(  // NOLINT
    "LngTerminal gas_node: the send-out joins the node balance and drains "
    "the tank")
{
  // One stage of two 10-h blocks; the 30 MW gas unit (3 $/MWh) runs at
  // capacity, the backup (50 $/MWh) the other 70 MW: 30 MW · 0.6
  // km³/MWh = 18 km³/h of network gas = 30 m³/h of LNG send-out; the
  // tank drains 2 · 300 m³.
  GasNodeCase c;
  c.nstages = 1;
  c.nblocks = 2;
  c.build();
  GasNodeSolved s(c);

  const auto& st = s.stage(0);
  const auto& cols = s.lng().regas_cols().at({s.scenario().uid(), st.uid()});
  REQUIRE(cols.size() == 2);
  for (const auto& block : st.blocks()) {
    CAPTURE(block.uid());
    const auto col = cols.at(block.uid());
    const auto nrow =
        s.node().balance_rows_at(s.scenario(), st).at(block.uid());
    const auto trow = s.lng().energy_rows_at(s.scenario(), st).at(block.uid());
    CHECK(s.li().get_coeff(nrow, col) != 0.0);  // node injection
    CHECK(s.li().get_coeff(trow, col) != 0.0);  // tank outflow
    CHECK(s.li().get_col_low()[col] == doctest::Approx(0.0));
  }

  REQUIRE(s.solve());
  for (const auto& block : st.blocks()) {
    CHECK(s.sol(cols.at(block.uid())) == doctest::Approx(30.0));
  }
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(30.0));
  CHECK(s.gen(Uid {2}, 0) == doctest::Approx(70.0));
  // 900 m³ − 2 blocks · 10 h · 30 m³/h
  CHECK(s.vend(0) == doctest::Approx(300.0));
  CHECK(s.li().get_obj_value()
        == doctest::Approx(2 * 10.0 * ((30.0 * 3.0) + (70.0 * 50.0))));
}

TEST_CASE(  // NOLINT
    "LngTerminal gas_node: the injection follows regas_factor")
{
  // regas_factor 0.5 km³/m³: 30 MW · 0.6 km³/MWh = 18 km³/h needs
  // 36 m³/h of LNG; one 10-h block drains 360 m³.
  GasNodeCase c;
  c.nstages = 1;
  c.regas_factor = 0.5;
  c.build();
  GasNodeSolved s(c);
  REQUIRE(s.solve());
  const auto r = s.regas(0);
  REQUIRE(r.has_value());
  CHECK(s.sol(r.value_or(ColIndex {})) == doctest::Approx(36.0));
  CHECK(s.vend(0) == doctest::Approx(900.0 - 360.0));
}

TEST_CASE("LngTerminal gas_node: sendout_max caps the send-out")  // NOLINT
{
  // A 500 MW gas unit (3 $/MWh) against the backup (50 $/MWh, 200 MW):
  // the plant would take all 100 MW, but the regasification capacity is
  // 20 m³/h = 12 km³/h = 20 MW.  The tank is abundant (no end value),
  // so the cap — not the stock — prices the network gas: the send-out
  // row (the vaporizer capacity) carries the regas rent.
  GasNodeCase c;
  c.nstages = 1;
  c.gas_capacity = 500.0;
  c.backup_capacity = 200.0;
  c.build();
  c.tank().sendout_max = 20.0;
  GasNodeSolved s(c);
  const auto r = s.regas(0);
  REQUIRE(r.has_value());
  const auto col = r.value_or(ColIndex {});
  // The regas capacity is a row (its dual is the regas rent), even with
  // no linked generators; the column itself is open.
  const auto& rows = s.lng().sendout_rows();
  REQUIRE(rows.size() == 1);
  const auto srow =
      rows.at({s.scenario().uid(), s.stage(0).uid()}).at(s.first_block(0));
  CHECK(s.li().get_coeff(srow, col) == doctest::Approx(1.0));
  CHECK(s.li().get_row_upp()[srow] == doctest::Approx(20.0));
  REQUIRE(s.solve());
  CHECK(s.sol(col) == doctest::Approx(20.0));
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(20.0));
  CHECK(s.gen(Uid {2}, 0) == doctest::Approx(80.0));
  CHECK(s.vend(0) == doctest::Approx(900.0 - 200.0));
  // Stock not scarce: zero tank value; the node gas price is positive.
  CHECK(std::abs(s.li().get_row_dual()[s.tank_row(0)])
        == doctest::Approx(0.0).epsilon(1e-9).scale(1.0));
  CHECK(std::abs(s.li().get_row_dual()[s.node_row(0)]) > 1e-6);
  // Regas rent: the binding vaporizer capacity has a non-zero dual (one
  // more m³/h of LNG = 1 MW of gas unit instead of backup, 47 $/MWh).
  CHECK(std::abs(s.li().get_row_dual()[srow]) > 1e-6);

  SUBCASE("enforce_sendout = false leaves the send-out open")
  {
    GasNodeCase o;
    o.nstages = 1;
    o.gas_capacity = 500.0;
    o.backup_capacity = 200.0;
    o.build();
    o.tank().sendout_max = 20.0;
    o.tank().enforce_sendout = false;
    GasNodeSolved so(o);
    REQUIRE(so.solve());
    CHECK(so.gen(Uid {1}, 0) == doctest::Approx(90.0));  // 900 m³ / 10 h
  }
}

TEST_CASE(  // NOLINT
    "LngTerminal gas_node: sendout_min without generators bounds the row")
{
  GasNodeCase c;
  c.nstages = 1;
  c.gas_capacity = 500.0;
  c.build();
  c.tank().sendout_min = 40.0;
  GasNodeSolved s(c);
  const auto r = s.regas(0);
  REQUIRE(r.has_value());
  const auto& rows = s.lng().sendout_rows();
  REQUIRE(rows.size() == 1);
  const auto srow =
      rows.at({s.scenario().uid(), s.stage(0).uid()}).at(s.first_block(0));
  CHECK(s.li().get_row_low()[srow] == doctest::Approx(40.0));
  REQUIRE(s.solve());
  // The VOM-only plant takes the whole stock (900 m³ / 10 h = 90 MW),
  // above the 40 m³/h floor.
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(90.0));
}

TEST_CASE(  // NOLINT
    "LngTerminal gas_node: node gas price = tank value per km³ of gas")
{
  // One 1-h block, 20 m³ in the tank (no end value), gas VOM 3 $/MWh vs
  // backup 50 $/MWh: the tank is the scarce resource.  20 m³ → 12 km³
  // → 20 MW of gas; one more km³ at TERM saves (50 − 3)/0.6 $, so the
  // gas price is 78.333 $/km³ and the tank value 0.6 · 78.333 = 47 $/m³:
  // ρ_g · λ_node = fcr · Δ · ϑ_tank (send-out interior, uncapped).
  GasNodeCase c;
  c.nstages = 1;
  c.hours = 1.0;
  c.eini = 20.0;
  c.backup_capacity = 200.0;
  c.build();
  GasNodeSolved s(c);
  REQUIRE(s.solve());
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(20.0));
  CHECK(s.vend(0) == doctest::Approx(0.0).epsilon(1e-9).scale(1.0));
  const auto lambda = std::abs(s.li().get_row_dual()[s.node_row(0)]);
  const auto theta = std::abs(s.li().get_row_dual()[s.tank_row(0)]);
  CHECK(lambda == doctest::Approx(47.0 / 0.6));
  CHECK(theta == doctest::Approx(47.0));
  CHECK(theta == doctest::Approx(c.regas_factor * lambda));
}

TEST_CASE(  // NOLINT
    "LngTerminal gas_node: the network uses the surplus before the ship, "
    "no flare")
{
  // eini 900, emax 1000, a 600 m³ cargo lands at the start of stage 2
  // (arrival mode, hard room bound): stage 1 must send out ≥ 500 m³.  A
  // 500 MW network plant (VOM 3 $/MWh against the 50 $/MWh backup) uses
  // all 1 500 m³ (1 m³ = 0.6 km³ = 1 MWh), so nothing is flared at the
  // node, whatever the flare cost: 3·1 500 + 50·500 = 29 500 $.
  for (const double f : {0.01, LngTerminal::default_flare_cost}) {
    GasNodeCase c;
    c.gas_capacity = 500.0;
    c.flare = true;
    c.build();
    c.tank().delivery = std::vector<Real> {0.0, 600.0};
    c.tank().delivery_mode = "arrival";
    c.tank().flare_cost = f;
    GasNodeSolved s(c);
    REQUIRE(s.room(1).has_value());
    REQUIRE(s.solve());
    const auto fl = s.flare(0);
    REQUIRE(fl.has_value());
    CHECK(s.sol(fl.value_or(ColIndex {}))
          == doctest::Approx(0.0).epsilon(1e-9));
    CHECK(s.sol(s.regas(0).value_or(ColIndex {})) >= 50.0 - 1e-6);
    CHECK(s.gen(Uid {1}, 0) + s.gen(Uid {1}, 1) == doctest::Approx(150.0));
    CHECK(s.vend(1) == doctest::Approx(0.0).epsilon(1e-9).scale(1.0));
    CHECK(s.li().get_obj_value() == doctest::Approx(29'500.0));
  }
}

TEST_CASE(  // NOLINT
    "LngTerminal gas_node: one send-out capacity for the network and the "
    "linked generators")
{
  // A second gas unit `direct` (uid 3, VOM 3 $/MWh, 1 m³/MWh) is linked
  // to the tank directly; the network unit costs 3 $/MWh too.  sendout_max
  // 50 m³/h caps the sum: 50 MW of gas in total, the backup the rest.
  GasNodeCase c;
  c.nstages = 1;
  c.gas_capacity = 500.0;
  c.backup_capacity = 200.0;
  c.build();
  c.system.generator_array.push_back(Generator {
      .uid = Uid {3},
      .name = "direct",
      .bus = Uid {1},
      .gcost = 3.0,
      .capacity = 500.0,
  });
  c.tank().generators = {
      {
          .generator = Uid {3},
          .heat_rate = 1.0,
      },
  };
  c.tank().sendout_max = 50.0;
  GasNodeSolved s(c);
  const auto r = s.regas(0);
  REQUIRE(r.has_value());
  const auto col = r.value_or(ColIndex {});
  const auto& rows = s.lng().sendout_rows();
  REQUIRE(rows.size() == 1);
  const auto srow =
      rows.at({s.scenario().uid(), s.stage(0).uid()}).at(s.first_block(0));
  CHECK(s.li().get_coeff(srow, col) == doctest::Approx(1.0));
  REQUIRE(s.solve());
  CHECK(s.gen(Uid {1}, 0) + s.gen(Uid {3}, 0) == doctest::Approx(50.0));
  CHECK(s.gen(Uid {2}, 0) == doctest::Approx(50.0));
  CHECK(s.sol(col) + s.gen(Uid {3}, 0) == doctest::Approx(50.0));
}

TEST_CASE(  // NOLINT
    "LngTerminal without gas_node: no send-out column")
{
  // Directly linked tank (the 30 MW plant, 1 m³/MWh, against the
  // 50 $/MWh backup; no cargo) with an unrelated gas node in the
  // system: no send-out column, `regas_factor` is inert, the LP and its
  // optimum are unchanged: 2 · 10 · (30·3 + 70·50) = 71 800 $.
  const auto make = [](std::optional<Real> rf)
  {
    GasNodeCase c;
    c.attach = false;
    c.build();
    c.system.gas_turbine_array.clear();
    c.tank().generators = {
        {
            .generator = Uid {1},
            .heat_rate = 1.0,
        },
    };
    c.tank().regas_factor = rf;
    return c;
  };
  auto c0 = make(std::nullopt);
  GasNodeSolved s0(c0);
  CHECK(s0.lng().regas_cols().empty());
  CHECK(s0.lng().flare_cols().empty());
  REQUIRE(s0.solve());
  CHECK(s0.li().get_obj_value() == doctest::Approx(71'800.0));

  auto c1 = make(0.5);
  GasNodeSolved s1(c1);
  CHECK(s1.lng().regas_cols().empty());
  CHECK(s1.li().get_numrows() == s0.li().get_numrows());
  CHECK(s1.li().get_numcols() == s0.li().get_numcols());
  REQUIRE(s1.solve());
  CHECK(s1.li().get_obj_value() == doctest::Approx(71'800.0));
}

TEST_CASE(  // NOLINT
    "LngTerminal gas_node: the flare takes what the network cannot")
{
  // Same room case with the 30 MW network plant and the gas-side flare
  // at TERM: stage 1 vaporizes 500 m³, the plant burns 300 m³ of them and
  // the other 200 m³ (20 m³/h of LNG = 12 km³/h of gas) are flared at
  // the node: 3·600 + 50·1 400 + 120 km³ · c = 71 800 + 200 · 0.6 · c $
  // (c = 1.1/0.6 $/km³, i.e. 1.1 $/m³_LNG); one m³ of room is worth
  // 0.6 · c = 1.1 $/m³.
  const double f = LngTerminal::default_flare_cost * 0.6;  // $/m³_LNG
  GasNodeCase c;
  c.flare = true;
  c.build();
  c.tank().delivery = std::vector<Real> {0.0, 600.0};
  c.tank().delivery_mode = "arrival";
  GasNodeSolved s(c);
  REQUIRE(s.solve());
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(30.0));
  // The vaporizers take the plant's gas and the flare's: 30 + 20 m³/h.
  CHECK(s.sol(s.regas(0).value_or(ColIndex {})) == doctest::Approx(50.0));
  CHECK(s.sol(s.flare(0).value_or(ColIndex {})) == doctest::Approx(12.0));
  CHECK(s.vend(0) == doctest::Approx(400.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(71'800.0 + (200.0 * f)));
  CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
        == doctest::Approx(f));
}

TEST_CASE("LngTerminal gas_node: PAMPL lng_terminal.regas")  // NOLINT
{
  // The VOM-only 500 MW plant would take 90 MW (900 m³ over 10 h); the
  // user row caps the send-out at 10 m³/h = 6 km³/h = 10 MW.
  GasNodeCase c;
  c.nstages = 1;
  c.gas_capacity = 500.0;
  c.backup_capacity = 200.0;
  c.build();
  c.system.user_constraint_array = {
      {
          .uid = Uid {1},
          .name = "regas_cap",
          .expression = "lng_terminal('gnl').regas <= 10",
      },
  };
  GasNodeSolved s(c);
  REQUIRE(s.solve());
  CHECK(s.sol(s.regas(0).value_or(ColIndex {})) == doctest::Approx(10.0));
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(10.0));
  CHECK(s.gen(Uid {2}, 0) == doctest::Approx(90.0));
}

TEST_CASE("validate_planning - LngTerminal gas_node")  // NOLINT
{
  const auto has_error = [](const ValidationResult& r, std::string_view needle)
  {
    return std::ranges::any_of(r.errors,
                               [needle](const std::string& m)
                               { return m.contains(needle); });
  };
  GasNodeCase c;
  c.build();
  Planning p;
  p.system = c.system;
  p.simulation = c.simulation;

  SUBCASE("attached terminal passes")
  {
    CHECK_FALSE(has_error(validate_planning(p), "LngTerminal"));
  }

  SUBCASE("unknown gas node")
  {
    p.system.lng_terminal_array[0].gas_node = SingleId {Name {"NOPE"}};
    CHECK(has_error(validate_planning(p),
                    "LngTerminal 'gnl' (uid 1): gas_node: references "
                    "non-existent GasNode"));
  }

  SUBCASE("non-positive regas_factor")
  {
    p.system.lng_terminal_array[0].regas_factor = 0.0;
    CHECK(has_error(validate_planning(p),
                    "LngTerminal 'gnl' (uid 1): regas_factor: 0"));
  }

  SUBCASE("an lng_regas GasSupply at the same node double-counts")
  {
    p.system.gas_supply_array = {
        {
            .uid = Uid {1},
            .name = "REGAS",
            .type = Name {"lng_regas"},
            .gas_node = Uid {1},
            .fmax = 100.0,
        },
    };
    CHECK(has_error(validate_planning(p),
                    "also has the lng_regas GasSupply 'REGAS'"));
  }

  SUBCASE("a pipeline-import GasSupply at the node is fine")
  {
    p.system.gas_supply_array = {
        {
            .uid = Uid {1},
            .name = "PIPE",
            .type = Name {"pipeline_import"},
            .gas_node = Uid {1},
            .fmax = 100.0,
        },
    };
    CHECK_FALSE(has_error(validate_planning(p), "LngTerminal"));
  }
}
