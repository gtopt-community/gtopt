// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_coherence_checks.cpp
 * @brief Coherence validators V1–V5 (P0-7): a clean
 *            pass on identical sides and ieee_14b, one synthetic failing
 *            case per rule
 */

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validation/coherence.hpp>

#include "json_parse_helpers.hpp"
#include "test_paths.hpp"

using namespace gtopt;
using namespace gtopt::coherence;

namespace coherence_test
{
namespace
{

/// Three buses, two AC lines (bus 3 a second island after `split`),
/// two units and one demand; one block.
CoherenceSide coh_side(std::string label)
{
  CoherenceSide s {
      .label = std::move(label),
      .network =
          {
              {.kind = "bus", .uid = Uid {1}, .kv = 220.0},
              {.kind = "bus", .uid = Uid {2}, .kv = 220.0},
              {.kind = "bus", .uid = Uid {3}, .kv = 220.0},
              {
                  .kind = "ac",
                  .uid = Uid {10},
                  .bus_a = Uid {1},
                  .bus_b = Uid {2},
                  .r = 1e-4,
                  .x = 1e-3,
                  .b = 12.0,
              },
              {
                  .kind = "ac",
                  .uid = Uid {11},
                  .bus_a = Uid {2},
                  .bus_b = Uid {3},
                  .r = 2e-4,
                  .x = 2e-3,
                  .tap = 1.025,
                  .shift_deg = 3.0,
              },
          },
      .slack_buses = {Uid {1}},
      .machines =
          {
              {
                  .uid = Uid {1},
                  .bus = Uid {1},
                  .mbase = 200.0,
                  .h = 4.5,
                  .vset = 1.02,
                  .qmin = -50.0,
                  .qmax = 80.0,
              },
              {
                  .uid = Uid {2},
                  .bus = Uid {3},
                  .mbase = 100.0,
                  .h = 3.0,
                  .vset = 1.0,
                  .qmin = -30.0,
                  .qmax = 40.0,
              },
          },
      .units =
          {
              {.k = {.scenario = 1, .stage = 1, .block = 1},
               .uid = Uid {1},
               .status = 1,
               .p = 120.0},
              {.k = {.scenario = 1, .stage = 1, .block = 1},
               .uid = Uid {2},
               .status = 0,
               .p = 0.0},
          },
      .demands =
          {
              {.k = {.scenario = 1, .stage = 1, .block = 1},
               .uid = Uid {1},
               .p = 118.5,
               .q = 30.0},
          },
  };
  return s;
}

CoherenceCase coh_same()
{
  return CoherenceCase {
      .reference = coh_side("gtopt"),
      .candidate = coh_side("stability"),
  };
}

/// The rules of the findings of @p res (errors then warnings).
std::vector<std::string> coh_rules(const ValidationResult& res)
{
  std::vector<std::string> out;
  for (const auto& d : res.diagnostics()) {
    out.push_back(d.meta.rule);
  }
  std::ranges::sort(out);
  return out;
}

bool coh_has_rule(const ValidationResult& res, std::string_view rule)
{
  return std::ranges::contains(coh_rules(res), std::string {rule});
}

CoherenceSide coh_side_of(const std::string& text)
{
  auto planning = gtopt::test_json::planning_from_json_strict(text);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  return gtopt_side(system_lp, simulation_lp.stages().front(), 100.0);
}

/// Two buses at 220 kV, one line in Ω/kV or in p.u. on 100 MVA
/// (declared through `ac_check_base_mva` when @p declare_base).
std::string coh_two_bus(bool per_unit,
                        bool with_r = false,
                        bool declare_base = true)
{
  // the p.u. form carries no voltage
  std::string line =
      per_unit ? R"("reactance": 0.1)" : R"("voltage": 220, "reactance": 48.4)";
  if (with_r) {
    line += per_unit ? R"(, "resistance": 0.01)" : R"(, "resistance": 4.84)";
  }
  std::string text = R"({
  "options": {"model_options": {BASE}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "coh",
    "bus_array": [{"uid": 1, "name": "b1", "voltage": 220,
                   "reference_theta": 0},
                  {"uid": 2, "name": "b2", "voltage": 220}],
    "generator_array": [{"uid": 1, "name": "g1", "bus": 1, "pmax": 10,
                         "gcost": 1, "vset": 1.01, "qmin": -5, "qmax": 5}],
    "inertia_provision_array": [{"uid": 1, "name": "ip1", "generator": 1,
                                 "inertia_constant": 4,
                                 "rated_power": 12}],
    "line_array": [{"uid": 5, "name": "l12", "bus_a": 1, "bus_b": 2, LINE,
                    "tmax_ab": 100, "tmax_ba": 100}]
  }
})";
  text.replace(text.find("LINE"), 4, line);
  text.replace(
      text.find("BASE"), 4, declare_base ? R"("ac_check_base_mva": 100)" : "");
  return text;
}

}  // namespace
}  // namespace coherence_test

using namespace coherence_test;

TEST_CASE("coherence: identical sides pass V1-V5")  // NOLINT
{
  auto c = coh_same();
  const auto res = validate_coherence(c);
  CHECK(res.ok());
  CHECK(res.size() == 0);
  const auto fams = coherence_registry().families();
  REQUIRE(fams.size() == 5);
  CHECK(fams[0].name == k_family_v1);
  CHECK(fams[4].name == k_family_v5);
}

TEST_CASE("coherence V1: a line parameter beyond 1e-9")  // NOLINT
{
  auto c = coh_same();
  c.candidate.network[3].x *= 1.0 + 1e-7;
  auto res = validate_coherence(c);
  CHECK_FALSE(res.ok());
  CHECK(coh_rules(res) == std::vector<std::string> {"V1.parameter"});
  const auto d = res.diagnostics().front();
  CHECK(d.meta.family == k_family_v1);
  CHECK(d.meta.uid == "10");
  CHECK(d.meta.field == "x");

  // within the tolerance: clean
  c = coh_same();
  c.candidate.network[3].x *= 1.0 + 1e-12;
  CHECK(validate_coherence(c).ok());

  // a declared repair: a warning only
  c = coh_same();
  c.candidate.network[4].tap = 1.0;
  c.repaired_lines = {Uid {11}};
  res = validate_coherence(c);
  CHECK(res.ok());
  CHECK(coh_rules(res) == std::vector<std::string> {"V1.repaired"});

  // a bus kV
  c = coh_same();
  c.candidate.network[1].kv = 230.0;
  CHECK(coh_has_rule(validate_coherence(c), "V1.parameter"));
}

TEST_CASE("coherence V2: missing, extra, ends, islands, slack")  // NOLINT
{
  SUBCASE("a missing line splits the island")
  {
    auto c = coh_same();
    c.candidate.network.pop_back();
    const auto res = validate_coherence(c);
    CHECK(coh_has_rule(res, "V2.missing"));
    CHECK(coh_has_rule(res, "V2.island"));
  }
  SUBCASE("an extra bus")
  {
    auto c = coh_same();
    c.candidate.network.push_back({.kind = "bus", .uid = Uid {9}});
    CHECK(coh_rules(validate_coherence(c))
          == std::vector<std::string> {"V2.extra"});
  }
  SUBCASE("other end buses")
  {
    auto c = coh_same();
    c.candidate.network[4].bus_a = Uid {1};
    CHECK(coh_has_rule(validate_coherence(c), "V2.ends"));
  }
  SUBCASE("the slack is not the reference bus")
  {
    auto c = coh_same();
    c.candidate.slack_buses = {Uid {2}};
    CHECK(coh_rules(validate_coherence(c))
          == std::vector<std::string> {"V2.slack"});
  }
}

TEST_CASE("coherence V1 V2: zero impedance modes and DC links")  // NOLINT
{
  auto c = coh_same();
  c.reference.network.push_back({
      .kind = "ac",
      .uid = Uid {12},
      .bus_a = Uid {1},
      .bus_b = Uid {3},
  });
  c.candidate.network.push_back(c.reference.network.back());
  c.reference.zero_impedance_mode = "floor";
  c.candidate.zero_impedance_mode = "floor";
  CHECK(validate_coherence(c).size() == 0);
  c.candidate.zero_impedance_mode = "merge";
  auto res = validate_coherence(c);
  CHECK(res.ok());
  CHECK(coh_rules(res) == std::vector<std::string> {"V1.zero_impedance"});

  c = coh_same();
  c.reference.network.push_back({
      .kind = "dc",
      .uid = Uid {20},
      .bus_a = Uid {1},
      .bus_b = Uid {3},
  });
  CHECK(coh_has_rule(validate_coherence(c), "V2.missing"));
  c.candidate.dc_links_as_injections = {Uid {20}};
  res = validate_coherence(c);
  CHECK(res.ok());
  CHECK(coh_rules(res) == std::vector<std::string> {"V2.dc_link"});
}

TEST_CASE("coherence V1: lines out of plain KVL are listed")  // NOLINT
{
  auto c = coh_same();
  c.reference.kvl_reclassified = {
      {
          .uid = Uid {10},
          .kind = "tie",
          .x_ohm = 0.0,
          .kv = 220.0,
          .flow_lp_mw = 40.0,
          .flow_ac_mw = 41.5,
      },
  };
  const auto res = validate_coherence(c);
  CHECK(res.ok());
  CHECK(coh_rules(res) == std::vector<std::string> {"V1.kvl_reclassified"});
  CHECK(res.warnings.front().find("zero-impedance tie") != std::string::npos);
  CHECK(res.warnings.front().find("41.500 MW") != std::string::npos);

  // gtopt_side finds the planning's ties (X = 0, tiny_reactance_mode tie)
  const auto side = coh_side_of(R"({
  "options": {"model_options": {"tiny_reactance_mode": "tie"}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "t",
    "bus_array": [{"uid": 1, "name": "b1", "voltage": 220},
                  {"uid": 2, "name": "b2", "voltage": 220}],
    "generator_array": [{"uid": 1, "name": "g1", "bus": 1, "pmax": 10,
                         "gcost": 1}],
    "line_array": [{"uid": 3, "name": "cpl", "bus_a": 1, "bus_b": 2,
                    "voltage": 220, "reactance": 0,
                    "tmax_ab": 50, "tmax_ba": 50}]
  }
})");
  REQUIRE(side.kvl_reclassified.size() == 1);
  CHECK(side.kvl_reclassified[0].kind == "tie");
  CHECK(side.kvl_reclassified[0].kv == doctest::Approx(220.0));
}

TEST_CASE("coherence V3: mbase, H, status and models")  // NOLINT
{
  SUBCASE("H from another source")
  {
    auto c = coh_same();
    c.candidate.machines[0].h = 5.0;
    const auto res = validate_coherence(c);
    CHECK(coh_rules(res) == std::vector<std::string> {"V3.machine"});
    CHECK(res.diagnostics().front().meta.field == "h");
  }
  SUBCASE("mbase")
  {
    auto c = coh_same();
    c.candidate.machines[1].mbase = 120.0;
    CHECK(coh_has_rule(validate_coherence(c), "V3.machine"));
  }
  SUBCASE("a unit off in gtopt is in service")
  {
    auto c = coh_same();
    c.candidate.units[1].status = 1;
    c.candidate.units[1].p = 0.0;
    CHECK(coh_rules(validate_coherence(c))
          == std::vector<std::string> {"V3.status"});
  }
  SUBCASE("a unit in service without a model")
  {
    auto c = coh_same();
    c.candidate.machines.erase(c.candidate.machines.begin());
    CHECK(coh_has_rule(validate_coherence(c), "V3.model"));
    // an explicit unmodeled entry is accepted
    c.candidate.machines.push_back({.uid = Uid {1}, .modeled = false});
    const auto res = validate_coherence(c);
    CHECK_FALSE(coh_has_rule(res, "V3.model"));
  }
}

TEST_CASE("coherence V3: H/S inheritance from the Generator")  // NOLINT
{
  // The Generator carries H and S (the unit's source of truth); the
  // provision inherits them.
  const auto inherited = coh_side_of(R"({
  "options": {"model_options": {"ac_check_base_mva": 100}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "coh",
    "bus_array": [{"uid": 1, "name": "b1", "voltage": 220,
                   "reference_theta": 0},
                  {"uid": 2, "name": "b2", "voltage": 220}],
    "generator_array": [{"uid": 1, "name": "g1", "bus": 1, "pmax": 10,
                         "gcost": 1, "inertia_constant": 4,
                         "rated_power": 12}],
    "inertia_provision_array": [{"uid": 1, "name": "ip1", "generator": 1}],
    "line_array": [{"uid": 5, "name": "l12", "bus_a": 1, "bus_b": 2,
                    "voltage": 220, "reactance": 48.4,
                    "tmax_ab": 100, "tmax_ba": 100}]
  }
})");
  REQUIRE(inherited.machines.size() == 1);
  CHECK(inherited.machines[0].h == doctest::Approx(4.0));
  CHECK(inherited.machines[0].mbase == doctest::Approx(12.0));
  CHECK(inherited.machines[0].h_source == "generator");
  CHECK(inherited.machines[0].mbase_source == "generator");

  // the dyn agrees: no V3.machine finding
  {
    CoherenceCase c;
    c.reference = inherited;
    c.candidate = inherited;
    c.candidate.label = "stability";
    CHECK(validate_coherence(c).ok());
  }

  // the dyn has another H: V3.machine, and the message names the origin
  // (inherited from the Generator, not a provision field)
  {
    CoherenceCase c;
    c.reference = inherited;
    c.candidate = inherited;
    c.candidate.label = "stability";
    c.candidate.machines[0].h = 5.0;
    const auto res = validate_coherence(c);
    CHECK(coh_rules(res) == std::vector<std::string> {"V3.machine"});
    const auto d = res.diagnostics().front();
    CHECK(d.meta.field == "h");
    CHECK(d.message.find("inherited from Generator") != std::string::npos);
  }

  // an explicit provision field that contradicts the Generator wins for
  // the effective value: the message says where it was set
  const auto direct = coh_side_of(R"({
  "options": {"model_options": {"ac_check_base_mva": 100}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "coh",
    "bus_array": [{"uid": 1, "name": "b1", "voltage": 220,
                   "reference_theta": 0},
                  {"uid": 2, "name": "b2", "voltage": 220}],
    "generator_array": [{"uid": 1, "name": "g1", "bus": 1, "pmax": 10,
                         "gcost": 1, "inertia_constant": 4,
                         "rated_power": 12}],
    "inertia_provision_array": [{"uid": 1, "name": "ip1", "generator": 1,
                                 "inertia_constant": 6}],
    "line_array": [{"uid": 5, "name": "l12", "bus_a": 1, "bus_b": 2,
                    "voltage": 220, "reactance": 48.4,
                    "tmax_ab": 100, "tmax_ba": 100}]
  }
})");
  REQUIRE(direct.machines.size() == 1);
  CHECK(direct.machines[0].h == doctest::Approx(6.0));
  CHECK(direct.machines[0].mbase == doctest::Approx(12.0));
  CHECK(direct.machines[0].h_source == "inertia_provision");
  CHECK(direct.machines[0].mbase_source == "generator");
  {
    CoherenceCase c;
    c.reference = direct;
    c.candidate = inherited;  // the dyn matches the Generator (4 s)
    c.candidate.label = "stability";
    const auto res = validate_coherence(c);
    CHECK(coh_rules(res) == std::vector<std::string> {"V3.machine"});
    const auto d = res.diagnostics().front();
    CHECK(d.meta.field == "h");
    CHECK(d.message.find("set on InertiaProvision") != std::string::npos);
  }
}

TEST_CASE("coherence V4: P of units and demands, losses")  // NOLINT
{
  auto c = coh_same();
  c.candidate.units[0].p += 2e-6;
  CHECK(coh_rules(validate_coherence(c)) == std::vector<std::string> {"V4.p"});
  c.candidate.units[0].p = 120.0 + 5e-7;  // within 1e-6 MW
  CHECK(validate_coherence(c).ok());
  c.candidate.demands[0].p = 118.0;
  CHECK(coh_has_rule(validate_coherence(c), "V4.p"));

  c = coh_same();
  c.tol.loss_tol_mw = 0.5;
  c.losses = {
      {.k = {.scenario = 1, .stage = 1, .block = 1},
       .ac_mw = 1.6,
       .dc_mw = 1.5},
      {.k = {.scenario = 1, .stage = 1, .block = 2},
       .ac_mw = 2.5,
       .dc_mw = 1.5},
  };
  const auto res = validate_coherence(c);
  CHECK(res.ok());  // a warning, with the threshold
  CHECK(coh_rules(res) == std::vector<std::string> {"V4.losses"});
}

TEST_CASE("coherence V4: the ZIP load model must match")  // NOLINT
{
  const auto side = coh_side_of(R"({
  "options": {"model_options": {"ac_check_base_mva": 100}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "coh",
    "bus_array": [{"uid": 1, "name": "b1", "voltage": 220,
                   "reference_theta": 0},
                  {"uid": 2, "name": "b2", "voltage": 220}],
    "generator_array": [{"uid": 1, "name": "g1", "bus": 1, "pmax": 10,
                         "gcost": 1}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 2, "lmax": 5,
                      "zip": {"pz": 0.3, "pi": 0.2, "pp": 0.5,
                              "qz": 0.1, "qi": 0.4, "qp": 0.5}},
                     {"uid": 2, "name": "d2", "bus": 2, "lmax": 3}],
    "line_array": [{"uid": 5, "name": "l12", "bus_a": 1, "bus_b": 2,
                    "voltage": 220, "reactance": 48.4,
                    "tmax_ab": 100, "tmax_ba": 100}]
  }
})");
  // only the demand with a zip publishes a row (d2 has none)
  REQUIRE(side.zips.size() == 1);
  CHECK(side.zips[0].uid == Uid {1});
  CHECK(side.zips[0].pz == doctest::Approx(0.3));
  CHECK(side.zips[0].qp == doctest::Approx(0.5));

  // both sides agree: clean (zip is compared where both sides give it)
  {
    CoherenceCase c;
    c.reference = side;
    c.candidate = side;
    c.candidate.label = "stability";
    CHECK(validate_coherence(c).ok());
  }

  // a stability-side coefficient differs: V4.zip names the coefficient
  {
    CoherenceCase c;
    c.reference = side;
    c.candidate = side;
    c.candidate.label = "stability";
    c.candidate.zips[0].pz = 0.25;
    const auto res = validate_coherence(c);
    CHECK(coh_rules(res) == std::vector<std::string> {"V4.zip"});
    const auto d = res.diagnostics().front();
    CHECK(d.meta.field == "pz");
    CHECK(d.message.find("demand 1 zip pz") != std::string::npos);
  }

  // a coefficient the reference does not give is the candidate's own
  // data (not compared)
  {
    CoherenceCase c;
    c.reference = side;
    c.candidate = side;
    c.candidate.label = "stability";
    c.candidate.zips[0].qi = k_nan;
    CHECK(validate_coherence(c).ok());
  }
}

TEST_CASE("coherence V5: vset and the Q limits")  // NOLINT
{
  auto c = coh_same();
  c.candidate.machines[0].vset = 1.0;
  c.candidate.machines[1].qmax = 35.0;
  const auto res = validate_coherence(c);
  CHECK(coh_rules(res) == std::vector<std::string> {"V5.qv", "V5.qv"});
  // a limit given on one side only
  c = coh_same();
  c.candidate.machines[1].qmin = std::nan("");
  CHECK(coh_has_rule(validate_coherence(c), "V5.qv"));
}

TEST_CASE("coherence gtopt_side: Ohm and p.u. planning agree")  // NOLINT
{
  const auto ohm = coh_side_of(coh_two_bus(/*per_unit=*/false));
  const auto pu = coh_side_of(coh_two_bus(/*per_unit=*/true));
  REQUIRE(ohm.machines.size() == 1);
  CHECK(ohm.machines[0].mbase == doctest::Approx(12.0));
  CHECK(ohm.machines[0].h == doctest::Approx(4.0));
  CHECK(ohm.machines[0].vset == doctest::Approx(1.01));
  CHECK(ohm.slack_buses == std::vector<Uid> {Uid {1}});
  CoherenceCase c {.reference = ohm, .candidate = pu};
  c.candidate.label = "pu";
  const auto res = validate_coherence(c);
  CHECK(res.ok());
  CHECK(res.size() == 0);
}

TEST_CASE("coherence gtopt_side: ieee_14b against itself")  // NOLINT
{
  std::ifstream in(std::filesystem::path {GTOPT_TEST_CASES_DIR} / "ieee_14b"
                   / "ieee_14b.json");
  REQUIRE(in.good());
  std::stringstream ss;
  ss << in.rdbuf();
  const auto ref = coh_side_of(ss.str());
  CHECK(ref.network.size() == 14 + 20);
  CHECK(ref.lines.size() == 20);
  CHECK(ref.element_counts.at("generator") == 5);
  CoherenceCase c {.reference = ref, .candidate = ref};
  // no reference_theta: gtopt pins bus 1 (a V1 warning per side and
  // island); the p.u. lines declare no base MVA but both sides resolve
  // gtopt's default 100 MVA (one aggregated V2 warning): a self
  // comparison is ok with only those warnings
  CHECK(ref.implicit_reference_buses == std::vector<Uid> {Uid {1}});
  CHECK(ref.slack_buses == std::vector<Uid> {Uid {1}});
  CHECK(ref.effective_base_mva == doctest::Approx(100.0));
  const auto self = validate_coherence(c);
  CHECK(self.ok());
  auto base = coh_rules(self);
  CHECK(base
        == std::vector<std::string> {
            "V1.reference_implicit",
            "V1.reference_implicit",
            "V2.base_implicit",
        });
  CHECK(self.warnings.back().find("20 p.u. line(s) of gtopt")
        != std::string::npos);
  // one line's reactance off by 1e-6: exactly one V1 error more
  for (auto& r : c.candidate.network) {
    if (r.kind == "ac") {
      r.x *= 1.0 + 1e-6;
      break;
    }
  }
  const auto res = coh_rules(validate_coherence(c));
  CHECK(res.size() == base.size() + 1);
  CHECK(std::ranges::count(res, std::string {"V1.parameter"}) == 1);
}

TEST_CASE(
    "coherence V1: ratings, element counts, a reference per island")  // NOLINT
{
  auto rated = []
  {
    auto c = coh_same();
    for (auto* s : {&c.reference, &c.candidate}) {
      s->lines = {{.uid = Uid {10}, .rating_mw = 150.0, .kv = 220.0},
                  {.uid = Uid {11}, .rating_mw = 80.0, .kv = 220.0}};
    }
    return c;
  };
  auto c = rated();
  CHECK(validate_coherence(c).size() == 0);

  SUBCASE("the 9999 placeholder where the source has a rating")
  {
    c.candidate.lines[0].rating_mw = 9999.0;
    const auto res = validate_coherence(c);
    CHECK(coh_rules(res) == std::vector<std::string> {"V1.rating_lost"});
    CHECK(res.diagnostics().front().meta.uid == "10");
    c.candidate.lines[0].rating_mw = std::nan("");
    CHECK(coh_has_rule(validate_coherence(c), "V1.rating_lost"));
  }
  SUBCASE("a rating off by more than 0.5 MW")
  {
    c.candidate.lines[1].rating_mw = 81.0;
    CHECK(coh_rules(validate_coherence(c))
          == std::vector<std::string> {"V1.rating"});
    c.candidate.lines[1].rating_mw = 80.4;
    CHECK(validate_coherence(c).size() == 0);
  }
  SUBCASE("both without a rating: nothing to compare")
  {
    c.reference.lines[0].rating_mw = 9999.0;
    c.candidate.lines[0].rating_mw = std::nan("");
    CHECK(validate_coherence(c).size() == 0);
  }
  SUBCASE("element counts by type")
  {
    c.reference.element_counts["impedance"] = 3;
    c.candidate.element_counts["impedance"] = 0;
    c.candidate.element_counts["shunt"] = 2;  // unknown on the reference
    CHECK(coh_rules(validate_coherence(c))
          == std::vector<std::string> {"V1.count"});
  }
  SUBCASE("an island without a reference bus, one with two")
  {
    c.candidate.slack_buses.clear();
    auto res = validate_coherence(c);
    CHECK(coh_has_rule(res, "V1.reference"));
    c = rated();
    c.reference.slack_buses = {Uid {1}, Uid {3}};
    res = validate_coherence(c);
    CHECK(coh_has_rule(res, "V1.reference"));
  }
}

TEST_CASE(
    "coherence V2: p.u. lines need a base, no R / angle / shift")  // NOLINT
{
  auto c = coh_same();
  c.reference.lines = {{.uid = Uid {10}, .rating_mw = 150.0}};
  c.reference.base_mva_declared = false;
  // no base resolved: an error
  CHECK(coh_rules(validate_coherence(c))
        == std::vector<std::string> {"V2.base"});
  // the documented default: one warning
  c.reference.effective_base_mva = 100.0;
  auto implicit = validate_coherence(c);
  CHECK(implicit.ok());
  CHECK(coh_rules(implicit) == std::vector<std::string> {"V2.base_implicit"});
  // the other side resolves another base: an error
  c.candidate.effective_base_mva = 50.0;
  implicit = validate_coherence(c);
  CHECK(coh_rules(implicit) == std::vector<std::string> {"V2.base"});
  CHECK(implicit.errors.front().find("differ") != std::string::npos);
  c.candidate.effective_base_mva = k_nan;
  c.reference.base_mva_declared = true;
  CHECK(validate_coherence(c).size() == 0);
  c.reference.lines[0].r = 0.01;
  c.reference.lines[0].angle_max_deg = 30.0;
  c.reference.lines[0].shift_deg = -2.0;
  auto res = validate_coherence(c);
  CHECK(coh_rules(res)
        == std::vector<std::string> {
            "V2.per_unit_extra", "V2.per_unit_extra", "V2.per_unit_extra"});
  // a line with a voltage may carry them
  c.reference.lines[0].kv = 220.0;
  CHECK(validate_coherence(c).size() == 0);
  // the rule can be turned off (once is fixed)
  c.reference.lines[0].kv = k_nan;
  c.tol.reject_per_unit_extras = false;
  CHECK(validate_coherence(c).size() == 0);
}

TEST_CASE("coherence V2: a p.u. planning with R and no base")  // NOLINT
{
  const auto pu = coh_side_of(
      coh_two_bus(/*per_unit=*/true, /*with_r=*/true, /*declare_base=*/false));
  CHECK_FALSE(pu.base_mva_declared);
  CoherenceCase c {.reference = pu, .candidate = pu};
  c.candidate.lines.clear();
  // gtopt resolves its default base: a warning; R on the p.u. line: an
  // error 
  CHECK(coh_rules(validate_coherence(c))
        == std::vector<std::string> {"V2.base_implicit", "V2.per_unit_extra"});
  c.reference.effective_base_mva = k_nan;
  CHECK(coh_rules(validate_coherence(c))
        == std::vector<std::string> {"V2.base", "V2.per_unit_extra"});
}

TEST_CASE(
    "coherence V3: pmin < 0, fixed Q, Q without vset, hash, units")  // NOLINT
{
  auto c = coh_same();
  for (auto* s : {&c.reference, &c.candidate}) {
    s->machines[0].pmin = 0.0;
    s->machines[0].pmax = 200.0;
  }
  CHECK(validate_coherence(c).size() == 0);

  SUBCASE("a negative pmin clamped by the converter")
  {
    c.reference.machines[0].pmin = -50.0;
    const auto res = validate_coherence(c);
    CHECK(coh_rules(res)
          == std::vector<std::string> {"V3.limits", "V3.pmin_negative"});
    CHECK(res.errors.size() == 1);
  }
  SUBCASE("Qmin = Qmax: a warning on both sides")
  {
    for (auto* s : {&c.reference, &c.candidate}) {
      s->machines[1].qmin = 10.0;
      s->machines[1].qmax = 10.0;
    }
    const auto res = validate_coherence(c);
    CHECK(res.ok());
    CHECK(coh_rules(res)
          == std::vector<std::string> {"V3.q_fixed", "V3.q_fixed"});
  }
  SUBCASE("Q limits without vset ")
  {
    c.reference.machines[1].vset = std::nan("");
    const auto res = validate_coherence(c);
    CHECK(coh_has_rule(res, "V3.q_without_vset"));
    CHECK(coh_has_rule(res, "V5.qv"));
  }
  SUBCASE("the unit count")
  {
    c.candidate.machines[0].units = 2;
    const auto res = validate_coherence(c);
    CHECK(coh_rules(res) == std::vector<std::string> {"V3.unit_count"});
  }
  SUBCASE("a unit on one side only: the table hashes")
  {
    c.candidate.machines.push_back({.uid = Uid {7}, .vset = 1.0});
    const auto res = validate_coherence(c);
    CHECK(coh_rules(res) == std::vector<std::string> {"V3.hash"});
    CHECK(res.errors.front().find(machine_table_sha256(c.candidate))
          != std::string::npos);
  }
  SUBCASE("the table hash is order free and sees every field")
  {
    std::ranges::reverse(c.candidate.machines);
    CHECK(machine_table_sha256(c.reference)
          == machine_table_sha256(c.candidate));
    c.candidate.machines[0].h += 1e-6;
    CHECK(machine_table_sha256(c.reference)
          != machine_table_sha256(c.candidate));
  }
}

TEST_CASE("coherence V4: AC totals and the loss-PWL range")  // NOLINT
{
  auto c = coh_same();
  for (auto* s : {&c.reference, &c.candidate}) {
    s->totals.qd_mvar = 30.0;
    s->totals.shunt_g_mw = 1.5;
    s->totals.zload_p_mw = 4.0;
  }
  CHECK(validate_coherence(c).size() == 0);

  SUBCASE("charging dropped by a converter")
  {
    c.candidate.network[3].b = 0.0;  // also a V1 row difference
    const auto res = validate_coherence(c);
    CHECK(coh_has_rule(res, "V4.total"));
    CHECK(coh_has_rule(res, "V1.parameter"));
  }
  SUBCASE("Qd, G shunts and Z loads dropped")
  {
    c.candidate.totals.qd_mvar = 0.0;
    c.candidate.totals.shunt_g_mw = 0.0;
    c.candidate.totals.zload_p_mw = 0.0;
    CHECK(coh_rules(validate_coherence(c))
          == std::vector<std::string> {"V4.total", "V4.total", "V4.total"});
  }
  SUBCASE("losses over a 9999 placeholder ")
  {
    c.reference.lines = {
        {.uid = Uid {10}, .rating_mw = 9999.0, .kv = 220.0, .losses = true}};
    const auto res = validate_coherence(c);
    CHECK(res.ok());
    CHECK(coh_rules(res) == std::vector<std::string> {"V4.loss_range"});
  }
}

TEST_CASE("coherence V5: the hand-off mismatch and the slack")  // NOLINT
{
  auto c = coh_same();
  c.handoff = {
      {.uid = Uid {1},
       .slack = true,
       .p_ref_mw = 120.0,
       .p_init_mw = 120.0,
       .q_ref_mvar = 10.0,
       .q_init_mvar = 10.0},
      {.uid = Uid {2},
       .p_ref_mw = 50.0,
       .p_init_mw = 50.0 + 1e-5,
       .q_ref_mvar = 5.0,
       .q_init_mvar = 5.0,
       .v_ref_pu = 1.0,
       .v_init_pu = 1.0},
  };
  CHECK(validate_coherence(c).size() == 0);  // 1e-7 p.u. on 100 MVA

  // the WSCC 9 phantom-loss point: the slack takes 3.27 MW
  c.handoff[0].p_init_mw = 123.27;
  c.handoff[0].q_init_mvar = 10.5;
  auto res = validate_coherence(c);
  CHECK(res.ok());
  CHECK(coh_rules(res) == std::vector<std::string> {"V5.slack"});
  CHECK(res.diagnostics().front().message.find("3.270000 MW")
        != std::string::npos);

  // a non-slack unit off its set-point
  c.handoff[1].v_init_pu = 1.0 + 1e-5;
  res = validate_coherence(c);
  CHECK_FALSE(res.ok());
  CHECK(coh_has_rule(res, "V5.handoff"));
}
