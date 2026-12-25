// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lng_terminal_arrival.cpp
 * @brief     LngTerminal `delivery_mode = "arrival"` and the hard room
 *            bound of a landing cargo (`room_bound`)
 */
#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/gas_node.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/lng_terminal.hpp>
#include <gtopt/lng_terminal_lp.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace
{

/// 1 bus; GAS: a small tank-fed plant (30 MW) whose gcost is only its
/// non-fuel VOM (3 $/MWh: the tank gas is paid on the ship), and a
/// thermal BACKUP (50 $/MWh) it displaces; `nstages` stages of `nblocks`
/// blocks of `hours` each.  The plant cannot burn more than 300 m³ in a
/// 10-h stage: a surplus it cannot take before a ship needs an outlet
/// (`surplus_mode`), else the LP is infeasible.
struct ArrivalCase
{
  Real demand {100.0};
  Real gas_cost {3.0};
  Real gas_capacity {30.0};
  Real backup_cost {50.0};
  Real backup_capacity {70.0};
  Real heat_rate {1.0};
  Real eini {900.0};
  Real emax {1000.0};
  Real emin {0.0};
  Real bog {0.0};  ///< annual_standing_loss [p.u./year]
  int nstages {2};
  int nblocks {1};
  Real hours {10.0};
  /// Gas-side flare: a terminal GasNode `gnl_gas`, ``surplus_mode =
  /// "flare"`` and `flare_capacity` 600 km³/h (= 1 000 m³_LNG/h, never
  /// binding here; tests that probe the capacity reset it).  The flare
  /// costs 1.1/0.6 $/km³ = 1.1 $/m³_LNG.  Off by default.
  bool flare {false};

  System system;
  Simulation simulation;

  void build()
  {
    system = System {
        .name = "arrival",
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
        .lng_terminal_array =
            {
                {
                    .uid = Uid {1},
                    .name = "gnl",
                    .emin = emin,
                    .emax = emax,
                    .eini = eini,
                    .annual_standing_loss = bog,
                    .use_state_variable = true,
                    .generators =
                        {
                            {
                                .generator = Uid {1},
                                .heat_rate = heat_rate,
                            },
                        },
                },
            },
    };
    if (flare) {
      system.gas_node_array = {
          {
              .uid = Uid {1},
              .name = "gnl_gas",
          },
      };
      auto& t = system.lng_terminal_array.front();
      t.gas_node = SingleId {Uid {1}};
      t.surplus_mode = "flare";
      t.flare_capacity = 600.0;
    }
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

struct ArrivalSolved
{
  PlanningOptionsLP options;
  SimulationLP simulation_lp;
  SystemLP system_lp;

  explicit ArrivalSolved(ArrivalCase& c, bool lp_reduction = false)
      : options(make_options(lp_reduction))
      , simulation_lp(c.simulation, options)
      , system_lp(c.system, simulation_lp)
  {
  }

  static PlanningOptionsLP make_options(bool lp_reduction)
  {
    PlanningOptions opts;
    opts.model_options.demand_fail_cost = 10'000.0;
    opts.model_options.scale_objective = 1.0;
    if (lp_reduction) {
      opts.model_options.lp_reduction = true;
    }
    return PlanningOptionsLP {opts};
  }

  [[nodiscard]] auto& li() { return system_lp.linear_interface(); }
  [[nodiscard]] const auto& lng() const
  {
    return system_lp.elements<LngTerminalLP>().front();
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

  /// Bus price [$/MWh] in the first block of stage `t`.
  ///
  /// `get_row_dual()` is LP-space and cost_factor-folded ($ per block);
  /// like `OutputContext::add_row_dual` (block rows ×
  /// `block_icost_factors()`), divide by `cost_factor(s, t, b)` =
  /// probability × discount × block duration to get $/MWh.
  [[nodiscard]] double price(int t)
  {
    const auto& s = stage(t);
    const auto& b = s.blocks().front();
    const auto& bus = system_lp.elements<BusLP>().front();
    return li().get_row_dual()[bus.balance_rows_at(scenario(), s).at(b.uid())]
        / CostHelper::cost_factor(scenario(), s, b);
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

  [[nodiscard]] std::optional<ColIndex> diversion(int t) const
  {
    const auto it =
        lng().diversion_cols().find({scenario().uid(), stage(t).uid()});
    if (it == lng().diversion_cols().end()) {
      return std::nullopt;
    }
    return it->second;
  }

  /// Gas-side flare [km³/h] in the first block of stage `t` (−1 = none).
  [[nodiscard]] double flare(int t)
  {
    const auto it = lng().flare_cols().find({scenario().uid(), stage(t).uid()});
    if (it == lng().flare_cols().end() || it->second.empty()) {
      return -1.0;
    }
    return sol(it->second.begin()->second);
  }

  bool solve()
  {
    const auto r = li().resolve();
    return r.has_value() && r.value() == 0;
  }
};

/// Stage 2 lands a 600 m³ cargo into a 1000 m³ tank holding 900 m³.
void arrival_with_cargo(ArrivalCase& c, std::optional<std::string> mode)
{
  c.build();
  c.tank().delivery = std::vector<Real> {0.0, 600.0};
  if (mode) {
    c.tank().delivery_mode = *mode;
  }
}

/// Literature-scale terminal (cases/lng_bog_room_2w): 160 000 m³ tank,
/// heel 10 000 m³, BOG 0.1 %/day, CCGTs at 0.3 m³/MWh with VOM 3 $/MWh,
/// 2 000 MW of free renewables, demand 2 500 MW, 168-h weeks.
/// Boil-off handling of the literature terminal: 0.7 % of the stock
/// boils off per 168-h week, handled at the default 1.1 $/m³ (the flare
/// O&M): 0.0077 $ per m³ held into a week, 840 m³ of the initial
/// 120 000 m³ in week 1 (924 $).
constexpr double bog_hold = 0.007 * 1.1;

[[nodiscard]] ArrivalCase literature_terminal()
{
  ArrivalCase c;
  c.demand = 2'500.0;
  c.gas_cost = 3.0;
  c.gas_capacity = 2'400.0;
  c.backup_cost = 0.0;
  c.backup_capacity = 2'000.0;
  c.heat_rate = 0.3;
  c.eini = 120'000.0;
  c.emax = 160'000.0;
  c.emin = 10'000.0;
  c.bog = 0.365;
  c.hours = 168.0;
  return c;
}

}  // namespace

TEST_CASE("LngTerminal delivery_mode parsing")  // NOLINT
{
  LngTerminal t;
  CHECK_FALSE(t.delivery_mode.has_value());
  CHECK_FALSE(t.room_bound.has_value());
  CHECK(t.delivery_mode_enum() == LngDeliveryMode::uniform);
  t.delivery_mode = "arrival";
  CHECK(t.delivery_mode_enum() == LngDeliveryMode::arrival);
  t.delivery_mode = "uniform";
  CHECK(t.delivery_mode_enum() == LngDeliveryMode::uniform);
  t.delivery_mode = "bogus";
  CHECK_FALSE(t.delivery_mode_enum().has_value());
}

TEST_CASE("LngTerminal unknown delivery_mode fails the build")  // NOLINT
{
  ArrivalCase c;
  arrival_with_cargo(c, "bogus");
  CHECK_THROWS(ArrivalSolved {c});
}

TEST_CASE("LngTerminal arrival lands the cargo in the first block")  // NOLINT
{
  // One stage of two 10-h blocks; a 600 m³ cargo.
  ArrivalCase c;
  c.nstages = 1;
  c.nblocks = 2;
  c.eini = 100.0;
  c.build();
  c.tank().delivery = 600.0;
  c.tank().delivery_mode = "arrival";
  ArrivalSolved s(c);

  const auto& st = s.stage(0);
  const auto& rows = s.lng().energy_rows_at(s.scenario(), st);
  const auto b1 = st.blocks()[0].uid();
  const auto b2 = st.blocks()[1].uid();
  // Only the first block's balance gets the cargo: rate 60 m³/h × 10 h.
  bool first = false;
  bool second = false;
  for (int j = 0; j < s.li().get_numcols(); ++j) {
    const ColIndex col {j};
    if (s.li().get_col_low()[col] == doctest::Approx(60.0)
        && s.li().get_col_upp()[col] == doctest::Approx(60.0))
    {
      first = first || s.li().get_coeff(rows.at(b1), col) != 0.0;
      second = second || s.li().get_coeff(rows.at(b2), col) != 0.0;
    }
  }
  CHECK(first);
  CHECK_FALSE(second);

  // Room row: V_start ≤ emax − cargo = 400, on the eini column.
  const auto r = s.room(0);
  REQUIRE(r.has_value());
  CHECK(s.li().get_row_upp()[r.value_or(RowIndex {})]
        == doctest::Approx(400.0));
  const auto v0 = s.lng().eini_col_at(s.scenario(), st);
  CHECK(s.li().get_coeff(r.value_or(RowIndex {}), v0) == doctest::Approx(1.0));

  REQUIRE(s.solve());
  // 100 + 600 − 2 blocks × 10 h × 30 MW (the 30 MW plant at capacity;
  // the tank never exceeds emax, so nothing is flared).
  CHECK(s.vend(0) == doctest::Approx(700.0 - (2 * 10.0 * 30.0)));
}

TEST_CASE(  // NOLINT
    "LngTerminal room bound: the gas-side flare takes what the plant "
    "cannot")
{
  // eini 900, emax 1000, cargo 600 lands at the start of stage 2: the
  // ship berths only if V_end(1) ≤ 400.  The 30 MW plant burns at most
  // 300 m³ in stage 1 (and does: 3 $/MWh against the 50 $/MWh backup);
  // the vaporizers send out 20 m³/h more = 12 km³/h of gas that the flare
  // at `gnl_gas` burns (1.1/0.6 $/km³ = 1.1 $/m³_LNG).
  // Objective 3·600 + 50·1400 + 1.1·200 = 72 020 $; one more m³ of room
  // saves one m³ of flare: room dual 1.1 $/m³.
  ArrivalCase c;
  c.flare = true;
  arrival_with_cargo(c, "arrival");
  ArrivalSolved s(c);
  REQUIRE(s.room(1).has_value());
  CHECK_FALSE(s.room(0).has_value());  // no cargo in stage 1
  REQUIRE(s.solve());
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(30.0));
  CHECK(s.gen(Uid {2}, 0) == doctest::Approx(70.0));
  CHECK(s.gen(Uid {1}, 1) == doctest::Approx(30.0));
  CHECK(s.flare(0) == doctest::Approx(12.0));
  CHECK(s.vend(0) == doctest::Approx(400.0));
  CHECK(s.vend(1) == doctest::Approx(700.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(72'020.0));
  CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
        == doctest::Approx(LngTerminal::default_flare_cost * 0.6));
}

TEST_CASE("LngTerminal room bound is hard without flare or release")  // NOLINT
{
  // Hard take-or-pay (the default without diversion data) and no flare
  // (the default): the plant cannot make the 200 m³, the ship cannot
  // berth, the LP is infeasible — a real data / physics signal.
  ArrivalCase c;
  c.flare = false;
  arrival_with_cargo(c, "arrival");
  ArrivalSolved s(c);
  CHECK_FALSE(s.solve());
}

TEST_CASE(
    "LngTerminal uniform and room_bound=false keep the former LP")  // NOLINT
{
  // Without the room row the tank only needs V ≤ emax at block ends:
  // 900 − b1 + 600 − b2 ≤ 1000 is met by the 300 m³ each stage burns
  // anyway, so nothing is flared: 3·600 + 50·1400 = 71 800 $.
  ArrivalCase base;
  arrival_with_cargo(base, std::nullopt);
  ArrivalSolved s0(base);
  const auto rows0 = s0.li().get_numrows();
  const auto cols0 = s0.li().get_numcols();
  REQUIRE(s0.solve());
  CHECK(s0.li().get_obj_value() == doctest::Approx(71'800.0));
  CHECK(s0.lng().room_rows().empty());

  ArrivalCase uni;
  arrival_with_cargo(uni, "uniform");
  ArrivalSolved s1(uni);
  CHECK(s1.li().get_numrows() == rows0);
  CHECK(s1.li().get_numcols() == cols0);

  ArrivalCase off;
  arrival_with_cargo(off, "arrival");
  off.tank().room_bound = false;
  ArrivalSolved s2(off);
  CHECK(s2.lng().room_rows().empty());
  REQUIRE(s2.solve());
  CHECK(s2.li().get_obj_value() == doctest::Approx(71'800.0));
}

TEST_CASE("LngTerminal arrival under lp_reduction folds the cargo")  // NOLINT
{
  ArrivalCase c;
  c.flare = true;
  arrival_with_cargo(c, "arrival");
  c.tank().delivery_cost = 2.0;  // $/m³: constant 1 200 $
  ArrivalSolved s(c, /*lp_reduction=*/true);
  REQUIRE(s.room(1).has_value());
  REQUIRE(s.solve());
  CHECK(s.li().get_obj_value() == doctest::Approx(72'020.0 + 1'200.0));
  CHECK(s.vend(0) == doctest::Approx(400.0));
}

TEST_CASE("LngTerminal spot cargo needs room before berthing")  // NOLINT
{
  // No scheduled cargo; a continuous spot slot in stage 2 (300 m³ each):
  // its column enters the stage's room row with coefficient fcr · 300.
  ArrivalCase c;
  c.build();
  c.tank().delivery_mode = "arrival";
  c.tank().spot_cargo_volume = 300.0;
  c.tank().spot_cargo_max = std::vector<Real> {0.0, 1.0};
  c.tank().spot_cost = 1.0;
  ArrivalSolved s(c);
  const auto r = s.room(1);
  REQUIRE(r.has_value());
  CHECK(s.li().get_row_upp()[r.value_or(RowIndex {})]
        == doctest::Approx(1000.0));
  const auto spot =
      s.lng().spot_cols().at({s.scenario().uid(), s.stage(1).uid()});
  CHECK(s.li().get_coeff(r.value_or(RowIndex {}), spot)
        == doctest::Approx(300.0));
}

TEST_CASE("LngTerminal BOG + heel + room: hand-verified terminal")  // NOLINT
{
  // Literature-scale terminal (see cases/lng_bog_room_2w/README.md):
  // 160 000 m³ tank, heel 10 000 m³, BOG 0.1 %/day (0.365 p.u./year,
  // 0.7 % per 168-h week), eini 120 000 m³, one 150 000 m³ cargo at the
  // start of week 2.  CCGTs at 0.3 m³/MWh, VOM 3 $/MWh; 2 000 MW of
  // free renewables, demand 2 500 MW.  Burn route only (hard mode, as
  // in the case; the flare / reroute variants are below).  Room before
  // the ship:
  //   120 000 · (1 − 0.007) − b1 ≤ 160 000 − 150 000  →  b1 = 109 160 m³
  // = 363 866.67 MWh = 2 165.873 MW in week 1 (renewables curtailed).
  // Week 2 burns the economic 500 MW = 25 200 m³.  BOG handled at
  // 1.1 $/m³: (840 + 70) m³ → 1 001 $.
  ArrivalCase c = literature_terminal();
  c.flare = false;
  c.build();
  c.tank().delivery = std::vector<Real> {0.0, 150'000.0};
  c.tank().delivery_mode = "arrival";
  ArrivalSolved s(c);
  REQUIRE(s.solve());
  CHECK(s.vend(0) == doctest::Approx(10'000.0));
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(109'160.0 / 0.3 / 168.0));
  CHECK(s.gen(Uid {1}, 1) == doctest::Approx(500.0));
  // 10 000 · 0.993 + 150 000 − 25 200 = 134 730 m³
  CHECK(s.vend(1) == doctest::Approx(134'730.0));
  CHECK(s.li().get_obj_value()
        == doctest::Approx((3.0 * ((109'160.0 + 25'200.0) / 0.3))
                           + (1.1 * (840.0 + 70.0))));
  // One more m³ of room saves 1/0.3 MWh of forced gas at 3 $/MWh, less
  // the handling of the 0.007 m³ it then boils off in week 2.
  CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
        == doctest::Approx((3.0 / 0.3) - bog_hold));

  // Uniform delivery: the room comes from week 2's own burn (cheaper by
  // the BOG factor): 0.993·b1 + b2 ≥ 108 325.88 with b1 = 25 200.
  ArrivalCase u = c;
  u.tank().delivery_mode = "uniform";
  ArrivalSolved su(u);
  REQUIRE(su.solve());
  CHECK(su.gen(Uid {1}, 0) == doctest::Approx(500.0));
  const double b2 = ((119'160.0 - 25'200.0) * 0.993) + 150'000.0 - 160'000.0;
  CHECK(su.gen(Uid {1}, 1) == doctest::Approx(b2 / 0.3 / 168.0));
}

// ── Cargo reroute (surplus_mode = "reroute") ─────────────────────────────
//
// The rerouted share x of the stage cargo earns its net-back v
// (`diversion_value`, required) less the optional `diversion_cost` c
// (default 0): column cost (c − v)·D·x ≤ 0, a legitimate revenue.  The
// tank gas then carries the opportunity cost v − c ≥ 0, so rerouting
// never makes a price negative.

namespace
{

/// The toy room case (900 m³ + a 600 m³ cargo at stage 2, 30 MW plant)
/// with the reroute outlet and net-back `value` [$/m³].
[[nodiscard]] ArrivalCase toy_reroute(double value)
{
  ArrivalCase c;
  arrival_with_cargo(c, "arrival");
  c.tank().surplus_mode = "reroute";
  c.tank().diversion_value = value;
  return c;
}

/// Scarce-gas reroute case (the scipy check of the branch): one 1 000 m³
/// cargo lands at stage 1 into an empty tank; a 200 MW unit (VOM
/// 3 $/MWh, 0.3 m³/MWh) against a 150 $/MWh diesel, demand 100 MW, two
/// 10-h stages.  Cargo price 214 $/m³ (sunk), net-back 214 − 3.21 =
/// 210.79 $/m³.
[[nodiscard]] ArrivalCase scarce_reroute(double cargo)
{
  ArrivalCase c;
  c.gas_capacity = 200.0;
  c.backup_cost = 150.0;
  c.backup_capacity = 100.0;
  c.heat_rate = 0.3;
  c.eini = 0.0;
  c.build();
  c.tank().delivery = std::vector<Real> {cargo, 0.0};
  c.tank().delivery_mode = "arrival";
  c.tank().delivery_cost = 214.0;
  c.tank().surplus_mode = "reroute";
  c.tank().diversion_cost = 3.21;
  c.tank().diversion_value = 214.0;
  return c;
}

}  // namespace

TEST_CASE("LngTerminal diversion fields default to unset")  // NOLINT
{
  const LngTerminal t;
  CHECK_FALSE(t.diversion_cost.has_value());
  CHECK_FALSE(t.diversion_value.has_value());
  CHECK_FALSE(t.diversion_max.has_value());
  CHECK_FALSE(t.diversion_integer.has_value());
  CHECK(LngTerminal::default_diversion_cost == doctest::Approx(0.0));

  // Flare mode: no reroute column (the flare makes the room).
  ArrivalCase c;
  c.flare = true;
  arrival_with_cargo(c, "arrival");
  ArrivalSolved s(c);
  CHECK(s.lng().diversion_cols().empty());
  REQUIRE(s.solve());
  CHECK(s.li().get_obj_value() == doctest::Approx(72'020.0));
}

TEST_CASE("LngTerminal diversion column coefficients")  // NOLINT
{
  // The column acts on the cargo before it enters the tank: +600 in the
  // landing block's balance, −600 in the room row; its cost is the
  // revenue (0 − 20)·600 < 0.
  auto c = toy_reroute(20.0);
  ArrivalSolved s(c);
  CHECK_FALSE(s.diversion(0).has_value());  // no cargo in stage 1
  const auto x = s.diversion(1).value_or(ColIndex {});
  REQUIRE(s.diversion(1).has_value());
  CHECK(s.li().get_col_upp()[x] == doctest::Approx(1.0));
  CHECK_FALSE(s.li().is_integer(x));
  const auto& st = s.stage(1);
  const auto erow =
      s.lng().energy_rows_at(s.scenario(), st).at(st.blocks().front().uid());
  CHECK(s.li().get_coeff(erow, x) == doctest::Approx(600.0));
  CHECK(s.li().get_coeff(s.room(1).value_or(RowIndex {}), x)
        == doctest::Approx(-600.0));
  CHECK(s.li().get_obj_coeff()[x] < 0.0);
}

TEST_CASE("LngTerminal reroute sells the cargo the plant cannot use")  // NOLINT
{
  // Net-back 20 $/m³ < the 47 $/m³ the plant saves: the plant still
  // burns 300 m³ per stage; the gas it cannot use (no end value) is
  // rerouted whole, x = 1: 71 800 − 20·600 = 59 800 $.  The backup sets
  // both prices (50 $/MWh); the room is slack.  The backup gets head room
  // (100 MW): at exactly 70 MW both units sit on their caps and the bus
  // dual is any value in [50, demand_fail_cost] (CPLEX returns 10 000).
  auto c = toy_reroute(20.0);
  c.system.generator_array[1].capacity = 100.0;
  ArrivalSolved s(c);
  REQUIRE(s.solve());
  CHECK(s.sol(s.diversion(1).value_or(ColIndex {})) == doctest::Approx(1.0));
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(30.0));
  CHECK(s.gen(Uid {1}, 1) == doctest::Approx(30.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(59'800.0));
  CHECK(s.price(0) == doctest::Approx(50.0));
  CHECK(s.price(1) == doctest::Approx(50.0));
  CHECK(s.vend(1) == doctest::Approx(300.0));
}

TEST_CASE(  // NOLINT
    "LngTerminal reroute: bus price = VOM + heat_rate x net-back")
{
  SUBCASE("ORV (alpha = 0)")
  {
    // The gas is scarce: 600 m³ cover the 2 000 MWh of demand, the other
    // 400 m³ are rerouted (x = 0.4).  The marginal m³ is sold at
    // 210.79 $/m³ or burnt: price 3 + 0.3·210.79 = 66.237 $/MWh in both
    // stages.  214·1 000 − 210.79·400 + 3·2 000 = 135 684 $ (scipy).
    auto c = scarce_reroute(1'000.0);
    ArrivalSolved s(c);
    REQUIRE(s.solve());
    CHECK(s.sol(s.diversion(0).value_or(ColIndex {})) == doctest::Approx(0.4));
    CHECK(s.price(0) == doctest::Approx(3.0 + (0.3 * 210.79)));
    CHECK(s.price(1) == doctest::Approx(3.0 + (0.3 * 210.79)));
    CHECK(s.li().get_obj_value() == doctest::Approx(135'684.0));
  }

  SUBCASE("SCV (alpha = 2 %): the heat rate grows by 1/(1 - alpha)")
  {
    // The vaporizer burns 2 % of the gas: the plant draws 0.3/0.98
    // m³/MWh of LNG; price 3 + 0.3/0.98·210.79 = 67.5276 $/MWh,
    // x = 1 − 600/0.98/1 000 (scipy: 138 265.102 $).
    auto c = scarce_reroute(1'000.0);
    c.tank().regas_fuel_share = 0.02;
    ArrivalSolved s(c);
    REQUIRE(s.solve());
    CHECK(s.sol(s.diversion(0).value_or(ColIndex {}))
          == doctest::Approx(1.0 - (600.0 / 0.98 / 1'000.0)));
    CHECK(s.price(0) == doctest::Approx(3.0 + (0.3 / 0.98 * 210.79)));
    CHECK(s.li().get_obj_value() == doctest::Approx(138'265.102));
  }

  SUBCASE("no surplus: no reroute")
  {
    // A 500 m³ cargo covers 1 666.67 MWh: all burnt (490 $/m³ of diesel
    // saved > 210.79), x = 0, diesel sets 150 $/MWh: 162 000 $.
    auto c = scarce_reroute(500.0);
    ArrivalSolved s(c);
    REQUIRE(s.solve());
    CHECK(s.sol(s.diversion(0).value_or(ColIndex {}))
          == doctest::Approx(0.0).epsilon(1e-9).scale(1.0));
    CHECK(s.price(0) == doctest::Approx(150.0));
    CHECK(s.li().get_obj_value() == doctest::Approx(162'000.0));
  }
}

TEST_CASE(  // NOLINT
    "LngTerminal reroute under room pressure with free renewables: no "
    "negative price")
{
  // 900 m³ in the tank, a 600 m³ cargo at stage 2, 100 MW of free solar
  // in stage 1 only.  Hard mode would burn 500 m³ in stage 1 against the
  // sun; the reroute sells the cargo instead (x = 1): stage 1 runs on
  // solar, stage 2 burns 300 m³: 214·600 − 210.79·600 + 3·1 000 =
  // 4 926 $.  Prices never negative: stage 1 in [0, 3], stage 2 the VOM.
  auto c = scarce_reroute(0.0);
  c.eini = 900.0;
  c.build();
  c.system.generator_array.push_back(Generator {
      .uid = Uid {3},
      .name = "solar",
      .bus = Uid {1},
      .gcost = 0.0,
      .capacity = std::vector<Real> {100.0, 0.0},
  });
  c.tank().delivery = std::vector<Real> {0.0, 600.0};
  c.tank().delivery_mode = "arrival";
  c.tank().delivery_cost = 214.0;
  c.tank().surplus_mode = "reroute";
  c.tank().diversion_cost = 3.21;
  c.tank().diversion_value = 214.0;
  ArrivalSolved s(c);
  REQUIRE(s.solve());
  CHECK(s.sol(s.diversion(1).value_or(ColIndex {})) == doctest::Approx(1.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(4'926.0));
  CHECK(s.price(0) >= -1e-9);
  CHECK(s.price(0) <= 3.0 + 1e-9);
  CHECK(s.price(1) == doctest::Approx(3.0));
}

TEST_CASE("LngTerminal diversion_max caps the release")  // NOLINT
{
  // At most 50 % = 300 m³ of the cargo rerouted (the room needs 200):
  // x = 0.5, 71 800 − 20·300 = 65 800 $.  At 20 % the room cannot be
  // made (needs x ≥ 1/3): infeasible, a data signal.
  auto c = toy_reroute(20.0);
  c.tank().diversion_max = 0.5;
  ArrivalSolved s(c);
  REQUIRE(s.solve());
  CHECK(s.sol(s.diversion(1).value_or(ColIndex {})) == doctest::Approx(0.5));
  CHECK(s.li().get_obj_value() == doctest::Approx(65'800.0));

  auto c2 = toy_reroute(20.0);
  c2.tank().diversion_max = 0.2;
  ArrivalSolved s2(c2);
  CHECK_FALSE(s2.solve());
}

TEST_CASE("LngTerminal binary diversion is all or nothing")  // NOLINT
{
  auto c = toy_reroute(20.0);
  c.tank().diversion_integer = true;
  ArrivalSolved s(c);
  const auto x = s.diversion(1).value_or(ColIndex {});
  CHECK(s.li().is_integer(x));
  REQUIRE(s.solve());
  CHECK(s.sol(x) == doctest::Approx(1.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(59'800.0));
}

TEST_CASE(
    "LngTerminal uniform-mode diversion spreads over the blocks")  // NOLINT
{
  // Uniform delivery over two 10-h blocks: the release leaves each
  // block's balance in proportion to its duration (300 m³ per block).
  ArrivalCase c;
  c.nstages = 1;
  c.nblocks = 2;
  c.eini = 100.0;
  c.build();
  c.tank().delivery = 600.0;
  c.tank().surplus_mode = "reroute";
  c.tank().diversion_value = 1.0;
  ArrivalSolved s(c);
  const auto x = s.diversion(0).value_or(ColIndex {});
  REQUIRE(s.diversion(0).has_value());
  CHECK(s.lng().room_rows().empty());
  const auto& st = s.stage(0);
  const auto& rows = s.lng().energy_rows_at(s.scenario(), st);
  for (const auto& b : st.blocks()) {
    CHECK(s.li().get_coeff(rows.at(b.uid()), x) == doctest::Approx(300.0));
  }
}

// ── surplus_mode on the literature terminal with free renewables ─────────
//
// The ship needs 83 960 m³ of room that the economic burn (500 MW) does
// not make.  Burning them only curtails free renewables (3/0.3 = 10 $/m³
// of VOM).

namespace
{

[[nodiscard]] ArrivalCase literature_with_mode(std::string_view mode)
{
  ArrivalCase c = literature_terminal();
  c.flare = mode == "flare";
  c.build();
  c.tank().delivery = std::vector<Real> {0.0, 150'000.0};
  c.tank().delivery_mode = "arrival";
  c.tank().surplus_mode = std::string {mode};
  return c;
}

}  // namespace

TEST_CASE(
    "LngTerminal surplus_mode hard: burn, renewables curtailed")  // NOLINT
{
  // No reroute, no flare: the CCGT burns 109 160 m³ in week 1
  // (2 165.873 MW, renewables curtailed to 334.127 MW):
  // 3·134 360/0.3 = 1 343 600 $.  Room dual −10 $/m³, but the bus
  // price is the curtailed renewables' 0 $/MWh (3 − 0.3·10), not
  // negative; 3 $/MWh in week 2.  BOG handling (840 + 70) m³ · 1.1 $.
  auto c = literature_with_mode("hard");
  ArrivalSolved s(c);
  CHECK_FALSE(s.lng().reroute());
  CHECK_FALSE(s.lng().has_flare());
  CHECK(s.lng().diversion_cols().empty());
  CHECK(s.lng().flare_cols().empty());
  REQUIRE(s.solve());
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(109'160.0 / 0.3 / 168.0));
  CHECK(s.gen(Uid {2}, 0) == doctest::Approx(2'500.0 - (109'160.0 / 50.4)));
  CHECK(s.vend(0) == doctest::Approx(10'000.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(1'343'600.0 + 1'001.0));
  CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
        == doctest::Approx(10.0 - bog_hold));
  CHECK(s.price(0) == doctest::Approx(0.0).epsilon(1e-9).scale(1.0));
  CHECK(s.price(1) == doctest::Approx(3.0));
}

TEST_CASE(  // NOLINT
    "LngTerminal surplus_mode reroute: literature-scale terminal")
{
  // cases/lng_bog_divert_2w: cargo price 300 $/m³ (sunk), net-back
  // 150 $/m³ (≈ 7 $/MMBtu).  The tank stays ample (week 1 burns the
  // economic 25 200 m³ and ends at 93 960 m³), so the whole cargo is
  // sold: 300·150 000 − 150·150 000 + 3·50 400/0.3 = 23 004 000 $, plus
  // the BOG handling 1.1·(840 + 0.007·93 960) = 1 647.492 $.  The CCGT
  // is marginal: 3 $/MWh in week 2, 3 − 0.3·0.0077 in week 1 (a m³ held
  // into week 2 costs its boil-off handling).
  auto c = literature_with_mode("reroute");
  c.tank().delivery_cost = 300.0;
  c.tank().diversion_value = 150.0;
  ArrivalSolved s(c);
  CHECK(s.lng().reroute());
  CHECK_FALSE(s.lng().has_flare());
  REQUIRE(s.solve());
  CHECK(s.sol(s.diversion(1).value_or(ColIndex {})) == doctest::Approx(1.0));
  CHECK(s.vend(0) == doctest::Approx(93'960.0));
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(500.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(23'005'647.492));
  CHECK(s.price(0) == doctest::Approx(3.0 - (0.3 * bog_hold)));
  CHECK(s.price(1) == doctest::Approx(3.0));
}

TEST_CASE(  // NOLINT
    "LngTerminal surplus_mode flare: the capacity binds, the burn takes "
    "the rest")
{
  // Default flare capacity 12 km³/h = 20 m³_LNG/h: 3 360 m³ flared in
  // the week, the CCGT burns the other 105 800 m³ (2 099.206 MW, the
  // renewables curtailed).  1 310 000 + 1.1·3 360 = 1 313 696 $, plus
  // the BOG handling 1 001 $.  The burn is marginal: room dual
  // −(10 − 0.0077) $/m³, bus price 0 $/MWh (curtailed renewables),
  // never negative.
  auto c = literature_with_mode("flare");
  c.tank().flare_capacity.reset();
  ArrivalSolved s(c);
  CHECK(s.lng().has_flare());
  CHECK(s.lng().flare_capacity()
        == doctest::Approx(LngTerminal::default_flare_capacity));
  REQUIRE(s.solve());
  CHECK(s.flare(0) == doctest::Approx(12.0));
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(105'800.0 / 0.3 / 168.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(1'313'696.0 + 1'001.0));
  CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
        == doctest::Approx(10.0 - bog_hold));
  CHECK(s.price(0) == doctest::Approx(0.0).epsilon(1e-9).scale(1.0));
}

TEST_CASE(  // NOLINT
    "LngTerminal surplus_mode flare: a loose flare prices the room at its "
    "O&M")
{
  // flare_capacity 600 km³/h: 83 960 m³ flared in week 1 (299.857
  // km³/h); 504 000 + 1.1·83 960 = 596 356 $, plus the BOG handling
  // 1 001 $.  Room dual −(1.1 − 0.0077) $/m³; week-1 price
  // 3 − 0.3·1.1 = 2.67 $/MWh ≥ −1.1·0.3.
  auto c = literature_with_mode("flare");
  ArrivalSolved s(c);
  REQUIRE(s.solve());
  CHECK(s.flare(0) == doctest::Approx(83'960.0 * 0.6 / 168.0));
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(500.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(596'356.0 + 1'001.0));
  const double f = LngTerminal::default_flare_cost * 0.6;  // $/m³_LNG
  CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
        == doctest::Approx(f - bog_hold));
  CHECK(s.price(0) >= -(f * 0.3) - 1e-9);
  CHECK(s.price(0) == doctest::Approx(3.0 - (0.3 * f)));

  // Emissions are reported on the gas legs, never priced: the flare
  // leg is (flare column, Δ = 168 h); the regas legs add up to the gas
  // regasified, 0.6 × (25 200 + 83 960) m³ in week 1.
  const auto& legs = s.lng().gas_emission_legs();
  const auto key = std::tuple {s.scenario().uid(), s.stage(0).uid()};
  const auto first = s.stage(0).blocks().front().uid();
  REQUIRE(legs.flare.contains(key));
  const auto& fl = legs.flare.at(key).at(first);
  REQUIRE(fl.size() == 1);
  CHECK(fl.front().second == doctest::Approx(168.0));
  REQUIRE(legs.regas.contains(key));
  double gas = 0.0;
  for (const auto& [col, k] : legs.regas.at(key).at(first)) {
    gas += k * s.sol(col);
  }
  CHECK(gas == doctest::Approx(0.6 * (25'200.0 + 83'960.0)));
}

TEST_CASE(  // NOLINT
    "LngTerminal surplus_mode flare: no surplus, no trace in the price")
{
  // No cargo: the tank covers both weeks, nothing is flared and the bus
  // price is the CCGT VOM, 3 $/MWh, in week 2; in week 1 a m³ held into
  // week 2 costs its boil-off handling, 3 − 0.3·0.0077 $/MWh (no flare
  // or reroute signature).
  auto c = literature_with_mode("flare");
  c.tank().delivery = std::vector<Real> {0.0, 0.0};
  ArrivalSolved s(c);
  REQUIRE(s.solve());
  CHECK(s.flare(0) == doctest::Approx(0.0).epsilon(1e-9).scale(1.0));
  CHECK(s.flare(1) == doctest::Approx(0.0).epsilon(1e-9).scale(1.0));
  CHECK(s.price(0) == doctest::Approx(3.0 - (0.3 * bog_hold)));
  CHECK(s.price(1) == doctest::Approx(3.0));
}

TEST_CASE("LngTerminal surplus_mode resolution")  // NOLINT
{
  LngTerminal t;
  CHECK_FALSE(t.reroute_enabled());
  CHECK_FALSE(t.flare_enabled());  // unset: hard
  t.diversion_value = 2.0;
  CHECK_FALSE(t.reroute_enabled());  // data alone never picks the mode
  t.surplus_mode = "hard";
  CHECK_FALSE(t.reroute_enabled());
  t.surplus_mode = "reroute";
  CHECK(t.reroute_enabled());
  CHECK_FALSE(t.flare_enabled());
  t.surplus_mode = "flare";
  CHECK(t.flare_enabled());
  CHECK_FALSE(t.reroute_enabled());
  t.flare_capacity = 0.0;
  CHECK_FALSE(t.flare_enabled());
  t.surplus_mode = "bogus";
  CHECK_FALSE(t.surplus_mode_valid());

  // An unknown name fails the build.
  ArrivalCase c;
  arrival_with_cargo(c, "arrival");
  c.tank().surplus_mode = "bogus";
  CHECK_THROWS(ArrivalSolved {c});
}

TEST_CASE("validate_planning - LngTerminal surplus outlets")  // NOLINT
{
  const auto has_error = [](const ValidationResult& r, std::string_view needle)
  {
    return std::ranges::any_of(r.errors,
                               [needle](const std::string& m)
                               { return m.contains(needle); });
  };
  const auto validate = [](const ArrivalCase& c)
  {
    Planning p;
    p.system = c.system;
    p.simulation = c.simulation;
    return validate_planning(p);
  };

  SUBCASE("reroute needs a net-back")
  {
    auto c = toy_reroute(20.0);
    c.tank().diversion_value.reset();
    c.tank().delivery_cost = 200.0;  // never a default for the net-back
    CHECK(has_error(validate(c), "unset with surplus_mode 'reroute'"));
  }

  SUBCASE("a net-back below the diversion cost is rejected")
  {
    auto c = toy_reroute(2.0);
    c.tank().diversion_cost = 5.0;
    CHECK(has_error(validate(c), "below the diversion_cost"));
  }

  SUBCASE("a valid reroute passes")
  {
    auto c = toy_reroute(20.0);
    CHECK_FALSE(has_error(validate(c), "LngTerminal"));
  }

  SUBCASE("flare needs a gas node")
  {
    ArrivalCase c;
    arrival_with_cargo(c, "arrival");
    c.tank().surplus_mode = "flare";
    CHECK(has_error(validate(c), "unset with surplus_mode 'flare'"));
  }

  SUBCASE("one outlet per terminal")
  {
    ArrivalCase c;
    c.flare = true;
    arrival_with_cargo(c, "arrival");
    c.tank().diversion_value = 20.0;
    CHECK(has_error(validate(c), "conflicts with the"));

    auto h = toy_reroute(20.0);
    h.tank().surplus_mode.reset();  // unset = hard
    CHECK(has_error(validate(h), "conflicts with the"));
  }
}
