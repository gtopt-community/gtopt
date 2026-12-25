// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// test_expansion_capacity_bound.cpp — an expansion line with `capacity`
// unset has no fixed capacity: it carries only what it builds
// (capainst = expcap·expmod, ≤ capmax).  When that expansion has no
// finite limit (expmod / capmax given as an "unlimited" sentinel) and
// the formulation needs a finite number — the C_max of the disjunctive
// candidate KVL, the flow range F of the loss model — gtopt uses the
// loadability of one circuit at the line's kV (3·SIL), else
// `model_options.default_expansion_capacity_bound` (5000 MW), and warns.
//
// 2-bus radial fixture:  b1 ── l (candidate) ── b2
//   g1 @ b1: 10 $/MWh;  g2 @ b2: 100 $/MWh;  load L @ b2.
//   With the line capped at C < L:  obj = 10·C + 100·(L − C) (+ annuity
//   C·1 $/MW-yr / 8760 h, < 1e-4 relative).

#include <cmath>
#include <format>
#include <optional>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/expansion_capacity_bound.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "log_capture.hpp"

using namespace gtopt;

namespace test_expansion_capacity_bound_ns
{
namespace
{

struct Case
{
  double load {6000.0};
  std::string_view mode {};  ///< expansion_capacity_bound_mode ("" = unset)
  std::optional<double> bound {};  ///< default_expansion_capacity_bound
  bool disjunctive {true};
  std::optional<double> kv_a {};
  std::optional<double> kv_b {};
  std::optional<double> line_kv {};
  double expcap {1.0};
  double expmod {1e30};  ///< "unlimited" sentinel
  bool capacity_zero {false};  ///< `capacity: 0` instead of unset
  /// Losses (use_kirchhoff off, g2 removed): line_losses_mode.
  std::string_view losses {};
};

[[nodiscard]] std::string opt_num(std::string_view key, std::optional<double> v)
{
  return v ? std::format(R"("{}": {}, )", key, *v) : std::string {};
}

[[nodiscard]] std::string make_json(const Case& c)
{
  const bool lossy = !c.losses.empty();
  std::string model = std::format(
      R"("use_single_bus": false, "use_kirchhoff": {}, "theta_max": 10000,
         "scale_objective": 1, "demand_fail_cost": 1000,
         "candidate_line_kvl_disjunctive": {}, )",
      lossy ? "false" : "true",
      c.disjunctive ? "true" : "false");
  if (!c.mode.empty()) {
    model += std::format(R"("expansion_capacity_bound_mode": "{}", )", c.mode);
  }
  model += opt_num("default_expansion_capacity_bound", c.bound);
  if (lossy) {
    model += std::format(
        R"("use_line_losses": true, "line_losses_mode": "{}",
           "loss_segments": 4, "loss_thermal_cost": 0.0, )",
        c.losses);
  }
  model += R"("auto_scale": false)";

  return std::format(
      R"({{
    "options": {{
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "model_options": {{ {} }}
    }},
    "simulation": {{
      "block_array": [{{ "uid": 1, "duration": 1 }}],
      "stage_array": [{{ "uid": 1, "first_block": 0, "count_block": 1 }}],
      "scenario_array": [{{ "uid": 1, "probability_factor": 1 }}]
    }},
    "system": {{
      "name": "exp_bound",
      "bus_array": [
        {{ "uid": 1, "name": "b1", {}"reference_theta": 0 }},
        {{ "uid": 2, "name": "b2" {} }}
      ],
      "generator_array": [
        {{ "uid": 1, "name": "g1", "bus": "b1", "gcost": 10,
           "capacity": 100000 }}{}
      ],
      "demand_array": [
        {{ "uid": 1, "name": "d2", "bus": "b2", "lmax": {} }}
      ],
      "line_array": [
        {{ "uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
           {}{}"reactance": {}, "expcap": {}, "expmod": {},
           "annual_capcost": 1.0 }}
      ]
    }}
  }})",
      model,
      opt_num("voltage", c.kv_a),
      c.kv_b ? std::format(R"(, "voltage": {})", *c.kv_b) : std::string {},
      lossy ? "" : R"(,
        { "uid": 2, "name": "g2", "bus": "b2", "gcost": 100,
          "capacity": 100000 })",
      c.load,
      c.capacity_zero ? R"("capacity": 0, )" : "",
      lossy ? std::format(R"("resistance": 10, "voltage": {}, )",
                          c.line_kv.value_or(220.0))
            : opt_num("voltage", c.line_kv),
      // 0.01 Ω at 220 kV is X/V² ≈ 2e-7 p.u., below the zero-impedance
      // floor: the line would become a tie and lose its resistance
      // (tie_line_losses = false).  The lossy cases use a real 50 Ω.
      lossy ? 50.0 : 0.01,
      c.expcap,
      c.expmod);
}

struct Solved
{
  double obj {};
  double cap {};
  double cap_uppb {};
  double gen {};
  double load {};
  bool finite {true};
};

/// The one column whose name starts with @p prefix (names are
/// `<class>_<var>_<uid>_<scenario>_<stage>[_<block>]`).
[[nodiscard]] ColIndex find_col(const LinearInterface& li,
                                std::string_view prefix)
{
  std::optional<ColIndex> found;
  int count = 0;
  for (const auto& [name, idx] : li.col_name_map()) {
    if (name.starts_with(prefix)) {
      found = idx;
      ++count;
    }
  }
  REQUIRE_MESSAGE(count == 1, prefix);
  return found.value_or(ColIndex {0});
}

[[nodiscard]] Solved solve(const Case& c)
{
  Planning planning;
  planning.merge(parse_planning_json(make_json(c)));
  LpMatrixOptions flat_opts;
  flat_opts.col_with_names = true;
  flat_opts.col_with_name_map = true;
  PlanningLP plp(std::move(planning), flat_opts);
  REQUIRE(plp.resolve().has_value());
  const auto& li = plp.systems().front().front().linear_interface();
  REQUIRE(li.is_optimal());

  Solved s;
  // No NaN / inf coefficient in the LP.
  const auto nrows = static_cast<int>(li.get_numrows());
  const auto ncols = static_cast<int>(li.get_numcols());
  for (int i = 0; i < nrows; ++i) {
    for (int j = 0; j < ncols; ++j) {
      if (!std::isfinite(li.get_coeff_raw(RowIndex {i}, ColIndex {j}))) {
        s.finite = false;
      }
    }
  }
  const auto cap = find_col(li, "line_capainst_1_");
  s.cap_uppb = li.get_col_upp()[cap];
  s.cap = li.get_col_sol()[cap];
  s.obj = li.get_obj_value();
  s.gen = li.get_col_sol()[find_col(li, "generator_generation_1_")];
  s.load = li.get_col_sol()[find_col(li, "demand_load_1_")];
  return s;
}

/// 10·C + 100·(L − C): the line capped at C below the load L.
[[nodiscard]] constexpr double capped_obj(double cap, double load)
{
  return (10.0 * cap) + (100.0 * (load - cap));
}

}  // namespace
}  // namespace test_expansion_capacity_bound_ns

using test_expansion_capacity_bound_ns::capped_obj;
using test_expansion_capacity_bound_ns::make_json;
using test_expansion_capacity_bound_ns::solve;

TEST_CASE("expansion bound — SIL table lookup at known kV")
{
  // 3·SIL, SIL from Kundur Table 6.1 (230/345/500/765 kV) and V²/Z_c.
  CHECK(loadability_bound_mw(66.0) == doctest::Approx(33.0));
  CHECK(loadability_bound_mw(110.0) == doctest::Approx(93.0));
  CHECK(loadability_bound_mw(154.0) == doctest::Approx(180.0));
  CHECK(loadability_bound_mw(220.0) == doctest::Approx(387.0));
  CHECK(loadability_bound_mw(230.0) == doctest::Approx(420.0));
  CHECK(loadability_bound_mw(345.0) == doctest::Approx(1275.0));
  CHECK(loadability_bound_mw(500.0) == doctest::Approx(3000.0));
  CHECK(loadability_bound_mw(765.0) == doctest::Approx(6900.0));
  // the table is increasing
  for (std::size_t i = 1; i < sil_table.size(); ++i) {
    CHECK(sil_table[i].kv > sil_table[i - 1].kv);
    CHECK(sil_table[i].sil_mw > sil_table[i - 1].sil_mw);
  }
}

TEST_CASE("expansion bound — interpolation and V² extrapolation")
{
  // 400 kV between 345 (425) and 500 (1000): 425 + 575·55/155.
  CHECK(surge_impedance_loading_mw(400.0)
        == doctest::Approx(425.0 + (575.0 * 55.0 / 155.0)));
  CHECK(loadability_bound_mw(400.0)
        == doctest::Approx(3.0 * (425.0 + (575.0 * 55.0 / 155.0))));
  // midpoint 220–230: (129 + 140)/2
  CHECK(surge_impedance_loading_mw(225.0) == doctest::Approx(134.5));
  // below 66 kV: SIL ∝ V² from the 66 kV point
  CHECK(surge_impedance_loading_mw(33.0) == doctest::Approx(11.0 / 4.0));
  // above 765 kV: ∝ V² from the 765 kV point
  CHECK(surge_impedance_loading_mw(1000.0)
        == doctest::Approx(2300.0 * (1000.0 / 765.0) * (1000.0 / 765.0)));
}

TEST_CASE("expansion bound — kV choice, transformer rule, fallback, modes")
{
  // Line.voltage wins over the bus kVs
  const auto from_line = expansion_line_kv(345.0, 220.0, 110.0);
  CHECK(from_line.kv.value_or(0.0) == doctest::Approx(345.0));
  CHECK(from_line.from_line);
  CHECK_FALSE(from_line.transformer);
  // two bus kVs that differ: a transformer, the lower kV
  const auto trafo = expansion_line_kv(std::nullopt, 220.0, 110.0);
  CHECK(trafo.kv.value_or(0.0) == doctest::Approx(110.0));
  CHECK(trafo.transformer);
  // equal bus kVs: no transformer
  CHECK_FALSE(expansion_line_kv(std::nullopt, 220.0, 220.0).transformer);
  // one known bus kV
  CHECK(expansion_line_kv(std::nullopt, std::nullopt, 154.0).kv.value_or(0.0)
        == doctest::Approx(154.0));
  // Line.voltage 1.0 is the per-unit convention: not a kV
  CHECK(expansion_line_kv(1.0, std::nullopt, std::nullopt).kv == std::nullopt);
  CHECK(expansion_line_kv(std::nullopt, std::nullopt, std::nullopt).kv
        == std::nullopt);

  using enum ExpansionCapacityBoundMode;
  // by_voltage: 3·SIL at the lower kV of a transformer
  const auto bv =
      expansion_capacity_bound(by_voltage, 5000.0, {}, 220.0, 110.0);
  REQUIRE(bv.has_value());
  CHECK(bv.value_or(ExpansionBound {}).mw == doctest::Approx(93.0));
  CHECK(bv.value_or(ExpansionBound {}).source == ExpansionBoundSource::voltage);
  // by_voltage without any kV: the fallback (5000 by default)
  const auto nokv = expansion_capacity_bound(by_voltage, 5000.0, {}, {}, {});
  CHECK(nokv.value_or(ExpansionBound {}).mw == doctest::Approx(5000.0));
  CHECK(nokv.value_or(ExpansionBound {}).source
        == ExpansionBoundSource::no_kv_fallback);
  // fixed: the option value whatever the kV
  CHECK(expansion_capacity_bound(fixed, 2000.0, 500.0, {}, {})
            .value_or(ExpansionBound {})
            .mw
        == doctest::Approx(2000.0));
  // off: no bound
  CHECK_FALSE(expansion_capacity_bound(off, 5000.0, 500.0, {}, {}).has_value());
}

TEST_CASE("expansion bound — options: defaults and validation")
{
  const PlanningOptionsLP defaults;
  CHECK(defaults.expansion_capacity_bound_mode()
        == ExpansionCapacityBoundMode::by_voltage);
  CHECK(defaults.default_expansion_capacity_bound() == doctest::Approx(5000.0));

  Planning bad_mode;
  bad_mode.merge(parse_planning_json(make_json({.mode = "bogus"})));
  CHECK_FALSE(validate_planning(bad_mode).errors.empty());
  Planning bad_bound;
  bad_bound.merge(parse_planning_json(make_json({.bound = -1.0})));
  CHECK_FALSE(validate_planning(bad_bound).errors.empty());
  Planning good;
  good.merge(
      parse_planning_json(make_json({.mode = "fixed", .bound = 2000.0})));
  CHECK(validate_planning(good).errors.empty());
}

TEST_CASE("expansion bound — candidate KVL C_max: no kV, 5000 MW fallback")
{
  // Build wanted: 6000 MW; capped at 5000 → 10·5000 + 100·1000.
  gtopt::test::LogCapture logs;
  const auto s = solve({});
  CHECK(s.finite);
  CHECK(s.cap_uppb == doctest::Approx(5000.0));
  CHECK(s.cap == doctest::Approx(5000.0));  // the solution sits at the bound
  CHECK(s.obj == doctest::Approx(capped_obj(5000.0, 6000.0)).epsilon(1e-4));
  CHECK(logs.contains("line 'l12': capacity unset"));
  CHECK(logs.contains("5000 MW"));
  CHECK(logs.contains("candidate KVL"));
  CHECK(logs.contains("no kV known"));
  CHECK(logs.contains("default_expansion_capacity_bound"));
}

TEST_CASE("expansion bound — candidate KVL C_max by voltage")
{
  SUBCASE("220 kV buses: 3·SIL = 387 MW, binding")
  {
    gtopt::test::LogCapture logs;
    const auto s = solve({.load = 500.0, .kv_a = 220.0, .kv_b = 220.0});
    CHECK(s.cap == doctest::Approx(387.0));
    // 10·387 + 100·113 = 15170
    CHECK(s.obj == doctest::Approx(15170.0).epsilon(1e-4));
    CHECK(logs.contains("387 MW"));
    CHECK(logs.contains("220 kV"));
  }
  SUBCASE("220 kV buses: not binding")
  {
    const auto s = solve({.load = 300.0, .kv_a = 220.0, .kv_b = 220.0});
    CHECK(s.cap_uppb == doctest::Approx(387.0));
    CHECK(s.cap == doctest::Approx(300.0));
    CHECK(s.obj == doctest::Approx(3000.0).epsilon(1e-4));
  }
  SUBCASE("transformer 220/110 kV: the lower kV, 93 MW")
  {
    gtopt::test::LogCapture logs;
    const auto s = solve({.load = 150.0, .kv_a = 220.0, .kv_b = 110.0});
    CHECK(s.cap == doctest::Approx(93.0));
    // 10·93 + 100·57 = 6630
    CHECK(s.obj == doctest::Approx(6630.0).epsilon(1e-4));
    CHECK(logs.contains("transformer"));
    CHECK(logs.contains("110 kV"));
  }
  SUBCASE("Line.voltage 345 kV wins over the bus kVs: 1275 MW")
  {
    const auto s = solve({
        .load = 2000.0,
        .kv_a = 220.0,
        .kv_b = 110.0,
        .line_kv = 345.0,
    });
    CHECK(s.cap == doctest::Approx(1275.0));
  }
}

TEST_CASE("expansion bound — option overrides")
{
  SUBCASE("fixed 2000 MW")
  {
    gtopt::test::LogCapture logs;
    const auto s = solve({.mode = "fixed", .bound = 2000.0, .kv_a = 220.0});
    CHECK(s.cap == doctest::Approx(2000.0));
    CHECK(s.obj == doctest::Approx(capped_obj(2000.0, 6000.0)).epsilon(1e-4));
    CHECK(logs.contains("expansion_capacity_bound_mode=fixed"));
  }
  SUBCASE("by_voltage, no kV, fallback 1500 MW")
  {
    const auto s = solve({.bound = 1500.0});
    CHECK(s.cap == doctest::Approx(1500.0));
  }
  SUBCASE("off: no bound, the line builds the whole load")
  {
    gtopt::test::LogCapture logs;
    const auto s = solve({.mode = "off"});
    CHECK(s.cap == doctest::Approx(6000.0));
    CHECK(s.obj == doctest::Approx(60000.0).epsilon(1e-4));
    CHECK_FALSE(logs.contains("capacity unset"));
  }
}

TEST_CASE("expansion bound — only where the formulation needs it")
{
  SUBCASE("no disjunctive KVL, no losses: no bound")
  {
    gtopt::test::LogCapture logs;
    const auto s = solve({.disjunctive = false, .kv_a = 220.0});
    CHECK(s.cap == doctest::Approx(6000.0));
    CHECK_FALSE(logs.contains("capacity unset"));
  }
  SUBCASE("finite expansion (expcap·expmod = 300): no fallback")
  {
    gtopt::test::LogCapture logs;
    const auto s = solve({.load = 500.0, .expcap = 100.0, .expmod = 3.0});
    CHECK(s.cap_uppb == doctest::Approx(300.0));
    CHECK(s.cap == doctest::Approx(300.0));
    CHECK(s.obj == doctest::Approx(capped_obj(300.0, 500.0)).epsilon(1e-4));
    CHECK_FALSE(logs.contains("capacity unset"));
  }
  SUBCASE("capacity: 0 explicit is not an unset capacity")
  {
    gtopt::test::LogCapture logs;
    const auto s = solve({.capacity_zero = true});
    CHECK_FALSE(logs.contains("capacity unset"));
    CHECK(s.cap == doctest::Approx(6000.0));
  }
}

TEST_CASE("expansion bound — every loss mode gets a finite F")
{
  // 220 kV line, R = 10 Ω: F = 3·SIL(220) = 387 MW, c = R/V² per MW.
  // A 1000 MW load saturates the line at F; F is a breakpoint of every
  // secant / tangent layout, so the loss there is c·F² exactly.
  constexpr double F = 387.0;
  constexpr double c = 10.0 / (220.0 * 220.0);
  for (const std::string_view mode :
       {
           "linear",
           "piecewise",
           "bidirectional",
           "adaptive",
           "dynamic",
           "piecewise_direct",
           "tangent_signed_flow",
       })
  {
    CAPTURE(mode);
    gtopt::test::LogCapture logs;
    const auto s = solve({
        .load = 1000.0,
        .disjunctive = false,
        .kv_a = 220.0,
        .kv_b = 220.0,
        .losses = mode,
    });
    CHECK(s.finite);
    CHECK(std::isfinite(s.cap_uppb));
    CHECK(s.cap_uppb == doctest::Approx(F));
    CHECK(s.cap == doctest::Approx(F));
    CHECK(logs.contains("line losses"));
    const double loss = s.gen - s.load;
    if (mode == "linear") {
      CHECK(loss >= -1e-9);
    } else if (mode == "tangent_signed_flow") {
      // tangent lower bound under a secant chord: with loss_thermal_cost = 0
      // the loss sits on the best tangent at F, at most c·F² (exact only
      // where a tangent touches F)
      CHECK(loss <= c * F * F * (1.0 + 1e-6));
      CHECK(loss >= 0.9 * c * F * F);
    } else {
      // the loss model is exact at the end point F of its range
      CHECK(s.gen == doctest::Approx(F).epsilon(1e-6));
      CHECK(loss == doctest::Approx(c * F * F).epsilon(1e-4));
    }
  }
}

TEST_CASE("expansion line with capacity unset is bounded by its modules")
{
  // capacity unset, expcap 30 × expmod 2: at most 60 MW, whatever the
  // option (the expansion is finite, so no fallback bound and no
  // warning).  10·60 + 100·90 = 9600.
  for (const bool disjunctive : {false, true}) {
    CAPTURE(disjunctive);
    gtopt::test::LogCapture logs;
    const auto s = solve({
        .load = 150.0,
        .disjunctive = disjunctive,
        .expcap = 30.0,
        .expmod = 2.0,
    });
    CHECK(s.cap == doctest::Approx(60.0));
    CHECK(s.obj == doctest::Approx(capped_obj(60.0, 150.0)).epsilon(1e-4));
    CHECK_FALSE(logs.contains("capacity unset"));
    // the same as `capacity: 0`
    const auto zero = solve({
        .load = 150.0,
        .disjunctive = disjunctive,
        .expcap = 30.0,
        .expmod = 2.0,
        .capacity_zero = true,
    });
    CHECK(zero.obj == doctest::Approx(s.obj).epsilon(1e-9));
  }
}
