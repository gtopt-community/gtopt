// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// P0-3 unit-consistency diagnostic of `PlanningLP::auto_scale_theta`:
// the line x_tau = X/V² spread.
//
//   * a single-unit-system spread (e.g. a Kron-reduced per-unit case with
//     a station coupler next to a weak equivalent line) is physical: a
//     [warn] naming both extreme lines, never an [error];
//   * per-unit-like lines (voltage unset or <= 2) mixed with physical
//     ones (voltage >= 10 kV): an [error] saying mixed unit systems are
//     likely;
//   * a spread below 1e4: no message at all.
//
// Only the load-time logs are checked; the LP is built, never solved.

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>

#include "json_parse_helpers.hpp"
#include "log_capture.hpp"

using namespace gtopt;

namespace
{

// 3 buses in a chain, 2 lines; the tests overwrite the line reactances
// and voltages.  The tiny-reactance floors are 0 so a 1e-7 pu coupler
// stays a regular line (not a zero-impedance tie) and enters the x_tau
// statistics.
constexpr std::string_view three_bus_json = R"json(
  {
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": false,
        "use_kirchhoff": true,
        "kirchhoff_mode": "node_angle",
        "line_losses_mode": "none",
        "dc_line_reactance_threshold": 0,
        "tiny_reactance_rel_threshold": 0,
        "scale_objective": 1,
        "demand_fail_cost": 1000
      }
    },
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1, "probability_factor": 1}]
    },
    "system": {
      "name": "xtau_spread",
      "bus_array": [
        {"uid": 1, "name": "b1"},
        {"uid": 2, "name": "b2"},
        {"uid": 3, "name": "b3"}
      ],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": "b1", "pmin": 0, "pmax": 300,
         "gcost": 10, "capacity": 300}
      ],
      "demand_array": [
        {"uid": 1, "name": "d3", "bus": "b3", "lmax": [[50.0]]}
      ],
      "line_array": [
        {"uid": 11, "name": "coupler_12", "bus_a": "b1", "bus_b": "b2",
         "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100},
        {"uid": 22, "name": "weak_23", "bus_a": "b2", "bus_b": "b3",
         "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100}
      ]
    }
  }
)json";

struct LineSetup
{
  double x {0.1};
  double v {0.0};  ///< 0 = voltage unset
};

/// Build the PlanningLP (which runs `auto_scale_theta` once at load) and
/// return the captured log messages.
[[nodiscard]] auto load_and_capture(LineSetup l1,
                                    LineSetup l2,
                                    bool declare_pu = false)
    -> std::vector<std::string>
{
  auto planning = gtopt::test_json::planning_from_json_strict(three_bus_json);
  if (declare_pu) {
    planning.options.model_options.line_impedance_units = OptName {"pu"};
  }
  auto& lines = planning.system.line_array;
  REQUIRE(lines.size() == 2);
  lines[0].reactance = l1.x;
  lines[1].reactance = l2.x;
  if (l1.v > 0.0) {
    lines[0].voltage = l1.v;
  }
  if (l2.v > 0.0) {
    lines[1].voltage = l2.v;
  }

  const gtopt::test::LogCapture logs;
  const PlanningLP planning_lp(std::move(planning));
  return logs.messages();
}

[[nodiscard]] auto count_containing(const std::vector<std::string>& msgs,
                                    std::string_view needle,
                                    std::string_view also = {}) -> std::size_t
{
  return static_cast<std::size_t>(std::ranges::count_if(
      msgs,
      [needle, also](const std::string& m)
      { return m.contains(needle) && m.contains(also); }));
}

}  // namespace

TEST_CASE("x_tau spread: per-unit coupler + weak line warns")  // NOLINT
{
  // Per-unit (no voltage): coupler X = 1e-7, weak line X = 1e3 → spread
  // 1e10, physical, single unit system.
  const auto msgs = load_and_capture({.x = 1e-7}, {.x = 1e3});

  CHECK(count_containing(msgs, "spread is") == 1);
  CHECK(count_containing(
            msgs,
            "single unit system (every classified line has V unset or <= 2)")
        == 1);
  // Both extreme lines are named.
  CHECK(count_containing(msgs, "min at line uid 11 'coupler_12'") == 1);
  CHECK(count_containing(msgs, "max at line uid 22 'weak_23'") == 1);
  CHECK(count_containing(msgs, "tiny_reactance_mode = tie") == 1);
  CHECK(count_containing(msgs, "spread is", "[warning]") == 1);
  // Never an error, never "unrecoverable", never "mixed".
  CHECK(count_containing(msgs, "spread is", "[error]") == 0);
  CHECK(count_containing(msgs, "unrecoverable") == 0);
  CHECK(count_containing(msgs, "mixed unit") == 0);
}

TEST_CASE("x_tau spread: per-unit + kV lines report mixed units")  // NOLINT
{
  // Line 11 in per-unit (V = 1, X = 0.1 → x_tau 0.1); line 22 physical
  // (V = 220 kV, X = 0.1 Ω → x_tau ≈ 2.07e-6).  Spread ≈ 4.8e4.
  const auto msgs =
      load_and_capture({.x = 0.1, .v = 1.0}, {.x = 0.1, .v = 220.0});

  CHECK(count_containing(msgs, "spread is", "[error]") == 1);
  CHECK(count_containing(msgs, "mixed unit systems likely", "[error]") == 1);
  CHECK(count_containing(msgs, "1 per-unit-like") == 1);
  CHECK(count_containing(msgs, "1 physical") == 1);
  CHECK(count_containing(msgs, "uid 11 'coupler_12'") == 1);
  CHECK(count_containing(msgs, "uid 22 'weak_23'") == 1);
  CHECK(count_containing(msgs, "unrecoverable") == 0);
  CHECK(count_containing(msgs, "single unit system") == 0);
}

TEST_CASE("x_tau spread below 1e4 logs nothing")  // NOLINT
{
  // Per-unit X = 0.01 and X = 10 → spread 1e3.
  const auto msgs = load_and_capture({.x = 0.01}, {.x = 10.0});

  CHECK(count_containing(msgs, "spread is") == 0);
  CHECK(count_containing(msgs, "mixed unit") == 0);

  // A mixed pair whose spread stays below 1e4 is not reported either:
  // V = 1 pu with X = 1e-4 (x_tau 1e-4) and V = 10 kV with X = 0.1 Ω
  // (x_tau 1e-3) → spread 10.
  const auto mixed =
      load_and_capture({.x = 1e-4, .v = 1.0}, {.x = 0.1, .v = 10.0});
  CHECK(count_containing(mixed, "spread is") == 0);
  CHECK(count_containing(mixed, "mixed unit") == 0);
}

TEST_CASE("x_tau spread: declared p.u. lines are on the system base")  // NOLINT
{
  // line_impedance_units = "pu": lines without voltage
  // are p.u. on the system base, x_tau = X/100, and are named so.
  const auto msgs =
      load_and_capture({.x = 1e-7}, {.x = 1e3}, /*declare_pu=*/true);
  CHECK(count_containing(msgs, "spread is") == 1);
  CHECK(count_containing(msgs,
                         "single unit system (every classified line is "
                         "per-unit on the system base)")
        == 1);
  CHECK(count_containing(msgs, "x_tau=1.000e-09") == 1);
  CHECK(count_containing(msgs, "mixed unit") == 0);
}
