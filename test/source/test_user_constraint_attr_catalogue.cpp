// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_user_constraint_attr_catalogue.cpp
 * @brief     The PAMPL attribute contract: catalogue, parser, iterators,
 *            aliases, docs §3 and the resolver's implicit-zero rules
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `register_ampl_variable_attributes` (ampl_dispatch_registry.cpp) is the
 * single list of LP-variable attributes a user constraint may reference;
 * `register_ampl_param_dispatchers` the list of parameters.  These tests
 * pin that both agree with what the elements actually register, with
 * what the parser accepts, with the `sum()` iterators and with the
 * documented contract (docs/user-constraints.md §3), and that the
 * resolver's implicit-zero rules hold for a known element without a
 * column (zero capacity, lp_reduction) while typos still fail.
 */

#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/ampl_attribute_aliases.hpp>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/user_constraint.hpp>

#include "test_paths.hpp"
#include "uc_attr_fixtures.hpp"

using namespace gtopt;
using namespace gtopt::test::uc_attr;

namespace uc_attr_catalogue
{
namespace
{

/// Catalogued attributes no fixture of uc_attr_fixtures.hpp builds, each
/// with the reason; everything else in the catalogue must be registered
/// by some fixture (so a stale catalogue row fails).
constexpr auto kNotInFixtures = std::to_array<std::string_view>({
    // CarrierProcess modes 2..8 (the fixture process has one mode).
    "carrier_process.activity_2",
    "carrier_process.activity_3",
    "carrier_process.activity_4",
    "carrier_process.activity_5",
    "carrier_process.activity_6",
    "carrier_process.activity_7",
    "carrier_process.activity_8",
    // Expansion columns of classes without an expandable fixture element.
    "ammonia_storage.capainst",
    "ammonia_storage.capacost",
    "ammonia_storage.expmod",
    "battery.capainst",
    "battery.capacost",
    "battery.expmod",
    "capacitor.capainst",
    "capacitor.capacost",
    "capacitor.expmod",
    "carrier_converter.capainst",
    "carrier_converter.capacost",
    "carrier_converter.expmod",
    "carrier_process.capainst",
    "carrier_process.capacost",
    "carrier_process.expmod",
    "commodity_storage.capainst",
    "commodity_storage.capacost",
    "commodity_storage.expmod",
    "converter.capainst",
    "converter.capacost",
    "converter.expmod",
    "demand.capainst",
    "demand.capacost",
    "demand.expmod",
    "hydrogen_storage.capainst",
    "hydrogen_storage.capacost",
    "hydrogen_storage.expmod",
    "line.capainst",
    "line.capacost",
    "line.expmod",
    "thermal_storage.capainst",
    "thermal_storage.capacost",
    "thermal_storage.expmod",
    // Single-flow battery (battery_flow_mode = single) and its cycling cap.
    "battery.flow",
    "battery.throughput",
    // Soft floors not configured on the fixture storages.
    "allowance_pool.soft_emin",
    "ammonia_storage.soft_emin",
    "battery.soft_emin",
    "commodity_storage.soft_emin",
    "hydrogen_storage.soft_emin",
    "lng_terminal.soft_emin",
    "reservoir.soft_emin",
    "thermal_storage.soft_emin",
    "volume_right.soft_emin",
    // Resolved by the bespoke BusLP::lookup_theta_col fallback (theta
    // columns are created lazily by the Kirchhoff rows), never through
    // add_ampl_variable.
    "bus.theta",
    // LinDistFlow-only columns (the fixtures use the DC network model):
    // squared bus voltage and generator reactive output.
    "bus.vsq",
    "generator.qgen",
    // Reliability indices: `reliability_mode = "radial_flow"` on a
    // LinDistFlow radial network (test_reliability_radial.cpp).
    "reliability_zone.eens",
    "reliability_zone.saidi",
    "reliability_zone.saifi",
    // Commitment start-up / shut-down need min up / down times or start
    // costs; line switching (line_commitment) needs a switchable line;
    // reservoir drains need a spillway cost (StorageLP builds the drain
    // only with `spillway_cost`); turbine.flow needs a
    // flow-connected turbine (the fixture's is waterway-connected).
    "commitment.startup",
    "commitment.shutdown",
    "line_commitment.status",
    "reservoir.drain",
    "turbine.flow",
    // Commitment power above pmin (piecewise / segment formulation),
    // auction purchases, flow-right bypass, gas compressor fuel / drive.
    "commitment.power",
    "allowance_pool.auction",
    "flow_right.bypass",
    "gas_compressor.fuel",
    "gas_compressor.power",
    "gas_pipe.flow_in",
    "gas_pipe.flow_out",
    "gas_pipe.linepack",
    // LNG send-out into a gas network and the gas-side flare: need
    // `LngTerminal.gas_node` (and `surplus_mode = "flare"`).
    "lng_terminal.regas",
    "lng_terminal.flare",
    // Rerouted cargo share: needs `surplus_mode = "reroute"` (with its
    // `diversion_value`) and a delivery landing in the stage.
    "lng_terminal.diversion",
    "volume_right.forfeit",
    "volume_right.saving",
    "line.loss",
    // block_state decision variables, soft user constraints and soft
    // flowgates.
    "decision_variable.value_in",
    "user_constraint.slack",
    "user_constraint.slack_pos",
    "user_constraint.slack_neg",
    "flowgate.slack_pos",
    "flowgate.slack_neg",
});

[[nodiscard]] std::string key_of(const AmplParamKey& key)
{
  return std::format("{}.{}", key.class_name, key.attribute);
}

/// Every "class.attribute" the fixtures register (all stages).
[[nodiscard]] std::set<std::string> fixture_registrations()
{
  std::set<std::string> out;
  for (const auto& [label, fixture] : kFixtures) {
    auto planning = make_planning(fixture);
    add_uc(planning,
           "enable",
           std::format("demand('{}').load >= 0",
                       planning.system.demand_array.front().name));
    std::string err;
    const auto plp = build_and_solve(std::move(planning), &err);
    REQUIRE_MESSAGE(plp != nullptr, std::format("{}: {}", label, err));
    for (auto& s : plp->simulation().ampl_registered_class_attributes()) {
      out.insert(std::move(s));
    }
  }
  return out;
}

/// The catalogue (from any built simulation).
[[nodiscard]] std::vector<AmplParamKey> catalogue_of(const PlanningLP& plp)
{
  return plp.simulation().ampl_variable_attributes();
}

[[nodiscard]] std::unique_ptr<PlanningLP> built_fixture(std::string_view json)
{
  auto planning = make_planning(json);
  add_uc(planning,
         "enable",
         std::format("demand('{}').load >= 0",
                     planning.system.demand_array.front().name));
  std::string err;
  auto plp = build_and_solve(std::move(planning), &err);
  REQUIRE_MESSAGE(plp != nullptr, err);
  return plp;
}

/// Cells of a markdown table row `| a | b | c |`, trimmed.
[[nodiscard]] std::vector<std::string> md_cells(std::string_view line)
{
  std::vector<std::string> cells;
  line.remove_prefix(1);  // leading '|'
  while (!line.empty()) {
    const auto bar = line.find('|');
    auto cell = line.substr(0, bar);
    while (!cell.empty() && cell.front() == ' ') {
      cell.remove_prefix(1);
    }
    while (!cell.empty() && cell.back() == ' ') {
      cell.remove_suffix(1);
    }
    cells.emplace_back(cell);
    if (bar == std::string_view::npos) {
      break;
    }
    line.remove_prefix(bar + 1);
  }
  if (!cells.empty() && cells.back().empty()) {
    cells.pop_back();
  }
  return cells;
}

/// Every `name` inside backticks of @p cell.
[[nodiscard]] std::vector<std::string> backticked(std::string_view cell)
{
  std::vector<std::string> out;
  for (auto pos = cell.find('`'); pos != std::string_view::npos;) {
    const auto end = cell.find('`', pos + 1);
    if (end == std::string_view::npos) {
      break;
    }
    out.emplace_back(cell.substr(pos + 1, end - pos - 1));
    pos = cell.find('`', end + 1);
  }
  return out;
}

/// §3 of docs/user-constraints.md (from "## 3." to "## 4.").
[[nodiscard]] std::string docs_section3()
{
  const auto path =
      std::filesystem::path {GTOPT_TEST_SHARE_DIR}.parent_path().parent_path()
      / "docs" / "user-constraints.md";
  std::ifstream in(path);
  REQUIRE_MESSAGE(in.good(), path.string());
  std::stringstream buf;
  buf << in.rdbuf();
  const auto text = buf.str();
  const auto begin = text.find("\n## 3. ");
  const auto end = text.find("\n## 4. ");
  REQUIRE(begin != std::string::npos);
  REQUIRE(end != std::string::npos);
  return text.substr(begin, end - begin);
}

/// Rows of the table whose header row starts with @p header.
[[nodiscard]] std::vector<std::vector<std::string>> md_table(
    const std::string& section, std::string_view header)
{
  std::vector<std::vector<std::string>> rows;
  std::istringstream in(section);
  std::string line;
  bool in_table = false;
  bool past_rule = false;
  while (std::getline(in, line)) {
    if (!in_table) {
      in_table = line.starts_with(header);
      continue;
    }
    if (!line.starts_with('|')) {
      break;
    }
    if (!past_rule) {
      past_rule = true;  // the |---|---| rule
      continue;
    }
    rows.push_back(md_cells(line));
  }
  return rows;
}

}  // namespace
}  // namespace uc_attr_catalogue

using namespace uc_attr_catalogue;

TEST_CASE(  // NOLINT
    "UC catalogue — every add_ampl_variable registration is catalogued, "
    "and the fixtures build every catalogued attribute but the listed ones")
{
  const auto registered = fixture_registrations();
  const auto plp = built_fixture(kElectricHydro);
  const auto catalogue = catalogue_of(*plp);

  std::set<std::string> catalogued;
  for (const auto& key : catalogue) {
    catalogued.insert(key_of(key));
  }
  for (const auto& r : registered) {
    CAPTURE(r);
    CHECK_MESSAGE(catalogued.contains(r),
                  "registered by an element but missing from "
                  "register_ampl_variable_attributes: "
                      << r);
  }
  const std::set<std::string_view> not_in_fixtures(kNotInFixtures.begin(),
                                                   kNotInFixtures.end());
  for (const auto& c : catalogued) {
    CAPTURE(c);
    const bool known = registered.contains(c) || not_in_fixtures.contains(c);
    CHECK_MESSAGE(known,
                  "catalogued but built by no fixture (stale row, or add "
                  "it to kNotInFixtures with the reason): "
                      << c);
  }
  for (const auto n : not_in_fixtures) {
    CAPTURE(n);
    CHECK(catalogued.contains(std::string {n}));
  }
}

TEST_CASE(  // NOLINT
    "UC catalogue — every class with variables or parameters parses, "
    "iterates and has an activity probe")
{
  const auto plp = built_fixture(kElectricHydro);
  const auto& sim = plp->simulation();
  std::set<std::string_view> classes;
  for (const auto& key : sim.ampl_variable_attributes()) {
    classes.insert(key.class_name);
  }
  for (const auto& [key, fn] : sim.ampl_params()) {
    classes.insert(key.class_name);
  }
  for (const auto& [cls, fn] : sim.ampl_iters()) {
    classes.insert(cls);
  }
  for (const auto cls : classes) {
    CAPTURE(cls);
    CHECK(ConstraintParser::is_element_class(cls));
    CHECK(sim.find_ampl_iter(cls) != nullptr);
    // simple_commitment is folded onto commitment by the parser.
    if (cls != "simple_commitment") {
      CHECK(sim.find_ampl_active(cls) != nullptr);
    }
  }
}

TEST_CASE(  // NOLINT
    "UC catalogue — attribute aliases fold onto catalogued attributes")
{
  const auto plp = built_fixture(kElectricHydro);
  const auto& sim = plp->simulation();
  for (const auto& row : ampl_attribute_aliases) {
    CAPTURE(row.class_name);
    CAPTURE(row.alias);
    CHECK(sim.is_ampl_variable_attribute(row.class_name, row.canonical));
    CHECK_FALSE(sim.is_ampl_variable_attribute(row.class_name, row.alias));
    const auto expr = ConstraintParser::parse(
        std::format("{}('x').{} <= 1", row.class_name, row.alias));
    REQUIRE(expr.terms.size() == 1);
    REQUIRE(expr.terms.front().element.has_value());
    CHECK(expr.terms.front().element.value_or(ElementRef {}).attribute
          == row.canonical);
  }

  SUBCASE("a _prev suffix keeps the alias fold")
  {
    const auto expr = ConstraintParser::parse("bus('b1').angle_prev <= 1");
    REQUIRE(expr.terms.size() == 1);
    REQUIRE(expr.terms.front().element.has_value());
    CHECK(expr.terms.front().element.value_or(ElementRef {}).attribute
          == "theta_prev");
  }

  SUBCASE("sum() and the filtration class alias fold too")
  {
    const auto expr = ConstraintParser::parse(
        "sum(reserve_provision(all).uprovision) + filtration('f').filtration "
        "<= 1");
    REQUIRE(expr.terms.size() == 2);
    REQUIRE(expr.terms.front().sum_ref.has_value());
    CHECK(expr.terms.front().sum_ref.value_or(SumElementRef {}).attribute
          == "up");
    REQUIRE(expr.terms.back().element.has_value());
    CHECK(expr.terms.back().element.value_or(ElementRef {}).element_type
          == "seepage");
    CHECK(expr.terms.back().element.value_or(ElementRef {}).attribute
          == "flow");
  }
}

TEST_CASE(  // NOLINT
    "UC catalogue — docs/user-constraints.md §3 lists exactly the "
    "catalogue, the aliases and the parameters")
{
  const auto plp = built_fixture(kElectricHydro);
  const auto& sim = plp->simulation();
  const auto section = docs_section3();

  // ── LP variables ────────────────────────────────────────────────
  std::set<std::string> doc_vars;
  std::set<std::string> doc_aliases;
  const auto var_rows = md_table(section, "| Element type | Variable |");
  REQUIRE_FALSE(var_rows.empty());
  for (const auto& cells : var_rows) {
    REQUIRE(cells.size() >= 3);
    const auto cls = backticked(cells[0]);
    const auto attr = backticked(cells[1]);
    REQUIRE(cls.size() == 1);
    REQUIRE(attr.size() == 1);
    doc_vars.insert(std::format("{}.{}", cls.front(), attr.front()));
    for (const auto& alias : backticked(cells[2])) {
      doc_aliases.insert(
          std::format("{}.{}->{}", cls.front(), alias, attr.front()));
    }
  }
  std::set<std::string> code_vars;
  for (const auto& key : sim.ampl_variable_attributes()) {
    code_vars.insert(key_of(key));
  }
  // Class-level compound registered in system_lp.cpp.
  code_vars.insert("converter.flow");
  std::set<std::string> code_aliases;
  for (const auto& row : ampl_attribute_aliases) {
    code_aliases.insert(
        std::format("{}.{}->{}", row.class_name, row.alias, row.canonical));
  }

  // ── Parameters ──────────────────────────────────────────────────
  std::set<std::string> doc_params;
  const auto param_rows = md_table(section, "| Element type | Parameters |");
  REQUIRE_FALSE(param_rows.empty());
  for (const auto& cells : param_rows) {
    REQUIRE(cells.size() >= 2);
    const auto cls = backticked(cells[0]);
    REQUIRE(cls.size() == 1);
    for (const auto& p : backticked(cells[1])) {
      doc_params.insert(std::format("{}.{}", cls.front(), p));
    }
  }
  std::set<std::string> code_params;
  for (const auto& [key, fn] : sim.ampl_params()) {
    code_params.insert(key_of(key));
  }

  const auto diff =
      [](const std::set<std::string>& a, const std::set<std::string>& b)
  {
    std::vector<std::string> out;
    std::ranges::set_difference(a, b, std::back_inserter(out));
    return out;
  };
  for (const auto& m : diff(code_vars, doc_vars)) {
    FAIL_CHECK("LP variable implemented but not documented in §3: " << m);
  }
  for (const auto& m : diff(doc_vars, code_vars)) {
    FAIL_CHECK("LP variable documented in §3 but not implemented: " << m);
  }
  for (const auto& m : diff(code_aliases, doc_aliases)) {
    FAIL_CHECK("alias implemented but not documented in §3: " << m);
  }
  for (const auto& m : diff(doc_aliases, code_aliases)) {
    FAIL_CHECK("alias documented in §3 but not implemented: " << m);
  }
  for (const auto& m : diff(code_params, doc_params)) {
    FAIL_CHECK("parameter registered but not documented in §3: " << m);
  }
  for (const auto& m : diff(doc_params, code_params)) {
    FAIL_CHECK("parameter documented in §3 but not registered: " << m);
  }
}

TEST_CASE(  // NOLINT
    "UC catalogue — unknown attribute: clear error listing the class's "
    "variables and parameters")
{
  auto planning = make_planning(kElectricHydro);
  add_uc(planning, "typo", "generator('g1').generattion <= 10");
  std::string err;
  CHECK(build_and_solve(std::move(planning), &err) == nullptr);
  CHECK(err.contains("unknown attribute 'generattion'"));
  CHECK(err.contains("valid attributes are"));
  CHECK(err.contains("generation"));  // a variable
  CHECK(err.contains("pmax"));  // a parameter

  SUBCASE("unknown class")
  {
    CHECK_THROWS(
        (void)ConstraintParser::parse("generatorr('g1').generation <= 10"));
  }
  SUBCASE("unknown element name")
  {
    auto p2 = make_planning(kElectricHydro);
    add_uc(p2, "typo_name", "generator('g_nope').generation <= 10");
    std::string err2;
    CHECK(build_and_solve(std::move(p2), &err2) == nullptr);
    CHECK(err2.contains("unknown generator name 'g_nope'"));
  }
}

TEST_CASE(  // NOLINT
    "UC catalogue — drain on a storage without a drain column is an error, "
    "never a silent 0")
{
  // StorageLP builds a drain column only for a spillway (reservoir) and
  // the junction drain; on the other storages (the LNG terminal too: it
  // never drains liquid) the
  // attribute used to resolve to an implicit 0.
  struct DrainRef
  {
    std::string_view fixture;
    std::string_view cls;
    std::string_view name;
  };
  const auto refs = std::to_array<DrainRef>({
      {.fixture = kMultiCarrier, .cls = "battery", .name = "bat1"},
      {.fixture = kMultiCarrier, .cls = "thermal_storage", .name = "tes"},
      {.fixture = kMultiCarrier, .cls = "hydrogen_storage", .name = "h2s"},
      {.fixture = kMultiCarrier, .cls = "ammonia_storage", .name = "nh3s"},
      {.fixture = kMultiCarrier, .cls = "commodity_storage", .name = "cs"},
      {.fixture = kMultiCarrier, .cls = "allowance_pool", .name = "pool"},
      {.fixture = kElectricHydro, .cls = "volume_right", .name = "vr1"},
      {.fixture = kGas, .cls = "lng_terminal", .name = "lng1"},
  });
  for (const auto& ref : refs) {
    for (const auto attr : std::to_array<std::string_view>({"drain", "spill"}))
    {
      CAPTURE(ref.cls);
      CAPTURE(attr);
      auto planning = make_planning(ref.fixture);
      add_uc(planning,
             "drain_ref",
             std::format("{}('{}').{} <= 5", ref.cls, ref.name, attr));
      std::string err;
      CHECK(build_and_solve(std::move(planning), &err) == nullptr);
      CHECK(err.contains(std::format("unknown attribute '{}'", attr)));
      CHECK(err.contains("has no drain column"));
      // The LNG terminal's surplus outlet is named in the hint; the
      // others are not told about it.
      CHECK(err.contains("gas-side 'flare'") == (ref.cls == "lng_terminal"));
    }
  }

  SUBCASE("a reservoir without a spillway keeps the implicit 0")
  {
    auto planning = make_planning(kElectricHydro);
    add_uc(planning, "rsv_drain", "reservoir('rsv1').drain <= 5");
    std::string err;
    CHECK_MESSAGE(build_and_solve(std::move(planning), &err) != nullptr, err);
  }
}

TEST_CASE(  // NOLINT
    "UC catalogue — reserve_zone up/dn on a hard requirement is an error, "
    "never a silent 0")
{
  // A hard requirement (no shortage cost) is the row `Σ pf·prov ≥ req`
  // with no "requirement met" column: the attribute has nothing to read.
  const auto hard_planning = []
  {
    auto planning = make_planning(kCommitReserve);
    auto& rz = planning.system.reserve_zone_array.front();
    rz.urcost.reset();
    rz.drcost.reset();
    return planning;
  };

  SUBCASE("single reference, up and dn")
  {
    for (const auto attr : std::to_array<std::string_view>({"up", "dn"})) {
      CAPTURE(attr);
      auto planning = hard_planning();
      add_uc(
          planning, "rz_ref", std::format("reserve_zone('rz').{} <= 50", attr));
      std::string err;
      CHECK(build_and_solve(std::move(planning), &err) == nullptr);
      CHECK(err.contains("HARD"));
      CHECK(err.contains("reserve_zone(\"rz\")"));
    }
  }
  SUBCASE("sum over all zones")
  {
    auto planning = hard_planning();
    add_uc(planning, "rz_sum", "sum(reserve_zone(all).up) <= 50");
    std::string err;
    CHECK(build_and_solve(std::move(planning), &err) == nullptr);
    CHECK(err.contains("HARD"));
  }
  SUBCASE("a priced zone keeps its requirement-met column")
  {
    auto planning = make_planning(kCommitReserve);
    add_uc(planning, "rz_ref", "reserve_zone('rz').up <= 50");
    std::string err;
    CHECK_MESSAGE(build_and_solve(std::move(planning), &err) != nullptr, err);
  }
}

TEST_CASE(  // NOLINT
    "UC catalogue — user_constraint and reservoir_discharge_limit resolve "
    "by name")
{
  auto planning = make_planning(kElectricHydro);
  auto& ucs = planning.system.user_constraint_array;
  ucs.push_back(UserConstraint {
      .uid = Uid {1},
      .name = "cap_g1",
      .expression = "generator('g1').generation <= 80",
      .rhs = 80.0,
  });
  // `user_constraint('cap_g1').rhs` reads the first constraint's `rhs`
  // field (80, which replaces the literal bound of its expression):
  // g1 ≤ 80 − 30 = 50 through a by-name reference.
  add_uc(planning,
         "by_name",
         "generator('g1').generation + 30 <= "
         "user_constraint('cap_g1').rhs");
  std::string err;
  const auto plp = build_and_solve(std::move(planning), &err);
  REQUIRE_MESSAGE(plp != nullptr, err);
  const auto g1 = eval_ref(*plp,
                           AttrRef {
                               .class_name = "generator",
                               .uid = Uid {1},
                               .attribute = "generation",
                           });
  REQUIRE(g1.has_value());
  CHECK(g1.value_or(0.0) <= 50.0 + 1e-6);
  const auto& sc = first_system(*plp).system_context();
  CHECK(sc.lookup_ampl_element_uid("user_constraint", "cap_g1").has_value());
}
