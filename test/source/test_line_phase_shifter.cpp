// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Controllable phase-shifting transformer (`Line.phase_shift_mode =
// "controllable"`): the angle α [deg] is a per-block LP column within
// [phase_shift_min_deg, phase_shift_max_deg] that replaces the fixed
// `phase_shift_deg` in the DC KVL row, f = (θ_a − θ_b − α)/x.
//
// Fixture (all by hand): 3-bus triangle, every line x = 0.001 rad/MW
// (V = 1), cheap g1 (10 $/MWh) at b1, expensive g3 (50 $/MWh) at b3,
// 150 MW demand at b3.  l13 (the PST line) is limited to 60 MW.
//
//   KVL:  θ1 − θ3 = 2·x·f12 (path b1–b2–b3, f12 = f23)
//         f13 = (θ1 − θ3 − α)/x = 2·f12 − a,  a = α_rad / x  [MW]
//   g1 output P = f12 + f13; with f13 = 60 binding,
//         f12 = (60 + a)/2,  P = 90 + a/2.
//
//   * no PST (α = 0):  P = 90, obj = 90·10 + 60·50 = 3 900.
//     LMPs: λ1 = 10, λ3 = 50, μ(l13) = 60, PTDF(l13; b2→b3) = 1/3
//     ⇒ λ2 = 50 − 60/3 = 30.
//   * α ∈ [−2°, 2°]: α = 2° binds, a = 2·(π/180)/x = 34.9066 MW,
//     P = 107.4533, obj = 10·P + 50·(150 − P); reduced cost of α =
//     dobj/dα = (10 − 50)·(1/2)·(π/180)/x = −349.066 $/(deg·h).
//   * α ∈ [−10°, 10°]: the PST relieves l13 completely: P = 150,
//     obj = 1 500, all LMPs = 10, any α ≥ 6.8755° (a ≥ 120 MW) is
//     optimal; with a tie-breaker cost on |α| the angle is exactly
//     α* = 0.12 rad = 6.8755°.

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/json/json_line.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/line.hpp>
#include <gtopt/line_commitment.hpp>
#include <gtopt/line_commitment_lp.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/user_constraint.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "test_paths.hpp"

using namespace gtopt;

namespace
{

constexpr double kX = 0.001;  // rad/MW (V = 1)
constexpr double kDeg = std::numbers::pi / 180.0;

constexpr std::string_view pst_triangle_json = R"json(
  {
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": false,
        "use_kirchhoff": true,
        "line_losses_mode": "none",
        "scale_objective": 1,
        "demand_fail_cost": 1000
      }
    },
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                      {"uid": 2, "first_block": 1, "count_block": 1}],
      "scenario_array": [{"uid": 1, "probability_factor": 1}]
    },
    "system": {
      "name": "pst3",
      "bus_array": [
        {"uid": 1, "name": "b1"},
        {"uid": 2, "name": "b2"},
        {"uid": 3, "name": "b3"}
      ],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": "b1", "pmin": 0, "pmax": 400,
         "gcost": 10, "capacity": 400},
        {"uid": 3, "name": "g3", "bus": "b3", "pmin": 0, "pmax": 400,
         "gcost": 50, "capacity": 400}
      ],
      "demand_array": [
        {"uid": 1, "name": "d3", "bus": "b3", "lmax": [[150.0], [150.0]]}
      ],
      "line_array": [
        {"uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
         "reactance": 0.001, "tmax_ab": 300, "tmax_ba": 300},
        {"uid": 2, "name": "l23", "bus_a": "b2", "bus_b": "b3",
         "reactance": 0.001, "tmax_ab": 300, "tmax_ba": 300},
        {"uid": 3, "name": "l13", "bus_a": "b1", "bus_b": "b3",
         "reactance": 0.001, "tmax_ab": 60, "tmax_ba": 60}
      ]
    }
  }
)json";

struct PstCase
{
  std::string_view kirchhoff_mode {"node_angle"};
  std::optional<std::string> mode {};  ///< phase_shift_mode
  std::optional<double> phase_shift_deg {};
  std::optional<OptTRealFieldSched> min_deg {};
  std::optional<OptTRealFieldSched> max_deg {};
  std::optional<double> cost {};
  /// Declared `line_impedance_units = "pu"` on this S_base [MVA]: every
  /// reactance becomes kX·S_base p.u., the same physical network.
  std::optional<double> pu_base_mva {};
};

struct PstResult
{
  double obj {0.0};
  int n_rows {0};
  int n_cols {0};
  std::vector<double> alpha;  ///< α [deg] per stage (empty: no column)
  std::vector<double> alpha_rc;  ///< reduced cost of α per stage
  std::vector<double> lmp;  ///< bus LMPs of stage 1 [$/MWh]
};

[[nodiscard]] Planning make_pst_planning(const PstCase& pc)
{
  auto planning =
      gtopt::test_json::planning_from_json_strict(pst_triangle_json);
  planning.options.model_options.kirchhoff_mode =
      OptName {std::string {pc.kirchhoff_mode}};
  auto& l13 = planning.system.line_array[2];
  if (pc.mode) {
    l13.phase_shift_mode = pc.mode;
  }
  if (pc.phase_shift_deg) {
    l13.phase_shift_deg = *pc.phase_shift_deg;
  }
  if (pc.min_deg) {
    l13.phase_shift_min_deg = *pc.min_deg;
  }
  if (pc.max_deg) {
    l13.phase_shift_max_deg = *pc.max_deg;
  }
  if (pc.cost) {
    l13.phase_shift_cost = *pc.cost;
  }
  if (pc.pu_base_mva) {
    planning.options.model_options.line_impedance_units = OptName {"pu"};
    planning.options.model_options.ac_check_base_mva = pc.pu_base_mva;
    for (auto& line : planning.system.line_array) {
      line.reactance = kX * *pc.pu_base_mva;
    }
  }
  return planning;
}

[[nodiscard]] PstResult solve_pst(const PstCase& pc)
{
  PlanningLP planning_lp(make_pst_planning(pc));
  auto result = planning_lp.resolve();
  REQUIRE(result.has_value());

  auto&& systems = planning_lp.systems();
  REQUIRE(!systems.empty());
  REQUIRE(!systems.front().empty());
  auto& sys_lp = systems.front().front();
  auto& li = sys_lp.linear_interface();

  PstResult out {
      .obj = li.get_obj_value(),
      .n_rows = static_cast<int>(li.get_numrows()),
      .n_cols = static_cast<int>(li.get_numcols()),
      .alpha = {},
      .alpha_rc = {},
      .lmp = {},
  };
  const auto& sim_lp = sys_lp.system_context().simulation();
  const auto& scenario = sim_lp.scenarios().front();
  const auto sol = li.get_col_sol();
  const auto rc = li.get_col_cost();
  const auto dual = li.get_row_dual();
  const auto& l13 = sys_lp.elements<LineLP>()[2];
  for (const auto& stage : sim_lp.stages()) {
    const auto& cols = l13.phase_shift_cols_at(scenario, stage);
    const auto buid = stage.blocks().front().uid();
    if (const auto it = cols.find(buid); it != cols.end()) {
      out.alpha.push_back(sol[it->second]);
      out.alpha_rc.push_back(rc[it->second]);
    }
  }
  const auto& stage1 = sim_lp.stages().front();
  const auto buid1 = stage1.blocks().front().uid();
  for (const auto& bus_lp : sys_lp.elements<BusLP>()) {
    const auto& rows = bus_lp.balance_rows_at(scenario, stage1);
    const auto it = rows.find(buid1);
    out.lmp.push_back(it != rows.end() ? dual[it->second] : std::nan(""));
  }
  return out;
}

/// Objective of the 2-stage fixture when α binds at `alpha_deg` in each
/// stage (both stages identical).
[[nodiscard]] double obj_at_alpha(double alpha_deg_1, double alpha_deg_2)
{
  const auto stage_obj = [](double alpha_deg)
  {
    const double a = alpha_deg * kDeg / kX;
    const double p = std::min(150.0, 90.0 + (a / 2.0));
    return (10.0 * p) + (50.0 * (150.0 - p));
  };
  return stage_obj(alpha_deg_1) + stage_obj(alpha_deg_2);
}

[[nodiscard]] bool has_msg(const std::vector<std::string>& msgs,
                           std::string_view needle)
{
  return std::ranges::any_of(msgs,
                             [&](const auto& m) { return m.contains(needle); });
}

}  // namespace

TEST_CASE("Controllable PST - 3-bus loop relieves congestion")  // NOLINT
{
  for (const auto* const kmode : {"node_angle", "cycle_basis"}) {
    CAPTURE(kmode);

    SUBCASE("no PST: congested base case, hand LMPs")
    {
      const auto r = solve_pst({.kirchhoff_mode = kmode});
      CHECK(r.obj == doctest::Approx(2.0 * 3900.0).epsilon(1e-7));
      CHECK(r.alpha.empty());
      REQUIRE(r.lmp.size() == 3);
      CHECK(r.lmp[0] == doctest::Approx(10.0).epsilon(1e-6));
      CHECK(r.lmp[1] == doctest::Approx(30.0).epsilon(1e-6));
      CHECK(r.lmp[2] == doctest::Approx(50.0).epsilon(1e-6));
    }

    SUBCASE("binding range [-2, 2] deg: objective drops, nonzero dual")
    {
      const auto r = solve_pst({
          .kirchhoff_mode = kmode,
          .mode = "controllable",
          .min_deg = OptTRealFieldSched {-2.0},
          .max_deg = OptTRealFieldSched {2.0},
      });
      CHECK(r.obj == doctest::Approx(obj_at_alpha(2.0, 2.0)).epsilon(1e-7));
      CHECK(r.obj < 2.0 * 3900.0);
      REQUIRE(r.alpha.size() == 2);
      CHECK(r.alpha[0] == doctest::Approx(2.0).epsilon(1e-7));
      CHECK(r.alpha[1] == doctest::Approx(2.0).epsilon(1e-7));
      // Marginal value of one more degree of range [$/(deg·h)].
      const double rc_hand = (10.0 - 50.0) * 0.5 * kDeg / kX;
      CHECK(r.alpha_rc[0] == doctest::Approx(rc_hand).epsilon(1e-6));
      // α fixed at its bound keeps the PTDFs: the LMPs are unchanged.
      REQUIRE(r.lmp.size() == 3);
      CHECK(r.lmp[1] == doctest::Approx(30.0).epsilon(1e-6));
    }

    SUBCASE("wide range: congestion removed, LMPs collapse to 10")
    {
      const auto r = solve_pst({
          .kirchhoff_mode = kmode,
          .mode = "controllable",
          .min_deg = OptTRealFieldSched {-10.0},
          .max_deg = OptTRealFieldSched {10.0},
      });
      CHECK(r.obj == doctest::Approx(2.0 * 1500.0).epsilon(1e-7));
      REQUIRE(r.alpha.size() == 2);
      // Degenerate: any α ≥ 6.8755° is optimal, strictly inside range.
      CHECK(r.alpha[0] >= (0.12 / kDeg) - 1e-6);
      CHECK(r.alpha[0] <= 10.0 + 1e-9);
      CHECK(r.alpha_rc[0] == doctest::Approx(0.0).epsilon(1e-9));
      REQUIRE(r.lmp.size() == 3);
      for (const double l : r.lmp) {
        CHECK(l == doctest::Approx(10.0).epsilon(1e-6));
      }
    }

    SUBCASE("tie-breaker cost picks the smallest relieving angle")
    {
      constexpr double cost = 0.01;  // $/(deg·h)
      const auto r = solve_pst({
          .kirchhoff_mode = kmode,
          .mode = "controllable",
          .min_deg = OptTRealFieldSched {-10.0},
          .max_deg = OptTRealFieldSched {10.0},
          .cost = cost,
      });
      const double alpha_star = 0.12 / kDeg;  // 6.8755°
      REQUIRE(r.alpha.size() == 2);
      CHECK(r.alpha[0] == doctest::Approx(alpha_star).epsilon(1e-6));
      CHECK(r.alpha[1] == doctest::Approx(alpha_star).epsilon(1e-6));
      CHECK(r.obj
            == doctest::Approx(2.0 * (1500.0 + (cost * alpha_star)))
                   .epsilon(1e-7));
    }

    SUBCASE("per-stage schedule of the range")
    {
      const auto r = solve_pst({
          .kirchhoff_mode = kmode,
          .mode = "controllable",
          .min_deg = OptTRealFieldSched {std::vector<double> {-1.0, -3.0}},
          .max_deg = OptTRealFieldSched {std::vector<double> {1.0, 3.0}},
      });
      REQUIRE(r.alpha.size() == 2);
      CHECK(r.alpha[0] == doctest::Approx(1.0).epsilon(1e-7));
      CHECK(r.alpha[1] == doctest::Approx(3.0).epsilon(1e-7));
      CHECK(r.obj == doctest::Approx(obj_at_alpha(1.0, 3.0)).epsilon(1e-7));
    }

    SUBCASE("range bounds: a range that excludes zero forces the angle")
    {
      // α ∈ [−3, −1]: the PST must push flow the wrong way; α = −1°.
      const auto r = solve_pst({
          .kirchhoff_mode = kmode,
          .mode = "controllable",
          .min_deg = OptTRealFieldSched {-3.0},
          .max_deg = OptTRealFieldSched {-1.0},
      });
      REQUIRE(r.alpha.size() == 2);
      CHECK(r.alpha[0] == doctest::Approx(-1.0).epsilon(1e-7));
      CHECK(r.obj == doctest::Approx(obj_at_alpha(-1.0, -1.0)).epsilon(1e-7));
      CHECK(r.obj > 2.0 * 3900.0);
      CHECK(r.alpha_rc[0] < 0.0);
    }
  }
}

TEST_CASE("Controllable PST - fixed mode is unchanged")  // NOLINT
{
  for (const auto* const kmode : {"node_angle", "cycle_basis"}) {
    CAPTURE(kmode);
    const auto base =
        solve_pst({.kirchhoff_mode = kmode, .phase_shift_deg = 1.5});

    SUBCASE("explicit phase_shift_mode = fixed is the default LP")
    {
      const auto r = solve_pst({
          .kirchhoff_mode = kmode,
          .mode = "fixed",
          .phase_shift_deg = 1.5,
      });
      CHECK(r.obj == doctest::Approx(base.obj).epsilon(1e-12));
      CHECK(r.n_rows == base.n_rows);
      CHECK(r.n_cols == base.n_cols);
      CHECK(r.alpha.empty());
      CHECK(base.obj == doctest::Approx(obj_at_alpha(1.5, 1.5)).epsilon(1e-7));
    }

    SUBCASE("controllable with min = max = φ reproduces fixed φ")
    {
      const auto r = solve_pst({
          .kirchhoff_mode = kmode,
          .mode = "controllable",
          .min_deg = OptTRealFieldSched {1.5},
          .max_deg = OptTRealFieldSched {1.5},
      });
      CHECK(r.obj == doctest::Approx(base.obj).epsilon(1e-9));
      CHECK(r.n_cols == base.n_cols + 2);  // one α per block
      REQUIRE(r.alpha.size() == 2);
      CHECK(r.alpha[0] == doctest::Approx(1.5).epsilon(1e-9));
    }
  }
}

TEST_CASE("Controllable PST - per-unit base change is a rescaling")  // NOLINT
{
  // the same network as declared p.u. on S_base (X =
  // kX·S_base) must give the same optimum and PST angle as the V = 1
  // fixture (X = kX rad/MW): a PST range in degrees is one physical
  // angle on any base.  (A 100x PST effect here was the regression of
  // the first per-unit-base change.)
  for (const auto* const kmode : {"node_angle", "cycle_basis"}) {
    for (const double base_mva : {100.0, 1.0}) {
      CAPTURE(kmode);
      CAPTURE(base_mva);
      const auto r = solve_pst({
          .kirchhoff_mode = kmode,
          .mode = "controllable",
          .min_deg = OptTRealFieldSched {-2.0},
          .max_deg = OptTRealFieldSched {2.0},
          .pu_base_mva = base_mva,
      });
      CHECK(r.obj == doctest::Approx(obj_at_alpha(2.0, 2.0)).epsilon(1e-7));
      REQUIRE(r.alpha.size() == 2);
      CHECK(r.alpha[0] == doctest::Approx(2.0).epsilon(1e-7));
      const double rc_hand = (10.0 - 50.0) * 0.5 * kDeg / kX;
      CHECK(r.alpha_rc[0] == doctest::Approx(rc_hand).epsilon(1e-6));

      const auto fixed = solve_pst({
          .kirchhoff_mode = kmode,
          .phase_shift_deg = 1.5,
          .pu_base_mva = base_mva,
      });
      CHECK(fixed.obj == doctest::Approx(obj_at_alpha(1.5, 1.5)).epsilon(1e-7));
    }
  }
}

TEST_CASE("Controllable PST - transport model emits no angle")  // NOLINT
{
  auto planning = make_pst_planning({
      .mode = "controllable",
      .min_deg = OptTRealFieldSched {-2.0},
      .max_deg = OptTRealFieldSched {2.0},
  });
  planning.options.model_options.use_kirchhoff = false;
  PlanningLP planning_lp(std::move(planning));
  REQUIRE(planning_lp.resolve().has_value());
  const auto& sys_lp = planning_lp.systems().front().front();
  const auto& sim_lp = sys_lp.system_context().simulation();
  const auto& l13 = sys_lp.elements<LineLP>()[2];
  CHECK(l13.phase_shift_cols_at(sim_lp.scenarios().front(),
                                sim_lp.stages().front())
            .empty());
  // Transport: no loop flow, g1 serves everything.
  CHECK(sys_lp.linear_interface().get_obj_value()
        == doctest::Approx(2.0 * 1500.0).epsilon(1e-7));
}

TEST_CASE("Controllable PST - validation")  // NOLINT
{
  const auto validate = [](const PstCase& pc, auto&& tweak)
  {
    auto planning = make_pst_planning(pc);
    tweak(planning);
    return validate_planning(planning);
  };
  const auto none = [](Planning&) {};

  SUBCASE("valid range: no message")
  {
    const auto r = validate(
        {
            .mode = "controllable",
            .min_deg = OptTRealFieldSched {-5.0},
            .max_deg = OptTRealFieldSched {5.0},
        },
        none);
    CHECK_FALSE(has_msg(r.errors, "phase_shift"));
    CHECK_FALSE(has_msg(r.warnings, "phase_shift"));
  }

  SUBCASE("min > max is an error")
  {
    const auto r = validate(
        {
            .mode = "controllable",
            .min_deg = OptTRealFieldSched {5.0},
            .max_deg = OptTRealFieldSched {-5.0},
        },
        none);
    CHECK(has_msg(r.errors, "phase_shift_min_deg = 5 > phase_shift_max_deg"));
  }

  SUBCASE("min > max in one stage of a schedule is an error")
  {
    const auto r = validate(
        {
            .mode = "controllable",
            .min_deg = OptTRealFieldSched {std::vector<double> {-1.0, 4.0}},
            .max_deg = OptTRealFieldSched {std::vector<double> {1.0, 3.0}},
        },
        none);
    CHECK(has_msg(r.errors, "(stage index 1)"));
  }

  SUBCASE("missing range is an error")
  {
    const auto r = validate({.mode = "controllable"}, none);
    CHECK(has_msg(r.errors, "needs both phase_shift_min_deg"));
  }

  SUBCASE("negative cost is an error")
  {
    const auto r = validate(
        {
            .mode = "controllable",
            .min_deg = OptTRealFieldSched {-5.0},
            .max_deg = OptTRealFieldSched {5.0},
            .cost = -1.0,
        },
        none);
    CHECK(has_msg(r.errors, "phase_shift_cost must be >= 0"));
  }

  SUBCASE("unknown mode name is an error")
  {
    const auto r = validate({.mode = "optimal"}, none);
    CHECK(has_msg(r.errors, "phase_shift_mode"));
  }

  SUBCASE("transport model: warning, angle meaningless")
  {
    const auto r = validate(
        {
            .mode = "controllable",
            .min_deg = OptTRealFieldSched {-5.0},
            .max_deg = OptTRealFieldSched {5.0},
        },
        [](Planning& p) { p.options.model_options.use_kirchhoff = false; });
    CHECK(r.errors.empty());
    CHECK(has_msg(r.warnings, "meaningless in the transport model"));
  }

  SUBCASE("phase_shift_deg ignored in controllable mode: warning")
  {
    const auto r = validate(
        {
            .mode = "controllable",
            .phase_shift_deg = 3.0,
            .min_deg = OptTRealFieldSched {-5.0},
            .max_deg = OptTRealFieldSched {5.0},
        },
        none);
    CHECK(has_msg(r.warnings, "phase_shift_deg is ignored"));
  }

  SUBCASE("range on a fixed-angle line: warning")
  {
    const auto r = validate(
        {
            .min_deg = OptTRealFieldSched {-5.0},
            .max_deg = OptTRealFieldSched {5.0},
        },
        none);
    CHECK(has_msg(r.warnings, "are ignored unless phase_shift_mode"));
  }

  SUBCASE("switchable PST (LineCommitment) is accepted")
  {
    const auto r = validate(
        {
            .mode = "controllable",
            .min_deg = OptTRealFieldSched {-5.0},
            .max_deg = OptTRealFieldSched {5.0},
        },
        [](Planning& p)
        {
          p.system.line_commitment_array = {
              {.uid = Uid {1}, .name = "l13_ots", .line = Uid {3}},
          };
        });
    CHECK_FALSE(has_msg(r.errors, "phase_shift"));
    CHECK_FALSE(has_msg(r.errors, "phase shifter"));
  }

  SUBCASE("expansion-candidate PST is accepted")
  {
    const auto r = validate(
        {
            .mode = "controllable",
            .min_deg = OptTRealFieldSched {-5.0},
            .max_deg = OptTRealFieldSched {5.0},
        },
        [](Planning& p)
        {
          auto& l13 = p.system.line_array[2];
          l13.expcap = 60.0;
          l13.expmod = 1.0;
        });
    CHECK_FALSE(has_msg(r.errors, "phase shifter"));
  }
}

namespace
{

/// MIP-capable solver loaded (the OTS status u is binary).
[[nodiscard]] bool pst_mip_available()
{
  auto& reg = SolverRegistry::instance();
  if (!reg.has_mip_solver()) {
    return false;
  }
  return std::ranges::any_of(reg.available_solvers(),
                             [&](const auto& n)
                             { return reg.supports_mip(n); });
}

struct PstOtsResult
{
  double obj {0.0};
  std::vector<double> status;  ///< u of l13 per stage
  std::vector<double> alpha;  ///< α [deg] per stage (empty: fixed line)
};

/// The triangle with l12 / l23 limited to 100 MW and l13 switchable
/// (`LineCommitment`, binary status u).  Hand values per stage:
///   * l13 open (u = 0): P = f12 ≤ 100, obj = 100·10 + 50·50 = 3 500;
///   * l13 closed, no PST: f13 = 60, f12 = 30, P = 90, obj = 3 900 —
///     worse than open (Braess), so OTS opens it;
///   * l13 closed, PST α ∈ [−10°, 10°]: f12 = 90, f13 = 60, a = 2·90 −
///     60 = 120 MW, α = 0.12 rad = 6.8755° inside the range, P = 150,
///     obj = 1 500 — OTS keeps it closed;
///   * l13 closed, PST α ∈ [−3°, −1°]: f13 = 2·f12 + |a|, P ≤ 81.8 —
///     open (3 500) wins; with u = 0 the decoupled row must still hold
///     −θ1 + θ3 + (π/180)·α with α ∈ [−3°, −1°] and θ1 − θ3 = 0.2 rad,
///     i.e. the big-M covers max|α| (also the existing-path bound
///     0.2 + 3° of `kvl_big_m_mode = shortest_path`).
[[nodiscard]] PstOtsResult solve_pst_ots(const PstCase& pc,
                                         std::string_view big_m_mode)
{
  auto planning = make_pst_planning(pc);
  planning.options.model_options.kvl_big_m_mode =
      OptName {std::string {big_m_mode}};
  for (auto& line : planning.system.line_array) {
    if (line.name != "l13") {
      line.tmax_ab = 100.0;
      line.tmax_ba = 100.0;
    }
  }
  // `LineCommitment` acts on chronological stages only.
  for (auto& stage : planning.simulation.stage_array) {
    stage.chronological = true;
  }
  planning.system.line_commitment_array = {
      {.uid = Uid {1}, .name = "l13_ots", .line = Uid {3}, .relax = false},
  };
  PlanningLP planning_lp(std::move(planning));
  auto result = planning_lp.resolve();
  REQUIRE(result.has_value());

  auto&& systems = planning_lp.systems();
  auto& sys_lp = systems.front().front();
  auto& li = sys_lp.linear_interface();
  PstOtsResult out {
      .obj = li.get_obj_value(),
      .status = {},
      .alpha = {},
  };
  const auto& sim_lp = sys_lp.system_context().simulation();
  const auto& scenario = sim_lp.scenarios().front();
  const auto sol = li.get_col_sol();
  const auto& l13 = sys_lp.elements<LineLP>()[2];
  const auto& lc = sys_lp.elements<LineCommitmentLP>().front();
  for (const auto& stage : sim_lp.stages()) {
    const auto buid = stage.blocks().front().uid();
    if (const auto u = lc.lookup_status_col(scenario, stage, buid)) {
      out.status.push_back(sol[*u]);
    }
    const auto& cols = l13.phase_shift_cols_at(scenario, stage);
    if (const auto it = cols.find(buid); it != cols.end()) {
      out.alpha.push_back(sol[it->second]);
    }
  }
  return out;
}

}  // namespace

TEST_CASE("Controllable PST - switchable line (OTS big-M)")  // NOLINT
{
  if (!pst_mip_available()) {
    MESSAGE("Skipping: no MIP solver available");
    return;
  }
  for (const auto* const kmode : {"node_angle", "cycle_basis"}) {
    for (const auto* const mmode : {"shortest_path", "global_theta"}) {
      CAPTURE(kmode);
      CAPTURE(mmode);

      SUBCASE("fixed line: OTS opens it (Braess)")
      {
        const auto r = solve_pst_ots({.kirchhoff_mode = kmode}, mmode);
        CHECK(r.obj == doctest::Approx(2.0 * 3500.0).epsilon(1e-7));
        REQUIRE(r.status.size() == 2);
        CHECK(r.status[0] == doctest::Approx(0.0));
        CHECK(r.alpha.empty());
      }

      SUBCASE("wide PST range: kept closed, angle relieves the loop")
      {
        const auto r = solve_pst_ots(
            {
                .kirchhoff_mode = kmode,
                .mode = "controllable",
                .min_deg = OptTRealFieldSched {-10.0},
                .max_deg = OptTRealFieldSched {10.0},
                .cost = 0.01,
            },
            mmode);
        const double alpha_star = 0.12 / kDeg;  // 6.8755°
        CHECK(r.obj
              == doctest::Approx(2.0 * (1500.0 + (0.01 * alpha_star)))
                     .epsilon(1e-6));
        REQUIRE(r.status.size() == 2);
        CHECK(r.status[0] == doctest::Approx(1.0));
        CHECK(r.status[1] == doctest::Approx(1.0));
        REQUIRE(r.alpha.size() == 2);
        CHECK(r.alpha[0] == doctest::Approx(alpha_star).epsilon(1e-6));
      }

      SUBCASE("range excluding zero: opened, decoupled rows feasible")
      {
        const auto r = solve_pst_ots(
            {
                .kirchhoff_mode = kmode,
                .mode = "controllable",
                .min_deg = OptTRealFieldSched {-3.0},
                .max_deg = OptTRealFieldSched {-1.0},
            },
            mmode);
        CHECK(r.obj == doctest::Approx(2.0 * 3500.0).epsilon(1e-7));
        REQUIRE(r.status.size() == 2);
        CHECK(r.status[0] == doctest::Approx(0.0));
        REQUIRE(r.alpha.size() == 2);
        CHECK(r.alpha[0] >= -3.0 - 1e-9);
        CHECK(r.alpha[0] <= -1.0 + 1e-9);
      }
    }
  }
}

TEST_CASE("Controllable PST - JSON round-trip")  // NOLINT
{
  const auto line = daw::json::from_json<Line>(
      R"({"uid": 7, "name": "pst", "bus_a": 1, "bus_b": 2,
          "reactance": 0.05, "phase_shift_mode": "controllable",
          "phase_shift_min_deg": -30, "phase_shift_max_deg": [25, 30],
          "phase_shift_cost": 0.5})",
      StrictParsePolicy);
  CHECK(line.is_controllable_pst());
  CHECK(line.phase_shift_mode.value_or("") == "controllable");

  const auto emitted = daw::json::to_json(line);
  CHECK(emitted.find("\"phase_shift_mode\":\"controllable\"")
        != std::string::npos);
  const auto back = daw::json::from_json<Line>(emitted, StrictParsePolicy);
  CHECK(back.is_controllable_pst());
  REQUIRE(back.phase_shift_min_deg.has_value());
  CHECK(std::get<double>(back.phase_shift_min_deg.value_or(0.0))
        == doctest::Approx(-30.0));
  REQUIRE(back.phase_shift_max_deg.has_value());
  const auto hi_sched =
      back.phase_shift_max_deg.value_or(OptTRealFieldSched::value_type {});
  const auto* hi = std::get_if<std::vector<double>>(&hi_sched);
  REQUIRE(hi != nullptr);
  CHECK(hi->size() == 2);
  CHECK(std::get<double>(back.phase_shift_cost.value_or(0.0))
        == doctest::Approx(0.5));

  const auto fixed = daw::json::from_json<Line>(
      R"({"uid": 8, "name": "plain", "bus_a": 1, "bus_b": 2})",
      StrictParsePolicy);
  CHECK_FALSE(fixed.is_controllable_pst());
  CHECK_FALSE(fixed.phase_shift_mode.has_value());
}

TEST_CASE("Controllable PST - multi-phase SDDP matches monolithic")  // NOLINT
{
  // 3-phase hydro + thermal toy (sddp_helpers) on a 3-bus loop: the
  // hydro unit at bus1, thermal + load at bus3, the PST on l13.  α is a
  // per-block decision, not a state: SDDP must reproduce the monolithic
  // optimum with LB ≤ UB.
  const auto make = []
  {
    auto planning = make_3phase_hydro_planning();
    auto& mo = planning.options.model_options;
    mo.use_single_bus = OptBool {false};
    mo.use_kirchhoff = OptBool {true};
    mo.kirchhoff_mode = OptName {std::string {"node_angle"}};
    auto& sys = planning.system;
    sys.bus_array = {
        {.uid = Uid {1}, .name = "bus1"},
        {.uid = Uid {2}, .name = "bus2"},
        {.uid = Uid {3}, .name = "bus3"},
    };
    sys.generator_array[1].bus = Uid {3};  // thermal at bus3
    sys.demand_array[0].bus = Uid {3};
    Line l12 {
        .uid = Uid {1}, .name = "l12", .bus_a = Uid {1}, .bus_b = Uid {2}};
    l12.reactance = 0.001;
    l12.tmax_ab = 300.0;
    l12.tmax_ba = 300.0;
    Line l23 = l12;
    l23.uid = Uid {2};
    l23.name = "l23";
    l23.bus_a = Uid {2};
    l23.bus_b = Uid {3};
    Line l13 = l12;
    l13.uid = Uid {3};
    l13.name = "l13";
    l13.bus_a = Uid {1};
    l13.bus_b = Uid {3};
    l13.tmax_ab = 20.0;
    l13.tmax_ba = 20.0;
    l13.phase_shift_mode = OptName {std::string {"controllable"}};
    l13.phase_shift_min_deg = -0.5;
    l13.phase_shift_max_deg = 0.5;
    sys.line_array = {l12, l23, l13};
    return planning;
  };

  // Monolithic reference: the same horizon as one phase (one LP).
  double mono_obj = 0.0;
  {
    auto mono = make();
    mono.simulation.phase_array.clear();
    PlanningLP planning_lp(std::move(mono));
    REQUIRE(planning_lp.resolve().has_value());
    const auto& phases = planning_lp.systems().front();
    REQUIRE(phases.size() == 1);
    mono_obj = phases.front().linear_interface().get_obj_value();
  }

  PlanningLP planning_lp(make());
  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 30;
  sddp_opts.convergence_tol = 1e-5;
  SDDPMethod sddp(planning_lp, sddp_opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  const auto& last = results->back();
  CHECK(last.lower_bound <= (last.upper_bound * (1.0 + 1e-8)) + 1e-8);
  CHECK(last.upper_bound == doctest::Approx(mono_obj).epsilon(1e-4));
  CHECK(last.lower_bound == doctest::Approx(mono_obj).epsilon(1e-4));
}

// ── Literature case: Kirschen & Strbac (2004), Fundamentals of Power
// System Economics, §6.3.2 three-bus network (doi 10.1002/0470020598),
// with a PST added in series with line 1-2 (cases/pst_3bus/README.md).
// Published (no PST): A = 50, B = 285, C = 0, D = 75 MW, 2835 $/h,
// LMPs 7.50 / 11.25 / 10.00 $/MWh.  With |φ| ≤ 0.1 rad the PST drives a
// 200 MW/rad loop flow: 2710 $/h, A = 100, D = 25, φ = 0.1 rad at its
// bound, dual −1250 $/(rad·h); with a wide range the economic dispatch
// (2647.50 $/h, all LMPs 7.5) is restored.
TEST_CASE("Controllable PST - Kirschen-Strbac 3-bus literature case")  // NOLINT
{
  const auto run_case = [](std::string_view file, std::string_view kmode)
  {
    const auto path =
        std::filesystem::path {GTOPT_TEST_CASES_DIR} / "pst_3bus" / file;
    REQUIRE(std::filesystem::exists(path));
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    auto planning = gtopt::test_json::planning_from_json_strict(ss.str());
    planning.options.model_options.kirchhoff_mode =
        OptName {std::string {kmode}};
    PlanningLP planning_lp(std::move(planning));
    REQUIRE(planning_lp.resolve().has_value());
    auto& sys_lp = planning_lp.systems().front().front();
    auto& li = sys_lp.linear_interface();
    const auto& sim_lp = sys_lp.system_context().simulation();
    const auto& scenario = sim_lp.scenarios().front();
    const auto& stage = sim_lp.stages().front();
    const auto buid = stage.blocks().front().uid();
    const auto sol = li.get_col_sol();
    const auto rc = li.get_col_cost();
    const auto dual = li.get_row_dual();
    PstResult r {
        .obj = li.get_obj_value(),
        .n_rows = 0,
        .n_cols = 0,
        .alpha = {},
        .alpha_rc = {},
        .lmp = {},
    };
    const auto& cols =
        sys_lp.elements<LineLP>()[0].phase_shift_cols_at(scenario, stage);
    if (const auto it = cols.find(buid); it != cols.end()) {
      r.alpha.push_back(sol[it->second]);
      r.alpha_rc.push_back(rc[it->second]);
    }
    for (const auto& bus_lp : sys_lp.elements<BusLP>()) {
      const auto& rows = bus_lp.balance_rows_at(scenario, stage);
      const auto it = rows.find(buid);
      r.lmp.push_back(it != rows.end() ? dual[it->second] : std::nan(""));
    }
    return r;
  };

  for (const auto* const kmode : {"node_angle", "cycle_basis"}) {
    CAPTURE(kmode);
    const auto base = run_case("pst_3bus_fixed.json", kmode);
    CHECK(base.obj == doctest::Approx(2835.0).epsilon(1e-9));
    REQUIRE(base.lmp.size() == 3);
    CHECK(base.lmp[0] == doctest::Approx(7.5).epsilon(1e-9));
    CHECK(base.lmp[1] == doctest::Approx(11.25).epsilon(1e-9));
    CHECK(base.lmp[2] == doctest::Approx(10.0).epsilon(1e-9));

    const auto pst = run_case("pst_3bus.json", kmode);
    CHECK(pst.obj == doctest::Approx(2710.0).epsilon(1e-9));
    REQUIRE(pst.alpha.size() == 1);
    CHECK(pst.alpha[0] == doctest::Approx(0.1 / kDeg).epsilon(1e-9));
    CHECK(pst.alpha_rc[0] == doctest::Approx(-1250.0 * kDeg).epsilon(1e-7));
    REQUIRE(pst.lmp.size() == 3);
    CHECK(pst.lmp[1] == doctest::Approx(11.25).epsilon(1e-9));

    const auto wide = run_case("pst_3bus_wide.json", kmode);
    CHECK(wide.obj == doctest::Approx(2647.5).epsilon(1e-9));
    REQUIRE(wide.alpha.size() == 1);
    CHECK(wide.alpha[0] >= (0.15 / kDeg) - 1e-6);
    CHECK(wide.alpha[0] <= (0.23 / kDeg) + 1e-6);
    for (const double l : wide.lmp) {
      CHECK(l == doctest::Approx(7.5).epsilon(1e-9));
    }
  }
}

TEST_CASE("Controllable PST - PAMPL line.phase_shift_angle")  // NOLINT
{
  // A user constraint caps the angle at 1° inside the wide [−10°, 10°]
  // range: the objective equals the 1° binding case.
  auto planning = make_pst_planning({
      .mode = "controllable",
      .min_deg = OptTRealFieldSched {-10.0},
      .max_deg = OptTRealFieldSched {10.0},
  });
  planning.system.user_constraint_array = {
      UserConstraint {
          .uid = Uid {1},
          .name = "pst_cap",
          .expression = "line('l13').phase_shift_angle <= 1",
      },
  };
  PlanningLP planning_lp(std::move(planning));
  REQUIRE(planning_lp.resolve().has_value());
  auto& li = planning_lp.systems().front().front().linear_interface();
  CHECK(li.get_obj_value()
        == doctest::Approx(obj_at_alpha(1.0, 1.0)).epsilon(1e-7));
}
