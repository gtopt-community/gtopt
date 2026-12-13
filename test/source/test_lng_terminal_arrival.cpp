// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lng_terminal_arrival.cpp
 * @brief     LngTerminal `delivery_mode = "arrival"` and the hard room
 *            bound of a landing cargo (`room_bound`)
 */
#include <cmath>
#include <optional>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/lng_terminal.hpp>
#include <gtopt/lng_terminal_lp.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{

/// 1 bus; GAS: a small tank-fed plant (30 MW) whose gcost is only its
/// non-fuel VOM (3 $/MWh: the tank gas is paid on the ship), and a
/// thermal BACKUP (50 $/MWh) it displaces; `nstages` stages of `nblocks`
/// blocks of `hours` each.  The plant cannot burn more than 300 m³ in a
/// 10-h stage: a surplus it cannot take before a ship is flared.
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
  /// Emergency flare enabled explicitly (`spillway_capacity` 1 000 m³/h);
  /// off by default, as in production.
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
                    .spillway_capacity = flare ? OptReal {1'000.0} : OptReal {},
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
    "LngTerminal room bound: an enabled emergency flare takes what the "
    "plant cannot")
{
  // eini 900, emax 1000, cargo 600 lands at the start of stage 2: the
  // ship berths only if V_end(1) ≤ 400.  The 30 MW plant burns at most
  // 300 m³ in stage 1 (and does: 3 $/MWh against the 50 $/MWh backup),
  // so with the flare enabled the remaining 200 m³ are flared
  // (20 m³/h × 10 h, 1.1 $/m³).
  // Objective 3·600 + 50·1400 + 1.1·200 = 72 020 $; one more m³ of room
  // saves one m³ of flare: room dual 1.1 $/m³.
  ArrivalCase c;
  c.flare = true;  // emergency flare, enabled explicitly
  arrival_with_cargo(c, "arrival");
  ArrivalSolved s(c);
  REQUIRE(s.room(1).has_value());
  CHECK_FALSE(s.room(0).has_value());  // no cargo in stage 1
  REQUIRE(s.solve());
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(30.0));
  CHECK(s.gen(Uid {2}, 0) == doctest::Approx(70.0));
  CHECK(s.gen(Uid {1}, 1) == doctest::Approx(30.0));
  CHECK(s.vend(0) == doctest::Approx(400.0));
  CHECK(s.vend(1) == doctest::Approx(700.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(72'020.0));
  CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
        == doctest::Approx(LngTerminal::default_flare_cost));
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
  c.flare = true;  // emergency flare, enabled explicitly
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
  // free renewables, demand 2 500 MW.  Burn route only (no flare, as in
  // the case; with the flare the LP flares, see "flare against free
  // renewables" below).  Room before the ship:
  //   120 000 · (1 − 0.007) − b1 ≤ 160 000 − 150 000  →  b1 = 109 160 m³
  // = 363 866.67 MWh = 2 165.873 MW in week 1 (renewables curtailed).
  // Week 2 burns the economic 500 MW = 25 200 m³.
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
        == doctest::Approx(3.0 * ((109'160.0 + 25'200.0) / 0.3)));
  // One more m³ of room saves 1/0.3 MWh of forced gas at 3 $/MWh.
  CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
        == doctest::Approx(3.0 / 0.3));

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

// ── Cargo release (diversion / cancellation) ──────────────────────────────
//
// The toy room case: the 30 MW plant cannot burn the 200 m³ of room the
// ship needs.  Hard take-or-pay without a flare is infeasible; with the
// emergency flare enabled they are flared (1.1 $/m³, 72 020 $).
// Rerouting a share x of the 600 m³ cargo at c $/m³ relaxes the room row
// by 600·x m³: 71 800 + 200·c.

TEST_CASE("LngTerminal diversion fields default to unset")  // NOLINT
{
  const LngTerminal t;
  CHECK_FALSE(t.diversion_cost.has_value());
  CHECK_FALSE(t.diversion_value.has_value());
  CHECK_FALSE(t.diversion_max.has_value());
  CHECK_FALSE(t.diversion_integer.has_value());

  // No contract data → no column, same LP (the flare makes the room).
  ArrivalCase c;
  c.flare = true;  // emergency flare, enabled explicitly
  arrival_with_cargo(c, "arrival");
  ArrivalSolved s(c);
  CHECK(s.lng().diversion_cols().empty());
  REQUIRE(s.solve());
  CHECK(s.li().get_obj_value() == doctest::Approx(72'020.0));
}

TEST_CASE("LngTerminal diversion column coefficients")  // NOLINT
{
  ArrivalCase c;
  arrival_with_cargo(c, "arrival");
  c.tank().diversion_cost = 10.0;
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
}

TEST_CASE("LngTerminal diversion makes the room the plant cannot")  // NOLINT
{
  // No flare: c = 10 $/m³ releases just the 200 m³ the room needs
  // (x = 1/3), 71 800 + 200 · 10 = 73 800 $; the room dual is −c.
  ArrivalCase c;
  c.flare = false;
  arrival_with_cargo(c, "arrival");
  c.tank().diversion_cost = 10.0;
  ArrivalSolved s(c);
  REQUIRE(s.solve());
  CHECK(s.sol(s.diversion(1).value_or(ColIndex {}))
        == doctest::Approx(1.0 / 3.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(73'800.0));
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(30.0));
  CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
        == doctest::Approx(10.0));
}

TEST_CASE("LngTerminal diversion dearer than the flare is not used")  // NOLINT
{
  // c = 60 > 1.1 $/m³: the 200 m³ are flared, x = 0, 72 020 $.
  ArrivalCase c;
  c.flare = true;  // emergency flare, enabled explicitly
  arrival_with_cargo(c, "arrival");
  c.tank().diversion_cost = 60.0;
  ArrivalSolved s(c);
  REQUIRE(s.solve());
  CHECK(s.sol(s.diversion(1).value_or(ColIndex {})) == doctest::Approx(0.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(72'020.0));
  CHECK(s.vend(0) == doctest::Approx(400.0));
}

TEST_CASE("LngTerminal diversion_value nets the resale")  // NOLINT
{
  // No flare; c = 30, net-back 25 → net 5 $/m³: 71 800 + 200 · 5 =
  // 72 800 $.
  ArrivalCase c;
  c.flare = false;
  arrival_with_cargo(c, "arrival");
  c.tank().diversion_cost = 30.0;
  c.tank().diversion_value = 25.0;
  ArrivalSolved s(c);
  REQUIRE(s.solve());
  CHECK(s.li().get_obj_value() == doctest::Approx(72'800.0));
}

TEST_CASE("LngTerminal diversion_max caps the release")  // NOLINT
{
  // At most 20 % = 120 m³ released at 0.5 $/m³ (cheaper than the
  // flare); the other 80 m³ of room are flared at 1.1:
  // 71 800 + 60 + 88 = 71 948 $.
  ArrivalCase c;
  c.flare = true;  // emergency flare, enabled explicitly
  arrival_with_cargo(c, "arrival");
  c.tank().diversion_cost = 0.5;
  c.tank().diversion_max = 0.2;
  ArrivalSolved s(c);
  REQUIRE(s.solve());
  CHECK(s.sol(s.diversion(1).value_or(ColIndex {})) == doctest::Approx(0.2));
  CHECK(s.vend(0) == doctest::Approx(520.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(71'948.0));
}

TEST_CASE("LngTerminal binary diversion is all or nothing")  // NOLINT
{
  // Whole cargo or nothing: releasing 600 m³ costs 600·c against the
  // 220 $ of flare.  c = 0.3 → 180 < 220: released, 71 980 $.  c = 1 →
  // 600 > 220: flared, 72 020 $ (the continuous release, x = 1/3, pays
  // 200: 72 000 $).  Without the flare the release is the only route:
  // c = 10, x = 1, 71 800 + 6 000 = 77 800 $.
  ArrivalCase c;
  c.flare = true;  // emergency flare, enabled explicitly
  arrival_with_cargo(c, "arrival");
  c.tank().diversion_cost = 0.3;
  c.tank().diversion_integer = true;
  ArrivalSolved s(c);
  const auto x = s.diversion(1).value_or(ColIndex {});
  CHECK(s.li().is_integer(x));
  REQUIRE(s.solve());
  CHECK(s.sol(x) == doctest::Approx(1.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(71'980.0));

  ArrivalCase c1;
  c1.flare = true;  // emergency flare, enabled explicitly
  arrival_with_cargo(c1, "arrival");
  c1.tank().diversion_cost = 1.0;
  c1.tank().diversion_integer = true;
  ArrivalSolved s1(c1);
  REQUIRE(s1.solve());
  CHECK(s1.sol(s1.diversion(1).value_or(ColIndex {})) == doctest::Approx(0.0));
  CHECK(s1.li().get_obj_value() == doctest::Approx(72'020.0));

  c1.tank().diversion_integer = false;
  ArrivalSolved s1c(c1);
  REQUIRE(s1c.solve());
  CHECK(s1c.li().get_obj_value() == doctest::Approx(72'000.0));

  ArrivalCase nf;
  nf.flare = false;
  arrival_with_cargo(nf, "arrival");
  nf.tank().diversion_cost = 10.0;
  nf.tank().diversion_integer = true;
  ArrivalSolved snf(nf);
  REQUIRE(snf.solve());
  CHECK(snf.sol(snf.diversion(1).value_or(ColIndex {}))
        == doctest::Approx(1.0));
  CHECK(snf.li().get_obj_value() == doctest::Approx(77'800.0));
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
  c.tank().diversion_cost = 1.0;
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

TEST_CASE("LngTerminal diversion: literature-scale terminal")  // NOLINT
{
  // cases/lng_bog_divert_2w: the 160 000 m³ terminal of the BOG
  // case, a reroute cost of 2.9 $/m³ (≈ 0.12 $/MMBtu at 24 MMBtu/m³)
  // against 3/0.3 = 10 $/m³ of burn that only curtails free renewables;
  // no flare (release route only, as in the case).  Week 1 burns only
  // the economic 25 200 m³ and ends at 93 960 m³; the room row then
  // needs x = 83 960 / 150 000 of the cargo released.  Objective:
  // 3·50 400/0.3 + 2.9·83 960 = 504 000 + 243 484 = 747 484 $.
  ArrivalCase c = literature_terminal();
  c.flare = false;
  c.build();
  c.tank().delivery = std::vector<Real> {0.0, 150'000.0};
  c.tank().delivery_mode = "arrival";
  c.tank().diversion_cost = 2.9;
  ArrivalSolved s(c);
  REQUIRE(s.solve());
  CHECK(s.sol(s.diversion(1).value_or(ColIndex {}))
        == doctest::Approx(83'960.0 / 150'000.0));
  CHECK(s.vend(0) == doctest::Approx(93'960.0));
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(500.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(747'484.0));
}

TEST_CASE("LngTerminal flare is off by default, enabled explicitly")  // NOLINT
{
  // No spillway field: no flare column (the former LP).  A positive
  // `spillway_capacity` enables it at `default_flare_cost`; a set
  // `spillway_cost` enables it at `default_spillway_capacity`.
  ArrivalCase off;
  arrival_with_cargo(off, "arrival");
  CHECK_FALSE(off.tank().spillway_cost.has_value());
  CHECK_FALSE(off.tank().spillway_capacity.has_value());
  ArrivalSolved s_off(off);
  CHECK_FALSE(s_off.lng().flare_enabled());
  CHECK_FALSE(s_off.lng().has_flare());
  CHECK_FALSE(s_off.lng().spillway_cost().has_value());
  CHECK(s_off.lng().find_drain_cols(s_off.scenario(), s_off.stage(0))
        == nullptr);

  ArrivalCase on;
  on.flare = true;
  arrival_with_cargo(on, "arrival");
  ArrivalSolved s_on(on);
  CHECK(s_on.lng().has_flare());
  CHECK(s_on.lng().spillway_cost().value_or(-1.0)
        == doctest::Approx(LngTerminal::default_flare_cost));
  for (int t = 0; t < 2; ++t) {
    const auto* cols =
        s_on.lng().find_drain_cols(s_on.scenario(), s_on.stage(t));
    REQUIRE(cols != nullptr);
    CHECK(cols->size() == 1);
  }
  CHECK(s_on.li().get_numcols() == s_off.li().get_numcols() + 2);

  ArrivalCase by_cost;
  arrival_with_cargo(by_cost, "arrival");
  by_cost.tank().spillway_cost = 2.0;
  ArrivalSolved s_cost(by_cost);
  CHECK(s_cost.lng().has_flare());
  CHECK(s_cost.lng().spillway_capacity()
        == doctest::Approx(LngTerminal::default_spillway_capacity));

  ArrivalCase zero;
  arrival_with_cargo(zero, "arrival");
  zero.tank().spillway_capacity = 0.0;
  ArrivalSolved s_zero(zero);
  CHECK_FALSE(s_zero.lng().has_flare());
}

TEST_CASE(  // NOLINT
    "LngTerminal flare only for what the plants cannot use (use first)")
{
  // The tank gas is paid on the ship: the plant burns it at its VOM
  // (3 $/MWh) and displaces the 50 $/MWh backup, a 47 $/m³ saving
  // against a 1.1 $/m³ flare that produces nothing.  The flare takes
  // only what the plant cannot burn before the ship.
  const auto flare_sol = [](ArrivalSolved& s)
  {
    const auto* cols = s.lng().find_drain_cols(s.scenario(), s.stage(0));
    return cols == nullptr ? -1.0 : s.sol(cols->begin()->second);
  };

  SUBCASE("30 MW plant: 200 m³ it cannot burn are flared")
  {
    const double f = LngTerminal::default_flare_cost;
    ArrivalCase c;
    c.flare = true;  // emergency flare, enabled explicitly
    arrival_with_cargo(c, "arrival");
    ArrivalSolved s(c);
    REQUIRE(s.solve());
    CHECK(flare_sol(s) == doctest::Approx(20.0));
    CHECK(s.gen(Uid {1}, 0) == doctest::Approx(30.0));
    CHECK(s.gen(Uid {2}, 0) == doctest::Approx(70.0));
    CHECK(s.vend(0) == doctest::Approx(400.0));
    CHECK(s.li().get_obj_value() == doctest::Approx(71'800.0 + (200.0 * f)));
    CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
          == doctest::Approx(f));
  }

  SUBCASE("500 MW plant absorbs the surplus: no flare, any flare cost")
  {
    // The plant burns all 1 500 m³ (stage 1 at least the 500 m³ the
    // ship needs; the split is degenerate): 3·1 500 + 50·500 =
    // 29 500 $.
    for (const double f : {0.01, LngTerminal::default_flare_cost, 100.0}) {
      ArrivalCase c;
      c.gas_capacity = 500.0;
      c.flare = true;  // emergency flare, enabled explicitly
      arrival_with_cargo(c, "arrival");
      c.tank().spillway_cost = f;
      ArrivalSolved s(c);
      REQUIRE(s.solve());
      CHECK(flare_sol(s) == doctest::Approx(0.0).epsilon(1e-9));
      CHECK(s.gen(Uid {1}, 0) + s.gen(Uid {1}, 1) == doctest::Approx(150.0));
      CHECK(s.vend(0) <= 400.0 + 1e-6);
      CHECK(s.vend(1) == doctest::Approx(0.0).epsilon(1e-9));
      CHECK(s.li().get_obj_value() == doctest::Approx(29'500.0));
    }
  }

  SUBCASE("a dear flare is still the last resort")
  {
    // 50 $/m³: the plant still cannot burn more, the room is hard.
    ArrivalCase c;
    c.flare = true;  // emergency flare, enabled explicitly
    arrival_with_cargo(c, "arrival");
    c.tank().spillway_cost = 50.0;
    ArrivalSolved s(c);
    REQUIRE(s.solve());
    CHECK(flare_sol(s) == doctest::Approx(20.0));
    CHECK(s.li().get_obj_value() == doctest::Approx(81'800.0));
    CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
          == doctest::Approx(50.0));
  }

  SUBCASE("spillway_capacity caps the flare, the release does the rest")
  {
    // 5 m³/h × 10 h = 50 m³ flared; the other 150 m³ of room come from
    // the cargo (x = 0.25 at 10 $/m³): 71 800 + 55 + 1 500 = 73 355 $.
    ArrivalCase c;
    c.flare = true;  // emergency flare, enabled explicitly
    arrival_with_cargo(c, "arrival");
    c.tank().spillway_capacity = 5.0;
    c.tank().diversion_cost = 10.0;
    ArrivalSolved s(c);
    REQUIRE(s.solve());
    CHECK(flare_sol(s) == doctest::Approx(5.0));
    CHECK(s.sol(s.diversion(1).value_or(ColIndex {})) == doctest::Approx(0.25));
    CHECK(s.li().get_obj_value() == doctest::Approx(73'355.0));
  }

  SUBCASE("no surplus: the flare stays at zero")
  {
    ArrivalCase c;
    c.flare = true;
    c.build();
    ArrivalSolved s(c);
    REQUIRE(s.solve());
    CHECK(flare_sol(s) == doctest::Approx(0.0).epsilon(1e-9));
  }
}

// ── surplus_mode on the literature terminal with free renewables ─────────
//
// The ship needs 83 960 m³ of room that the economic burn (500 MW) does
// not make.  Burning them only curtails free renewables (3/0.3 = 10 $/m³
// of VOM).  The outlet is the terminal's mode, never a penalty, so the
// LNG room never drives the bus price below −(outlet cost) · heat_rate.

namespace
{

[[nodiscard]] ArrivalCase literature_with_mode(std::string_view mode)
{
  ArrivalCase c = literature_terminal();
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
  // negative; 3 $/MWh in week 2.
  auto c = literature_with_mode("hard");
  ArrivalSolved s(c);
  CHECK_FALSE(s.lng().reroute());
  CHECK_FALSE(s.lng().has_flare());
  CHECK(s.lng().diversion_cols().empty());
  CHECK(s.lng().find_drain_cols(s.scenario(), s.stage(0)) == nullptr);
  REQUIRE(s.solve());
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(109'160.0 / 0.3 / 168.0));
  CHECK(s.gen(Uid {2}, 0) == doctest::Approx(2'500.0 - (109'160.0 / 50.4)));
  CHECK(s.vend(0) == doctest::Approx(10'000.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(1'343'600.0));
  CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
        == doctest::Approx(10.0));
  CHECK(s.price(0) == doctest::Approx(0.0).epsilon(1e-9).scale(1.0));
  CHECK(s.price(1) == doctest::Approx(3.0));
}

TEST_CASE(  // NOLINT
    "LngTerminal surplus_mode reroute: contract cost against the burn value")
{
  SUBCASE("default reroute cost 3.21 $/m³ < 10: reroute")
  {
    // 0.15 $/MMBtu × 21.4 MMBtu/m³; x = 83 960/150 000;
    // 504 000 + 3.21·83 960 = 773 511.6 $.  Week-1 price
    // 3 − 0.3·3.21 = 2.037 $/MWh.
    auto c = literature_with_mode("reroute");
    ArrivalSolved s(c);
    CHECK(s.lng().reroute());
    CHECK_FALSE(s.lng().has_flare());
    REQUIRE(s.solve());
    CHECK(s.sol(s.diversion(1).value_or(ColIndex {}))
          == doctest::Approx(83'960.0 / 150'000.0));
    CHECK(s.gen(Uid {1}, 0) == doctest::Approx(500.0));
    CHECK(s.li().get_obj_value()
          == doctest::Approx(
              504'000.0 + (LngTerminal::default_diversion_cost * 83'960.0)));
    CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
          == doctest::Approx(LngTerminal::default_diversion_cost));
    CHECK(
        s.price(0)
        == doctest::Approx(3.0 - (0.3 * LngTerminal::default_diversion_cost)));
  }

  SUBCASE("reroute cost 12 $/m³ > 10: burn")
  {
    auto c = literature_with_mode("reroute");
    c.tank().diversion_cost = 12.0;
    ArrivalSolved s(c);
    REQUIRE(s.solve());
    CHECK(s.sol(s.diversion(1).value_or(ColIndex {}))
          == doctest::Approx(0.0).epsilon(1e-9));
    CHECK(s.li().get_obj_value() == doctest::Approx(1'343'600.0));
    CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
          == doctest::Approx(10.0));
    CHECK(s.price(0) >= -1e-9);
  }
}

TEST_CASE(  // NOLINT
    "LngTerminal surplus_mode flare: O&M only, bus price not below "
    "-flare cost x heat rate")
{
  // The flare (1.1 $/m³, O&M only) undercuts curtailing free
  // renewables: 83 960 m³ flared in week 1 (499.76 m³/h);
  // 504 000 + 1.1·83 960 = 596 356 $.  Room dual −1.1 $/m³; week-1
  // price 3 − 0.3·1.1 = 2.67 $/MWh ≥ −1.1·0.3.  Emissions reported only.
  auto c = literature_with_mode("flare");
  ArrivalSolved s(c);
  CHECK(s.lng().has_flare());
  CHECK_FALSE(s.lng().reroute());
  CHECK(s.lng().spillway_cost().value_or(-1.0)
        == doctest::Approx(LngTerminal::default_flare_cost));
  REQUIRE(s.solve());
  const auto* cols = s.lng().find_drain_cols(s.scenario(), s.stage(0));
  REQUIRE(cols != nullptr);
  CHECK(s.sol(cols->begin()->second) == doctest::Approx(83'960.0 / 168.0));
  CHECK(s.gen(Uid {1}, 0) == doctest::Approx(500.0));
  CHECK(s.li().get_obj_value() == doctest::Approx(596'356.0));
  CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
        == doctest::Approx(LngTerminal::default_flare_cost));
  CHECK(s.price(0) >= -(LngTerminal::default_flare_cost * 0.3) - 1e-9);
  CHECK(s.price(0)
        == doctest::Approx(3.0 - (0.3 * LngTerminal::default_flare_cost)));
}

TEST_CASE("LngTerminal surplus_mode resolution")  // NOLINT
{
  LngTerminal t;
  CHECK_FALSE(t.reroute_enabled());
  CHECK_FALSE(t.flare_enabled());  // unset, no data: hard
  t.diversion_cost = 2.0;
  CHECK(t.reroute_enabled());  // former LP: diversion data
  t.surplus_mode = "hard";
  CHECK_FALSE(t.reroute_enabled());
  t.surplus_mode = "reroute";
  CHECK(t.reroute_enabled());
  CHECK_FALSE(t.flare_enabled());
  t.surplus_mode = "flare";
  CHECK(t.flare_enabled());
  CHECK_FALSE(t.reroute_enabled());
  t.spillway_capacity = 0.0;
  CHECK_FALSE(t.flare_enabled());
  t.surplus_mode = "bogus";
  CHECK_FALSE(t.surplus_mode_valid());

  // An unknown name fails the build.
  ArrivalCase c;
  arrival_with_cargo(c, "arrival");
  c.tank().surplus_mode = "bogus";
  CHECK_THROWS(ArrivalSolved {c});
}

TEST_CASE("LngTerminal diversion and flare are separate releases")  // NOLINT
{
  // The 200 m³ of room the plant cannot burn come either from flaring
  // (cost f per m³, a tank outflow in stage 1) or from releasing part of
  // the stage-2 cargo (cost c per m³, `diversion`, out of the room row).
  // The cheaper one is used alone; the room dual is min(f, c).
  const auto release = [](double f, double c_div)
  {
    ArrivalCase c;
    c.flare = true;  // emergency flare, enabled explicitly
    arrival_with_cargo(c, "arrival");
    c.tank().spillway_cost = f;
    c.tank().diversion_cost = c_div;
    return c;
  };

  SUBCASE("flare cheaper than the diversion")
  {
    auto c = release(5.0, 10.0);
    ArrivalSolved s(c);
    REQUIRE(s.solve());
    const auto* cols = s.lng().find_drain_cols(s.scenario(), s.stage(0));
    REQUIRE(cols != nullptr);
    CHECK(s.sol(cols->begin()->second) == doctest::Approx(20.0));
    CHECK(s.sol(s.diversion(1).value_or(ColIndex {}))
          == doctest::Approx(0.0).epsilon(1e-9));
    CHECK(s.li().get_obj_value() == doctest::Approx(72'800.0));
    CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
          == doctest::Approx(5.0));
  }

  SUBCASE("diversion cheaper than the flare")
  {
    auto c = release(5.0, 2.0);
    ArrivalSolved s(c);
    REQUIRE(s.solve());
    const auto* cols = s.lng().find_drain_cols(s.scenario(), s.stage(0));
    REQUIRE(cols != nullptr);
    CHECK(s.sol(cols->begin()->second) == doctest::Approx(0.0).epsilon(1e-9));
    CHECK(s.sol(s.diversion(1).value_or(ColIndex {}))
          == doctest::Approx(1.0 / 3.0));
    CHECK(s.li().get_obj_value() == doctest::Approx(72'200.0));
    CHECK(std::abs(s.li().get_row_dual()[s.room(1).value_or(RowIndex {})])
          == doctest::Approx(2.0));
  }
}
