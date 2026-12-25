// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// test_line_commitment_regression.cpp — end-to-end invariants of the
// optimal transmission switching (LineCommitment) model, the safety net
// of the #580 u/v/w refactor:
//
//   (A) every switchable line forced CLOSED (binary u, must_run or
//       fixed_status = 1) gives exactly the objective and flows of the
//       same case without LineCommitment;
//   (B) a switchable line forced OPEN (fixed_status = 0) gives exactly
//       the objective and flows of the case with that line inactive;
//   (C) free binary switching gives the optimum of the exhaustive
//       enumeration of the open/closed topologies (no relaxation leaks
//       through the KVL big-M nor through the loss / flow gates), with
//       integral status values inside their bounds and zero flow on
//       every open line.
//
// Each invariant runs in both kirchhoff modes (node_angle,
// cycle_basis) and with the loss modes none / piecewise /
// tangent_signed_flow.
//
// Fixture: 4-bus ring b1-b2-b3-b4 with the chord b1-b3.  g1 (10 $/MWh)
// at b1, g3 (100 $/MWh) at b3, 200 MW load at b2.  l34 is rated 20 MW
// and binds when the ring is closed (KVL pushes 1/8 of the load
// through b1-b4-b3), so opening l34 is a Braess-type improvement.
// Switchable lines: l12 and l34, co-tree edges of the tree {l23, l41,
// l13}: each lies in exactly one fundamental cycle, as cycle_basis
// requires.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/solver_registry.hpp>

using namespace gtopt;

namespace
{
namespace lc_regression
{

/// How the switchable lines are treated in one fixture build.
enum class Switch : std::uint8_t
{
  none,  ///< no LineCommitment rows
  must_run,  ///< binary u with must_run = true
  fixed_closed,  ///< binary u with fixed_status = 1
  free,  ///< free binary u (OTS)
};

struct Knobs
{
  std::string_view kirchhoff_mode = "node_angle";
  std::string_view loss_mode = "none";
  Switch sw = Switch::none;
  /// uid of a switchable line forced open via fixed_status = 0 (with
  /// LineCommitment) — or made inactive (without LineCommitment).
  std::optional<int> open_uid {};
  /// Without LineCommitment: further lines made inactive (enumeration).
  std::vector<int> inactive {};
};

constexpr int kSw12 = 1;  ///< l12 uid (switchable)
constexpr int kSw34 = 3;  ///< l34 uid (switchable)

[[nodiscard]] std::string make_json(const Knobs& k)
{
  struct L
  {
    int uid;
    std::string_view name;
    int a;
    int b;
    double tmax;
  };
  constexpr std::array<L, 5> lines {{
      {.uid = 1, .name = "l12", .a = 1, .b = 2, .tmax = 1000.0},
      {.uid = 2, .name = "l23", .a = 2, .b = 3, .tmax = 1000.0},
      {.uid = 3, .name = "l34", .a = 3, .b = 4, .tmax = 20.0},
      {.uid = 4, .name = "l41", .a = 4, .b = 1, .tmax = 1000.0},
      {.uid = 5, .name = "l13", .a = 1, .b = 3, .tmax = 1000.0},
  }};

  const bool with_lc = k.sw != Switch::none;
  std::string line_json;
  for (const auto& l : lines) {
    const bool inactive = (!with_lc && k.open_uid == l.uid)
        || std::ranges::find(k.inactive, l.uid) != k.inactive.end();
    line_json += std::format(
        R"({}{{ "uid": {}, "name": "{}", "bus_a": {}, "bus_b": {},
          "voltage": 100, "resistance": 0.5, "reactance": 10,
          "line_losses_mode": "{}", "loss_segments": 4,
          "tmax_ab": {}, "tmax_ba": {}, "capacity": {}{} }})",
        line_json.empty() ? "" : ",\n",
        l.uid,
        l.name,
        l.a,
        l.b,
        k.loss_mode,
        l.tmax,
        l.tmax,
        l.tmax,
        inactive ? R"(, "active": 0)" : "");
  }

  std::string lc_json;
  if (with_lc) {
    for (const int uid : {kSw12, kSw34}) {
      std::string extra;
      if (k.open_uid == uid) {
        extra = R"(, "fixed_status": 0)";
      } else if (k.sw == Switch::must_run) {
        extra = R"(, "must_run": true)";
      } else if (k.sw == Switch::fixed_closed) {
        extra = R"(, "fixed_status": 1)";
      }
      lc_json +=
          std::format(R"({}{{ "uid": {}, "name": "sw{}", "line": {}{} }})",
                      lc_json.empty() ? "" : ",\n",
                      uid,
                      uid,
                      uid,
                      extra);
    }
    lc_json = std::format(R"(,
      "line_commitment_array": [{}])",
                          lc_json);
  }

  return std::format(
      R"({{
    "options": {{
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {{
        "use_single_bus": false,
        "use_kirchhoff": true,
        "kirchhoff_mode": "{}",
        "scale_objective": 1000,
        "demand_fail_cost": 1000,
        "loss_thermal_cost": 0.0
      }}
    }},
    "simulation": {{
      "block_array": [{{ "uid": 1, "duration": 1 }}],
      "stage_array": [
        {{ "uid": 1, "first_block": 0, "count_block": 1,
          "active": 1, "chronological": true }}
      ],
      "scenario_array": [{{ "uid": 1, "probability_factor": 1 }}]
    }},
    "system": {{
      "name": "lc_regression_ring",
      "bus_array": [
        {{ "uid": 1, "name": "b1" }}, {{ "uid": 2, "name": "b2" }},
        {{ "uid": 3, "name": "b3" }}, {{ "uid": 4, "name": "b4" }}
      ],
      "generator_array": [
        {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 1000 }},
        {{ "uid": 3, "name": "g3", "bus": 3, "gcost": 100, "capacity": 1000 }}
      ],
      "demand_array": [
        {{ "uid": 1, "name": "d2", "bus": 2, "lmax": [[200.0]] }}
      ],
      "line_array": [{}]{}
    }}
  }})",
      k.kirchhoff_mode,
      line_json,
      lc_json);
}

struct Result
{
  double obj {};
  std::map<int, double> flow;  ///< line uid → signed flow [MW]
  std::map<int, double> status;  ///< LC uid → u
  std::map<int, std::pair<double, double>> status_bounds;
};

/// uid parsed from "<prefix><uid>_..." or nullopt.
[[nodiscard]] std::optional<int> uid_after(std::string_view name,
                                           std::string_view prefix)
{
  if (!name.starts_with(prefix)) {
    return std::nullopt;
  }
  name.remove_prefix(prefix.size());
  int uid = 0;
  std::size_t i = 0;
  while (i < name.size() && name[i] >= '0' && name[i] <= '9') {
    uid = (uid * 10) + (name[i] - '0');
    ++i;
  }
  if (i == 0 || (i < name.size() && name[i] != '_')) {
    return std::nullopt;
  }
  return uid;
}

[[nodiscard]] Result solve(const Knobs& k)
{
  Planning planning;
  planning.merge(parse_planning_json(make_json(k)));
  LpMatrixOptions mopts;
  mopts.col_with_names = true;
  mopts.col_with_name_map = true;
  PlanningLP planning_lp(std::move(planning), mopts);
  const auto rc = planning_lp.resolve();
  REQUIRE(rc.has_value());

  const auto& li = planning_lp.systems().front().front().linear_interface();
  Result r;
  r.obj = li.get_obj_value();
  const auto sol = li.get_col_sol();
  const auto low = li.get_col_low();
  const auto upp = li.get_col_upp();
  for (const auto& [name, idx] : li.col_name_map()) {
    const auto i = static_cast<std::size_t>(value_of(idx));
    if (const auto u = uid_after(name, "line_flowp_")) {
      r.flow[*u] += sol[i];
    } else if (const auto u = uid_after(name, "line_flown_")) {
      r.flow[*u] -= sol[i];
    } else if (const auto u = uid_after(name, "line_flows_")) {
      r.flow[*u] += sol[i];
    } else if (const auto u = uid_after(name, "linecommitment_status_")) {
      r.status[*u] = sol[i];
      r.status_bounds[*u] = {low[i], upp[i]};
    }
  }
  return r;
}

[[nodiscard]] bool mip_available()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_mip_solver()) {
    return false;
  }
  return std::ranges::any_of(reg.available_solvers(),
                             [&](const auto& n)
                             { return reg.supports_mip(n); });
}

constexpr std::array<std::string_view, 2> kModes {"node_angle", "cycle_basis"};
constexpr std::array<std::string_view, 3> kLosses {
    "none",
    "piecewise",
    "tangent_signed_flow",
};

/// Flows of `a` and `b` agree on every line (an absent line has 0).
void check_same_flows(const Result& a, const Result& b)
{
  for (int uid = 1; uid <= 5; ++uid) {
    CAPTURE(uid);
    const auto fa = a.flow.contains(uid) ? a.flow.at(uid) : 0.0;
    const auto fb = b.flow.contains(uid) ? b.flow.at(uid) : 0.0;
    CHECK(fa == doctest::Approx(fb).epsilon(1e-6).scale(1.0));
  }
}

}  // namespace lc_regression
}  // namespace

namespace lcr = lc_regression;

TEST_CASE(
    "LineCommitment regression: all closed = no LineCommitment")  // NOLINT
{
  if (!lcr::mip_available()) {
    MESSAGE("Skipping — no MIP solver available");
    return;
  }
  for (const auto mode : lcr::kModes) {
    for (const auto loss : lcr::kLosses) {
      CAPTURE(mode);
      CAPTURE(loss);
      const auto base = lcr::solve({.kirchhoff_mode = mode, .loss_mode = loss});
      // The fixture must exercise KVL: l34 binds and g3 runs.
      CHECK(base.obj > 2000.0 + 1.0);
      for (const auto sw : {lcr::Switch::must_run, lcr::Switch::fixed_closed}) {
        CAPTURE(static_cast<int>(sw));
        const auto closed =
            lcr::solve({.kirchhoff_mode = mode, .loss_mode = loss, .sw = sw});
        CHECK(closed.obj == doctest::Approx(base.obj).epsilon(1e-7));
        lcr::check_same_flows(closed, base);
        REQUIRE(closed.status.size() == 2);
        for (const auto& [uid, u] : closed.status) {
          CAPTURE(uid);
          CHECK(u == doctest::Approx(1.0).epsilon(1e-9));
          CHECK(closed.status_bounds.at(uid).first == doctest::Approx(1.0));
          CHECK(closed.status_bounds.at(uid).second == doctest::Approx(1.0));
        }
      }
    }
  }
}

TEST_CASE("LineCommitment regression: forced open = line inactive")  // NOLINT
{
  if (!lcr::mip_available()) {
    MESSAGE("Skipping — no MIP solver available");
    return;
  }
  for (const auto mode : lcr::kModes) {
    for (const auto loss : lcr::kLosses) {
      for (const int open : {lcr::kSw12, lcr::kSw34}) {
        CAPTURE(mode);
        CAPTURE(loss);
        CAPTURE(open);
        const auto ref = lcr::solve(
            {.kirchhoff_mode = mode, .loss_mode = loss, .open_uid = open});
        // The other switchable line is pinned closed so both runs share
        // one topology.
        const auto forced = lcr::solve({.kirchhoff_mode = mode,
                                        .loss_mode = loss,
                                        .sw = lcr::Switch::must_run,
                                        .open_uid = open});
        CHECK(forced.obj == doctest::Approx(ref.obj).epsilon(1e-7));
        lcr::check_same_flows(forced, ref);
        REQUIRE(forced.status.contains(open));
        CHECK(forced.status.at(open) == doctest::Approx(0.0).scale(1.0));
        CHECK(forced.status_bounds.at(open).second
              == doctest::Approx(0.0).scale(1.0));
        CHECK(std::abs(forced.flow.contains(open) ? forced.flow.at(open) : 0.0)
              < 1e-6);
      }
    }
  }
}

TEST_CASE("LineCommitment regression: free OTS = best topology")  // NOLINT
{
  if (!lcr::mip_available()) {
    MESSAGE("Skipping — no MIP solver available");
    return;
  }
  for (const auto mode : lcr::kModes) {
    for (const auto loss : lcr::kLosses) {
      CAPTURE(mode);
      CAPTURE(loss);
      // Exhaustive enumeration over {l12, l34} open/closed (both open
      // islands b2's load behind l23 only — still feasible).
      double best = std::numeric_limits<double>::infinity();
      double closed_obj = 0.0;
      for (const auto& off :
           std::vector<std::vector<int>> {
               {},
               {lcr::kSw12},
               {lcr::kSw34},
               {lcr::kSw12, lcr::kSw34},
           })
      {
        const auto r = lcr::solve(
            {.kirchhoff_mode = mode, .loss_mode = loss, .inactive = off});
        if (off.empty()) {
          closed_obj = r.obj;
        }
        best = std::min(best, r.obj);
      }
      // Opening l34 must pay (otherwise the OTS test is vacuous).
      CHECK(best < closed_obj - 1.0);

      const auto ots = lcr::solve(
          {.kirchhoff_mode = mode, .loss_mode = loss, .sw = lcr::Switch::free});
      // Never below the best topology: a lower value is a relaxation.
      CHECK(ots.obj == doctest::Approx(best).epsilon(1e-6));
      REQUIRE(ots.status.size() == 2);
      bool any_open = false;
      for (const auto& [uid, u] : ots.status) {
        CAPTURE(uid);
        const auto [lb, ub] = ots.status_bounds.at(uid);
        // The post-MIP dual recovery pins every integer column at its
        // incumbent, so the bounds read after the solve are [u, u]
        // inside the declared [0, 1].
        CHECK(lb >= -1e-9);
        CHECK(ub <= 1.0 + 1e-9);
        CHECK(u >= lb - 1e-9);
        CHECK(u <= ub + 1e-9);
        CHECK(std::abs(u - std::round(u)) < 1e-6);
        if (u < 0.5) {
          any_open = true;
          CHECK(std::abs(ots.flow.contains(uid) ? ots.flow.at(uid) : 0.0)
                < 1e-6);
        }
      }
      CHECK(any_open);
    }
  }
}
