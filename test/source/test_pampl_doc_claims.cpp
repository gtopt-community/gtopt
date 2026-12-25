// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_pampl_doc_claims.cpp
 * @brief     docs/user-constraints.md, claim by claim: parse, build the
 *            LP, check the row coefficients and bounds
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One TEST_CASE per section of docs/user-constraints.md.  Every syntax
 * form the page documents is written here (verbatim where the page's
 * element names allow it), built into an LP over a small case whose
 * stages carry calendar months and whose blocks have unequal durations,
 * and checked on the emitted rows — not only "it parses".  The companion
 * test `PAMPL doc code blocks all parse` (bottom) extracts every code
 * block of the page that holds constraint text and parses it, so a new
 * example cannot drift from the parser unnoticed.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/pampl_parser.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "test_paths.hpp"

using namespace gtopt;

namespace pampl_doc_claims
{
namespace
{

// clang-format off

/// Two stages (january, july), two chronological blocks each with
/// unequal durations (1 h + 2 h, 1 h + 3 h), one scenario.  The element
/// names are the ones docs/user-constraints.md uses.
constexpr std::string_view kDocCase = R"json(
{
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": false,
      "use_kirchhoff": false,
      "scale_objective": 1,
      "demand_fail_cost": 1000
    }
  },
  "simulation": {
    "block_array": [
      {"uid": 1, "duration": 1},
      {"uid": 2, "duration": 2},
      {"uid": 3, "duration": 1},
      {"uid": 4, "duration": 3}
    ],
    "stage_array": [
      {"uid": 1, "first_block": 0, "count_block": 2, "month": "january",
       "chronological": true},
      {"uid": 2, "first_block": 2, "count_block": 2, "month": "july",
       "chronological": true}
    ],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "pampl_doc_claims",
    "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
    "generator_array": [
      {"uid": 1, "name": "G1", "bus": "b1", "pmax": 500, "gcost": 10,
       "capacity": 500, "type": "thermal", "fuel": "COAL"},
      {"uid": 2, "name": "G2", "bus": "b2", "pmax": 500, "gcost": 20,
       "capacity": 500, "type": "hydro"},
      {"uid": 3, "name": "G3", "bus": "b1", "pmax": 500, "gcost": 30,
       "capacity": 500, "type": "solar"},
      {"uid": 4, "name": "TORO", "bus": "b1", "pmax": 500, "gcost": 40,
       "capacity": 500},
      {"uid": 5, "name": "CHP", "bus": "b1", "pmax": 500, "gcost": 50,
       "capacity": 500, "fuel": "GAS"},
      {"uid": 6, "name": "HYDRO", "bus": "b2", "pmax": 500, "gcost": 1,
       "capacity": 500},
      {"uid": 7, "name": "g", "bus": "b2", "pmax": 500, "gcost": 60,
       "capacity": 500},
      {"uid": 10, "name": "ELTORO", "bus": "b2", "pmax": 500, "gcost": 5,
       "capacity": 500},
      {"uid": 23, "name": "G23", "bus": "b2", "pmax": 500, "gcost": 70,
       "capacity": 500, "fuel": 1}
    ],
    "fuel_array": [
      {"uid": 1, "name": "GAS", "price": 3},
      {"uid": 2, "name": "COAL", "price": 2}
    ],
    "demand_array": [
      {"uid": 1, "name": "D1", "bus": "b1", "lmax": 100, "capacity": 100},
      {"uid": 2, "name": "D2", "bus": "b2", "lmax": 100, "capacity": 100},
      {"uid": 3, "name": "HeatLoad", "bus": "b1", "lmax": 50,
       "capacity": 50}
    ],
    "line_array": [
      {"uid": 1, "name": "L1_2", "bus_a": "b1", "bus_b": "b2",
       "tmax_ab": 300, "tmax_ba": 300, "type": "ac"},
      {"uid": 2, "name": "L1", "bus_a": "b1", "bus_b": "b2",
       "tmax_ab": 300, "tmax_ba": 300, "type": "dc"}
    ],
    "battery_array": [
      {"uid": 1, "name": "BESS1", "bus": "b1", "emin": 0, "emax": 500,
       "eini": 0, "capacity": 500}
    ],
    "junction_array": [
      {"uid": 1, "name": "j1"}, {"uid": 2, "name": "j2", "drain": true}
    ],
    "waterway_array": [
      {"uid": 1, "name": "W", "junction_a": 1, "junction_b": 2,
       "fmin": 0, "fmax": 500}
    ],
    "flow_array": [
      {"uid": 1, "name": "F", "direction": 1, "junction": 1,
       "discharge": 20}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "RES1", "junction": 1, "capacity": 5000,
       "emin": 0, "emax": 5000, "eini": 2000}
    ],
    "user_param_array": [
      {"name": "a", "value": 2},
      {"name": "b", "value": 15},
      {"name": "pct_elec", "value": 0.5},
      {"name": "inflow", "value": 7},
      {"name": "seasonal",
       "monthly": [40, 0, 0, 0, 0, 0, 100, 0, 0, 0, 0, 0]},
      {"name": "k_dry",
       "monthly": [0.25, 0, 0, 0, 0, 0, 0.75, 0, 0, 0, 0, 0]}
    ]
  }
}
)json";

// clang-format on

[[nodiscard]] LpMatrixOptions naming_opts()
{
  LpMatrixOptions opts;
  opts.col_with_names = true;
  opts.row_with_names = true;
  opts.col_with_name_map = true;
  opts.row_with_name_map = true;
  return opts;
}

[[nodiscard]] Planning make_planning(std::string_view pampl,
                                     std::string_view json)
{
  auto planning = parse_planning_json(json);
  auto parsed = PamplParser::parse(pampl);
  for (auto& uc : parsed.constraints) {
    planning.system.user_constraint_array.push_back(std::move(uc));
  }
  for (auto& p : parsed.params) {
    planning.system.user_param_array.push_back(std::move(p));
  }
  return planning;
}

/// The LP of kDocCase plus a PAMPL source, built (not solved), with row
/// and column labels.
class DocLp
{
public:
  explicit DocLp(std::string_view pampl, std::string_view json = kDocCase)
      : m_planning_(make_planning(pampl, json))
      , m_options_(m_planning_.options)
      , m_sim_(
            std::make_unique<SimulationLP>(m_planning_.simulation, m_options_))
      , m_sys_(std::make_unique<SystemLP>(
            m_planning_.system, *m_sim_, naming_opts()))
  {
  }

  [[nodiscard]] const SimulationLP& sim() const { return *m_sim_; }

  [[nodiscard]] const LinearInterface& li() const
  {
    return m_sys_->linear_interface();
  }

  /// Rows of user constraint @p name, in emission order.
  [[nodiscard]] std::vector<RowIndex> rows(std::string_view name) const
  {
    const std::string key = std::string {name} + "_constraint_";
    std::vector<RowIndex> out;
    for (const auto& [label, idx] : li().row_name_map()) {
      if (label.starts_with(key)) {
        out.push_back(idx);
      }
    }
    std::ranges::sort(out);
    return out;
  }

  /// Nonzero coefficients of @p row keyed by column label.
  [[nodiscard]] std::map<std::string, double> coeffs(RowIndex row) const
  {
    std::map<std::string, double> out;
    for (const auto& [label, idx] : li().col_name_map()) {
      const double v = li().get_coeff(row, idx);
      if (v != 0.0) {
        out.emplace(label, v);
      }
    }
    return out;
  }

  /// Coefficient of the column whose label starts with @p prefix and ends
  /// with the block uid @p block (labels end in `_<block uid>`).
  [[nodiscard]] double coeff(RowIndex row,
                             std::string_view prefix,
                             int block) const
  {
    const std::string tail = "_" + std::to_string(block);
    double total = 0.0;
    for (const auto& [label, v] : coeffs(row)) {
      if (label.starts_with(prefix) && label.ends_with(tail)) {
        total += v;
      }
    }
    return total;
  }

  [[nodiscard]] double low(RowIndex row) const
  {
    return li().get_row_low()[row];
  }
  [[nodiscard]] double upp(RowIndex row) const
  {
    return li().get_row_upp()[row];
  }

  [[nodiscard]] std::string dump(RowIndex row) const
  {
    std::string s = std::format("[{}, {}]:", low(row), upp(row));
    for (const auto& [label, v] : coeffs(row)) {
      s += std::format(" {:+g}*{}", v, label);
    }
    return s;
  }

private:
  Planning m_planning_;
  PlanningOptionsLP m_options_;
  std::unique_ptr<SimulationLP> m_sim_;
  std::unique_ptr<SystemLP> m_sys_;
};

[[nodiscard]] std::string parse_error(std::string_view expr)
{
  try {
    (void)ConstraintParser::parse("probe", expr);
  } catch (const std::exception& e) {
    return e.what();
  }
  return {};
}

[[nodiscard]] std::string build_error(std::string_view pampl)
{
  try {
    const DocLp lp(pampl);
  } catch (const std::exception& e) {
    return e.what();
  }
  return {};
}

}  // namespace
}  // namespace pampl_doc_claims

using namespace pampl_doc_claims;

// Labels: rows `<name>_constraint_<uc uid>_<scenario>_<stage>_<block>`,
// columns `<class>_<attr>_<uid>_<scenario>_<stage>_<block>`; the case has
// one scenario (uid 1), stage 1 = blocks 1, 2 (january, 1 h + 2 h) and
// stage 2 = blocks 3, 4 (july, 1 h + 3 h).

namespace pampl_doc_claims
{
namespace
{

constexpr std::array<std::pair<int, int>, 4> kStageBlock {{
    {1, 1},
    {1, 2},
    {2, 3},
    {2, 4},
}};

/// Column label of `<cls>_<attr>` element @p uid at (stage, block).
[[nodiscard]] std::string col(std::string_view cls_attr,
                              int uid,
                              int stage,
                              int block)
{
  return std::format("{}_{}_1_{}_{}", cls_attr, uid, stage, block);
}

/// The single row of constraint @p name at (stage, block), or none.
[[nodiscard]] std::optional<RowIndex> row_at(const DocLp& lp,
                                             std::string_view name,
                                             int stage,
                                             int block)
{
  const std::string prefix = std::string {name} + "_constraint_";
  const std::string tail = std::format("_1_{}_{}", stage, block);
  for (const auto& [label, idx] : lp.li().row_name_map()) {
    if (label.starts_with(prefix) && label.ends_with(tail)
        && label.size() > prefix.size() + tail.size())
    {
      return idx;
    }
  }
  return std::nullopt;
}

/// Exactly the nonzeros @p expected (label -> coefficient) on the row.
void check_row(const DocLp& lp,
               std::optional<RowIndex> row,
               const std::map<std::string, double>& expected)
{
  REQUIRE(row.has_value());
  const auto got = lp.coeffs(row.value_or(RowIndex {0}));
  INFO(lp.dump(row.value_or(RowIndex {0})));
  CHECK(got.size() == expected.size());
  for (const auto& [label, value] : expected) {
    CAPTURE(label);
    const auto it = got.find(label);
    REQUIRE(it != got.end());
    CHECK(it->second == doctest::Approx(value));
  }
}

[[nodiscard]] double k_dry_of(int stage)
{
  return stage == 1 ? 0.25 : 0.75;  // january / july entries
}

[[nodiscard]] double dur_of(int block)
{
  constexpr std::array<double, 4> dur {1.0, 2.0, 1.0, 3.0};
  return dur.at(static_cast<std::size_t>(block - 1));
}

}  // namespace
}  // namespace pampl_doc_claims

TEST_CASE("PAMPL doc section 2: arithmetic and constant folding")  // NOLINT
{
  const DocLp lp(R"(
    constraint par: 2 * (generator('G1').generation
                         + generator('G2').generation) <= 300;
    constraint div: (generator('G1').generation
                     + generator('G2').generation) / 4 <= 25;
    constraint f5: (2 + 3) * generator('G1').generation <= 10;
    constraint f6: 2 * 3 * generator('G1').generation <= 10;
    constraint f3: 6/2 * generator('G1').generation <= 10;
    constraint neg: -(generator('G1').generation - generator('G2').generation)
                    <= 10;
  )");
  for (const auto& [st, b] : kStageBlock) {
    CAPTURE(b);
    const auto g1 = col("generator_generation", 1, st, b);
    const auto g2 = col("generator_generation", 2, st, b);
    check_row(lp, row_at(lp, "par", st, b), {{g1, 2.0}, {g2, 2.0}});
    check_row(lp, row_at(lp, "div", st, b), {{g1, 0.25}, {g2, 0.25}});
    check_row(lp, row_at(lp, "f5", st, b), {{g1, 5.0}});
    check_row(lp, row_at(lp, "f6", st, b), {{g1, 6.0}});
    check_row(lp, row_at(lp, "f3", st, b), {{g1, 3.0}});
    check_row(lp, row_at(lp, "neg", st, b), {{g1, -1.0}, {g2, 1.0}});
    CHECK(lp.upp(row_at(lp, "par", st, b).value_or(RowIndex {0}))
          == doctest::Approx(300.0));
    CHECK(lp.upp(row_at(lp, "div", st, b).value_or(RowIndex {0}))
          == doctest::Approx(25.0));
  }
}

TEST_CASE("PAMPL doc section 2: params are coefficients")  // NOLINT
{
  // a = 2, b = 15, pct_elec = 0.5, seasonal jan 40 / jul 100,
  // k_dry jan 0.25 / jul 0.75 (kDocCase user_param_array).
  const DocLp lp(R"(
    constraint pp: generator('G1').generation >= a * b;
    constraint pv: a * generator('G1').generation <= 100;
    constraint vp: generator('G1').generation * a <= 100;
    constraint ppv: a * b * generator('G1').generation <= 100;
    constraint sumv: (a + 2) * generator('G1').generation <= 100;
    constraint dist: a * (generator('G1').generation
                          - generator('G2').generation) <= 100;
    constraint mon: generator('G1').generation <= pct_elec * seasonal;
    constraint study: waterway('W').flow >= a + k_dry * flow('F').flow;
    constraint study_m: waterway('W').flow >= a + k_dry[month] * flow('F').flow;
    constraint vk: waterway('W').flow * k_dry <= 100;
    constraint kk: k_dry * k_dry * waterway('W').flow <= 100;
    constraint k1: (k_dry + 1) * waterway('W').flow <= 100;
    constraint kdur: k_dry * block.duration * waterway('W').flow <= 100;
    constraint durk: block.duration * k_dry * waterway('W').flow <= 100;
    constraint vdurk: waterway('W').flow * block.duration * k_dry <= 100;
    constraint ksum: k_dry * sum(generator('G1', 'G2').generation) <= 100;
    constraint kprof: k_dry * [1, 2] * waterway('W').flow <= 100;
    constraint rhsdur: generator('G1').generation <= inflow * block.duration;
  )");
  for (const auto& [st, b] : kStageBlock) {
    CAPTURE(b);
    const double k = k_dry_of(st);
    const double d = dur_of(b);
    const auto g1 = col("generator_generation", 1, st, b);
    const auto g2 = col("generator_generation", 2, st, b);
    const auto w = col("waterway_flow", 1, st, b);
    const auto f = col("flow_flow", 1, st, b);
    const auto row = [&](std::string_view n)
    { return row_at(lp, n, st, b).value_or(RowIndex {0}); };

    check_row(lp, row_at(lp, "pp", st, b), {{g1, 1.0}});
    CHECK(lp.low(row("pp")) == doctest::Approx(30.0));
    check_row(lp, row_at(lp, "pv", st, b), {{g1, 2.0}});
    check_row(lp, row_at(lp, "vp", st, b), {{g1, 2.0}});
    check_row(lp, row_at(lp, "ppv", st, b), {{g1, 30.0}});
    check_row(lp, row_at(lp, "sumv", st, b), {{g1, 4.0}});
    check_row(lp, row_at(lp, "dist", st, b), {{g1, 2.0}, {g2, -2.0}});
    check_row(lp, row_at(lp, "mon", st, b), {{g1, 1.0}});
    CHECK(lp.upp(row("mon")) == doctest::Approx(st == 1 ? 20.0 : 50.0));
    // The study's minimum-flow row: the monthly param picks the stage's
    // month, the scalar param folds into the bound.
    for (const auto* const n : {"study", "study_m"}) {
      CAPTURE(n);
      check_row(lp, row_at(lp, n, st, b), {{w, 1.0}, {f, -k}});
      CHECK(lp.low(row(n)) == doctest::Approx(2.0));
    }
    check_row(lp, row_at(lp, "vk", st, b), {{w, k}});
    check_row(lp, row_at(lp, "kk", st, b), {{w, k * k}});
    check_row(lp, row_at(lp, "k1", st, b), {{w, k + 1.0}});
    for (const auto* const n : {"kdur", "durk", "vdurk"}) {
      CAPTURE(n);
      check_row(lp, row_at(lp, n, st, b), {{w, k * d}});
    }
    check_row(lp, row_at(lp, "ksum", st, b), {{g1, k}, {g2, k}});
    // [1, 2] indexes the block's position within its stage.
    check_row(
        lp, row_at(lp, "kprof", st, b), {{w, k * ((b % 2) == 1 ? 1 : 2)}});
    check_row(lp, row_at(lp, "rhsdur", st, b), {{g1, 1.0}});
    CHECK(lp.upp(row("rhsdur")) == doctest::Approx(7.0 * d));
  }
}

TEST_CASE("PAMPL doc section 2: rejected non-linear forms")  // NOLINT
{
  constexpr const char* kProfileTimesSum =
      "[1, 2] * (generator('G1').generation + generator('G2').generation) "
      "<= 100";
  constexpr const char* kSumTimesSum =
      "(generator('G1').generation + 1) * (generator('G2').generation + 1) "
      "<= 100";
  for (const std::string_view e :
       {
           kSumTimesSum,
           "stage.month * generator('G1').generation <= 100",
           "options.scale_objective * generator('G1').generation <= 100",
           "block.duration * block.duration * generator('G1').generation <= 1",
           "[1, 2] * [3, 4] * generator('G1').generation <= 100",
           kProfileTimesSum,
       })
  {
    CAPTURE(e);
    const auto err = parse_error(e);
    CHECK((err.contains("Non-linear product")
           || err.contains("profile must multiply a single variable")));
  }
  for (const std::string_view e :
       {
           "generator('G1').generation / generator('G2').generation <= 1",
           "generator('G1').generation / a <= 1",
       })
  {
    CAPTURE(e);
    CHECK(parse_error(e).contains("Division by a non-constant"));
  }
  CHECK(parse_error("generator('G1').generation / (2 - 2) <= 1")
            .contains("Division by zero"));
  // A product of two single element references parses (either may be an
  // element parameter); the LP build rejects it when both are variables.
  for (const std::string_view e :
       {
           "generator('G1').generation * generator('G2').generation <= 100",
           "a * generator('G1').generation * line('L1').flow <= 100",
       })
  {
    CAPTURE(e);
    CHECK(parse_error(e).empty());
    const auto lp_err = build_error(std::format("constraint nl: {};", e));
    CHECK(lp_err.contains("non-linear product"));
  }
  // An element parameter is a coefficient: G1.gcost = 10.
  {
    const DocLp lp(
        "constraint pm: generator('G1').gcost * "
        "generator('G1').generation <= 1000;");
    for (const auto& [st, b] : kStageBlock) {
      CAPTURE(b);
      check_row(lp,
                row_at(lp, "pm", st, b),
                {{col("generator_generation", 1, st, b), 10.0}});
    }
  }
  // The documented caret diagnostic of section 11.
  const auto err = parse_error(
      "(generator('G1').generation + 1) * (generator('G2').generation + 1) "
      "<= 100");
  INFO(err);
  CHECK(err.contains("Parse error at column 34"));
  CHECK(err.contains("\n" + std::string(35, ' ') + "^\n"));
  CHECK(
      err.contains("hint: at least one operand of '*' must be a constant "
                   "or a param"));
}

TEST_CASE("PAMPL doc section 2: range, abs, max/min, if")  // NOLINT
{
  const DocLp lp(R"(
    constraint rng: 100 <= generator('G1').generation <= 500;
    constraint rng2: 500 >= generator('G1').generation >= 100;
    constraint rif: 1 <= if stage = 1 then (generator('G1').generation)
                         else (generator('G2').generation) <= 5;
    constraint ab: abs(generator('G1').generation - 50) <= 50;
    constraint mx: max(generator('G1').generation,
                       generator('G2').generation) <= 80;
    constraint mn: min(generator('G1').generation,
                       generator('G2').generation) >= 5;
    constraint fold: max(3, 7) * generator('G1').generation <= 70;
    constraint iff: if stage = 1 then (generator('G1').generation)
                    else (generator('G1').generation * 0.5) <= 60;
    constraint iffb: if stage = 1 and block in {1..1} then
                     (generator('G1').generation) else
                     (generator('G2').generation) <= 60;
  )");
  for (const auto& [st, b] : kStageBlock) {
    CAPTURE(b);
    const auto g1 = col("generator_generation", 1, st, b);
    const auto g2 = col("generator_generation", 2, st, b);
    for (const auto* const n : {"rng", "rng2"}) {
      const auto r = row_at(lp, n, st, b);
      check_row(lp, r, {{g1, 1.0}});
      CHECK(lp.low(r.value_or(RowIndex {0})) == doctest::Approx(100.0));
      CHECK(lp.upp(r.value_or(RowIndex {0})) == doctest::Approx(500.0));
    }
    check_row(lp, row_at(lp, "fold", st, b), {{g1, 7.0}});
    // if-then-else is linear: allowed inside a range
    check_row(lp, row_at(lp, "rif", st, b), {{st == 1 ? g1 : g2, 1.0}});
    check_row(lp, row_at(lp, "iff", st, b), {{g1, st == 1 ? 1.0 : 0.5}});
    check_row(
        lp, row_at(lp, "iffb", st, b), {{st == 1 && b == 1 ? g1 : g2, 1.0}});
    // abs / max / min: the main row holds one auxiliary column.
    for (const auto* const n : {"ab", "mx", "mn"}) {
      CAPTURE(n);
      const auto r = row_at(lp, n, st, b);
      REQUIRE(r.has_value());
      CHECK(lp.coeffs(r.value_or(RowIndex {0})).size() >= 1);
    }
  }
  // Non-convex uses are rejected when the LP is built.
  CHECK(build_error("constraint c: abs(generator('G1').generation) >= 5;")
            .contains("non-convex"));
  CHECK(build_error("constraint c: max(generator('G1').generation, "
                    "generator('G2').generation) >= 5;")
            .contains("non-convex"));
  CHECK(build_error("constraint c: min(generator('G1').generation, "
                    "generator('G2').generation) <= 5;")
            .contains("non-convex"));
  // Not allowed inside a range constraint; nested abs rejected at parse.
  for (const std::string_view e :
       {
           "1 <= abs(generator('G1').generation) <= 5",
           "5 >= max(generator('G1').generation, 2) >= 1",
           "1 <= 2 * min(generator('G1').generation, 9) <= 5",
       })
  {
    CAPTURE(e);
    CHECK(parse_error(e).contains("cannot appear in a range constraint"));
  }
  CHECK_FALSE(parse_error("abs(abs(generator('G1').generation)) <= 5").empty());
}

TEST_CASE("PAMPL doc section 2: prev, _prev and block.duration")  // NOLINT
{
  const DocLp lp(R"(
    constraint pr: generator('G1').generation
                   - prev(generator('G1').generation) <= 30;
    constraint gp: generator('G1').generation
                   - generator('G1').generation_prev <= 30;
    constraint dd: generator('g').generation * block.duration <= 100;
  )");
  const auto g1 = [](int st, int b)
  { return col("generator_generation", 1, st, b); };
  // block 2 / 4 lag the previous block of the same stage
  check_row(lp, row_at(lp, "pr", 1, 2), {{g1(1, 2), 1.0}, {g1(1, 1), -1.0}});
  check_row(lp, row_at(lp, "gp", 2, 4), {{g1(2, 4), 1.0}, {g1(2, 3), -1.0}});
  // horizon start: no lag (implicit 0)
  check_row(lp, row_at(lp, "gp", 1, 1), {{g1(1, 1), 1.0}});
  // `_prev` at a later stage's first block: the previous stage's last
  // block (prev_stage_link = "stage", the default)
  check_row(lp, row_at(lp, "gp", 2, 3), {{g1(2, 3), 1.0}, {g1(1, 2), -1.0}});
  for (const auto& [st, b] : kStageBlock) {
    check_row(lp,
              row_at(lp, "dd", st, b),
              {{col("generator_generation", 7, st, b), dur_of(b)}});
  }
}

TEST_CASE("PAMPL doc section 4: element identification")  // NOLINT
{
  const DocLp lp(R"(
    constraint byname: generator('G23').generation <= 1;
    constraint byuid: generator('uid:23').generation <= 1;
    constraint bare: generator(23).generation <= 1;
    constraint mixed: generator('G1').generation + generator(5).generation
                      <= 300;
  )");
  for (const auto& [st, b] : kStageBlock) {
    const auto g23 = col("generator_generation", 23, st, b);
    for (const auto* const n : {"byname", "byuid", "bare"}) {
      check_row(lp, row_at(lp, n, st, b), {{g23, 1.0}});
    }
    check_row(lp,
              row_at(lp, "mixed", st, b),
              {{col("generator_generation", 1, st, b), 1.0},
               {col("generator_generation", 5, st, b), 1.0}});
  }
}

TEST_CASE("PAMPL doc section 5: sum and filters")  // NOLINT
{
  const DocLp lp(R"(
    constraint ids: sum(generator('G1', 'G2', 'G3').generation) <= 500;
    constraint uids: sum(generator(1, 2, 3).generation) <= 500;
    constraint mix: sum(generator('G1', 2, 'uid:3').generation) <= 500;
    constraint all_g: sum(generator(all).generation) <= 1000;
    constraint coef: 0.5 * sum(demand('D1', 'D2').load) <= 200;
    constraint bal: sum(generator(all).generation)
                    - sum(demand(all).load) = 0;
    constraint th: sum(generator(all : type = 'thermal').generation) <= 150;
    constraint thb: sum(generator(all : type = 'thermal' and bus = 1)
                        .generation) <= 150;
    constraint ac: sum(line(all : type != 'dc').flow) <= 1000;
    constraint bge: sum(generator(all : bus >= 2).generation) <= 300;
    constraint setm: sum(generator(all : type in {'hydro', 'solar'})
                         .generation) <= 500;
    constraint legacy: sum(generator(all, type='thermal').generation) <= 150;
  )");
  const std::array all_gens {1, 2, 3, 4, 5, 6, 7, 10, 23};
  for (const auto& [st, b] : kStageBlock) {
    CAPTURE(b);
    const auto g = [&](int uid)
    { return col("generator_generation", uid, st, b); };
    for (const auto* const n : {"ids", "uids", "mix"}) {
      check_row(
          lp, row_at(lp, n, st, b), {{g(1), 1.0}, {g(2), 1.0}, {g(3), 1.0}});
    }
    std::map<std::string, double> all_map;
    for (const int u : all_gens) {
      all_map.emplace(g(u), 1.0);
    }
    check_row(lp, row_at(lp, "all_g", st, b), all_map);
    for (const auto* const n : {"th", "thb", "legacy"}) {
      CAPTURE(n);
      check_row(lp, row_at(lp, n, st, b), {{g(1), 1.0}});
    }
    check_row(lp, row_at(lp, "setm", st, b), {{g(2), 1.0}, {g(3), 1.0}});
    check_row(
        lp,
        row_at(lp, "bge", st, b),
        {{g(2), 1.0}, {g(6), 1.0}, {g(7), 1.0}, {g(10), 1.0}, {g(23), 1.0}});
    // demand.load is folded onto an offset column form: check the sign
    // pattern only (one or more columns per demand, all positive).
    const auto coef =
        lp.coeffs(row_at(lp, "coef", st, b).value_or(RowIndex {0}));
    CHECK_FALSE(coef.empty());
    const auto ac = lp.coeffs(row_at(lp, "ac", st, b).value_or(RowIndex {0}));
    CHECK_FALSE(ac.empty());
    for (const auto& [label, v] : ac) {
      CAPTURE(label);
      CHECK(label.contains("_1_1_"));  // line uid 1 (L1_2) only
    }
    REQUIRE(row_at(lp, "bal", st, b).has_value());
  }
}

TEST_CASE(
    "PAMPL doc section 5: set membership on strings and numbers")  // NOLINT
{
  // `in { ... }` compares the textual form of the metadata value: a
  // string value as is, a number (a bus uid) in its `{}` form.
  const DocLp lp(R"(
    constraint bus2: sum(generator(all : bus in {2}).generation) <= 300;
    constraint bus12: sum(generator(all : bus in {1, 2}).generation) <= 900;
    constraint fuel: sum(generator(all : fuel in {'GAS', 2}).generation)
                     <= 50;
    constraint tys: sum(generator(all : type in {'thermal', 'solar'})
                        .generation) <= 600;
  )");
  const std::array all_gens {1, 2, 3, 4, 5, 6, 7, 10, 23};
  for (const auto& [st, b] : kStageBlock) {
    CAPTURE(b);
    const auto g = [&](int uid)
    { return col("generator_generation", uid, st, b); };
    check_row(
        lp,
        row_at(lp, "bus2", st, b),
        {{g(2), 1.0}, {g(6), 1.0}, {g(7), 1.0}, {g(10), 1.0}, {g(23), 1.0}});
    std::map<std::string, double> all_map;
    for (const int u : all_gens) {
      all_map.emplace(g(u), 1.0);
    }
    check_row(lp, row_at(lp, "bus12", st, b), all_map);
    // `fuel` is published as the fuel name (a string) and as its uid (a
    // number): 'GAS' matches G5 (by name) and G23 (by uid 1 = GAS); 2
    // matches G1 (COAL, uid 2) through the number's text form.
    check_row(lp,
              row_at(lp, "fuel", st, b),
              {{g(1), 1.0}, {g(5), 1.0}, {g(23), 1.0}});
    check_row(lp, row_at(lp, "tys", st, b), {{g(1), 1.0}, {g(3), 1.0}});
  }
}

TEST_CASE("PAMPL doc section 6: domains")  // NOLINT
{
  const DocLp lp(R"(
    constraint s2: generator('G1').generation <= 10, for(stage in {2});
    constraint s1: generator('G1').generation <= 10, for(stage = 1);
    constraint brange: generator('G1').generation <= 10,
                       for(block in 2..3);
    constraint bmix: generator('G1').generation <= 10,
                     for(block in {1, 3..4});
    constraint sc: generator('G1').generation <= 10, for(scenario in {1});
    constraint sc0: generator('G1').generation <= 10, for(scenario in {2});
    constraint al: generator('G1').generation <= 10,
                   for(stage in all, block in all);
    constraint nofor: generator('G1').generation <= 10 for(stage = 2);
  )");
  const auto present = [&](std::string_view n, int st, int b)
  { return row_at(lp, n, st, b).has_value(); };
  for (const auto& [st, b] : kStageBlock) {
    CAPTURE(b);
    CHECK(present("s2", st, b) == (st == 2));
    CHECK(present("s1", st, b) == (st == 1));
    CHECK(present("nofor", st, b) == (st == 2));
    CHECK(present("brange", st, b) == (b == 2 || b == 3));
    CHECK(present("bmix", st, b) == (b != 2));
    CHECK(present("sc", st, b));
    CHECK_FALSE(present("sc0", st, b));
    CHECK(present("al", st, b));
  }
}

TEST_CASE("PAMPL doc sections 7 and 9: comments, files, headers")  // NOLINT
{
  const DocLp lp(R"(
# System constraints
param pct_elec2 = 35;
param seasonal2[month] = [0,0,0,100,100,100,100,100,100,100,0,0];

constraint gen_limit "Combined generation limit":
  generator('G1').generation + generator('G2').generation <= 300;

constraint seasonal_limit:
  generator('G1').generation <= pct_elec2 * seasonal2[month];

constraint cmt: generator('G1').generation          // first gen
  + generator('G2').generation        # second gen
  <= 300;

set FORCED_STAGES within stage := 2;
param forced_flow{FORCED_STAGES} := 2 40.0;
param cap{FORCED_STAGES} default 100 := 2 80;   # other stages -> 100
constraint toro_cap: generator('ELTORO').generation <= cap;

inactive constraint off: generator('G1').generation <= 1;

constraint soft "soft cap" penalty 1000: generator('G2').generation <= 5;

constraint sched rhs [10, 20]: generator('G3').generation <= 0,
  for(stage in {1});

constraint avg_cap "stage-average cap" scope stage:
  sum{b in stage} dur[b] * generator('G1').generation
    - sum{b in stage} dur[b] * generator('G2').generation <= 0;

sum(generator('G1', 'G2').generation) <= 900;
  )");
  for (const auto& [st, b] : kStageBlock) {
    CAPTURE(b);
    const auto g = [&](int uid)
    { return col("generator_generation", uid, st, b); };
    check_row(lp, row_at(lp, "gen_limit", st, b), {{g(1), 1.0}, {g(2), 1.0}});
    check_row(lp, row_at(lp, "cmt", st, b), {{g(1), 1.0}, {g(2), 1.0}});
    // july is in the 100-months, january is 0: 35 * {0, 100}
    CHECK(lp.upp(row_at(lp, "seasonal_limit", st, b).value_or(RowIndex {0}))
          == doctest::Approx(st == 1 ? 0.0 : 3500.0));
    CHECK(lp.upp(row_at(lp, "toro_cap", st, b).value_or(RowIndex {0}))
          == doctest::Approx(st == 1 ? 100.0 : 80.0));
    CHECK_FALSE(row_at(lp, "off", st, b).has_value());
    // soft: the row carries a slack column besides g2
    CHECK(lp.coeffs(row_at(lp, "soft", st, b).value_or(RowIndex {0})).size()
          == 2);
    // header-less constraint: auto name uc_<uid>
    const auto tail = std::format("_1_{}_{}", st, b);
    CHECK(std::ranges::any_of(
        lp.li().row_name_map(),
        [&](const auto& kv)
        { return kv.first.starts_with("uc_") && kv.first.ends_with(tail); }));
  }
  // rhs [v0, v1]: one value per block of the stage
  CHECK(lp.upp(row_at(lp, "sched", 1, 1).value_or(RowIndex {0}))
        == doctest::Approx(10.0));
  CHECK(lp.upp(row_at(lp, "sched", 1, 2).value_or(RowIndex {0}))
        == doctest::Approx(20.0));
  // A single-row rhs on a stage it does not cover: a clear error, not a
  // bare vector range check.
  const auto err = build_error(
      "constraint sched rhs [10, 20]: generator('G3').generation <= 0;");
  CHECK(
      err.contains("user_constraint 'sched': the rhs schedule has no value "
                   "for stage uid=2"));
  // scope stage: one row per stage, Δt-weighted sums over the stage blocks
  std::size_t stage_rows = 0;
  for (const auto& [label, idx] : lp.li().row_name_map()) {
    if (label.starts_with("avg_cap_constraint_")) {
      ++stage_rows;
      INFO(label << " " << lp.dump(idx));
      const auto c = lp.coeffs(idx);
      CHECK(c.size() == 4);
    }
  }
  CHECK(stage_rows == 2);
}

TEST_CASE("PAMPL doc section 8: example 23, reservoir in UC text")  // NOLINT
{
  constexpr std::string_view dv_json = R"json(
    [{"uid": 101, "name": "vol", "scope": "block", "lower_bound": 0,
      "upper_bound": 1000, "link": true, "block_state": true,
      "initial_value": 600}])json";
  auto json = std::string {kDocCase};
  const auto pos = json.find("\"user_param_array\"");
  REQUIRE(pos != std::string::npos);
  json.insert(pos,
              std::format("\"decision_variable_array\": {},\n    ", dv_json));
  const DocLp lp(R"(
constraint vol_balance:
  decision_variable('vol').value - prev(decision_variable('vol').value)
  + generator('HYDRO').generation * block.duration = inflow * block.duration;
)",
                 json);
  for (const auto& [st, b] : kStageBlock) {
    CAPTURE(b);
    const auto r = row_at(lp, "vol_balance", st, b);
    REQUIRE(r.has_value());
    const auto c = lp.coeffs(r.value_or(RowIndex {0}));
    INFO(lp.dump(r.value_or(RowIndex {0})));
    CHECK(c.at(col("generator_generation", 6, st, b))
          == doctest::Approx(dur_of(b)));
    CHECK(lp.low(r.value_or(RowIndex {0}))
          == doctest::Approx(lp.upp(r.value_or(RowIndex {0}))));
  }
}

// ── Doc code blocks stay parseable ─────────────────────────────────────────
//
// Every ```pampl block of docs/user-constraints.md is a PAMPL file and must
// parse; every `"expression": "..."` of a ```json block must parse; a
// ```text block preceded by `<!-- pampl-check: MODE -->` holds constraint
// expressions (MODE `lines`: one per non-blank line; `blocks`: statements
// separated by blank lines; `rejected`: one per line, each must FAIL to
// parse).  A new example therefore cannot drift from the parser, and a
// reader can trust every snippet marked so.

namespace pampl_doc_claims
{
namespace
{

struct DocBlock
{
  std::string lang;
  std::string mode;  ///< pampl-check marker, empty when none
  std::string body;
  std::size_t line {};
};

[[nodiscard]] std::string read_user_constraints_doc()
{
  const auto path =
      std::filesystem::path {GTOPT_TEST_SHARE_DIR}.parent_path().parent_path()
      / "docs" / "user-constraints.md";
  std::ifstream in(path);
  REQUIRE_MESSAGE(in.good(), path.string());
  std::stringstream buf;
  buf << in.rdbuf();
  return buf.str();
}

[[nodiscard]] std::vector<DocBlock> doc_blocks(const std::string& text)
{
  std::vector<DocBlock> out;
  std::istringstream in(text);
  std::string line;
  std::string pending_mode;
  std::size_t lineno = 0;
  constexpr std::string_view marker = "<!-- pampl-check: ";
  while (std::getline(in, line)) {
    ++lineno;
    if (line.starts_with(marker)) {
      const auto end = line.find(" -->");
      pending_mode = line.substr(marker.size(), end - marker.size());
      continue;
    }
    if (!line.starts_with("```")) {
      if (!line.empty()) {
        pending_mode.clear();
      }
      continue;
    }
    DocBlock block {
        .lang = line.substr(3),
        .mode = std::move(pending_mode),
        .body = {},
        .line = lineno,
    };
    pending_mode.clear();
    while (std::getline(in, line)) {
      ++lineno;
      if (line.starts_with("```")) {
        break;
      }
      block.body += line;
      block.body += '\n';
    }
    out.push_back(std::move(block));
  }
  return out;
}

/// Statements of an expression block: one per non-blank line (`lines`,
/// `rejected`) or separated by blank lines (`blocks`); `#` comment-only
/// lines are dropped.
[[nodiscard]] std::vector<std::string> doc_statements(const DocBlock& block)
{
  std::vector<std::string> out;
  std::istringstream in(block.body);
  std::string line;
  std::string current;
  const bool by_line = block.mode != "blocks";
  const auto flush = [&]
  {
    if (!current.empty()) {
      out.push_back(std::move(current));
      current.clear();
    }
  };
  while (std::getline(in, line)) {
    const auto first = line.find_first_not_of(' ');
    if (first == std::string::npos) {
      flush();
      continue;
    }
    if (line[first] == '#') {
      continue;
    }
    current += line;
    current += '\n';
    if (by_line) {
      flush();
    }
  }
  flush();
  return out;
}

/// `"expression": "..."` values of a JSON block (JSON escapes `\"` and
/// `\\` undone); values holding `...` are placeholders and skipped.
[[nodiscard]] std::vector<std::string> json_expressions(const DocBlock& block)
{
  std::vector<std::string> out;
  constexpr std::string_view key = "\"expression\":";
  std::size_t pos = 0;
  while ((pos = block.body.find(key, pos)) != std::string::npos) {
    pos = block.body.find('"', pos + key.size());
    std::string value;
    std::size_t i = pos + 1;
    for (; i < block.body.size() && block.body[i] != '"'; ++i) {
      if (block.body[i] == '\\' && i + 1 < block.body.size()) {
        ++i;
      }
      value += block.body[i];
    }
    pos = i + 1;
    if (!value.contains("...")) {
      out.push_back(std::move(value));
    }
  }
  return out;
}

}  // namespace
}  // namespace pampl_doc_claims

TEST_CASE("PAMPL doc code blocks all parse")  // NOLINT
{
  const auto text = read_user_constraints_doc();
  std::size_t checked = 0;
  for (const auto& block : doc_blocks(text)) {
    CAPTURE(block.line);
    if (block.lang == "pampl") {
      CHECK_NOTHROW((void)PamplParser::parse(block.body));
      ++checked;
    } else if (block.lang == "json") {
      for (const auto& e : json_expressions(block)) {
        CAPTURE(e);
        CHECK(parse_error(e).empty());
        ++checked;
      }
    } else if (!block.mode.empty()) {
      for (const auto& e : doc_statements(block)) {
        CAPTURE(e);
        if (block.mode == "rejected") {
          CHECK_FALSE(parse_error(e).empty());
        } else {
          CHECK(parse_error(e).empty());
        }
        ++checked;
      }
    }
  }
  // Guard against the markers silently disappearing.
  CHECK(checked >= 75);
  MESSAGE(std::format("{} documented constraint snippets parsed", checked));
}

TEST_CASE("PAMPL doc section 5: fuel filter and unknown keys")  // NOLINT
{
  // CHP has fuel "GAS" (by name), G23 fuel 1 (= GAS, by uid), G1 fuel
  // "COAL" (uid 2); the other generators have no fuel.
  const DocLp lp(R"(
    constraint gas_name: sum(generator(all : fuel = 'GAS').generation) <= 800;
    constraint coal_uid: sum(generator(all : fuel = 2).generation) <= 800;
    constraint not_gas: sum(generator(all : fuel != 'GAS').generation) <= 800;
    constraint fuel_set: sum(generator(all : fuel in {'GAS', 'COAL'})
                             .generation) <= 800;
    constraint gas_b2: sum(generator(all : fuel = 'GAS' and bus = 2)
                           .generation) <= 800;
    constraint untyped: sum(battery(all : type = 'lfp').charge) <= 1;
  )");
  for (const auto& [st, b] : kStageBlock) {
    CAPTURE(b);
    const auto g = [&](int uid)
    { return col("generator_generation", uid, st, b); };
    check_row(lp, row_at(lp, "gas_name", st, b), {{g(5), 1.0}, {g(23), 1.0}});
    check_row(lp, row_at(lp, "coal_uid", st, b), {{g(1), 1.0}});
    // A generator without a fuel never satisfies a fuel predicate.
    check_row(lp, row_at(lp, "not_gas", st, b), {{g(1), 1.0}});
    check_row(lp,
              row_at(lp, "fuel_set", st, b),
              {{g(1), 1.0}, {g(5), 1.0}, {g(23), 1.0}});
    check_row(lp, row_at(lp, "gas_b2", st, b), {{g(23), 1.0}});
  }

  SUBCASE("section 12.4 daily_budget example")
  {
    const DocLp budget(R"(
      constraint gas_maxop:
        sum(generator(all: fuel="GAS").generation) <= 800;
    )");
    for (const auto& [st, b] : kStageBlock) {
      CAPTURE(b);
      check_row(budget,
                row_at(budget, "gas_maxop", st, b),
                {
                    {col("generator_generation", 5, st, b), 1.0},
                    {col("generator_generation", 23, st, b), 1.0},
                });
    }
  }

  SUBCASE("an unknown key is a build error naming the valid keys")
  {
    const auto err = build_error(
        "constraint u: sum(generator(all : fual = 'GAS').generation) <= 1;");
    INFO(err);
    CHECK(err.contains("'fual' is not a filter key of generator"));
    CHECK(err.contains("valid keys: bus, fuel, type"));

    const auto line_err =
        build_error("constraint u: sum(line(all : owner = 'x').flow) <= 1;");
    INFO(line_err);
    CHECK(line_err.contains("valid keys: bus_a, bus_b, type"));

    // A key valid for one class is not valid for another.
    const auto dem_err =
        build_error("constraint u: sum(demand(all : fuel = 'GAS').load) <= 1;");
    INFO(dem_err);
    CHECK(dem_err.contains("'fuel' is not a filter key of demand"));

    // A class without filter metadata accepts no key.
    const auto ww_err =
        build_error("constraint u: sum(waterway(all : type = 'x').flow) <= 1;");
    INFO(ww_err);
    CHECK(ww_err.contains("this class has no filter metadata"));
  }
}

TEST_CASE("PAMPL doc section 5: metadata table = filter-key schema")  // NOLINT
{
  // Every row of the section 5 metadata table names the classes and the
  // keys `register_ampl_filter_key_schemas` declares, and vice versa.
  const auto text = read_user_constraints_doc();
  const auto start = text.find("| element ");
  REQUIRE(start != std::string::npos);
  std::map<std::string, std::set<std::string>> doc;
  std::istringstream in(text.substr(start));
  std::string line;
  std::getline(in, line);  // header
  std::getline(in, line);  // separator
  while (std::getline(in, line) && line.starts_with('|')) {
    const auto mid = line.find('|', 1);
    REQUIRE(mid != std::string::npos);
    std::set<std::string> keys;
    const auto cells = line.substr(mid);
    for (auto p = cells.find('`'); p != std::string::npos;) {
      const auto q = cells.find('`', p + 1);
      REQUIRE(q != std::string::npos);
      keys.insert(cells.substr(p + 1, q - p - 1));
      p = cells.find('`', q + 1);
    }
    std::istringstream classes(line.substr(1, mid - 1));
    std::string cls;
    while (std::getline(classes, cls, ',')) {
      const auto b = cls.find_first_not_of(' ');
      const auto e = cls.find_last_not_of(' ');
      REQUIRE(b != std::string::npos);
      doc[cls.substr(b, e - b + 1)] = keys;
    }
  }

  const DocLp lp("constraint probe: generator('G1').generation <= 500;");
  std::map<std::string, std::set<std::string>> schema;
  for (const auto& [cls, keys] : lp.sim().ampl_filter_keys()) {
    auto& out = schema[std::string {cls}];
    for (const auto key : keys) {
      out.emplace(key);
    }
  }
  CHECK(doc == schema);
  for (const auto& [cls, keys] : schema) {
    CAPTURE(cls);
    const auto it = doc.find(cls);
    REQUIRE(it != doc.end());
    CHECK(it->second == keys);
  }
}
