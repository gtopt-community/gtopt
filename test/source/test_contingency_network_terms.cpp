// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_contingency_network_terms.cpp
 * @brief     The post-contingency network must carry every term of the base
 *            network: zero-impedance ties, line losses, compressor load,
 *            phase shifts
 *
 * Common network: triangle b1 (l1) b2 (l2) b3 and l3 = b1-b3, 100 kV and
 * 10 ohm each, so b = 100^2 / 10 = 1000 MW/rad and power from b1 to b3
 * splits 2/3 on l3 and 1/3 on l1-l2.  One block of 1 h.
 */

#include <cstddef>
#include <filesystem>
#include <format>
#include <map>
#include <numbers>
#include <string>
#include <string_view>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{
namespace ctg_terms_test
{

struct CtgTermsCase
{
  std::string opts {};  ///< extra model options (leading comma)
  double limit {200.0};  ///< rating of the three lines, MW
  bool ref_b1 {false};  ///< reference (slack) bus b1 instead of b3
  std::string line_extra {};  ///< extra fields of every line
  std::string l3_extra {};  ///< extra fields of l3
  std::string more_lines {};
  std::string more_buses {};
  std::string generators {};
  std::string arrays {};  ///< further element arrays (leading comma)
};

std::string ctg_terms_json(const CtgTermsCase& c)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1, "demand_fail_cost": 1000,
      "contingency_rating": "normal"{0}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {{
    "name": "ctg_terms",
    "bus_array": [
      {{"uid": 1, "name": "b1"{8}}},
      {{"uid": 2, "name": "b2"}},
      {{"uid": 3, "name": "b3"{9}}}{1}
    ],
    "generator_array": [{2}],
    "demand_array": [
      {{"uid": 1, "name": "d3", "bus": "b3", "lmax": [[100]]}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l1", "bus_a": "b1", "bus_b": "b2", "voltage": 100,
        "reactance": 10, "tmax_ab": {3}, "tmax_ba": {3}{4}}},
      {{"uid": 2, "name": "l2", "bus_a": "b2", "bus_b": "b3", "voltage": 100,
        "reactance": 10, "tmax_ab": {3}, "tmax_ba": {3}{4}}},
      {{"uid": 3, "name": "l3", "bus_a": "b1", "bus_b": "b3", "voltage": 100,
        "reactance": 10, "tmax_ab": {3}, "tmax_ba": {3}{4}{5}}}{6}
    ]{7}
  }}
}})",
      c.opts,
      c.more_buses,
      c.generators,
      c.limit,
      c.line_extra,
      c.l3_extra,
      c.more_lines,
      c.arrays,
      c.ref_b1 ? R"(, "reference_theta": 0)" : "",
      c.ref_b1 ? "" : R"(, "reference_theta": 0)");
}

struct CtgTermsRun
{
  double obj {0.0};
  std::string error {};
  /// `contingency_flows`: (line, check or kind) -> post-contingency MW
  std::map<std::pair<std::string, std::string>, double> post {};
};

CtgTermsRun ctg_terms_solve(const CtgTermsCase& c)
{
  auto planning = parse_planning_json(ctg_terms_json(c));
  const auto dir = gtopt::test::unique_test_dir("ctg_terms");
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  CtgTermsRun r;
  if (auto res = plp.resolve(); !res) {
    r.error = res.error().message;
    return r;
  }
  r.obj = plp.systems().front().front().linear_interface().get_obj_value();
  if (!std::filesystem::exists(dir)) {
    return r;
  }
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    if (!e.path().filename().string().starts_with("contingency_flows_s")) {
      continue;
    }
    const auto csv = read_csv_strings_file(e.path());
    REQUIRE(csv.has_value());
    // `corrective` writes (check, post_flow), `report` (kind, flow)
    const bool corrective =
        c.opts.contains(R"("contingency_mode": "corrective")");
    const std::string_view what = corrective ? "check" : "kind";
    const std::string_view flow = corrective ? "post_flow" : "flow";
    for (std::size_t k = 0; k < csv->rows.size(); ++k) {
      r.post[{csv->at(k, "line"), csv->at(k, what)}] =
          std::stod(csv->at(k, flow));
    }
  }
  return r;
}

constexpr std::string_view ctg_terms_tie_bus = R"(,
      {"uid": 4, "name": "b4"})";

/// Zero-impedance tie `bus`-b4.
std::string ctg_terms_tie(std::string_view bus)
{
  return std::format(R"(,
      {{"uid": 4, "name": "tie", "bus_a": "{}", "bus_b": "b4",
        "voltage": 100, "reactance": 0, "tmax_ab": 1000, "tmax_ba": 1000}})",
                     bus);
}

/// g1 (10 $/MWh) at `bus`, g2 (50 $/MWh) at b3.
std::string ctg_terms_units(std::string_view bus)
{
  return std::format(R"(
      {{"uid": 1, "name": "g1", "bus": "{}", "gcost": 10, "pmax": 300}},
      {{"uid": 2, "name": "g2", "bus": "b3", "gcost": 50, "pmax": 300}})",
                     bus);
}

/// Trip of g1, covered by free up reserve on g2.
constexpr std::string_view ctg_terms_g1_trip = R"(,
    "contingency_array": [{"uid": 1, "name": "kg", "generators": ["g1"]}],
    "reserve_provision_array": [
      {"uid": 1, "name": "rp", "generator": "g2", "urmax": 300,
       "ur_provision_factor": 1}])";

/// Gas load of 60 behind an electric compressor on b3 (free gas).
constexpr std::string_view ctg_terms_motor = R"(,
    "gas_node_array": [
      {"uid": 1, "name": "S", "pmin": 40, "pmax": 40},
      {"uid": 2, "name": "T", "pmin": 50, "pmax": 50}],
    "gas_supply_array": [
      {"uid": 1, "name": "sup", "gas_node": "S", "fmax": 1000, "cost": 0}],
    "gas_demand_array": [
      {"uid": 1, "name": "city", "gas_node": "T", "load": 60,
       "fail_cost": 3000}],
    "gas_compressor_array": [
      {"uid": 1, "name": "cs", "gas_node_in": "S", "gas_node_out": "T",
       "fmax": 150, "max_ratio": 1.6, "fuel_model": "fixed_fraction",
       "fuel_fraction": 0.005, "drive": "electric", "bus": "b3",
       "motor_efficiency": 0.95, "power_max": 5}])";

}  // namespace ctg_terms_test
}  // namespace

TEST_CASE("Unit outage behind a zero-impedance tie: report")  // NOLINT
{
  using namespace ctg_terms_test;
  // g1 (cheap, 50 MW) feeds b3, g2 at the reference b1 the other 50 MW.
  // Without g1 the reference picks up the whole 100 MW: l3 = 200/3 =
  // 66.67 MW, above its 40 MW, whether g1 sits on b3 or behind a tie.
  const auto solve = [](bool tie)
  {
    return ctg_terms_solve({
        .opts = R"(, "contingency_mode": "report")",
        .limit = 40.0,
        .ref_b1 = true,
        .more_lines = tie ? ctg_terms_tie("b3") : std::string {},
        .more_buses = tie ? std::string {ctg_terms_tie_bus} : std::string {},
        .generators = std::format(R"(
      {{"uid": 1, "name": "g1", "bus": "{}", "gcost": 10, "pmax": 50}},
      {{"uid": 2, "name": "g2", "bus": "b1", "gcost": 20, "pmax": 300}})",
                                  tie ? "b4" : "b3"),
        .arrays = R"(,
    "contingency_array": [{"uid": 1, "name": "k", "generators": ["g1"]}])",
    });
  };
  for (const bool tie : {false, true}) {
    CAPTURE(tie);
    const auto r = solve(tie);
    REQUIRE(r.error.empty());
    REQUIRE(r.post.size() == 1);
    CHECK(r.post.begin()->first.first == "l3");
    CHECK(r.post.begin()->second == doctest::Approx(200.0 / 3.0));
  }
}

TEST_CASE("Unit outage behind a zero-impedance tie: corrective")  // NOLINT
{
  using namespace ctg_terms_test;
  // g1 at b1 serves the 100 MW of b3.  Right after its trip the slack b3
  // feeds its own load: no line flow is left, tie or not.
  for (const bool tie : {false, true}) {
    CAPTURE(tie);
    const auto r = ctg_terms_solve({
        .opts = R"(, "contingency_mode": "corrective",
      "contingency_corrective_minutes": 15)",
        .more_lines = tie ? ctg_terms_tie("b1") : std::string {},
        .more_buses = tie ? std::string {ctg_terms_tie_bus} : std::string {},
        .generators = ctg_terms_units(tie ? "b4" : "b1"),
        .arrays = std::string {ctg_terms_g1_trip},
    });
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(1000.0));
    for (const auto* line : {"l1", "l2", "l3"}) {
      CAPTURE(line);
      const auto it = r.post.find({line, "immediate"});
      REQUIRE(it != r.post.end());
      CHECK(it->second == doctest::Approx(0.0).epsilon(1e-6));
    }
  }
}

TEST_CASE("Corrective N-1 balances the base losses and motor load")  // NOLINT
{
  using namespace ctg_terms_test;
  // Losing l1 leaves b1-b3 on l3, well inside its 200 MW: the base
  // dispatch is secure as it is, so `corrective` must cost what `off`
  // costs, without any reserve in the case.  g1 serves the 100 MW at
  // 10 $/MWh plus the losses (about 3 MW) or the motor.
  const auto solve =
      [](std::string_view mode, std::string_view loss_mode, bool motor)
  {
    return ctg_terms_solve({
        .opts = std::format(
            R"(, "contingency_mode": "{}", "line_losses_mode": "{}")",
            mode,
            loss_mode),
        .line_extra = motor ? "" : R"(, "resistance": 5)",
        .generators = ctg_terms_units("b1"),
        .arrays = std::format(R"(,
    "contingency_array": [{{"uid": 1, "name": "k1", "lines": ["l1"]}}]{})",
                              motor ? ctg_terms_motor : ""),
    });
  };
  for (const auto* loss_mode : {"tangent_signed_flow", "piecewise"}) {
    CAPTURE(loss_mode);
    const auto off = solve("off", loss_mode, false);
    REQUIRE(off.error.empty());
    CHECK(off.obj > 1020.0);
    CHECK(off.obj < 1050.0);
    const auto corrective = solve("corrective", loss_mode, false);
    REQUIRE(corrective.error.empty());
    CHECK(corrective.obj == doctest::Approx(off.obj));
  }
  // electric compressor at b3: 60 units of gas need about 1 MW
  const auto off = solve("off", "tangent_signed_flow", true);
  REQUIRE(off.error.empty());
  CHECK(off.obj > 1005.0);
  CHECK(off.obj < 1015.0);
  const auto corrective = solve("corrective", "tangent_signed_flow", true);
  REQUIRE(corrective.error.empty());
  CHECK(corrective.obj == doctest::Approx(off.obj));
}

TEST_CASE("Corrective N-1 keeps the phase shifts after the window")  // NOLINT
{
  using namespace ctg_terms_test;
  // A shift phi = 5 deg on l3.  With g1 out, g2 serves b3 on the spot and
  // only the shift drives a loop flow x on l1 and l2 against l3:
  //   x = b (th1 - th3) / 2 and -x = b (th1 - th3 - phi)
  //   => x = b phi / 3 = 1000 x 0.0872665 / 3 = 29.0888 MW.
  constexpr double loop_mw = 1000.0 * 5.0 * std::numbers::pi / 180.0 / 3.0;
  for (const auto* shift : {R"(, "phase_shift_deg": 5)",
                            R"(, "phase_shift_mode": "controllable",
        "phase_shift_min_deg": 5, "phase_shift_max_deg": 5)"})
  {
    CAPTURE(shift);
    const auto solve = [&](double limit)
    {
      return ctg_terms_solve({
          .opts = R"(, "contingency_mode": "corrective",
      "contingency_corrective_minutes": 15)",
          .limit = limit,
          .l3_extra = shift,
          .generators = ctg_terms_units("b1"),
          .arrays = std::string {ctg_terms_g1_trip},
      });
    };
    const auto r = solve(200.0);
    REQUIRE(r.error.empty());
    CHECK(r.obj == doctest::Approx(1000.0));
    // immediate (from the base flows) and post-window flows agree
    for (const auto* check : {"immediate", "post_window"}) {
      CAPTURE(check);
      REQUIRE(r.post.contains({"l1", check}));
      REQUIRE(r.post.contains({"l3", check}));
      CHECK(r.post.at({"l1", check}) == doctest::Approx(loop_mw));
      CHECK(r.post.at({"l3", check}) == doctest::Approx(-loop_mw));
    }
  }
}

TEST_CASE("Corrective N-1 rejects a phase shift on a tie")  // NOLINT
{
  using namespace ctg_terms_test;
  // The base network holds th_b - th_a = -phi on a zero-impedance tie; the
  // post-outage network has one angle for both buses, so it would lose the
  // shift.  `report` works on flow changes, which a fixed shift leaves alone.
  const auto solve = [](std::string_view mode, std::string_view shift)
  {
    return ctg_terms_solve({
        .opts = std::format(R"(, "contingency_mode": "{}")", mode),
        .more_lines = std::format(R"(,
      {{"uid": 4, "name": "tie", "bus_a": "b1", "bus_b": "b4",
        "voltage": 100, "reactance": 0, "tmax_ab": 1000, "tmax_ba": 1000{}}})",
                                  shift),
        .more_buses = std::string {ctg_terms_tie_bus},
        .generators = ctg_terms_units("b4"),
        .arrays = std::string {ctg_terms_g1_trip},
    });
  };
  for (const auto* shift : {R"(, "phase_shift_deg": 5)",
                            R"(, "phase_shift_mode": "controllable",
        "phase_shift_min_deg": 5, "phase_shift_max_deg": 5)"})
  {
    CAPTURE(shift);
    CHECK(solve("corrective", shift).error.contains("line 'tie'"));
    CHECK(solve("report", shift).error.empty());
  }
  CHECK(solve("corrective", R"(, "phase_shift_deg": 0)").error.empty());
}
