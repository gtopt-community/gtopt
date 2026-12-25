// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_volume_right_reset_debit_remaining.cpp
 * @brief     VolumeRight `reset_debit_mode`: spent vs remaining debit state
 * @date      Wed Dec 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The reset row of a VolumeRight with `reset_debit_right` (PLP INICIOTEMP
 * debit, genpdlajam.f:234-239) has two forms:
 *
 *   spent     (default):  eini + g = P      g = early-spending up-counter
 *   remaining:            eini − a = P − A  a = A − g, A = debit emax
 *
 * Fixture (Tier 9.4 of test_irrigation_anchoring.cpp): one december
 * stage; `vga` is the debit right (A = emax = 100 hm³) carrying 5 hm³ of
 * early spending (spent: eini 5; remaining: eini 100 − 5 = 95, its
 * september reset does not fire); `vdr` re-provisions via a flat
 * bound_rule worth P = 100 hm³.  Both forms give vdr eini = 95.
 */

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_volume_right.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>
#include <gtopt/volume_right_lp.hpp>

using namespace gtopt;

namespace
{

constexpr Real rdr_debit_cap = 100.0;  // A: vga emax [hm³]
constexpr Real rdr_spent = 5.0;  // g: early spending [hm³]
constexpr Real rdr_provision = 100.0;  // P: flat bound_rule [hm³]

// One bus, free hydro (reservoir -> ww -> drain, pf 2) vs 100 $/MWh
// thermal; 50 MW demand over one 24 h block.
[[nodiscard]] System rdr_make_system(Array<VolumeRight> vrs, std::string name)
{
  return {
      .name = std::move(name),
      .bus_array = {{.uid = Uid {1}, .name = "b1"}},
      .demand_array =
          {{.uid = Uid {1}, .name = "d1", .bus = Uid {1}, .lmax = 50.0}},
      .generator_array =
          {
              {.uid = Uid {1},
               .name = "hydro",
               .bus = Uid {1},
               .gcost = 0.0,
               .capacity = 200.0},
              {.uid = Uid {2},
               .name = "thermal",
               .bus = Uid {1},
               .gcost = 100.0,
               .capacity = 200.0},
          },
      .junction_array =
          {
              {.uid = Uid {1}, .name = "j_up"},
              {.uid = Uid {2}, .name = "j_down", .drain = true},
          },
      .waterway_array = {{.uid = Uid {1},
                          .name = "ww",
                          .junction_a = Uid {1},
                          .junction_b = Uid {2},
                          .fmin = 0.0,
                          .fmax = 200.0}},
      .reservoir_array = {{.uid = Uid {1},
                           .name = "rsv",
                           .junction = Uid {1},
                           .capacity = 200.0,
                           .emin = 0.0,
                           .emax = 200.0,
                           .eini = 100.0}},
      .turbine_array = {{.uid = Uid {1},
                         .name = "tur",
                         .waterway = Uid {1},
                         .generator = Uid {1},
                         .production_factor = 2.0}},
      .volume_right_array = std::move(vrs),
  };
}

// `mode` unset = field omitted.  The debit right's eini is the state in
// the mode's convention: g (spent) or A − g (remaining).  `with_demand`
// adds a 120 hm³ demand on vdr (fail_cost 10 $/hm³) so the provision
// drives the objective: 95 served, 25 failed.
[[nodiscard]] Array<VolumeRight> rdr_make_rights(
    std::optional<ResetDebitMode> mode, bool with_demand)
{
  const bool remaining =
      mode.value_or(ResetDebitMode::spent) == ResetDebitMode::remaining;
  VolumeRight vdr {
      .uid = Uid {12},
      .name = "vdr",
      .emax = 200.0,
      .eini = 50.0,
      .demand =
          with_demand ? OptTRealFieldSched {120.0} : OptTRealFieldSched {},
      .fmax =
          with_demand ? OptTBRealFieldSched {5000.0} : OptTBRealFieldSched {},
      .fail_cost = with_demand ? OptReal {10.0} : OptReal {},
      .use_state_variable = true,
      .reset_month = MonthType::december,
      .reset_at_start = true,
      .reset_debit_right = Uid {11},
      .reset_debit_mode = mode,
      .bound_rule =
          RightBoundRule {
              .reservoir = Uid {1},
              .segments =
                  {
                      {.volume = 0.0, .slope = 0.0, .constant = rdr_provision},
                  },
          },
  };
  return {
      {
          .uid = Uid {11},
          .name = "vga",
          .emax = rdr_debit_cap,
          .eini = remaining ? rdr_debit_cap - rdr_spent : rdr_spent,
          .use_state_variable = true,
          .reset_month = MonthType::september,
          .reset_value = remaining ? rdr_debit_cap : 0.0,
      },
      std::move(vdr),
  };
}

[[nodiscard]] Simulation rdr_make_simulation()
{
  return {
      .block_array = {{.uid = Uid {1}, .duration = 24}},
      .stage_array = {{.uid = Uid {1},
                       .first_block = 0,
                       .count_block = 1,
                       .month = MonthType::december}},
      .scenario_array = {{.uid = Uid {0}}},
  };
}

[[nodiscard]] PlanningOptions rdr_make_options()
{
  PlanningOptions popts;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.demand_fail_cost = 1000.0;
  return popts;
}

// The reset row of vdr: its coefficients on (vdr eini, vga eini) and
// its rhs, read back in physical units before solving.
struct RdrRow
{
  double coeff_eini {0.0};
  double coeff_debit {0.0};
  double low {0.0};
  double upp {0.0};
};

[[nodiscard]] RdrRow rdr_read_row(SystemLP& system_lp)
{
  const auto& s = system_lp.scene().scenarios()[0];
  const auto& t = system_lp.phase().stages()[0];
  const auto& vrs_lp = system_lp.elements<VolumeRightLP>();
  const auto& li = system_lp.linear_interface();
  const auto row = vrs_lp[1].find_reset_debit_row(s, t);
  REQUIRE(row.has_value());
  const auto r = row.value_or(RowIndex {0});
  return {
      .coeff_eini = li.get_coeff(r, vrs_lp[1].eini_col_at(s, t)),
      .coeff_debit = li.get_coeff(r, vrs_lp[0].eini_col_at(s, t)),
      .low = li.get_row_low()[r],
      .upp = li.get_row_upp()[r],
  };
}

struct RdrSolution
{
  double obj {0.0};
  double vga_eini {0.0};
  double vdr_eini {0.0};
};

[[nodiscard]] RdrSolution rdr_solve(SystemLP& system_lp)
{
  auto& li = system_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  REQUIRE(li.is_optimal());
  const auto col_sol = li.get_col_sol();
  const auto& s = system_lp.scene().scenarios()[0];
  const auto& t = system_lp.phase().stages()[0];
  const auto& vrs_lp = system_lp.elements<VolumeRightLP>();
  return {
      .obj = li.get_obj_value(),
      .vga_eini = col_sol[vrs_lp[0].eini_col_at(s, t)],
      .vdr_eini = col_sol[vrs_lp[1].eini_col_at(s, t)],
  };
}

[[nodiscard]] bool rdr_has_message(const std::vector<std::string>& msgs,
                                   std::string_view needle)
{
  return std::ranges::any_of(
      msgs, [needle](const std::string& m) { return m.contains(needle); });
}

}  // namespace

TEST_CASE("VolumeRight reset_debit_mode - JSON parse and round-trip")  // NOLINT
{
  SUBCASE("remaining")
  {
    constexpr std::string_view src = R"({
      "uid": 12, "name": "vdr", "emax": 200.0,
      "reset_month": "december", "reset_debit_right": 11,
      "reset_debit_mode": "remaining"
    })";
    const auto vr = daw::json::from_json<VolumeRight>(src);
    CHECK(vr.reset_debit_mode.value_or(ResetDebitMode::spent)
          == ResetDebitMode::remaining);
    const auto js = daw::json::to_json(vr);
    CHECK(js.contains(R"("reset_debit_mode":"remaining")"));
    const auto back = daw::json::from_json<VolumeRight>(js);
    CHECK(back.reset_debit_mode.value_or(ResetDebitMode::spent)
          == ResetDebitMode::remaining);
  }

  SUBCASE("spent")
  {
    constexpr std::string_view src = R"({
      "uid": 12, "name": "vdr", "reset_debit_right": 11,
      "reset_debit_mode": "spent"
    })";
    const auto vr = daw::json::from_json<VolumeRight>(src);
    CHECK(vr.reset_debit_mode.value_or(ResetDebitMode::remaining)
          == ResetDebitMode::spent);
    const auto back = daw::json::from_json<VolumeRight>(daw::json::to_json(vr));
    CHECK(back.reset_debit_mode.value_or(ResetDebitMode::remaining)
          == ResetDebitMode::spent);
  }

  SUBCASE("omitted stays unset and is not written")
  {
    constexpr std::string_view src = R"({
      "uid": 12, "name": "vdr", "reset_debit_right": 11
    })";
    const auto vr = daw::json::from_json<VolumeRight>(src);
    CHECK_FALSE(vr.reset_debit_mode.has_value());
    CHECK_FALSE(daw::json::to_json(vr).contains("reset_debit_mode"));
  }

  SUBCASE("an unknown value is a parse error")
  {
    constexpr std::string_view src = R"({
      "uid": 12, "name": "vdr", "reset_debit_right": 11,
      "reset_debit_mode": "left_over"
    })";
    CHECK_THROWS(std::ignore = daw::json::from_json<VolumeRight>(src));
  }
}

TEST_CASE("VolumeRight reset_debit_mode - reset row coefficients")  // NOLINT
{
  const PlanningOptionsLP options(rdr_make_options());
  const auto sim = rdr_make_simulation();

  SUBCASE("spent: eini + g = P")
  {
    const auto system = rdr_make_system(
        rdr_make_rights(ResetDebitMode::spent, /*with_demand=*/false),
        "rdr_row_spent");
    SimulationLP simulation_lp(sim, options);
    SystemLP system_lp(system, simulation_lp);
    const auto row = rdr_read_row(system_lp);
    CHECK(row.coeff_eini == doctest::Approx(1.0));
    CHECK(row.coeff_debit == doctest::Approx(1.0));
    CHECK(row.low == doctest::Approx(rdr_provision));
    CHECK(row.upp == doctest::Approx(rdr_provision));
  }

  SUBCASE("remaining: eini - a = P - A")
  {
    const auto system = rdr_make_system(
        rdr_make_rights(ResetDebitMode::remaining, /*with_demand=*/false),
        "rdr_row_rem");
    SimulationLP simulation_lp(sim, options);
    SystemLP system_lp(system, simulation_lp);
    const auto row = rdr_read_row(system_lp);
    CHECK(row.coeff_eini == doctest::Approx(1.0));
    CHECK(row.coeff_debit == doctest::Approx(-1.0));
    CHECK(row.low == doctest::Approx(rdr_provision - rdr_debit_cap));
    CHECK(row.upp == doctest::Approx(rdr_provision - rdr_debit_cap));

    // update_lp refreshes the bound_rule provision (still P) and keeps
    // the -A offset of the remaining form.
    std::ignore = rdr_solve(system_lp);
    const auto& s = system_lp.scene().scenarios()[0];
    const auto& t = system_lp.phase().stages()[0];
    std::ignore =
        system_lp.elements<VolumeRightLP>()[1].update_lp(system_lp, s, t);
    const auto after = rdr_read_row(system_lp);
    CHECK(after.low == doctest::Approx(rdr_provision - rdr_debit_cap));
    CHECK(after.upp == doctest::Approx(rdr_provision - rdr_debit_cap));
  }
}

TEST_CASE(  // NOLINT
    "VolumeRight reset_debit_mode - omitted equals spent (same LP)")
{
  const PlanningOptionsLP options(rdr_make_options());
  const auto sim = rdr_make_simulation();
  const auto sys_unset = rdr_make_system(
      rdr_make_rights(std::nullopt, /*with_demand=*/true), "rdr_unset");
  const auto sys_spent = rdr_make_system(
      rdr_make_rights(ResetDebitMode::spent, /*with_demand=*/true),
      "rdr_spent");
  SimulationLP sim_unset(sim, options);
  SimulationLP sim_spent(sim, options);
  SystemLP lp_unset(sys_unset, sim_unset);
  SystemLP lp_spent(sys_spent, sim_spent);

  const auto& li_u = lp_unset.linear_interface();
  const auto& li_s = lp_spent.linear_interface();
  REQUIRE(li_u.get_numrows() == li_s.get_numrows());
  REQUIRE(li_u.get_numcols() == li_s.get_numcols());
  const auto nrows = static_cast<std::size_t>(li_u.get_numrows());
  const auto low_u = li_u.get_row_low();
  const auto low_s = li_s.get_row_low();
  const auto upp_u = li_u.get_row_upp();
  const auto upp_s = li_s.get_row_upp();
  // Exact equality on purpose: the two LPs must be identical (and
  // Approx cannot compare the infinite bounds of one-sided rows).
  for (std::size_t i = 0; i < nrows; ++i) {
    CHECK(low_u[i] == low_s[i]);
    CHECK(upp_u[i] == upp_s[i]);
  }

  const auto row_u = rdr_read_row(lp_unset);
  const auto row_s = rdr_read_row(lp_spent);
  CHECK(row_u.coeff_eini == row_s.coeff_eini);
  CHECK(row_u.coeff_debit == row_s.coeff_debit);
  CHECK(row_u.coeff_debit == doctest::Approx(1.0));
}

TEST_CASE(  // NOLINT
    "VolumeRight reset_debit_mode - spent g and remaining A-g are equivalent")
{
  const PlanningOptionsLP options(rdr_make_options());
  const auto sim = rdr_make_simulation();
  const auto sys_spent = rdr_make_system(
      rdr_make_rights(ResetDebitMode::spent, /*with_demand=*/true),
      "rdr_eq_spent");
  const auto sys_rem = rdr_make_system(
      rdr_make_rights(ResetDebitMode::remaining, /*with_demand=*/true),
      "rdr_eq_rem");
  SimulationLP sim_spent(sim, options);
  SimulationLP sim_rem(sim, options);
  SystemLP lp_spent(sys_spent, sim_spent);
  SystemLP lp_rem(sys_rem, sim_rem);

  const auto sol_spent = rdr_solve(lp_spent);
  const auto sol_rem = rdr_solve(lp_rem);

  // The debit states are the two conventions of the same 5 hm³ spent.
  CHECK(sol_spent.vga_eini == doctest::Approx(rdr_spent));
  CHECK(sol_rem.vga_eini == doctest::Approx(rdr_debit_cap - rdr_spent));
  // Same provision P − g = 95 hm³ and the same objective (25 hm³ of the
  // 120 hm³ demand fail in both).
  CHECK(sol_spent.vdr_eini == doctest::Approx(rdr_provision - rdr_spent));
  CHECK(sol_rem.vdr_eini == doctest::Approx(rdr_provision - rdr_spent));
  CHECK(sol_rem.obj == doctest::Approx(sol_spent.obj));
  CHECK(sol_spent.obj >= (25.0 * 10.0) - 1e-6);
}

TEST_CASE(  // NOLINT
    "VolumeRight reset_debit_mode - validation of a dangling mode")
{
  Planning p;
  p.system.bus_array = {{.uid = Uid {1}, .name = "b1"}};
  p.simulation.block_array = {{.uid = Uid {1}, .duration = 1.0}};
  p.simulation.stage_array = {{.uid = Uid {1}, .count_block = 1}};
  p.system.volume_right_array = {
      {.uid = Uid {11}, .name = "vga", .emax = 100.0},
      {.uid = Uid {12},
       .name = "vdr",
       .reset_debit_mode = ResetDebitMode::remaining},
  };
  constexpr std::string_view msg = "reset_debit_mode is set but";

  SUBCASE("mode without reset_debit_right is an error")
  {
    const auto r = validate_planning(p);
    CHECK_FALSE(r.ok());
    CHECK(rdr_has_message(r.errors, msg));
  }
  SUBCASE("mode with reset_debit_right is accepted")
  {
    p.system.volume_right_array[1].reset_debit_right = Uid {11};
    const auto r = validate_planning(p);
    CHECK_FALSE(rdr_has_message(r.errors, msg));
    CHECK_FALSE(rdr_has_message(r.errors, "needs an emax"));
  }
  SUBCASE("remaining with a debit right without emax is an error")
  {
    p.system.volume_right_array[0].emax = OptTBRealFieldSched {};
    // Referenced by name: resolved like a uid reference.
    p.system.volume_right_array[1].reset_debit_right = Name {"vga"};
    const auto r = validate_planning(p);
    CHECK_FALSE(r.ok());
    CHECK(rdr_has_message(
        r.errors,
        "reset_debit_mode remaining on 'vdr' needs an emax on its debit "
        "right 'vga'"));
  }
  SUBCASE("spent with a debit right without emax is accepted")
  {
    p.system.volume_right_array[0].emax = OptTBRealFieldSched {};
    p.system.volume_right_array[1].reset_debit_right = Uid {11};
    p.system.volume_right_array[1].reset_debit_mode = ResetDebitMode::spent;
    const auto r = validate_planning(p);
    CHECK_FALSE(rdr_has_message(r.errors, "needs an emax"));
  }
}
