// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_power_scale_index.cpp
 * @brief     `PlanningLP::auto_scale_power_areas` (`power_scale_mode =
 *            "area"`): user entries win through a hash index, O(N)
 *
 * The pass appends one `variable_scales` entry per power column of every
 * LinDistFlow element unless the user already set it, exactly (class,
 * variable, uid) or by wildcard (class, variable, uid unset).  The check
 * used to be a linear scan per appended entry: O(N²), minutes on a
 * 59k-line feeder.  These tests pin the semantics (the appended list
 * equals the no-user-entry list minus the user-covered keys, same order)
 * and that a 50k-line feeder runs in well under a minute.
 */

#include <chrono>
#include <cstddef>
#include <format>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/demand.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator.hpp>
#include <gtopt/line.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>

using namespace gtopt;

namespace
{

/// Radial 23 kV feeder of @p nlines sections from a slack bus, a 1 MW
/// load on every other bus, under `power_scale_mode = "area"`.
Planning ps_index_feeder(std::size_t nlines)
{
  Planning p;
  auto& mo = p.options.model_options;
  mo.network_model = "lindistflow";
  mo.use_single_bus = false;
  mo.power_scale_mode = "area";
  auto& sys = p.system;
  sys.bus_array.reserve(nlines + 1);
  for (std::size_t i = 0; i <= nlines; ++i) {
    Bus bus;
    bus.uid = static_cast<Uid>(i + 1);
    bus.name = std::format("b{}", i);
    bus.voltage = 23.0;
    if (i == 0) {
      bus.reference_theta = 0.0;
    }
    sys.bus_array.push_back(std::move(bus));
  }
  Generator gen;
  gen.uid = Uid {1};
  gen.name = "src";
  gen.bus = Uid {1};
  gen.pmax = 1.0e3;
  sys.generator_array.push_back(std::move(gen));
  sys.line_array.reserve(nlines);
  for (std::size_t i = 0; i < nlines; ++i) {
    Line line;
    line.uid = static_cast<Uid>(i + 1);
    line.name = std::format("l{}", i);
    line.bus_a = static_cast<Uid>(i + 1);
    line.bus_b = static_cast<Uid>(i + 2);
    line.resistance = 0.3;
    line.reactance = 0.4;
    sys.line_array.push_back(std::move(line));
    if (i % 2 == 0) {
      Demand dem;
      dem.uid = static_cast<Uid>(i + 1);
      dem.name = std::format("d{}", i);
      dem.bus = static_cast<Uid>(i + 2);
      dem.lmax = 1.0;
      sys.demand_array.push_back(std::move(dem));
    }
  }
  return p;
}

bool same_entry(const VariableScale& a, const VariableScale& b)
{
  return a.class_name == b.class_name && a.variable == b.variable
      && a.uid == b.uid && a.scale == b.scale && a.name == b.name;
}

}  // namespace

TEST_CASE("auto_scale_power_areas: user entries win, same order")  // NOLINT
{
  constexpr std::size_t n = 6;
  auto base = ps_index_feeder(n);
  PlanningLP::auto_scale_power_areas(base, 1e20);
  const auto ref = base.options.variable_scales;
  REQUIRE_FALSE(ref.empty());

  const std::string line_cls {Line::class_name.full_name()};
  const std::string dem_cls {Demand::class_name.full_name()};
  const std::vector<VariableScale> user {
      // exact: one line's qflow
      {.class_name = line_cls,
       .variable = std::string {LineLP::QflowName},
       .uid = Uid {3},
       .scale = 7.0,
       .name = "user_q3"},
      // wildcard: every line's flowp
      {.class_name = line_cls,
       .variable = std::string {LineLP::FlowpName},
       .uid = unknown_uid,
       .scale = 5.0,
       .name = "user_fp"},
      // exact on another class
      {.class_name = dem_cls,
       .variable = std::string {DemandLP::LoadName},
       .uid = Uid {1},
       .scale = 3.0,
       .name = "user_d1"},
  };
  auto with_user = ps_index_feeder(n);
  with_user.options.variable_scales = user;
  PlanningLP::auto_scale_power_areas(with_user, 1e20);
  const auto& got = with_user.options.variable_scales;

  // expected: the user entries, then the reference list minus every
  // key a user entry covers (exact or wildcard), in the same order
  std::vector<VariableScale> expected = user;
  std::size_t dropped = 0;
  for (const auto& e : ref) {
    bool covered = false;
    for (const auto& u : user) {
      covered = covered
          || (u.class_name == e.class_name && u.variable == e.variable
              && (u.uid == e.uid || u.uid == unknown_uid));
    }
    if (covered) {
      ++dropped;
      continue;
    }
    expected.push_back(e);
  }
  CHECK(dropped == n + 2);  // n flowp (wildcard) + qflow 3 + load 1
  REQUIRE(got.size() == expected.size());
  for (std::size_t i = 0; i < got.size(); ++i) {
    CAPTURE(i);
    CHECK(same_entry(got[i], expected[i]));
  }
}

TEST_CASE("auto_scale_power_areas: second pass adds nothing")  // NOLINT
{
  auto p = ps_index_feeder(4);
  PlanningLP::auto_scale_power_areas(p, 1e20);
  const auto first = p.options.variable_scales.size();
  REQUIRE(first > 0);
  PlanningLP::auto_scale_power_areas(p, 1e20);
  CHECK(p.options.variable_scales.size() == first);
}

TEST_CASE("auto_scale_power_areas is linear on a 50k-line feeder")  // NOLINT
{
  constexpr std::size_t n = 50'000;
  auto p = ps_index_feeder(n);
  // a wildcard user entry keeps the "user entries win" path busy
  p.options.variable_scales.push_back(VariableScale {
      .class_name = std::string {Line::class_name.full_name()},
      .variable = std::string {LineLP::LossName},
      .uid = unknown_uid,
      .scale = 2.0,
  });
  const auto t0 = std::chrono::steady_clock::now();
  PlanningLP::auto_scale_power_areas(p, 1e20);
  const double secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();
  // the user's entry, 2 source-generator columns, 14 line columns (loss
  // is the user's; the #1044 boundary `bndpin` is the 14th) and 2
  // columns per demand; the
  // O(N²) scan took hours here, the index well under a second even at
  // -O0: a minute is a generous, non-flaky ceiling.
  const auto& vs = p.options.variable_scales;
  CHECK(vs.size() == 1 + 2 + (14 * n) + (2 * (n / 2)));
  CHECK(secs < 60.0);
}
