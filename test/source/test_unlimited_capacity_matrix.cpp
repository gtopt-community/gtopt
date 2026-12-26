// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_unlimited_capacity_matrix.cpp
 * @brief     Matrix of UNLIMITED lines / capacities: every combination
 *            solves and gives physical results
 *
 * Owner requirement (2026-12-08): gtopt runs correctly with lines that
 * have no ``tmax`` (or a placeholder cap: 9999, 99999, 1e6, 1e30) and
 * with elements that have no ``pmax`` / capacity.  A hand-written model
 * must solve correctly, not only converter output.
 *
 * Policy under test (`UnlimitedLineLosses`): an unlimited line is built
 * LOSSLESS by default (one free signed flow column), whatever the loss
 * mode; ``unlimited_line_losses = tangent_signed_flow`` keeps its losses
 * with the one loss model proven without a cap; ``keep`` is the
 * historical behaviour (the line's own mode over the physical range).
 *
 * Network (4 buses, 110 kV, R = 1 Ω, X = 400 Ω per line): a meshed loop
 * b1–b2–b3 plus the radial l34.  g1 (b1, 10 USD/MWh), g2 (b2, 40
 * USD/MWh), loads 150 MW at b3 and 200 MW at b4.  x_τ = X/V² = 0.033
 * rad/MW, so a ±2π angle floor would cap a line at 190 MW < the 200 MW
 * l34 must carry: θ must not cap unrated lines.
 *
 * Every case asserts: optimal; finite primal / dual / reduced-cost
 * values with no DblMax-sized entries; a bounded objective; no load
 * shed; finite matrix coefficients and bounds of a reasonable spread
 * (kappa when the backend reports it); no phantom losses
 * (``Σ gen − Σ load ≤ 1.2·Σ R·f²/V² + 0.5 MW``) and no fp/fn circulation.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{
namespace unlimited_matrix_test
{

constexpr double kKv = 110.0;
constexpr double kR = 1.0;  ///< Ω, every line
constexpr double kLoad = 350.0;  ///< 150 MW at b3 + 200 MW at b4
/// Values at or above this are "infinite" bounds (solver infinity).
constexpr double kInfBound = 1e20;

struct Case
{
  std::string_view kirchhoff {"node_angle"};  ///< or cycle_basis, transport
  std::string_view mode {"none"};  ///< line_losses_mode
  std::string opts {};  ///< extra model_options members (leading comma)
  /// Extra fields of l12, l23, l13, l34 (rating, PST, ...; "" = unrated).
  std::array<std::string, 4> line {};
  std::string g1 {};  ///< g1 limit fields ("" = no pmax / capacity)
  std::string g2 {R"(, "pmax": 300)"};  ///< g2 limit fields
  std::string extra_gens {};  ///< appended to generator_array
  std::string system_extra {};  ///< appended to system (leading comma)
  std::string extra_lines {};  ///< appended to line_array
  bool sddp {false};  ///< 2-phase SDDP instead of monolithic
  bool mip {false};  ///< MIP (SOS2): no LP duals to check
  bool balance {true};  ///< Σ gen − Σ load is the line loss
};

[[nodiscard]] std::string case_json(const Case& c)
{
  const bool transport = c.kirchhoff == "transport";
  const auto kvl = transport
      ? std::string {R"("use_kirchhoff": false)"}
      : std::format(R"("use_kirchhoff": true, "kirchhoff_mode": "{}")",
                    c.kirchhoff);
  constexpr std::array<std::array<int, 2>, 4> ends {{
      {1, 2},
      {2, 3},
      {1, 3},
      {3, 4},
  }};
  std::string lines;
  for (std::size_t i = 0; i < ends.size(); ++i) {
    lines += std::format(
        R"({}{{"uid": {}, "name": "l{}{}", "bus_a": {}, "bus_b": {},
          "voltage": {}, "resistance": {}, "reactance": 400{}}})",
        i == 0 ? "" : ",",
        i + 1,
        ends.at(i)[0],
        ends.at(i)[1],
        ends.at(i)[0],
        ends.at(i)[1],
        kKv,
        kR,
        c.line.at(i));
  }
  const auto simulation = c.sddp
      ? std::string {R"("block_array": [{"uid": 1, "duration": 1},
                       {"uid": 2, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                      {"uid": 2, "first_block": 1, "count_block": 1}],
      "scenario_array": [{"uid": 1, "probability_factor": 1}],
      "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 1},
                      {"uid": 2, "first_stage": 1, "count_stage": 1}],
      "scene_array": [{"uid": 1, "first_scenario": 0, "count_scenario": 1}],
      "aperture_array": [{"uid": 1, "source_scenario": 1,
                          "probability_factor": 1}])"}
      : std::string {R"("block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1, "probability_factor": 1}])"};
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0{},
    "model_options": {{
      "use_single_bus": false, {},
      "line_losses_mode": "{}", "loss_segments": 4,
      "scale_objective": 1, "demand_fail_cost": 1000{}
    }}
  }},
  "simulation": {{ {} }},
  "system": {{
    "name": "unlimited4",
    "bus_array": [
      {{"uid": 1, "name": "b1", "reference_theta": 0}},
      {{"uid": 2, "name": "b2"}}, {{"uid": 3, "name": "b3"}},
      {{"uid": 4, "name": "b4"}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10{}}},
      {{"uid": 2, "name": "g2", "bus": 2, "gcost": 40{}}}{}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d3", "bus": 3, "lmax": 150}},
      {{"uid": 2, "name": "d4", "bus": 4, "lmax": 200}}
    ],
    "line_array": [{}{}]{}
  }}
}})",
      c.sddp ? R"(, "method": "sddp")" : "",
      kvl,
      c.mode,
      c.opts,
      simulation,
      c.g1,
      c.g2,
      c.extra_gens,
      lines,
      c.extra_lines,
      c.system_extra);
}

struct Run
{
  bool optimal {true};
  bool finite {true};  ///< every primal / dual / reduced cost finite
  double max_abs_value {0.0};  ///< largest |primal|, |dual|, |red. cost|
  double obj {0.0};
  double served {0.0};  ///< Σ load [MW], all blocks
  double lp_loss {0.0};  ///< Σ gen − Σ load [MW]
  double quad_loss {0.0};  ///< Σ R·f²/V² at the LP flows [MW]
  double circulation {0.0};  ///< max min(fp, fn) over lines and blocks
  std::size_t two_column_lines {0};  ///< (line, block) cells with fn
  double max_coef {0.0};  ///< largest |a_ij|
  double min_coef {0.0};  ///< smallest nonzero |a_ij|
  double max_bound {0.0};  ///< largest finite |bound| (below kInfBound)
  std::optional<double> kappa {};
  double theta_max {0.0};
  double scale_theta {0.0};
  double lb {0.0};  ///< SDDP lower bound
  double ub {0.0};  ///< SDDP upper bound
};

/// Matrix coefficients and bounds of one LP, before the solve.
void scan_matrix(const LinearInterface& li, Run& r)
{
  const auto nrows = static_cast<int>(li.get_numrows());
  const auto ncols = static_cast<int>(li.get_numcols());
  for (int i = 0; i < nrows; ++i) {
    for (int j = 0; j < ncols; ++j) {
      const double a = std::abs(li.get_coeff_raw(RowIndex {i}, ColIndex {j}));
      if (!std::isfinite(a)) {
        r.finite = false;
      } else if (a > 0.0) {
        r.max_coef = std::max(r.max_coef, a);
        r.min_coef = r.min_coef > 0.0 ? std::min(r.min_coef, a) : a;
      }
    }
  }
  for (const auto& v : {li.get_col_low_raw(), li.get_col_upp_raw()}) {
    for (const double b : v) {
      if (std::isnan(b)) {
        r.finite = false;
      } else if (std::abs(b) < kInfBound) {
        r.max_bound = std::max(r.max_bound, std::abs(b));
      }
    }
  }
}

void scan_values(std::span<const double> v, Run& r)
{
  for (const double x : v) {
    if (!std::isfinite(x)) {
      r.finite = false;
    } else {
      r.max_abs_value = std::max(r.max_abs_value, std::abs(x));
    }
  }
}

/// Solution of one solved system (all its blocks) folded into @p r.
void scan_solution(SystemLP& sys, bool with_duals, Run& r)
{
  auto& li = sys.linear_interface();
  r.optimal = r.optimal && li.is_optimal();
  if (const auto k = li.get_kappa()) {
    r.kappa = std::max(r.kappa.value_or(0.0), *k);
  }
  const auto sol = li.get_col_sol();
  std::vector<double> buf(sol.begin(), sol.end());
  scan_values(buf, r);
  if (with_duals) {
    const auto dual = li.get_row_dual();
    buf.assign(dual.begin(), dual.end());
    scan_values(buf, r);
    const auto rc = li.get_col_cost();
    buf.assign(rc.begin(), rc.end());
    scan_values(buf, r);
  }
  const auto& scenario = sys.scene().scenarios().front();
  const double v2 = kKv * kKv;
  for (const auto& stage : sys.phase().stages()) {
    for (const auto& block : stage.blocks()) {
      const auto buid = block.uid();
      double gen = 0.0;
      double load = 0.0;
      for (const auto& g : sys.elements<GeneratorLP>()) {
        const auto& cols = g.generation_cols_at(scenario, stage);
        if (const auto it = cols.find(buid); it != cols.end()) {
          gen += sol[it->second];
        }
      }
      for (const auto& d : sys.elements<DemandLP>()) {
        // the case loads only (a battery's charge is a demand too)
        if (const auto& n = d.object().name; n != "d3" && n != "d4") {
          continue;
        }
        const auto& cols = d.load_cols_at(scenario, stage);
        if (const auto it = cols.find(buid); it != cols.end()) {
          load += sol[it->second];
        }
      }
      r.served += load;
      r.lp_loss += gen - load;
      for (const auto& line : sys.elements<LineLP>()) {
        const auto val = [&](const auto& cols) -> std::optional<double>
        {
          const auto it = cols.find(buid);
          if (it == cols.end()) {
            return std::nullopt;
          }
          return sol[it->second];
        };
        const auto seg_sum = [&](const auto& cols) -> std::optional<double>
        {
          const auto it = cols.find(buid);
          if (it == cols.end()) {
            return std::nullopt;
          }
          double s = 0.0;
          for (const auto& c : it->second) {
            s += sol[c];
          }
          return s;
        };
        const auto fs = val(line.flows_cols_at(scenario, stage));
        auto fp = val(line.flowp_cols_at(scenario, stage));
        auto fn = val(line.flown_cols_at(scenario, stage));
        if (!fp) {
          fp = seg_sum(line.flowp_seg_cols_at(scenario, stage));
        }
        if (!fn) {
          fn = seg_sum(line.flown_seg_cols_at(scenario, stage));
        }
        if (fn) {
          ++r.two_column_lines;
          r.circulation =
              std::max(r.circulation, std::min(fp.value_or(0.0), *fn));
        }
        const double f = fs.value_or(0.0) + fp.value_or(0.0) - fn.value_or(0.0);
        r.quad_loss += kR * f * f / v2;
      }
    }
  }
}

[[nodiscard]] Run solve(const Case& c)
{
  Run r;
  PlanningLP plp(gtopt::test_json::planning_from_json_strict(case_json(c)));
  r.theta_max = plp.options().theta_max();
  r.scale_theta = plp.options().scale_theta();
  for (auto& scene : plp.systems()) {
    for (auto& sys : scene) {
      scan_matrix(sys.linear_interface(), r);
    }
  }
  if (c.sddp) {
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 30;
    opts.convergence_tol = 1e-6;
    opts.enable_api = false;
    SDDPMethod sddp(plp, opts);
    const auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    r.lb = results->back().lower_bound;
    r.ub = results->back().upper_bound;
    r.obj = r.ub;
  } else {
    REQUIRE(plp.resolve().has_value());
    r.obj =
        plp.systems().front().front().linear_interface().get_obj_value_raw();
  }
  for (auto& scene : plp.systems()) {
    for (auto& sys : scene) {
      // SDDP under low_memory = compress drops the element collections.
      sys.rebuild_collections_if_needed();
      scan_solution(sys, !c.mip && !c.sddp, r);
    }
  }
  return r;
}

[[nodiscard]] std::string describe(const Run& r)
{
  return std::format(
      "opt={} finite={} obj={:.4f} USD served={:.3f} MW loss={:.4f} MW "
      "quad={:.4f} MW circ={:.2e} MW 2col={} coef=[{:.2e},{:.2e}] "
      "maxbound={:.3g} kappa={} theta_max={:.4g} rad scale_theta={:.4g} "
      "max|v|={:.3g}",
      r.optimal,
      r.finite,
      r.obj,
      r.served,
      r.lp_loss,
      r.quad_loss,
      r.circulation,
      r.two_column_lines,
      r.min_coef,
      r.max_coef,
      r.max_bound,
      r.kappa ? std::format("{:.3g}", *r.kappa) : std::string {"n/a"},
      r.theta_max,
      r.scale_theta,
      r.max_abs_value);
}

/// The invariants every combination must meet.
void check_physical(const Case& c, const Run& r, double n_blocks = 1.0)
{
  CHECK(r.optimal);
  CHECK(r.finite);
  CHECK(r.max_abs_value < 1e9);
  CHECK(std::isfinite(r.obj));
  CHECK(std::abs(r.obj) < 1e7);
  CHECK(r.served == doctest::Approx(kLoad * n_blocks).epsilon(1e-6));
  CHECK(r.max_coef < 1e7);
  CHECK(r.max_bound < 1e7);
  if (r.min_coef > 0.0) {
    CHECK(r.max_coef / r.min_coef < 1e10);
  }
  if (r.kappa) {
    CHECK(*r.kappa < 1e12);
  }
  CHECK(r.circulation <= 1e-6);
  if (c.balance) {
    CHECK(r.lp_loss >= -1e-6);
    CHECK(r.lp_loss <= (1.2 * r.quad_loss) + 0.5);
  }
}

[[nodiscard]] std::array<std::string, 4> all_lines(std::string_view f)
{
  return {std::string {f}, std::string {f}, std::string {f}, std::string {f}};
}

constexpr std::array kKirchhoff {
    std::string_view {"node_angle"},
    std::string_view {"cycle_basis"},
    std::string_view {"transport"},
};

constexpr std::array kModes {
    std::string_view {"none"},
    std::string_view {"linear"},
    std::string_view {"piecewise"},
    std::string_view {"bidirectional"},
    std::string_view {"adaptive"},
    std::string_view {"piecewise_direct"},
    std::string_view {"tangent_signed_flow"},
};

/// SOS2 λ-form of tangent_signed_flow (binary encoding off CPLEX).
constexpr std::string_view kSos2Opts =
    R"(, "loss_secant_segments": 3, "loss_use_sos2": true,
       "sos2_fallback": "binary")";

/// Negative-price mechanism: a must-take source at b4 bid at −30
/// USD/MWh (400 MW > the 350 MW load): every bus price goes negative,
/// so a loss model that can burn energy does.
///
/// No pure-LP loss hull is immune to it: every mode can book up to its
/// chord / secant ceiling over the loss range as loss (here the whole
/// 50 MW surplus), unlimited line or not.  The documented guard is a
/// loss-side price ``loss_thermal_cost >= ½·|bus-price pair sum|``
/// (`Line.loss_thermal_cost`), which `kGuardEps` applies.
constexpr std::string_view kNegativeGen =
    R"(, {"uid": 3, "name": "gneg", "bus": 4, "gcost": -30, "pmax": 400})";

/// ``loss_thermal_cost`` sized for the −30 USD/MWh prices: at least half the
/// bus-price pair sum (−60), i.e. above 30 USD/MWh.
constexpr std::string_view kGuardEps = R"(, "loss_thermal_cost": 35)";

constexpr std::array kCaps {
    std::string_view {""},
    std::string_view {R"(, "tmax_ab": 9999, "tmax_ba": 9999)"},
    std::string_view {R"(, "tmax_ab": 99999, "tmax_ba": 99999)"},
    std::string_view {R"(, "tmax_ab": 1e6, "tmax_ba": 1e6)"},
    std::string_view {R"(, "tmax_ab": 1e30, "tmax_ba": 1e30)"},
};

}  // namespace unlimited_matrix_test
}  // namespace

using namespace unlimited_matrix_test;

TEST_CASE("Unlimited lines: lossless by default in every mode")  // NOLINT
{
  for (const auto kvl : kKirchhoff) {
    for (const auto mode : kModes) {
      for (const bool sos2 : {false, true}) {
        if (sos2 && mode != "tangent_signed_flow") {
          continue;
        }
        for (const bool negative : {false, true}) {
          const Case c {
              .kirchhoff = kvl,
              .mode = mode,
              .opts = sos2 ? std::string {kSos2Opts} : std::string {},
              .extra_gens =
                  negative ? std::string {kNegativeGen} : std::string {},
              .mip = sos2,
          };
          CAPTURE(kvl);
          CAPTURE(mode);
          CAPTURE(sos2);
          CAPTURE(negative);
          const auto r = solve(c);
          MESSAGE(std::format("default {} {}{}{}: {}",
                              kvl,
                              mode,
                              sos2 ? " sos2" : "",
                              negative ? " neg-price" : "",
                              describe(r)));
          check_physical(c, r);
          // lossless, one signed flow column per line: no fn column
          CHECK(std::abs(r.lp_loss) <= 1e-6);
          CHECK(r.two_column_lines == 0);
        }
      }
    }
  }
}

TEST_CASE(
    "Unlimited lines: tangent_signed_flow keeps physical losses")  // NOLINT
{
  for (const auto kvl : kKirchhoff) {
    for (const bool sos2 : {false, true}) {
      for (const bool negative : {false, true}) {
        const Case c {
            .kirchhoff = kvl,
            .mode = "piecewise",
            .opts = std::string {R"(, "unlimited_line_losses": )"
                                 R"("tangent_signed_flow")"}
                + (sos2 ? std::string {kSos2Opts} : std::string {})
                + (negative ? std::string {kGuardEps} : std::string {}),
            .extra_gens =
                negative ? std::string {kNegativeGen} : std::string {},
            .mip = sos2,
        };
        CAPTURE(kvl);
        CAPTURE(sos2);
        CAPTURE(negative);
        const auto r = solve(c);
        MESSAGE(std::format("tsf {}{}{}: {}",
                            kvl,
                            sos2 ? " sos2" : "",
                            negative ? " neg-price" : "",
                            describe(r)));
        check_physical(c, r);
        CHECK(r.lp_loss > 0.1);  // losses kept
      }
    }
  }
}

TEST_CASE("Unlimited lines: historical keep mode report")  // NOLINT
{
  // Not asserted beyond solvability: `keep` is the old behaviour, kept
  // reachable.  The MESSAGE lines are the pass/fail matrix of each mode
  // on unlimited lines (phantom losses under negative prices).
  for (const auto kvl : kKirchhoff) {
    for (const auto mode : kModes) {
      for (const int variant : {0, 1, 2}) {  // base, neg, neg + guard
        const bool negative = variant > 0;
        const bool guard = variant == 2;
        const Case c {
            .kirchhoff = kvl,
            .mode = mode,
            .opts = std::string {R"(, "unlimited_line_losses": "keep")"}
                + (guard ? std::string {kGuardEps} : std::string {}),
            .extra_gens =
                negative ? std::string {kNegativeGen} : std::string {},
        };
        CAPTURE(kvl);
        CAPTURE(mode);
        CAPTURE(variant);
        const auto r = solve(c);
        const bool phantom =
            r.lp_loss > (1.2 * r.quad_loss) + 0.5 || r.circulation > 1e-6;
        MESSAGE(std::format("keep {} {}{}: {} -> {}",
                            kvl,
                            mode,
                            guard          ? " neg-price+eps35"
                                : negative ? " neg-price"
                                           : "",
                            describe(r),
                            phantom ? "PHANTOM" : "ok"));
        CHECK(r.optimal);
        CHECK(r.finite);
      }
    }
  }
}

TEST_CASE("Unlimited lines: placeholder caps equal the unset case")  // NOLINT
{
  for (const std::string_view policy : {"none", "tangent_signed_flow"}) {
    for (const auto kvl : kKirchhoff) {
      std::optional<Run> base;
      for (const auto cap : kCaps) {
        const Case c {
            .kirchhoff = kvl,
            .mode = "piecewise",
            .opts = std::format(R"(, "unlimited_line_losses": "{}")", policy),
            .line = all_lines(cap),
        };
        CAPTURE(policy);
        CAPTURE(kvl);
        CAPTURE(cap);
        const auto r = solve(c);
        MESSAGE(
            std::format("cap {} {} '{}': {}", policy, kvl, cap, describe(r)));
        check_physical(c, r);
        if (!base) {
          base = r;
          continue;
        }
        // the cap never binds: same results, same θ scaling
        CHECK(r.obj == doctest::Approx(base->obj).epsilon(1e-6));
        CHECK(r.lp_loss == doctest::Approx(base->lp_loss).epsilon(1e-6));
        CHECK(r.theta_max == doctest::Approx(base->theta_max).epsilon(1e-9));
        CHECK(r.scale_theta
              == doctest::Approx(base->scale_theta).epsilon(1e-9));
        CHECK(r.max_coef <= (base->max_coef * 1.01) + 1e-12);
      }
    }
  }
}

TEST_CASE("Unlimited lines: mixed, one-way, PST, N-1")  // NOLINT
{
  const std::string rated = R"(, "tmax_ab": 300, "tmax_ba": 300)";
  for (const auto kvl : kKirchhoff) {
    for (const auto mode : {std::string_view {"piecewise"},
                            std::string_view {"tangent_signed_flow"}})
    {
      CAPTURE(kvl);
      CAPTURE(mode);
      SUBCASE("mixed rated and unrated lines")
      {
        const Case c {
            .kirchhoff = kvl,
            .mode = mode,
            .line = {rated, "", rated, ""},
        };
        const auto r = solve(c);
        MESSAGE(std::format("mixed {} {}: {}", kvl, mode, describe(r)));
        check_physical(c, r);
        CHECK(r.lp_loss > 0.0);  // the rated lines keep their losses
      }
      SUBCASE("one-way unrated lines")
      {
        // l34 one-way by flow_direction, l13 by a zero reverse cap
        const Case c {
            .kirchhoff = kvl,
            .mode = mode,
            .line = {"",
                     "",
                     R"(, "tmax_ba": 0)",
                     R"(, "flow_direction": "ab")"},
        };
        const auto r = solve(c);
        MESSAGE(std::format("one-way {} {}: {}", kvl, mode, describe(r)));
        check_physical(c, r);
      }
      if (kvl != "transport") {
        SUBCASE("controllable PST on an unrated line")
        {
          const Case c {
              .kirchhoff = kvl,
              .mode = mode,
              .line = {"",
                       "",
                       R"(, "phase_shift_mode": "controllable",
                          "phase_shift_min_deg": -10,
                          "phase_shift_max_deg": 10)",
                       ""},
          };
          const auto r = solve(c);
          MESSAGE(std::format("pst {} {}: {}", kvl, mode, describe(r)));
          check_physical(c, r);
        }
        SUBCASE("preventive N-1 with unrated lines")
        {
          const Case c {
              .kirchhoff = kvl,
              .mode = mode,
              .opts = R"(, "contingency_mode": "preventive")",
              .line = {rated, "", "", ""},
              .system_extra =
                  R"(, "contingency_array": [{"uid": 1, "name": "out_l23",
                       "lines": ["l23"]}])",
          };
          const auto r = solve(c);
          MESSAGE(std::format("n-1 {} {}: {}", kvl, mode, describe(r)));
          check_physical(c, r);
        }
      }
    }
  }
}

TEST_CASE("Unlimited capacities: generator, battery, candidates")  // NOLINT
{
  for (const auto kvl : kKirchhoff) {
    for (const std::string_view policy : {"none", "tangent_signed_flow"}) {
      CAPTURE(kvl);
      CAPTURE(policy);
      const auto opts =
          std::format(R"(, "unlimited_line_losses": "{}")", policy);
      SUBCASE("generators with no pmax / capacity")
      {
        // g2 has a small pmax: the physical loss range must not be
        // Σ finite pmax = 50 MW when g1 is unlimited (flows reach 350)
        const Case c {
            .kirchhoff = kvl,
            .mode = "piecewise",
            .opts = opts,
            .g2 = R"(, "pmax": 50)",
        };
        const auto r = solve(c);
        MESSAGE(std::format("gen {} {}: {}", policy, kvl, describe(r)));
        check_physical(c, r);
        // all from g1 at 10 USD/MWh plus its losses (no overflow price)
        CHECK(r.obj < 10.0 * (kLoad + 20.0));
      }
      SUBCASE("battery with unlimited charge / discharge")
      {
        const Case c {
            .kirchhoff = kvl,
            .mode = "piecewise",
            .opts = opts,
            .system_extra = R"(, "battery_array": [{"uid": 1, "name": "bess",
                "bus": 3, "input_efficiency": 0.95, "output_efficiency": 0.95,
                "emin": 0, "emax": 100, "eini": 50, "efin": 50}])",
            .balance = false,
        };
        const auto r = solve(c);
        MESSAGE(std::format("bess {} {}: {}", policy, kvl, describe(r)));
        check_physical(c, r);
      }
      SUBCASE("expansion candidates with no capacity cap")
      {
        // generator candidate with no capmax; a line candidate b2–b4
        // with no tmax / capacity (its flow range is the installed
        // capacity, so it keeps its losses)
        const Case c {
            .kirchhoff = kvl,
            .mode = "piecewise",
            .opts = opts,
            .extra_gens = R"(, {"uid": 3, "name": "gcand", "bus": 4,
                "gcost": 5, "expcap": 50, "expmod": 10,
                "annual_capcost": 8760})",
            .extra_lines = R"(, {"uid": 5, "name": "l24", "bus_a": 2,
                "bus_b": 4, "voltage": 110, "resistance": 1,
                "reactance": 400, "expcap": 100, "expmod": 5,
                "annual_capcost": 8760})",
        };
        const auto r = solve(c);
        MESSAGE(std::format("cand {} {}: {}", policy, kvl, describe(r)));
        check_physical(c, r);
      }
    }
  }
}

TEST_CASE("Unlimited lines and generator: 2-phase SDDP")  // NOLINT
{
  for (const std::string_view policy : {"none", "tangent_signed_flow"}) {
    for (const auto kvl : kKirchhoff) {
      const Case c {
          .kirchhoff = kvl,
          .mode = "piecewise",
          .opts = std::format(R"(, "unlimited_line_losses": "{}")", policy),
          .system_extra = R"(, "battery_array": [{"uid": 1, "name": "bess",
              "bus": 3, "input_efficiency": 0.95, "output_efficiency": 0.95,
              "emin": 0, "emax": 100, "eini": 50}])",
          .sddp = true,
          .balance = false,
      };
      CAPTURE(policy);
      CAPTURE(kvl);
      const auto r = solve(c);
      MESSAGE(std::format("sddp {} {}: lb={:.4f} ub={:.4f} {}",
                          policy,
                          kvl,
                          r.lb,
                          r.ub,
                          describe(r)));
      check_physical(c, r, 2.0);
      CHECK(std::isfinite(r.lb));
      CHECK(std::isfinite(r.ub));
      CHECK(r.lb == doctest::Approx(r.ub).epsilon(1e-4));
    }
  }
}
