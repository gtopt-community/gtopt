// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// test_kirchhoff_candidate.cpp — disjunctive DC voltage law of candidate
// (new-corridor) lines, `model_options.candidate_line_kvl_disjunctive`.
//
// The plain KVL row of a candidate line, −θ_a + θ_b + x·f = −φ, still
// holds when the line is unbuilt (C = 0 ⇒ f = 0), so the unbuilt corridor
// pins θ_a = θ_b — an angle tie that changes the dispatch of the existing
// network.  The option writes |−θ_a + θ_b + x·f + φ| ≤ M·(1 − u) instead.
//
// 3-bus fixture (x = 0.1 p.u. everywhere, scale_objective = 1):
//
//      b1 ── l1_2 (100 MW) ── b2 ── l2_3 (100 MW) ── b3
//       └──────────── l1_3 candidate (100 MW) ───────┘
//   g1 @ b1: 10 $/MWh, 300 MW;  g3 @ b3: 100 $/MWh;  load 150 MW @ b3.
//
//   unbuilt, correct:   path carries 100 MW → 100·10 + 50·100 = 6000
//   unbuilt, tie (off): θ1 = θ3 ⇒ path flow 0 → 150·100       = 15000
//   built:              f13 = 2·f_path (x_path = 2·x13), f13 = 100,
//                       f_path = 50 → 150·10 = 1500 + annuity

#include <filesystem>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/kirchhoff_cycle_basis.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/validate_planning.hpp>

#include "sddp_engine_test_options.hpp"
#include "test_paths.hpp"

using namespace gtopt;

namespace test_kirchhoff_candidate_ns
{
namespace
{

struct Fixture3
{
  /// unset: the model_options default (false)
  std::optional<bool> disjunctive {};
  std::string_view mode {"node_angle"};
  double annual_capcost {1e9};  ///< 1e9: never built
  double expcap {100.0};
  int expmod {1};
  bool integer {false};
  /// Workaround of the report: LineCommitment on l1_3 tied to capainst
  /// by a user constraint (100·u = capainst).
  bool workaround {false};
  /// Two 1 h stages (SDDP / cascade fixtures) ...
  bool two_stage {false};
  /// ... in two phases (else one phase: the monolithic reference).
  bool phases {false};
};

[[nodiscard]] std::string make_3bus_json(const Fixture3& f)
{
  std::string out = std::format(
      R"({{
    "options": {{
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {{
        "use_single_bus": false,
        "use_kirchhoff": true,
        "kirchhoff_mode": "{}",
        {}
        "scale_objective": 1,
        "demand_fail_cost": 1000
      }}
    }},
    "simulation": {{
      {},
      "scenario_array": [{{ "uid": 1, "probability_factor": 1 }}]
    }},
    "system": {{
      "name": "kvl_cand_3b",
      "bus_array": [
        {{ "uid": 1, "name": "b1", "reference_theta": 0 }},
        {{ "uid": 2, "name": "b2" }},
        {{ "uid": 3, "name": "b3" }}
      ],
      "generator_array": [
        {{ "uid": 1, "name": "g1", "bus": "b1", "pmax": 300, "gcost": 10,
           "capacity": 300 }},
        {{ "uid": 2, "name": "g3", "bus": "b3", "pmax": 300, "gcost": 100,
           "capacity": 300 }}
      ],
      "demand_array": [
        {{ "uid": 1, "name": "d3", "bus": "b3", "lmax": 150.0 }}
      ],
      "line_array": [
        {{ "uid": 1, "name": "l1_2", "bus_a": "b1", "bus_b": "b2",
           "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100 }},
        {{ "uid": 2, "name": "l2_3", "bus_a": "b2", "bus_b": "b3",
           "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100 }},
        {{ "uid": 3, "name": "l1_3", "bus_a": "b1", "bus_b": "b3",
           "reactance": 0.1, "capacity": 0, "expcap": {}, "expmod": {},
           "integer_expmod": {}, "annual_capcost": {} }}
      ])",
      f.mode,
      f.disjunctive ? std::format(R"("candidate_line_kvl_disjunctive": {},)",
                                  *f.disjunctive)
                    : std::string {},
      f.two_stage ? std::string {R"(
      "block_array": [{ "uid": 1, "duration": 1 }, { "uid": 2, "duration": 1 }],
      "stage_array": [
        { "uid": 1, "first_block": 0, "count_block": 1, "active": 1 },
        { "uid": 2, "first_block": 1, "count_block": 1, "active": 1 }])"}
              + (f.phases ? R"(,
      "phase_array": [{ "uid": 1, "first_stage": 0, "count_stage": 1 },
                      { "uid": 2, "first_stage": 1, "count_stage": 1 }])"
                          : "")
                  : std::string {R"(
      "block_array": [{ "uid": 1, "duration": 1 }],
      "stage_array": [{ "uid": 1, "first_block": 0, "count_block": 1,
                        "active": 1, "chronological": true }])"},
      f.expcap,
      f.expmod,
      f.integer ? "true" : "false",
      f.annual_capcost);
  if (f.workaround) {
    out += R"(,
      "line_commitment_array": [
        { "uid": 1, "name": "c13", "line": "l1_3", "relax": false,
          "kvl_big_m": 20.0 }
      ],
      "user_constraint_array": [
        { "uid": 1, "name": "c13_built",
          "expression": "100 * line_commitment('c13').status = line('l1_3').capainst" }
      ])";
  }
  out += R"(
    }
  })";
  return out;
}

struct Solved
{
  double obj {};
  double f12 {};
  double f13 {};
  double cap13 {};
  double theta3 {};
  int theta_minus_rows {};
  int kirchhoff_rows {};
  int kvlbuild_cols {};
};

[[nodiscard]] double col_value(const LinearInterface& li, std::string_view name)
{
  const auto& names = li.col_name_map();
  const auto it = names.find(std::string {name});
  if (it == names.end()) {
    return 0.0;  // e.g. an expansion column that was not created
  }
  return li.get_col_sol()[it->second];
}

[[nodiscard]] Solved solve_json(const std::string& json)
{
  Planning planning;
  planning.merge(parse_planning_json(json));
  LpMatrixOptions flat_opts;
  flat_opts.col_with_names = true;
  flat_opts.col_with_name_map = true;
  flat_opts.row_with_names = true;
  flat_opts.row_with_name_map = true;
  PlanningLP planning_lp(std::move(planning), flat_opts);
  REQUIRE(planning_lp.resolve().has_value());
  const auto& li = planning_lp.systems().front().front().linear_interface();
  REQUIRE(li.is_optimal());
  Solved s {
      .obj = li.get_obj_value(),
      .f12 = col_value(li, "line_flowp_1_1_1_1"),
      .f13 = col_value(li, "line_flowp_3_1_1_1"),
      .cap13 = col_value(li, "line_capainst_3_1_1"),
      .theta3 = col_value(li, "bus_theta_3_1_1_1"),
  };
  for (const auto& [name, _] : li.row_name_map()) {
    s.theta_minus_rows += name.contains("line_theta_minus") ? 1 : 0;
    s.kirchhoff_rows += name.starts_with("kirchhoff_") ? 1 : 0;
  }
  for (const auto& [name, _] : li.col_name_map()) {
    s.kvlbuild_cols += name.contains("line_kvlbuild") ? 1 : 0;
  }
  return s;
}

[[nodiscard]] bool mip_available()
{
  auto& reg = SolverRegistry::instance();
  if (!reg.has_mip_solver()) {
    return false;
  }
  for (const auto& name : reg.available_solvers()) {
    if (reg.supports_mip(name)) {
      return true;
    }
  }
  return false;
}

}  // namespace
}  // namespace test_kirchhoff_candidate_ns

using test_kirchhoff_candidate_ns::make_3bus_json;
using test_kirchhoff_candidate_ns::mip_available;
using test_kirchhoff_candidate_ns::solve_json;

TEST_CASE("candidate KVL — unbuilt candidate is an angle tie by default")
{
  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);
    const auto off = solve_json(make_3bus_json({
        .disjunctive = false,
        .mode = mode,
    }));
    // θ1 = θ3 forces f12 = f23 = 0: the whole load from g3.
    CHECK(off.obj == doctest::Approx(15000.0));
    CHECK(off.f12 == doctest::Approx(0.0));
    CHECK(off.theta_minus_rows == 0);
  }
}

TEST_CASE("candidate KVL — disjunctive: unbuilt candidate leaves angles free")
{
  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);
    const auto on = solve_json(make_3bus_json({
        .disjunctive = true,
        .mode = mode,
    }));
    CHECK(on.obj == doctest::Approx(6000.0));
    CHECK(on.f12 == doctest::Approx(100.0));
    CHECK(on.f13 == doctest::Approx(0.0));
    CHECK(on.cap13 == doctest::Approx(0.0));
    if (mode == "node_angle") {
      // θ1 = 0 (reference), path 1→3 carries 100 MW over x = 0.2 ⇒
      // θ3 = −20 rad·(p.u.) — not tied to θ1 any more.
      CHECK(on.theta3 == doctest::Approx(-20.0));
      CHECK(on.theta_minus_rows == 1);
    } else {
      // one cycle → its row and its `kvl_minus` twin
      CHECK(on.kirchhoff_rows == 2);
    }
  }
}

TEST_CASE("candidate KVL — built candidate: analytic 2:1 flow split")
{
  // Annuity 1 $/MW-yr: negligible, the line is built to its 100 MW.
  for (const bool disjunctive : {false, true}) {
    for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
      CAPTURE(disjunctive);
      CAPTURE(mode);
      const auto s = solve_json(make_3bus_json({
          .disjunctive = disjunctive,
          .mode = mode,
          .annual_capcost = 1.0,
      }));
      CHECK(s.cap13 == doctest::Approx(100.0));
      CHECK(s.f13 == doctest::Approx(100.0));
      CHECK(s.f12 == doctest::Approx(50.0));
      CHECK(s.f13 == doctest::Approx(2.0 * s.f12));
      CHECK(s.obj == doctest::Approx(1500.0).epsilon(1e-3));
    }
  }
}

TEST_CASE("candidate KVL — LP relaxation uses the build fraction C/C_max")
{
  // Annuity between the two corners: the LP builds a fraction.  The
  // node_angle and cycle_basis forms give the same optimum.
  const auto na = solve_json(make_3bus_json({
      .disjunctive = true,
      .mode = "node_angle",
      .annual_capcost = 2.0e7,
  }));
  const auto cb = solve_json(make_3bus_json({
      .disjunctive = true,
      .mode = "cycle_basis",
      .annual_capcost = 2.0e7,
  }));
  CHECK(na.obj == doctest::Approx(cb.obj).epsilon(1e-6));
  CHECK(na.obj <= 6000.0 + 1e-6);
}

TEST_CASE(
    "candidate KVL — equals the LineCommitment + user-constraint "
    "workaround")
{
  if (!mip_available()) {
    MESSAGE("Skipping MIP test — no MIP solver available");
    return;
  }
  for (const double capcost : {1.0, 3.0e6, 1.0e9}) {
    CAPTURE(capcost);
    const auto builtin = solve_json(make_3bus_json({
        .disjunctive = true,
        .annual_capcost = capcost,
        .integer = true,
    }));
    const auto workaround = solve_json(make_3bus_json({
        .disjunctive = false,
        .annual_capcost = capcost,
        .integer = true,
        .workaround = true,
    }));
    CHECK(builtin.obj == doctest::Approx(workaround.obj).epsilon(1e-6));
    CHECK(builtin.cap13 == doctest::Approx(workaround.cap13));
  }
}

TEST_CASE("candidate KVL — integer modules: one built module closes the line")
{
  if (!mip_available()) {
    MESSAGE("Skipping MIP test — no MIP solver available");
    return;
  }
  // Two 50 MW modules.  With u = C/C_max a single module would leave
  // the KVL half-open (M/2 of slack); the binary `kvlbuild` closes it.
  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    for (const double capcost : {1.0, 1.0e7, 4.0e7, 1.0e9}) {
      CAPTURE(mode);
      CAPTURE(capcost);
      const auto s = solve_json(make_3bus_json({
          .disjunctive = true,
          .mode = mode,
          .annual_capcost = capcost,
          .expcap = 50.0,
          .expmod = 2,
          .integer = true,
      }));
      CHECK(s.kvlbuild_cols == 1);
      if (s.cap13 > 1e-6) {
        CHECK(s.f13 == doctest::Approx(2.0 * s.f12));  // exact KVL
      } else {
        CHECK(s.f13 == doctest::Approx(0.0));
      }
    }
  }
}

TEST_CASE("candidate KVL — Line.kvl_big_m override and validation")
{
  // A loose user big-M changes nothing in the integer optimum.
  auto json = make_3bus_json({
      .disjunctive = true,
      .integer = true,
  });
  const std::string key = R"("integer_expmod": true,)";
  const auto pos = json.find(key);
  REQUIRE(pos != std::string::npos);
  auto loose = json;
  loose.insert(pos + key.size(), R"( "kvl_big_m": 50.0,)");
  if (mip_available()) {
    CHECK(solve_json(loose).obj == doctest::Approx(6000.0));
  }

  auto bad = json;
  bad.insert(pos + key.size(), R"( "kvl_big_m": -1.0,)");
  Planning planning;
  planning.merge(parse_planning_json(bad));
  const auto result = validate_planning(planning);
  CHECK_FALSE(result.errors.empty());
}

TEST_CASE("candidate KVL — plain equality stays the default")
{
  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);
    const auto def = solve_json(make_3bus_json({.mode = mode}));
    const auto plain =
        solve_json(make_3bus_json({.disjunctive = false, .mode = mode}));
    const auto disj =
        solve_json(make_3bus_json({.disjunctive = true, .mode = mode}));
    CHECK(def.obj == doctest::Approx(plain.obj));
    CHECK(disj.obj == doctest::Approx(6000.0));
    CHECK(disj.f12 == doctest::Approx(100.0));
  }
}

namespace
{

/// New bus b3 reached only through two candidates (c1_3, c2_3); the
/// existing l1_2 (90 MW) closes the loop b1-b2-b3.  g1 (10 $/MWh) at b1,
/// g2 (100 $/MWh) and a 150 MW load at b2, every x = 0.1.  Both
/// candidates are cheap whole modules (integer_expmod) and built: KVL around
/// the loop gives f12 = 2·f_path, so l1_2 caps the import at 135 MW: 135·10 +
/// 15·100 = 2850 (a loop left unenforced would give 1500).
struct NewBus
{
  bool integer {true};  ///< integer_expmod on both candidates
  std::string_view indicator {};  ///< candidate_line_kvl_indicator
  bool capacity_zero {true};  ///< false: `capacity` unset
};

[[nodiscard]] std::string make_new_bus_json(std::string_view mode,
                                            const NewBus& nb = {})
{
  const auto cand = [&](int uid,
                        std::string_view name,
                        std::string_view a,
                        std::string_view b)
  {
    return std::format(
        R"({{ "uid": {}, "name": "{}", "bus_a": "{}", "bus_b": "{}",
           "reactance": 0.1, {}"expcap": 100, "expmod": 1,
           "integer_expmod": {}, "annual_capcost": 1.0 }})",
        uid,
        name,
        a,
        b,
        nb.capacity_zero ? R"("capacity": 0, )" : "",
        nb.integer);
  };
  return std::format(
      R"({{
    "options": {{
      "output_format": "csv",
      "model_options": {{
        "use_single_bus": false, "use_kirchhoff": true,
        "kirchhoff_mode": "{}", "scale_objective": 1,
        "candidate_line_kvl_disjunctive": true,
        {}"demand_fail_cost": 1000
      }}
    }},
    "simulation": {{
      "annual_discount_rate": 0.0,
      "block_array": [{{ "uid": 1, "duration": 1 }}],
      "stage_array": [{{ "uid": 1, "first_block": 0, "count_block": 1 }}],
      "scenario_array": [{{ "uid": 1, "probability_factor": 1 }}]
    }},
    "system": {{
      "name": "kvl_new_bus",
      "bus_array": [{{ "uid": 1, "name": "b1", "reference_theta": 0 }},
                    {{ "uid": 2, "name": "b2" }}, {{ "uid": 3, "name": "b3" }}],
      "generator_array": [
        {{ "uid": 1, "name": "g1", "bus": "b1", "pmax": 300, "gcost": 10,
           "capacity": 300 }},
        {{ "uid": 2, "name": "g2", "bus": "b2", "pmax": 300, "gcost": 100,
           "capacity": 300 }}],
      "demand_array": [{{ "uid": 1, "name": "d2", "bus": "b2",
                          "lmax": 150.0 }}],
      "line_array": [
        {{ "uid": 1, "name": "l1_2", "bus_a": "b1", "bus_b": "b2",
           "reactance": 0.1, "tmax_ab": 90, "tmax_ba": 90 }},
        {}, {}]
    }}
  }})",
      mode,
      nb.indicator.empty()
          ? std::string {}
          : std::format(R"("candidate_line_kvl_indicator": "{}", )",
                        nb.indicator),
      cand(2, "c1_3", "b1", "b3"),
      cand(3, "c2_3", "b3", "b2"));
}

}  // namespace

TEST_CASE(
    "candidate KVL — cycle_basis falls back to node_angle for a new "
    "bus reached only by candidates")
{
  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);
    Planning planning;
    planning.merge(parse_planning_json(make_new_bus_json(mode)));
    PlanningLP plp(std::move(planning));
    // The static topology check picked the exact angle form.
    CHECK(plp.planning().options.model_options.kirchhoff_mode.value_or("")
          == "node_angle");
    REQUIRE(plp.resolve().has_value());
    const auto& li = plp.systems().front().front().linear_interface();
    REQUIRE(li.is_optimal());
    CHECK(li.get_obj_value() == doctest::Approx(2850.0).epsilon(1e-4));
  }
  // Candidates linked by existing lines keep cycle_basis.
  Planning planning;
  planning.merge(parse_planning_json(
      make_3bus_json({.disjunctive = true, .mode = "cycle_basis"})));
  const PlanningLP plp(std::move(planning));
  CHECK(plp.planning().options.model_options.kirchhoff_mode.value_or("")
        == "cycle_basis");
}

namespace
{

[[nodiscard]] double solve_new_bus(std::string_view mode, const NewBus& nb)
{
  Planning planning;
  planning.merge(parse_planning_json(make_new_bus_json(mode, nb)));
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  const auto& li = plp.systems().front().front().linear_interface();
  REQUIRE(li.is_optimal());
  return li.get_obj_value();
}

}  // namespace

TEST_CASE("candidate KVL — indicator fraction vs binary (continuous)")
{
  // Continuous modules.  `fraction` (default): u = capainst/C_max, the
  // path needs only 60 of the 100 MW, so the law of the partly built
  // loop is relaxed and g1 serves the whole load (1500).  `binary`: the
  // kvlbuild binary closes the loop exactly once built (2850).
  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);
    CHECK(solve_new_bus(mode, {.integer = false})
          == doctest::Approx(1500.0).epsilon(1e-4));
    CHECK(solve_new_bus(mode, {.integer = false, .indicator = "fraction"})
          == doctest::Approx(1500.0).epsilon(1e-4));
    if (mip_available()) {
      CHECK(solve_new_bus(mode, {.integer = false, .indicator = "binary"})
            == doctest::Approx(2850.0).epsilon(1e-4));
    }
  }

  Planning bad;
  bad.merge(parse_planning_json(
      make_new_bus_json("node_angle", {.indicator = "bogus"})));
  CHECK_FALSE(validate_planning(bad).errors.empty());
}

TEST_CASE(
    "candidate KVL — candidate with capacity unset = unlimited "
    "(expansion-bounded)")
{
  // Owner decision (2026-12-01): "sin límite si está marcada como línea
  // de expansión" — a line marked for expansion (expcap·expmod > 0) with
  // `capacity` unset has no fixed capacity; it carries only what it
  // builds, capainst = expcap·expmod ≤ C_max.  Before c068ed411 the
  // unset capacity put the capainst lower bound at +inf (infeasible LP).
  //
  // New-bus case (continuous modules): 1500 (fraction) — see above.
  if (mip_available()) {
    CHECK(solve_new_bus("node_angle", {.capacity_zero = false})
          == doctest::Approx(2850.0).epsilon(1e-4));
  }
  CHECK(solve_new_bus("node_angle", {.integer = false, .capacity_zero = false})
        == doctest::Approx(1500.0).epsilon(1e-4));

  // 3-bus loop, l1_3 unbuilt (annuity 1e9 $/MW-yr), capacity unset.
  // From first principles (x = 0.1 everywhere, load 150 MW at b3):
  //  * disjunctive KVL: the unbuilt l1_3 leaves θ1, θ3 free, the path
  //    b1-b2-b3 carries its 100 MW limit from g1 and g3 the rest:
  //    100·10 + 50·100 = 6000;
  //  * plain KVL (the option off, its default): the unbuilt l1_3 still
  //    writes θ1 = θ3 (f13 = 0), so the path carries nothing and g3
  //    serves all: 150·100 = 15000.
  // The earlier version of this test expected 6000 without turning the
  // disjunctive option on, which is why it read 15000: the unset
  // capacity itself was handled right.  Both match `capacity: 0`.
  const auto unset_capacity = [](test_kirchhoff_candidate_ns::Fixture3 f)
  {
    auto json = make_3bus_json(f);
    const std::string_view zero = R"("capacity": 0, )";
    const auto pos = json.find(zero);
    REQUIRE(pos != std::string::npos);
    json.erase(pos, zero.size());
    return json;
  };
  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);
    const auto on = solve_json(unset_capacity({
        .disjunctive = true,
        .mode = mode,
    }));
    CHECK(on.obj == doctest::Approx(6000.0));
    CHECK(on.cap13 == doctest::Approx(0.0));
    CHECK(on.f12 == doctest::Approx(100.0));
    const auto off = solve_json(unset_capacity({
        .disjunctive = false,
        .mode = mode,
    }));
    CHECK(off.obj == doctest::Approx(15000.0));
    // Built (annuity 1 $/MW-yr): the 100 MW module, 2:1 split, 1500.
    const auto built = solve_json(unset_capacity({
        .disjunctive = true,
        .mode = mode,
        .annual_capcost = 1.0,
    }));
    CHECK(built.cap13 == doctest::Approx(100.0));
    CHECK(built.obj == doctest::Approx(1500.0).epsilon(1e-3));
  }
}

TEST_CASE("line with capacity unset and no expansion stays unbounded")
{
  // Not marked for expansion (expcap·expmod = 0): unset capacity keeps
  // its old meaning, "unbounded".  l1_3 is then an existing line: the
  // loop splits 2:1, f13 = 100, path 50, g1 serves the whole 150 MW:
  // 150·10 = 1500, and l1_3 has no capainst column.
  auto json = make_3bus_json({.expcap = 0.0, .expmod = 0});
  const std::string_view zero = R"("capacity": 0, )";
  const auto pos = json.find(zero);
  REQUIRE(pos != std::string::npos);
  json.erase(pos, zero.size());
  const auto s = solve_json(json);
  CHECK(s.obj == doctest::Approx(1500.0));
  CHECK(s.f13 == doctest::Approx(100.0));
  CHECK(s.f12 == doctest::Approx(50.0));
  CHECK(s.cap13 == doctest::Approx(0.0));  // no capainst column
}

TEST_CASE(
    "expansion line with capacity unset has nothing before its "
    "expansion stage")
{
  // 2 stages of 1 h; l12 (capacity unset) may build 2×30 MW only from
  // stage 2 (expcap = [0, 30]).  b1: g1 10 $/MWh, b2: g2 100 $/MWh,
  // load 150 MW.  Stage 1: nothing built, nothing flows: 150·100 =
  // 15000.  Stage 2: 60 MW built: 60·10 + 90·100 = 9600.  Total 24600
  // (+ the 1 $/MW-yr annuity, negligible).  Before, stage 1 read the
  // unset capacity as "unbounded" and imported all 150 MW (1500).
  constexpr std::string_view json = R"({
    "options": {"annual_discount_rate": 0.0, "output_format": "csv",
                "model_options": {"use_single_bus": false,
                                  "use_kirchhoff": true,
                                  "demand_fail_cost": 1000,
                                  "scale_objective": 1}},
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                      {"uid": 2, "first_block": 1, "count_block": 1}],
      "scenario_array": [{"uid": 1, "probability_factor": 1}]},
    "system": {
      "name": "late_candidate",
      "bus_array": [{"uid": 1, "name": "b1", "reference_theta": 0},
                    {"uid": 2, "name": "b2"}],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": "b1", "gcost": 10, "capacity": 1000},
        {"uid": 2, "name": "g2", "bus": "b2", "gcost": 100,
         "capacity": 1000}],
      "demand_array": [{"uid": 1, "name": "d2", "bus": "b2", "lmax": 150}],
      "line_array": [{"uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
                      "reactance": 0.1, "expcap": [0, 30], "expmod": 2,
                      "annual_capcost": 1.0}]}
  })";
  const auto s = solve_json(std::string {json});
  CHECK(s.obj == doctest::Approx(24600.0).epsilon(1e-4));
}

TEST_CASE("expandable generator with capacity unset starts at 0")
{
  constexpr std::string_view json = R"({
    "options": {"output_format": "csv",
                "model_options": {"use_single_bus": true,
                                  "demand_fail_cost": 1000,
                                  "scale_objective": 1}},
    "simulation": {
      "annual_discount_rate": 0.0,
      "block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1, "probability_factor": 1}]},
    "system": {
      "name": "gen_unset_cap",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 80}],
      "generator_array": [{"uid": 1, "name": "g1", "bus": "b1",
                           "gcost": 10, "expcap": 50, "expmod": 2,
                           "annual_capcost": 8760}]}
  })";
  // Builds 80 MW at 1 $/MW-h plus 80 MWh at 10 $/MWh = 880.
  const auto r = solve_json(std::string {json});
  CHECK(r.obj == doctest::Approx(880.0).epsilon(1e-6));
}

namespace
{

[[nodiscard]] double kvl_monolithic(std::string_view mode, double capcost)
{
  Planning planning;
  planning.merge(parse_planning_json(make_3bus_json({
      .disjunctive = true,
      .mode = mode,
      .annual_capcost = capcost,
      .two_stage = true,
  })));
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
  return plp.systems().front().front().linear_interface().get_obj_value();
}

[[nodiscard]] double kvl_sddp(std::string_view mode,
                              double capcost,
                              LowMemoryMode low_memory)
{
  Planning planning;
  planning.merge(parse_planning_json(make_3bus_json({
      .disjunctive = true,
      .mode = mode,
      .annual_capcost = capcost,
      .two_stage = true,
      .phases = true,
  })));
  PlanningLP plp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 20;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.apertures = std::vector<Uid> {};
  opts.enable_api = false;
  opts.low_memory_mode = low_memory;
  SDDPMethod sddp(plp, opts);
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  CHECK(results->back().lower_bound
        == doctest::Approx(results->back().upper_bound).epsilon(1e-6));
  return results->back().upper_bound;
}

}  // namespace

TEST_CASE("candidate KVL — SDDP matches the monolithic optimum")
{
  // capainst is an SDDP state: built in phase 1 it serves both phases.
  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    for (const double capcost : {1.0, 2.0e7, 1.0e9}) {
      CAPTURE(mode);
      CAPTURE(capcost);
      const double mono = kvl_monolithic(mode, capcost);
      CHECK(kvl_sddp(mode, capcost, LowMemoryMode::off)
            == doctest::Approx(mono).epsilon(1e-6));
      CHECK(kvl_sddp(mode, capcost, LowMemoryMode::compress)
            == doctest::Approx(mono).epsilon(1e-6));
    }
  }
  // Unbuilt: 2 × 6000 (no tie through the unbuilt corridor).
  CHECK(kvl_monolithic("cycle_basis", 1.0e9) == doctest::Approx(12000.0));
}

TEST_CASE("candidate KVL — cascade transport → full network")
{
  for (const double capcost : {1.0, 1.0e9}) {
    CAPTURE(capcost);
    const double mono = kvl_monolithic("cycle_basis", capcost);
    Planning planning;
    planning.merge(parse_planning_json(make_3bus_json({
        .disjunctive = true,
        .mode = "cycle_basis",
        .annual_capcost = capcost,
        .two_stage = true,
        .phases = true,
    })));
    PlanningLP planning_lp(std::move(planning));
    SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
    sddp_opts.max_iterations = 30;
    sddp_opts.convergence_tol = 1.0e-9;
    sddp_opts.apertures = std::vector<Uid> {};
    CascadeOptions cascade_opts;
    cascade_opts.level_array = {
        CascadeLevel {
            .name = OptName {"transport"},
            .model_options =
                ModelOptions {
                    .use_single_bus = OptBool {false},
                    .use_kirchhoff = OptBool {false},
                },
            .sddp_options =
                CascadeLevelMethod {
                    .max_iterations = OptInt {10},
                    .apertures = Array<Uid> {},
                },
        },
        CascadeLevel {
            .name = OptName {"full_network"},
            .model_options =
                ModelOptions {
                    .use_single_bus = OptBool {false},
                    .use_kirchhoff = OptBool {true},
                },
            .sddp_options =
                CascadeLevelMethod {
                    .max_iterations = OptInt {20},
                    .apertures = Array<Uid> {},
                },
            .transition =
                CascadeTransition {
                    .inherit_optimality_cuts = OptInt {0},
                },
        },
    };
    CascadePlanningMethod solver(std::move(sddp_opts), std::move(cascade_opts));
    const auto result = solver.solve(planning_lp, SolverOptions {});
    REQUIRE(result.has_value());
    REQUIRE(solver.level_stats().size() == 2);
    const auto& last = solver.level_stats().back();
    CHECK(last.upper_bound == doctest::Approx(mono).epsilon(1e-6));
  }
}

TEST_CASE("cycle basis — deferred edges join the spanning tree last")
{
  using namespace kirchhoff::cycle_basis;
  // Triangle 0-1-2 with the 0-2 edge deferred (a candidate): the
  // candidate lies in exactly one fundamental cycle — its own.
  const std::vector<Edge> edges {
      {.line_index = 0, .bus_a = 0, .bus_b = 2},  // candidate, listed first
      {.line_index = 1, .bus_a = 0, .bus_b = 1},
      {.line_index = 2, .bus_a = 1, .bus_b = 2},
  };
  const std::vector<bool> deferred {true, false, false};
  const auto plain = build_fundamental_cycles(3, edges);
  const auto ordered = build_fundamental_cycles(3, edges, deferred);
  REQUIRE(plain.size() == 1);
  REQUIRE(ordered.size() == 1);
  // The closing (non-tree) edge is the last one of the cycle.
  CHECK(ordered.front().back().line_index == 0);
  CHECK(plain.front().back().line_index != 0);
}

#ifdef GTOPT_TEST_CASES_DIR
namespace
{

struct TepRun
{
  double obj {};
  int built {};
};

TepRun solve_tep(bool disjunctive,
                 std::string_view mode,
                 bool integer,
                 bool drop_candidates = false)
{
  const auto path = std::filesystem::path {GTOPT_TEST_CASES_DIR}
      / "ieee_24b_tep" / "ieee_24b_tep.json";
  auto parsed = parse_planning_files({path.string()});
  REQUIRE_MESSAGE(parsed.has_value(), parsed.error_or(""));
  auto planning = std::move(*parsed);
  auto& mo = planning.options.model_options;
  mo.candidate_line_kvl_disjunctive = disjunctive;
  mo.kirchhoff_mode = OptName {std::string {mode}};
  auto& lines = planning.system.line_array;
  if (drop_candidates) {
    std::erase_if(lines, [](const Line& l) { return l.expcap.has_value(); });
  }
  for (auto& l : lines) {
    if (l.expcap.has_value()) {
      l.integer_expmod = integer;
    }
  }
  LpMatrixOptions flat_opts;
  flat_opts.col_with_names = true;
  flat_opts.col_with_name_map = true;
  PlanningLP plp {std::move(planning), flat_opts};
  REQUIRE(plp.resolve(SolverOptions {}).has_value());
  const auto& li = plp.systems().front().front().linear_interface();
  REQUIRE(li.is_optimal());
  TepRun r {.obj = li.get_obj_value()};
  const auto sol = li.get_col_sol();
  for (const auto& [name, idx] : li.col_name_map()) {
    if (name.starts_with("line_capainst_") && sol[idx] > 1e-6) {
      ++r.built;
    }
  }
  return r;
}

}  // namespace

TEST_CASE("candidate KVL — IEEE 24-bus TEP with new corridors")
{
  // Reference values (both kirchhoff_modes).
  // No candidates at all:                 19095.789
  // LP  plain KVL (ties) / disjunctive:   16907.810 / 15918.511
  // MIP plain KVL (ties) / disjunctive:   18565.922 / 16514.017
  //     (6 corridors built to undo ties)    (2 built: 14-23, 16-23)
  const auto base = solve_tep(/*disjunctive=*/false,
                              "node_angle",
                              /*integer=*/false,
                              /*drop_candidates=*/true);
  CHECK(base.obj == doctest::Approx(19095.789).epsilon(1e-6));

  for (const std::string_view mode : {"node_angle", "cycle_basis"}) {
    CAPTURE(mode);
    const auto lp_off =
        solve_tep(/*disjunctive=*/false, mode, /*integer=*/false);
    const auto lp_on = solve_tep(/*disjunctive=*/true, mode, /*integer=*/false);
    CHECK(lp_off.obj == doctest::Approx(16907.810).epsilon(1e-6));
    CHECK(lp_on.obj == doctest::Approx(15918.511).epsilon(1e-6));
    CHECK(lp_on.obj <= lp_off.obj);
    CHECK(lp_on.obj <= base.obj);

    if (mip_available()) {
      const auto mip_off =
          solve_tep(/*disjunctive=*/false, mode, /*integer=*/true);
      const auto mip_on =
          solve_tep(/*disjunctive=*/true, mode, /*integer=*/true);
      CHECK(mip_off.obj == doctest::Approx(18565.922).epsilon(1e-6));
      CHECK(mip_on.obj == doctest::Approx(16514.017).epsilon(1e-6));
      CHECK(mip_off.built == 6);
      CHECK(mip_on.built == 2);
    }
  }
}
#endif
