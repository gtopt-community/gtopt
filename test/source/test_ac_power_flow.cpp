// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_ac_power_flow.cpp
 * @brief     Unit tests of the in-process AC power flow (sweep,
 *            loop compensation, Newton–Raphson)
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <limits>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/ac_power_flow.hpp>

using namespace gtopt;
using acpf::Complex;

namespace acpf_test
{
namespace
{

/// Slack 0 —(r, x)→ 1 with a constant-PQ load: the 2-bus feeder of
/// test_lindistflow_ac_terms.cpp (1 Ω + j2 Ω at 10 kV, 1 MW + 0.75 MVAr).
acpf::Network two_bus()
{
  return acpf::Network {
      .slack = 0,
      .v_slack = 1.0,
      .s_load = {Complex {}, Complex {1.0, 0.75}},
      .b_shunt = {0.0, 0.0},
      .branches = {{.from = 0, .to = 1, .r = 0.01, .x = 0.02}},
  };
}

/// DistFlow identity of branch k at the solution:
/// |V_to|² = |V_from/t|² − 2 Re(z* S_from) + |z|²|I|².
double distflow_residual(const acpf::Network& net, const acpf::Result& r, int k)
{
  const auto& br = net.branches[static_cast<std::size_t>(k)];
  const double wf =
      std::norm(r.v[static_cast<std::size_t>(br.from)]) / (br.tap * br.tap);
  const double wt = std::norm(r.v[static_cast<std::size_t>(br.to)]);
  const Complex s = r.s_from[static_cast<std::size_t>(k)];
  return wf - (2.0 * ((br.r * s.real()) + (br.x * s.imag())))
      + (((br.r * br.r) + (br.x * br.x)) * r.isq(k)) - wt;
}

double max_dv(const acpf::Result& a, const acpf::Result& b)
{
  double d = 0.0;
  for (std::size_t q = 0; q < a.v.size(); ++q) {
    d = std::max(d, std::abs(a.v[q] - b.v[q]));
  }
  return d;
}

}  // namespace
}  // namespace acpf_test

using namespace acpf_test;

TEST_CASE("AC power flow: two-bus analytic point")  // NOLINT
{
  const auto net = two_bus();
  for (const auto m : {acpf::Method::automatic, acpf::Method::newton}) {
    const auto r = acpf::solve(net, {.method = m});
    REQUIRE(r.converged);
    CHECK(r.loops == 0);
    CHECK(std::norm(r.v[1])
          == doctest::Approx(0.9491769184597666).epsilon(1e-9));
    CHECK(r.isq(0) == doctest::Approx(1.646163080467101).epsilon(1e-8));
    // sending end = load + series losses
    CHECK(r.s_from[0].real() == doctest::Approx(1.0 + (0.01 * r.isq(0))));
    CHECK(r.s_from[0].imag() == doctest::Approx(0.75 + (0.02 * r.isq(0))));
    CHECK(std::abs(distflow_residual(net, r, 0)) < 1e-10);
  }
  CHECK(acpf::solve(net).used == acpf::Method::sweep);
  CHECK(acpf::solve(net, {.method = acpf::Method::newton}).used
        == acpf::Method::newton);
}

TEST_CASE("AC power flow: three-bus radial with shunt and tap")  // NOLINT
{
  // 0 —line→ 1 —regulator (t = 0.95 at bus 1)→ 2, capacitor at 2
  acpf::Network net {
      .slack = 0,
      .v_slack = 1.02,
      .s_load = {Complex {}, Complex {0.5, 0.2}, Complex {1.2, 0.6}},
      .b_shunt = {0.0, 0.0, 0.4},
      .branches =
          {
              {.from = 0, .to = 1, .r = 0.02, .x = 0.04},
              {.from = 1, .to = 2, .r = 0.01, .x = 0.03, .tap = 0.95},
          },
  };
  const auto sw = acpf::solve(net, {.method = acpf::Method::sweep});
  const auto nr = acpf::solve(net, {.method = acpf::Method::newton});
  REQUIRE(sw.converged);
  REQUIRE(nr.converged);
  CHECK(max_dv(sw, nr) < 1e-9);
  for (int k = 0; k < 2; ++k) {
    CHECK(std::abs(distflow_residual(net, sw, k)) < 1e-9);
  }
  // the tap boosts bus 2 above bus 1
  CHECK(std::abs(sw.v[2]) > std::abs(sw.v[1]));
  // bus-1 balance: what enters at line 0 = load + what leaves to line 1
  const Complex recv0 =
      sw.s_from[0] - Complex {0.02 * sw.isq(0), 0.04 * sw.isq(0)};
  CHECK(std::abs(recv0 - net.s_load[1] - sw.s_from[1]) < 1e-9);
  // bus-2 balance with the shunt injection b·|V|²
  const Complex recv1 =
      sw.s_from[1] - Complex {0.01 * sw.isq(1), 0.03 * sw.isq(1)};
  const Complex shunt {0.0, 0.4 * std::norm(sw.v[2])};
  CHECK(std::abs(recv1 + shunt - net.s_load[2]) < 1e-9);

  SUBCASE("a branch oriented against the tree keeps its tap side")
  {
    auto rev = net;
    rev.branches[1] = {.from = 2, .to = 1, .r = 0.01, .x = 0.03, .tap = 1.05};
    const auto a = acpf::solve(rev, {.method = acpf::Method::sweep});
    const auto b = acpf::solve(rev, {.method = acpf::Method::newton});
    REQUIRE(a.converged);
    REQUIRE(b.converged);
    CHECK(max_dv(a, b) < 1e-9);
    CHECK(std::abs(distflow_residual(rev, a, 1)) < 1e-9);
    CHECK(std::abs(a.current[1] - b.current[1]) < 1e-8);
  }
}

TEST_CASE("AC power flow: parallel circuits are one edge")  // NOLINT
{
  auto net = two_bus();
  auto par = net;
  par.branches.push_back(par.branches.front());
  par.branches.push_back({.from = 1, .to = 0, .r = 0.01, .x = 0.02});
  const auto r = acpf::solve(par);
  REQUIRE(r.converged);
  // two equal circuits merge; the reversed third one is compensated
  CHECK(r.loops == 1);
  auto one = net;
  one.branches[0].r = 0.01 / 3.0;
  one.branches[0].x = 0.02 / 3.0;
  const auto e = acpf::solve(one);
  REQUIRE(e.converged);
  CHECK(std::abs(r.v[1] - e.v[1]) < 1e-9);
  CHECK(std::abs(r.current[0] - (e.current[0] / 3.0)) < 1e-9);
  CHECK(std::abs(r.current[2] + (e.current[0] / 3.0)) < 1e-9);
}

TEST_CASE("AC power flow: four-bus ring (loop compensation)")  // NOLINT
{
  // 0 — 1 — 2 — 3 — 0 ring with loads at 1..3
  const acpf::Network ring {
      .slack = 0,
      .v_slack = 1.0,
      .s_load = {Complex {},
                 Complex {0.6, 0.3},
                 Complex {0.8, 0.4},
                 Complex {0.5, 0.1}},
      .b_shunt = {0.0, 0.0, 0.1, 0.0},
      .branches =
          {
              {.from = 0, .to = 1, .r = 0.01, .x = 0.03},
              {.from = 1, .to = 2, .r = 0.02, .x = 0.04},
              {.from = 2, .to = 3, .r = 0.015, .x = 0.05},
              {.from = 3, .to = 0, .r = 0.01, .x = 0.02},
          },
  };
  const auto comp = acpf::solve(ring, {.method = acpf::Method::sweep});
  const auto nr = acpf::solve(ring, {.method = acpf::Method::newton});
  REQUIRE(comp.converged);
  REQUIRE(nr.converged);
  CHECK(comp.loops == 1);
  CHECK(comp.used == acpf::Method::sweep);
  CHECK(max_dv(comp, nr) < 1e-9);
  for (int k = 0; k < 4; ++k) {
    CHECK(std::abs(comp.current[static_cast<std::size_t>(k)]
                   - nr.current[static_cast<std::size_t>(k)])
          < 1e-8);
    CHECK(std::abs(distflow_residual(ring, comp, k)) < 1e-9);
  }
  // KCL at bus 2: in from 1, out to 3, load and shunt
  const Complex in =
      comp.s_from[1] - Complex {0.02 * comp.isq(1), 0.04 * comp.isq(1)};
  const Complex shunt {0.0, 0.1 * std::norm(comp.v[2])};
  CHECK(std::abs(in + shunt - ring.s_load[2] - comp.s_from[2]) < 1e-9);

  SUBCASE("a tapped loop branch")
  {
    auto t = ring;
    t.branches[3] = {.from = 0, .to = 3, .r = 0.01, .x = 0.02, .tap = 0.98};
    const auto a = acpf::solve(t, {.method = acpf::Method::sweep});
    const auto b = acpf::solve(t, {.method = acpf::Method::newton});
    REQUIRE(a.converged);
    REQUIRE(b.converged);
    CHECK(max_dv(a, b) < 1e-9);
  }
}

TEST_CASE("AC power flow: islands, failures and fallbacks")  // NOLINT
{
  SUBCASE("a bus off the slack island is NaN and reported")
  {
    auto net = two_bus();
    net.s_load.emplace_back(0.1, 0.0);
    net.b_shunt.push_back(0.0);
    const auto r = acpf::solve(net);
    REQUIRE(r.converged);
    CHECK(std::isnan(r.v[2].real()));
    CHECK(r.message.find("not connected") != std::string::npos);
  }
  SUBCASE("no slack")
  {
    auto net = two_bus();
    net.slack = 5;
    CHECK_FALSE(acpf::solve(net).converged);
    CHECK_FALSE(acpf::solve(acpf::Network {}).converged);
  }
  SUBCASE("a load beyond the nose point does not converge")
  {
    auto net = two_bus();
    net.s_load[1] = {30.0, 20.0};
    const auto sw =
        acpf::solve(net, {.method = acpf::Method::sweep, .max_iterations = 50});
    CHECK_FALSE(sw.converged);
    CHECK_FALSE(sw.message.empty());
    const auto au = acpf::solve(net, {.max_iterations = 30});
    CHECK_FALSE(au.converged);
    CHECK(au.used == acpf::Method::newton);
  }
  SUBCASE("a diverging Newton keeps best_v per bus, unreached bus NaN")
  {
    // bus 1 is off the slack island and has a lower index than the
    // reached bus 2: best_v used to be sized by the reached buses and
    // written at bus 2 (out of bounds)
    const acpf::Network net {
        .slack = 0,
        .v_slack = 1.0,
        .s_load = {Complex {}, Complex {0.1, 0.0}, Complex {30.0, 20.0}},
        .b_shunt = {0.0, 0.0, 0.0},
        .branches = {{.from = 0, .to = 2, .r = 0.01, .x = 0.02}},
    };
    const auto r = acpf::solve(
        net, {.method = acpf::Method::newton, .max_iterations = 20});
    REQUIRE_FALSE(r.converged);
    REQUIRE(r.best_v.size() == 3);
    CHECK(std::isfinite(r.best_v[0].real()));
    CHECK(std::isnan(r.best_v[1].real()));
    CHECK(std::isfinite(r.best_v[2].real()));
    CHECK(r.mismatch_bus == 2);
  }
  SUBCASE("a NaN mismatch is never converged")
  {
    // P_1 = NaN, every other equation 0 at the flat start: `|f| > fmax`
    // is false for NaN, so Newton used to report convergence at once,
    // and the radial sweep's `std::max(dv, NaN)` dropped the NaN step
    auto net = two_bus();
    net.s_load[1] = {std::numeric_limits<double>::quiet_NaN(), 0.0};
    for (const auto m :
         {acpf::Method::newton, acpf::Method::sweep, acpf::Method::automatic})
    {
      CAPTURE(static_cast<int>(m));
      const auto r = acpf::solve(net, {.method = m});
      CHECK_FALSE(r.converged);
      CHECK_FALSE(r.message.empty());
    }
  }
  SUBCASE("zero-impedance branch")
  {
    auto net = two_bus();
    net.s_load.emplace_back(0.2, 0.1);
    net.b_shunt.push_back(0.0);
    net.branches.push_back({.from = 1, .to = 2, .r = 0.0, .x = 0.0});
    const auto r = acpf::solve(net);
    REQUIRE(r.converged);
    CHECK(std::abs(r.v[2] - r.v[1]) < 1e-8);
    CHECK(std::abs(r.current[1] - Complex {0.2, -0.1} / std::conj(r.v[2]))
          < 1e-6);
  }
}

TEST_CASE("AC power flow: PV buses, line charging, injections")  // NOLINT
{
  // 0 (slack) — 1 (PV, generates 0.8 MW at 1.01 p.u.) — 2 (PQ load)
  acpf::Network pv {
      .slack = 0,
      .v_slack = 1.0,
      .s_load = {Complex {}, Complex {-0.8, 0.0}, Complex {1.5, 0.5}},
      .b_shunt = {0.0, 0.0, 0.0},
      .branches =
          {
              {.from = 0, .to = 1, .r = 0.01, .x = 0.05},
              {.from = 1, .to = 2, .r = 0.02, .x = 0.06},
          },
      .v_set = {std::nan(""), 1.01, std::nan("")},
  };
  CHECK(pv.is_pv(1));
  CHECK_FALSE(pv.is_pv(0));
  CHECK_FALSE(pv.is_pv(2));
  const auto r = acpf::solve(pv);
  REQUIRE(r.converged);
  CHECK(r.used == acpf::Method::newton);
  CHECK(std::abs(r.v[1]) == doctest::Approx(1.01).epsilon(1e-10));
  // P held at the PV bus, Q is what holds |V|
  CHECK(r.s_bus[1].real() == doctest::Approx(0.8).epsilon(1e-9));
  CHECK(r.s_bus[2].real() == doctest::Approx(-1.5).epsilon(1e-9));
  CHECK(r.s_bus[2].imag() == doctest::Approx(-0.5).epsilon(1e-9));
  // the slack covers the rest: Σ injections = series losses
  const Complex sum = r.s_bus[0] + r.s_bus[1] + r.s_bus[2];
  CHECK(sum.real() == doctest::Approx(r.total_loss().real()).epsilon(1e-9));
  CHECK(sum.imag() == doctest::Approx(r.total_loss().imag()).epsilon(1e-9));

  SUBCASE("the PV solution as a PQ bus gives the same voltages")
  {
    auto pq = pv;
    pq.v_set.clear();
    pq.s_load[1] = -r.s_bus[1];
    for (const auto m : {acpf::Method::sweep, acpf::Method::newton}) {
      const auto e = acpf::solve(pq, {.method = m});
      REQUIRE(e.converged);
      CHECK(max_dv(e, r) < 1e-8);
    }
  }
  SUBCASE("sweep refuses PV buses")
  {
    const auto s = acpf::solve(pv, {.method = acpf::Method::sweep});
    CHECK_FALSE(s.converged);
    CHECK(s.message.find("PV") != std::string::npos);
  }
  SUBCASE("line charging equals end-bus shunts")
  {
    auto ch = pv;
    ch.v_set.clear();
    ch.s_load[1] = {0.2, 0.1};
    ch.branches[1].b = 0.3;
    ch.branches[1].tap = 0.97;
    auto sh = ch;
    sh.branches[1].b = 0.0;
    sh.b_shunt[1] += 0.15 / (0.97 * 0.97);
    sh.b_shunt[2] += 0.15;
    const auto a = acpf::solve(ch);
    const auto b = acpf::solve(sh);
    REQUIRE(a.converged);
    REQUIRE(b.converged);
    CHECK(max_dv(a, b) < 1e-10);
    CHECK(std::abs(a.loss[1] - b.loss[1]) < 1e-10);
  }
}

TEST_CASE("AC power flow: distributed slack and the Solver")  // NOLINT
{
  // scheduled injections balance (1.0 + 0.5 = 1.5): λ is the AC loss
  acpf::Network net {
      .slack = 0,
      .v_slack = 1.0,
      .s_load = {Complex {-1.0, 0.0}, Complex {-0.5, 0.0}, Complex {1.5, 0.4}},
      .b_shunt = {0.0, 0.0, 0.0},
      .branches =
          {
              {.from = 0, .to = 2, .r = 0.02, .x = 0.06},
              {.from = 1, .to = 2, .r = 0.03, .x = 0.08},
          },
      .participation = {1.0, 3.0, 0.0},
  };
  REQUIRE(net.distributed());
  const auto r = acpf::solve(net);
  REQUIRE(r.converged);
  CHECK(r.used == acpf::Method::newton);
  CHECK(r.slack_p > 0.0);
  CHECK(r.slack_p == doctest::Approx(r.total_loss().real()).epsilon(1e-9));
  CHECK(r.s_bus[0].real() == doctest::Approx(1.0 + (0.25 * r.slack_p)));
  CHECK(r.s_bus[1].real() == doctest::Approx(0.5 + (0.75 * r.slack_p)));
  CHECK(r.s_bus[2].real() == doctest::Approx(-1.5).epsilon(1e-9));
  CHECK(r.s_bus[1].imag() == doctest::Approx(0.0).epsilon(1e-9));

  SUBCASE("single slack takes it all")
  {
    auto single = net;
    single.participation.clear();
    const auto s = acpf::solve(single);
    REQUIRE(s.converged);
    CHECK(s.slack_p == 0.0);
    CHECK(s.s_bus[1].real() == doctest::Approx(0.5).epsilon(1e-9));
    CHECK(s.s_bus[0].real()
          == doctest::Approx(1.0 + s.total_loss().real()).epsilon(1e-9));
  }
  SUBCASE("participation only off the slack island: refused, no 0/0")
  {
    const std::array<int, 3> order {0, 1, 2};
    const auto k = acpf::detail::normalised_participation(net, order);
    const auto kv = k.value_or(std::vector<double> {});
    REQUIRE(kv.size() == 3);
    CHECK(kv[0] == doctest::Approx(0.25));
    CHECK(kv[1] == doctest::Approx(0.75));
    CHECK(kv[2] == 0.0);

    // bus 3 is isolated and holds the only positive factor
    auto island = net;
    island.s_load.emplace_back(0.0, 0.0);
    island.b_shunt.push_back(0.0);
    island.participation = {0.0, 0.0, 0.0, 1.0};
    REQUIRE(island.distributed());
    CHECK_FALSE(
        acpf::detail::normalised_participation(island, order).has_value());
    const auto failed = acpf::solve(island);
    CHECK_FALSE(failed.converged);
    CHECK(failed.message.contains("no participation factor"));

    // a converged single-slack point, linearised with the distributed
    // slack: voltage_sensitivities refuses instead of dividing by 0
    auto single = island;
    single.participation.clear();
    const auto base = acpf::solve(single);
    REQUIRE(base.converged);
    const std::array<int, 1> target {2};
    const auto sens = acpf::voltage_sensitivities(island, base, target);
    REQUIRE(sens.size() == 1);
    CHECK(sens[0].terms.empty());
  }
  SUBCASE("sweep refuses a distributed slack")
  {
    CHECK_FALSE(acpf::solve(net, {.method = acpf::Method::sweep}).converged);
  }
  SUBCASE("a Solver reuses the tree across load levels, warm started")
  {
    auto radial = two_bus();
    const acpf::Solver solver(radial);
    CHECK(solver.loops() == 0);
    std::vector<Complex> prev;
    for (const double scale : {1.0, 0.9, 0.5, 1.2}) {
      auto blk = radial;
      blk.s_load[1] *= scale;
      blk.branches[0].tap = 1.0 - (0.01 * scale);
      const auto a = solver.solve(blk, {.v_start = prev});
      const auto b = acpf::solve(blk);
      REQUIRE(a.converged);
      REQUIRE(b.converged);
      CHECK(max_dv(a, b) < 1e-9);
      if (!prev.empty()) {
        CHECK(a.iterations <= b.iterations);
      }
      prev = a.v;
    }
    // another topology falls back to a fresh tree
    auto ring = radial;
    ring.s_load.emplace_back(0.1, 0.0);
    ring.b_shunt.push_back(0.0);
    ring.branches.push_back({.from = 1, .to = 2, .r = 0.01, .x = 0.01});
    const auto c = solver.solve(ring);
    REQUIRE(c.converged);
    CHECK(max_dv(c, acpf::solve(ring)) < 1e-9);
  }
}

namespace acpf_test
{
namespace
{

struct Ieee14Bus
{
  double pd;  // [MW]
  double qd;  // [MVAr]
  double bs;  // [MVAr at 1 p.u.]
  double vm;  // pandapower |V| [p.u.]
  double va;  // pandapower angle [deg]
};

struct Ieee14Branch
{
  int f;
  int t;
  double r;  // [p.u. on 100 MVA]
  double x;
  double b;
  double tap;
};

struct Ieee14Gen
{
  int bus;
  double pg;  // [MW]
  double vg;  // [p.u.]
  double qmin;  // pandapower limits [MVAr]
  double qmax;
};

// MATPOWER case14 as converted by pandapower 3.5 (net._ppc), and the
// pandapower 3.5 solution (runpp, tolerance_mva = 1e-12, flat start).
constexpr std::array ieee14_bus {
    Ieee14Bus {
        .pd = 0,
        .qd = 0,
        .bs = 0,
        .vm = 1.06,
        .va = 0,
    },
    Ieee14Bus {
        .pd = 21.7,
        .qd = 12.7,
        .bs = 0,
        .vm = 1.045,
        .va = -4.98258914197503,
    },
    Ieee14Bus {
        .pd = 94.2,
        .qd = 19,
        .bs = 0,
        .vm = 1.01,
        .va = -12.725099938268,
    },
    Ieee14Bus {
        .pd = 47.8,
        .qd = -3.9,
        .bs = 0,
        .vm = 1.01767085369176,
        .va = -10.3129010923316,
    },
    Ieee14Bus {
        .pd = 7.6,
        .qd = 1.6,
        .bs = 0,
        .vm = 1.01951385981906,
        .va = -8.77385389829537,
    },
    Ieee14Bus {
        .pd = 11.2,
        .qd = 7.5,
        .bs = 0,
        .vm = 1.07,
        .va = -14.2209464637021,
    },
    Ieee14Bus {
        .pd = 0,
        .qd = 0,
        .bs = 0,
        .vm = 1.06151953249094,
        .va = -13.3596273653463,
    },
    Ieee14Bus {
        .pd = 0,
        .qd = 0,
        .bs = 0,
        .vm = 1.09,
        .va = -13.3596273653463,
    },
    Ieee14Bus {
        .pd = 29.5,
        .qd = 16.6,
        .bs = 19,
        .vm = 1.05593172063697,
        .va = -14.9385212952291,
    },
    Ieee14Bus {
        .pd = 9,
        .qd = 5.8,
        .bs = 0,
        .vm = 1.05098462499985,
        .va = -15.0972884630711,
    },
    Ieee14Bus {
        .pd = 3.5,
        .qd = 1.8,
        .bs = 0,
        .vm = 1.05690651854036,
        .va = -14.7906220313216,
    },
    Ieee14Bus {
        .pd = 6.1,
        .qd = 1.6,
        .bs = 0,
        .vm = 1.0551885631971,
        .va = -15.0755845204244,
    },
    Ieee14Bus {
        .pd = 13.5,
        .qd = 5.8,
        .bs = 0,
        .vm = 1.0503817136286,
        .va = -15.156276336222,
    },
    Ieee14Bus {
        .pd = 14.9,
        .qd = 5,
        .bs = 0,
        .vm = 1.03552994585357,
        .va = -16.0336445292056,
    },
};

constexpr std::array ieee14_branch {
    Ieee14Branch {
        .f = 0,
        .t = 1,
        .r = 0.01938,
        .x = 0.05917,
        .b = 0.0528,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 0,
        .t = 4,
        .r = 0.05403,
        .x = 0.22304,
        .b = 0.0492,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 1,
        .t = 2,
        .r = 0.04699,
        .x = 0.19797,
        .b = 0.0438,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 1,
        .t = 3,
        .r = 0.05811,
        .x = 0.17632,
        .b = 0.034,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 1,
        .t = 4,
        .r = 0.05695,
        .x = 0.17388,
        .b = 0.0346,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 2,
        .t = 3,
        .r = 0.06701,
        .x = 0.17103,
        .b = 0.0128,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 3,
        .t = 4,
        .r = 0.01335,
        .x = 0.04211,
        .b = 0,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 5,
        .t = 10,
        .r = 0.09498,
        .x = 0.1989,
        .b = 0,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 5,
        .t = 11,
        .r = 0.12291,
        .x = 0.25581,
        .b = 0,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 5,
        .t = 12,
        .r = 0.06615,
        .x = 0.13027,
        .b = 0,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 8,
        .t = 9,
        .r = 0.03181,
        .x = 0.0845,
        .b = 0,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 8,
        .t = 13,
        .r = 0.12711,
        .x = 0.27038,
        .b = 0,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 9,
        .t = 10,
        .r = 0.08205,
        .x = 0.19207,
        .b = 0,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 11,
        .t = 12,
        .r = 0.22092,
        .x = 0.19988,
        .b = 0,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 12,
        .t = 13,
        .r = 0.17093,
        .x = 0.34802,
        .b = 0,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 3,
        .t = 6,
        .r = 0,
        .x = 0.20912,
        .b = 0,
        .tap = 0.978,
    },
    Ieee14Branch {
        .f = 3,
        .t = 8,
        .r = 0,
        .x = 0.55618,
        .b = 0,
        .tap = 0.969,
    },
    Ieee14Branch {
        .f = 4,
        .t = 5,
        .r = 0,
        .x = 0.25202,
        .b = 0,
        .tap = 0.932,
    },
    Ieee14Branch {
        .f = 6,
        .t = 7,
        .r = 0,
        .x = 0.17615,
        .b = 0,
        .tap = 1,
    },
    Ieee14Branch {
        .f = 6,
        .t = 8,
        .r = 0,
        .x = 0.11001,
        .b = 0,
        .tap = 1,
    },
};

constexpr std::array ieee14_gen {
    Ieee14Gen {
        .bus = 1,
        .pg = 40,
        .vg = 1.045,
        .qmin = -40,
        .qmax = 50,
    },
    Ieee14Gen {
        .bus = 2,
        .pg = 0,
        .vg = 1.01,
        .qmin = 0,
        .qmax = 40,
    },
    Ieee14Gen {
        .bus = 5,
        .pg = 0,
        .vg = 1.07,
        .qmin = -6,
        .qmax = 24,
    },
    Ieee14Gen {
        .bus = 7,
        .pg = 0,
        .vg = 1.09,
        .qmin = -6,
        .qmax = 24,
    },
};

/// IEEE 14 in the core's units (p.u. on 1 MVA): loads in MW / MVAr,
/// impedances / 100, charging × 100.
acpf::Network ieee14()
{
  acpf::Network net;
  net.v_slack = 1.06;
  const auto n = ieee14_bus.size();
  net.s_load.resize(n);
  net.b_shunt.resize(n);
  net.v_set.assign(n, std::nan(""));
  net.q_min.assign(n, -std::numeric_limits<double>::infinity());
  net.q_max.assign(n, std::numeric_limits<double>::infinity());
  for (std::size_t i = 0; i < n; ++i) {
    net.s_load[i] = Complex {ieee14_bus[i].pd, ieee14_bus[i].qd};
    net.b_shunt[i] = ieee14_bus[i].bs;
  }
  for (const auto& g : ieee14_gen) {
    const auto i = static_cast<std::size_t>(g.bus);
    net.s_load[i] -= Complex {g.pg, 0.0};
    net.v_set[i] = g.vg;
    net.q_min[i] = g.qmin;
    net.q_max[i] = g.qmax;
  }
  for (const auto& b : ieee14_branch) {
    net.branches.push_back({
        .from = b.f,
        .to = b.t,
        .r = b.r / 100.0,
        .x = b.x / 100.0,
        .tap = b.tap,
        .b = b.b * 100.0,
    });
  }
  return net;
}

}  // namespace
}  // namespace acpf_test

TEST_CASE("AC power flow: IEEE 14 matches pandapower")  // NOLINT
{
  const auto net = ieee14();
  const auto r = acpf::solve(net, {.tolerance = 1e-11});
  REQUIRE(r.converged);
  CHECK(r.used == acpf::Method::newton);
  for (std::size_t i = 0; i < ieee14_bus.size(); ++i) {
    CAPTURE(i);
    CHECK(std::abs(r.v[i]) == doctest::Approx(ieee14_bus[i].vm).epsilon(1e-9));
    CHECK(std::arg(r.v[i]) * 180.0 / std::numbers::pi
          == doctest::Approx(ieee14_bus[i].va).epsilon(1e-8));
  }
  // slack generation (pandapower 232.393272357899 MW, −16.549 MVAr)
  CHECK(r.s_bus[0].real() == doctest::Approx(232.393272357899).epsilon(1e-9));
  CHECK(r.s_bus[0].imag() == doctest::Approx(-16.5493005413878).epsilon(1e-8));
  // terminal flows: from-end minus to-end = series loss − charging Q
  for (std::size_t k = 0; k < net.branches.size(); ++k) {
    const Complex sum = r.s_from_term[k] + r.s_to_term[k];
    CHECK(sum.real() == doctest::Approx(r.loss[k].real()).epsilon(1e-9));
  }
  // Σ injections = Σ losses (real part)
  Complex inj {};
  for (const auto& s : r.s_bus) {
    inj += s;
  }
  CHECK(inj.real() == doctest::Approx(r.total_loss().real()).epsilon(1e-9));
}

TEST_CASE("AC power flow: every sparse LU backend, one workspace")  // NOLINT
{
  const auto net = ieee14();
  const auto ref = acpf::solve(net, {.tolerance = 1e-11});
  REQUIRE(ref.converged);
  for (const auto& info : sparse_lu::available_backends()) {
    if (!info.available) {
      continue;
    }
    CAPTURE(std::string {sparse_lu::backend_name(info.backend)});
    acpf::NewtonWorkspace ws {info.backend};
    auto loaded = net;
    for (int round = 0; round < 4; ++round) {
      CAPTURE(round);
      // the same structure each round: one analysis, refactors after
      for (auto& s : loaded.s_load) {
        s *= 1.0 + (0.02 * round);
      }
      const acpf::Options opts {
          .method = acpf::Method::newton,
          .tolerance = 1e-11,
          .workspace = &ws,
      };
      const auto r = acpf::solve(loaded, opts);
      const auto cold = acpf::solve(loaded,
                                    {
                                        .method = acpf::Method::newton,
                                        .tolerance = 1e-11,
                                    });
      REQUIRE(r.converged);
      REQUIRE(cold.converged);
      CHECK(r.iterations == cold.iterations);
      for (std::size_t i = 0; i < r.v.size(); ++i) {
        CHECK(std::abs(r.v[i] - cold.v[i]) < 1e-9);
      }
    }
    CHECK(ws.analyses == 1);
    CHECK(ws.factors >= 1);
    CHECK(ws.dense_fallbacks == 0);
    CHECK(ws.solves == ws.factors + ws.refactors - ws.repivots);
    CHECK(ws.jac_nnz > 0);
    CHECK(ws.fill_nnz >= ws.jac_nnz);
    CHECK(ws.peak_bytes > 0);
    // a PV -> PQ change is another structure: re-analysed
    auto pq = net;
    pq.v_set[1] = std::numeric_limits<double>::quiet_NaN();
    pq.s_load[1] -= Complex {0.0, 30.0};
    const auto r2 = acpf::solve(pq,
                                {
                                    .method = acpf::Method::newton,
                                    .tolerance = 1e-11,
                                    .workspace = &ws,
                                });
    REQUIRE(r2.converged);
    CHECK(ws.analyses == 2);
  }
}

TEST_CASE(
    "AC power flow: a flagged builtin LU pivot takes the dense fallback")  // NOLINT
{
  const auto net = ieee14();
  const acpf::Options base {
      .method = acpf::Method::newton,
      .tolerance = 1e-11,
  };
  const auto ref = acpf::solve(net, base);
  REQUIRE(ref.converged);

  SUBCASE("the default (relative + growth check) takes no fallback")
  {
    acpf::NewtonWorkspace ws {sparse_lu::Backend::builtin};
    CHECK(ws.lu_options.pivot_mode == sparse_lu::PivotMode::relative);
    auto o = base;
    o.workspace = &ws;
    const auto r = acpf::solve(net, o);
    REQUIRE(r.converged);
    CHECK(ws.dense_fallbacks == 0);
    CHECK(r.iterations == ref.iterations);
  }

  SUBCASE("the old absolute test, no growth check: no fallback either")
  {
    sparse_lu::Options old;
    old.pivot_mode = sparse_lu::PivotMode::absolute;
    old.growth_limit = 0.0;
    acpf::NewtonWorkspace ws {sparse_lu::Backend::builtin, old};
    auto o = base;
    o.workspace = &ws;
    const auto r = acpf::solve(net, o);
    REQUIRE(r.converged);
    CHECK(ws.dense_fallbacks == 0);
    for (std::size_t i = 0; i < r.v.size(); ++i) {
      CHECK(std::abs(r.v[i] - ref.v[i]) < 1e-9);
    }
  }

  SUBCASE("every pivot flagged: the dense LU gives the same solution")
  {
    for (const auto mode :
         {sparse_lu::PivotMode::relative, sparse_lu::PivotMode::absolute})
    {
      CAPTURE(std::string {sparse_lu::pivot_mode_name(mode)});
      // a tolerance no pivot can pass: every builtin factor fails with
      // tiny_pivot and newton_step solves with the dense LU
      sparse_lu::Options strict;
      strict.pivot_mode = mode;
      strict.pivot_tolerance = 1e9;
      acpf::NewtonWorkspace ws {sparse_lu::Backend::builtin, strict};
      auto o = base;
      o.workspace = &ws;
      const auto r = acpf::solve(net, o);
      REQUIRE(r.converged);
      CHECK(ws.dense_fallbacks > 0);
      CHECK(ws.solves == 0);
      CHECK(ws.repivots == 0);  // the builtin is not re-pivoted
      CHECK(r.iterations == ref.iterations);
      for (std::size_t i = 0; i < r.v.size(); ++i) {
        CHECK(std::abs(r.v[i] - ref.v[i]) < 1e-9);
      }
    }
  }

  SUBCASE("the dense fallback is capped and the sparse error is kept")
  {
    CHECK(acpf::Options {}.max_dense_unknowns == acpf::k_max_dense_unknowns);
    sparse_lu::Options strict;
    strict.pivot_tolerance = 1e9;  // every builtin factor fails
    {
      acpf::NewtonWorkspace ws {sparse_lu::Backend::builtin, strict};
      auto o = base;
      o.workspace = &ws;
      o.max_dense_unknowns = 10;  // IEEE 14: 22 unknowns
      const auto r = acpf::solve(net, o);
      CHECK_FALSE(r.converged);
      CHECK(ws.dense_fallbacks == 0);
      CHECK(r.message.contains("singular Newton Jacobian"));
      CHECK(r.message.contains("sparse LU (builtin)"));
      CHECK(r.message.contains("dense LU fallback refused"));
    }
    {
      acpf::NewtonWorkspace ws {sparse_lu::Backend::builtin, strict};
      auto o = base;
      o.workspace = &ws;
      o.max_dense_unknowns = -1;  // no cap
      const auto r = acpf::solve(net, o);
      REQUIRE(r.converged);
      CHECK(ws.dense_fallbacks > 0);
    }
    {
      // analyze fails: its error is the reason
      sparse_lu::Options bad;
      bad.pivot_tolerance = -1.0;
      acpf::NewtonWorkspace ws {sparse_lu::Backend::builtin, bad};
      auto o = base;
      o.workspace = &ws;
      o.max_dense_unknowns = 0;
      const auto r = acpf::solve(net, o);
      CHECK_FALSE(r.converged);
      CHECK(r.message.contains("pivot_tolerance"));
      CHECK(r.message.contains("dense LU fallback refused"));
    }
  }

  SUBCASE("an invalid LU option: analyze fails, the dense LU still solves")
  {
    sparse_lu::Options bad;
    bad.pivot_tolerance = -1.0;
    acpf::NewtonWorkspace ws {sparse_lu::Backend::builtin, bad};
    auto o = base;
    o.workspace = &ws;
    const auto r = acpf::solve(net, o);
    REQUIRE(r.converged);
    CHECK(ws.dense_fallbacks > 0);
    for (std::size_t i = 0; i < r.v.size(); ++i) {
      CHECK(std::abs(r.v[i] - ref.v[i]) < 1e-9);
    }
  }
}

TEST_CASE("AC power flow: Q limits switch PV buses to PQ")  // NOLINT
{
  auto net = ieee14();
  // pandapower enforce_q_lims with gen bus 7 qmax 10, bus 5 [-3, 8]:
  // buses 1 (qmax 50), 5 and 7 end at their limits
  net.q_max[7] = 10.0;
  net.q_min[5] = -3.0;
  net.q_max[5] = 8.0;
  constexpr std::array<std::pair<double, double>, 14> pp_q {{
      {1.06, 0},
      {1.04476387936801, -0.0871573739628296},
      {1.01, -0.223088242226899},
      {1.0113391236329, -0.178900598603566},
      {1.0136106559133, -0.151951935984046},
      {1.05220269684973, -0.249012636379606},
      {1.04297292821633, -0.233396921178538},
      {1.05959717042057, -0.233396921178538},
      {1.0384945336835, -0.261933472634732},
      {1.03335846891486, -0.264810443769147},
      {1.03913931902186, -0.259289852732188},
      {1.03716984549434, -0.264436077731349},
      {1.0323219812192, -0.265900712357922},
      {1.01749737686285, -0.28173419227552},
  }};
  SUBCASE("not enforced: the PV set-points hold")
  {
    const auto r = acpf::solve(net, {.tolerance = 1e-11});
    REQUIRE(r.converged);
    CHECK(r.q_limited.empty());
    CHECK(std::abs(r.v[7]) == doctest::Approx(1.09));
  }
  SUBCASE("enforced: pandapower's point")
  {
    const auto r = acpf::solve(net, {.tolerance = 1e-11, .q_limits = true});
    REQUIRE(r.converged);
    REQUIRE(r.q_limited.size() == 14);
    CHECK(r.q_limited[1] == 1);
    CHECK(r.q_limited[2] == 0);
    CHECK(r.q_limited[5] == 1);
    CHECK(r.q_limited[7] == 1);
    CHECK(r.q_switch_rounds >= 1);
    for (std::size_t i = 0; i < 14; ++i) {
      CAPTURE(i);
      CHECK(std::abs(r.v[i]) == doctest::Approx(pp_q[i].first).epsilon(1e-9));
      CHECK(std::arg(r.v[i]) == doctest::Approx(pp_q[i].second).epsilon(1e-8));
    }
    // generation at the limits: Q_g = Im(s_bus) + Im(s_load)
    CHECK(r.s_bus[7].imag() + net.s_load[7].imag() == doctest::Approx(10.0));
    CHECK(r.s_bus[5].imag() + net.s_load[5].imag() == doctest::Approx(8.0));
    CHECK(r.s_bus[1].imag() + net.s_load[1].imag() == doctest::Approx(50.0));
  }
  SUBCASE("a lower limit binds")
  {
    net.q_min[2] = 30.0;  // bus 2 needs 25.08 MVAr: held at 30
    const auto r = acpf::solve(net, {.tolerance = 1e-11, .q_limits = true});
    REQUIRE(r.converged);
    CHECK(r.q_limited[2] == -1);
    CHECK(r.s_bus[2].imag() + net.s_load[2].imag() == doctest::Approx(30.0));
    CHECK(std::abs(r.v[2]) > 1.01);  // more Q than needed raises |V|
  }
  SUBCASE("sweep refuses PV buses")
  {
    const auto r = acpf::solve(net, {.method = acpf::Method::sweep});
    CHECK_FALSE(r.converged);
  }
}

TEST_CASE("AC power flow: DC-angle cold start")  // NOLINT
{
  SUBCASE("IEEE 14: same point, no more iterations than flat")
  {
    const auto net = ieee14();
    const auto flat = acpf::solve(net, {.tolerance = 1e-11});
    const auto dc = acpf::solve(
        net, {.tolerance = 1e-11, .cold_start = acpf::ColdStart::dc});
    REQUIRE(flat.converged);
    REQUIRE(dc.converged);
    CHECK(dc.iterations <= flat.iterations);
    for (std::size_t i = 0; i < ieee14_bus.size(); ++i) {
      CAPTURE(i);
      CHECK(std::abs(dc.v[i] - flat.v[i]) < 1e-9);
    }
    // the DC start is a valid start: one Newton iteration from it, with
    // the tolerance loose, does not move far from the DC angles
    const auto one = acpf::solve(net,
                                 {
                                     .method = acpf::Method::newton,
                                     .max_iterations = 0,
                                     .cold_start = acpf::ColdStart::dc,
                                 });
    for (std::size_t i = 1; i < ieee14_bus.size(); ++i) {
      CAPTURE(i);
      if (std::isfinite(one.v[i].real())) {
        // within 0.05 rad of the AC angle
        CHECK(std::abs(std::arg(one.v[i]) - std::arg(flat.v[i])) < 0.05);
      }
    }
  }
  SUBCASE("two buses: the DC angle is -P·x")
  {
    // lossless line: θ_DC = −P·x exactly; with a phase shift +shift
    acpf::Network net {
        .slack = 0,
        .s_load = {Complex {}, Complex {0.5, 0.0}},
        .b_shunt = {0.0, 0.0},
        .branches =
            {
                {.from = 0, .to = 1, .r = 0.0, .x = 0.2},
            },
        .v_set = {1.0, 1.0},
    };
    for (const double shift : {0.0, 0.05}) {
      CAPTURE(shift);
      net.branches[0].shift = shift;
      const auto r = acpf::solve(net,
                                 {
                                     .method = acpf::Method::newton,
                                     .max_iterations = 0,
                                     .cold_start = acpf::ColdStart::dc,
                                 });
      REQUIRE(std::isfinite(r.v[1].real()));
      CHECK(std::arg(r.v[1]) == doctest::Approx(-(0.5 * 0.2) - shift));
      CHECK(std::abs(r.v[1]) == doctest::Approx(1.0));
      const auto ok = acpf::solve(net,
                                  {
                                      .method = acpf::Method::newton,
                                      .cold_start = acpf::ColdStart::dc,
                                  });
      CHECK(ok.converged);
      // exact AC: sin(θ0 − θ1 − shift) = P·x
      CHECK(std::sin(-std::arg(ok.v[1]) - shift)
            == doctest::Approx(0.5 * 0.2).epsilon(1e-9));
    }
  }
  SUBCASE("a zero-reactance cut keeps the flat start")
  {
    acpf::Network net {
        .slack = 0,
        .s_load = {Complex {}, Complex {0.1, 0.0}},
        .b_shunt = {0.0, 0.0},
        .branches =
            {
                {.from = 0, .to = 1, .r = 0.05, .x = 0.0},
            },
    };
    const auto r = acpf::solve(net,
                               {
                                   .method = acpf::Method::newton,
                                   .cold_start = acpf::ColdStart::dc,
                               });
    CHECK(r.converged);
  }
}

TEST_CASE("AC power flow: phase-shift cold start")  // NOLINT
{
  // 0 —Yd 30° (shift at 0)→ 1 —line→ 2 ←Yd 150° (shift at 3)— 3: the
  // shifts put bus 1 and 2 at −30° and bus 3 at −30° + 150° at no load
  constexpr double deg = std::numbers::pi / 180.0;
  acpf::Network net {
      .slack = 0,
      .s_load = {Complex {}, Complex {}, Complex {}, Complex {}},
      .b_shunt = {0.0, 0.0, 0.0, 0.0},
      .branches =
          {
              {.from = 0, .to = 1, .r = 0.0, .x = 0.1, .shift = 30.0 * deg},
              {.from = 1, .to = 2, .r = 0.01, .x = 0.1},
              {.from = 3, .to = 2, .r = 0.0, .x = 0.1, .shift = 150.0 * deg},
          },
  };
  const acpf::Options start_only {
      .method = acpf::Method::newton,
      .max_iterations = 0,
      .cold_start = acpf::ColdStart::shifted,
  };
  const auto s0 = acpf::solve(net, start_only);
  REQUIRE(std::isfinite(s0.v[3].real()));
  CHECK(std::arg(s0.v[1]) == doctest::Approx(-30.0 * deg));
  CHECK(std::arg(s0.v[2]) == doctest::Approx(-30.0 * deg));
  // bus 3 is the from side of the 150° unit: θ3 = θ2 + 150°
  CHECK(std::arg(s0.v[3]) == doctest::Approx(120.0 * deg));
  CHECK(std::abs(s0.v[3]) == doctest::Approx(1.0));
  // at no load that start is the solution
  const auto noload = acpf::solve(net,
                                  {.method = acpf::Method::newton,
                                   .tolerance = 1e-12,
                                   .cold_start = acpf::ColdStart::shifted});
  REQUIRE(noload.converged);
  CHECK(noload.iterations <= 1);
  CHECK(std::abs(noload.v[3] - s0.v[3]) < 1e-9);

  // loaded: converges from the shifted start, to the point the DC start
  // (which carries the shifts as injections) reaches too
  net.s_load[2] = Complex {0.8, 0.3};
  net.s_load[3] = Complex {0.4, 0.1};
  const auto sh = acpf::solve(net,
                              {.method = acpf::Method::newton,
                               .tolerance = 1e-12,
                               .cold_start = acpf::ColdStart::shifted});
  const auto dc = acpf::solve(net,
                              {.method = acpf::Method::newton,
                               .tolerance = 1e-12,
                               .cold_start = acpf::ColdStart::dc});
  REQUIRE(sh.converged);
  REQUIRE(dc.converged);
  for (std::size_t i = 0; i < 4; ++i) {
    CAPTURE(i);
    CHECK(std::abs(sh.v[i] - dc.v[i]) < 1e-9);
  }
}

TEST_CASE("AC power flow: phase shifter")  // NOLINT
{
  // two parallel paths 0 → 1; a shift on one of them moves P between
  // them (the shifted path carries less A→B flow for a positive shift
  // of the from-side angle reference, MATPOWER convention)
  acpf::Network net {
      .slack = 0,
      .s_load = {Complex {}, Complex {2.0, 0.5}},
      .b_shunt = {0.0, 0.0},
      .branches =
          {
              {.from = 0, .to = 1, .r = 0.001, .x = 0.01},
              {.from = 0, .to = 1, .r = 0.001, .x = 0.01},
          },
  };
  const auto base = acpf::solve(net, {.method = acpf::Method::newton});
  REQUIRE(base.converged);
  CHECK(base.s_from[0].real() == doctest::Approx(base.s_from[1].real()));
  net.branches[1].shift = 0.01;
  const auto sh = acpf::solve(net);
  REQUIRE(sh.converged);
  CHECK(sh.used == acpf::Method::newton);
  CHECK(sh.s_from[1].real() < sh.s_from[0].real() - 0.5);
  // still balanced: Σ sending = load + losses
  const double sent = sh.s_from[0].real() + sh.s_from[1].real();
  CHECK(sent == doctest::Approx(2.0 + sh.total_loss().real()).epsilon(1e-9));
  CHECK_FALSE(acpf::solve(net, {.method = acpf::Method::sweep}).converged);
}

TEST_CASE("AC power flow: sparse Newton matches the sweep on a ring")  // NOLINT
{
  // 30-bus ring with chords: the sweep / compensation result and the
  // sparse Newton result agree
  acpf::Network net;
  constexpr int n = 30;
  net.s_load.resize(n);
  net.b_shunt.assign(n, 0.0);
  for (int i = 1; i < n; ++i) {
    net.s_load[static_cast<std::size_t>(i)] =
        Complex {0.05 + (0.001 * i), 0.02};
  }
  for (int i = 0; i < n; ++i) {
    net.branches.push_back(
        {.from = i, .to = (i + 1) % n, .r = 0.002, .x = 0.006});
  }
  for (int i = 0; i < n; i += 7) {
    net.branches.push_back(
        {.from = i, .to = (i + 13) % n, .r = 0.004, .x = 0.01});
  }
  const auto sw = acpf::solve(net, {.method = acpf::Method::sweep});
  const auto nr = acpf::solve(net, {.method = acpf::Method::newton});
  REQUIRE(sw.converged);
  REQUIRE(nr.converged);
  CHECK(max_dv(sw, nr) < 1e-9);
  CHECK(nr.iterations <= 6);
}

TEST_CASE("AC power flow: voltage sensitivities")  // NOLINT
{
  // ∂|V_i|/∂(P_j, Q_j) against central finite differences of the
  // solved flow, IEEE 14 (PV buses 1, 2, 5, 7; PQ buses tested)
  const auto net = ieee14();
  const acpf::Options opts {.method = acpf::Method::newton, .tolerance = 1e-12};
  const auto base = acpf::solve(net, opts);
  REQUIRE(base.converged);
  const std::array<int, 3> targets {4, 9, 13};
  const auto sens = acpf::voltage_sensitivities(net, base, targets, 0.0);
  REQUIRE(sens.size() == targets.size());
  constexpr double h = 1e-2;  // [MW]
  for (const int j : {3, 8, 12}) {
    for (const bool reactive : {false, true}) {
      CAPTURE(j);
      CAPTURE(reactive);
      // an injection is a negative consumption
      const Complex d = reactive ? Complex {0.0, h} : Complex {h, 0.0};
      auto up = net;
      up.s_load[static_cast<std::size_t>(j)] -= d;
      auto dn = net;
      dn.s_load[static_cast<std::size_t>(j)] += d;
      const auto ru = acpf::solve(up, opts);
      const auto rd = acpf::solve(dn, opts);
      REQUIRE(ru.converged);
      REQUIRE(rd.converged);
      for (std::size_t t = 0; t < targets.size(); ++t) {
        const auto i = static_cast<std::size_t>(targets[t]);
        CAPTURE(i);
        const double fd = (std::abs(ru.v[i]) - std::abs(rd.v[i])) / (2.0 * h);
        double an = 0.0;
        for (const auto& [bus, dp, dq] : sens[t].terms) {
          if (bus == j) {
            an = reactive ? dq : dp;
          }
        }
        CHECK(an == doctest::Approx(fd).epsilon(1e-3).scale(1e-6));
      }
    }
  }
  SUBCASE("PV and slack buses get no terms; prune drops small entries")
  {
    const std::array<int, 3> pv {0, 1, 2};  // slack, PV, PV
    const auto none = acpf::voltage_sensitivities(net, base, pv);
    for (const auto& vs : none) {
      CHECK(vs.terms.empty());
    }
    const auto all = acpf::voltage_sensitivities(net, base, targets, 0.0);
    const auto pruned = acpf::voltage_sensitivities(net, base, targets, 0.5);
    for (std::size_t t = 0; t < targets.size(); ++t) {
      CHECK(pruned[t].terms.size() <= all[t].terms.size());
      CHECK_FALSE(pruned[t].terms.empty());
    }
  }
}

TEST_CASE("sparse LU threshold: AC power flow Newton converges")  // NOLINT
{
  // a 4x4 meshed grid, two PV buses: the Newton Jacobian factored with
  // threshold pivoting gives the static order's voltages
  const int side = 4;
  const int nb = side * side;
  acpf::Network net;
  net.slack = 0;
  net.s_load.assign(static_cast<std::size_t>(nb), {0.03, 0.01});
  net.b_shunt.assign(static_cast<std::size_t>(nb), 0.0);
  net.v_set.assign(static_cast<std::size_t>(nb),
                   std::numeric_limits<double>::quiet_NaN());
  net.v_set[5] = 1.02;
  net.v_set[10] = 1.01;
  net.s_load[5] = {-0.2, 0.0};
  for (int r = 0; r < side; ++r) {
    for (int c = 0; c < side; ++c) {
      const int i = (r * side) + c;
      if (c + 1 < side) {
        net.branches.push_back({.from = i, .to = i + 1, .r = 0.01, .x = 0.05});
      }
      if (r + 1 < side) {
        net.branches.push_back(
            {.from = i, .to = i + side, .r = 0.01, .x = 0.05});
      }
    }
  }
  acpf::Options o;
  o.method = acpf::Method::newton;
  acpf::NewtonWorkspace ws_static;
  o.workspace = &ws_static;
  const auto r0 = acpf::solve(net, o);
  REQUIRE(r0.converged);
  for (const auto ord :
       {sparse_lu::Ordering::natural, sparse_lu::Ordering::btf})
  {
    CAPTURE(sparse_lu::ordering_name(ord));
    sparse_lu::Options lu;
    lu.pivoting = sparse_lu::Pivoting::threshold;
    lu.ordering = ord;
    lu.threshold_u = 0.1;
    lu.scaling = sparse_lu::Scaling::max;
    acpf::NewtonWorkspace ws(sparse_lu::Backend::builtin, lu);
    o.workspace = &ws;
    const auto r1 = acpf::solve(net, o);
    REQUIRE(r1.converged);
    CHECK(ws.dense_fallbacks == 0);
    for (int i = 0; i < nb; ++i) {
      CHECK(std::abs(r1.v[static_cast<std::size_t>(i)]
                     - r0.v[static_cast<std::size_t>(i)])
            <= 1e-9);
    }
  }
}

namespace acpf_test
{
namespace
{

/// A meshed 6-bus network whose bus 1 has a cancelling admittance
/// diagonal: a line to the slack (b = 10) and two series-compensated
/// branches (x < 0, b = −5 each), so Y_11 = 0 and, at a flat start, the
/// Newton pivots dP_1/dθ_1 and dQ_1/d|V|_1 are exactly 0.  Bus 1 has the
/// least degree (2, the slack left out), so the minimum-degree order
/// eliminates it first and the builtin static order fails on it.  The
/// paths through bus 1 keep a nonzero net reactance: the system is
/// regular.
acpf::Network cancelling_diagonal()
{
  return acpf::Network {
      .slack = 0,
      .v_slack = 1.0,
      .s_load =
          {
              Complex {},
              Complex {0.05, 0.01},
              Complex {0.2, 0.05},
              Complex {0.2, 0.05},
              Complex {0.1, 0.02},
              Complex {0.1, 0.02},
          },
      .b_shunt = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
      .branches =
          {
              {.from = 0, .to = 1, .r = 0.0, .x = 0.1},
              {.from = 1, .to = 2, .r = 0.0, .x = -0.2},
              {.from = 1, .to = 3, .r = 0.0, .x = -0.2},
              {.from = 0, .to = 2, .r = 0.0, .x = 0.15},
              {.from = 0, .to = 3, .r = 0.0, .x = 0.15},
              {.from = 2, .to = 3, .r = 0.0, .x = 0.3},
              {.from = 2, .to = 4, .r = 0.0, .x = 0.2},
              {.from = 3, .to = 4, .r = 0.0, .x = 0.2},
              {.from = 4, .to = 5, .r = 0.0, .x = 0.2},
              {.from = 2, .to = 5, .r = 0.0, .x = 0.25},
              {.from = 3, .to = 5, .r = 0.0, .x = 0.25},
          },
  };
}

}  // namespace
}  // namespace acpf_test

TEST_CASE("AC power flow: newton_step re-pivots only where it can")  // NOLINT
{
  using sparse_lu::Backend;
  using sparse_lu::Pivoting;
  sparse_lu::Options st;
  CHECK_FALSE(acpf::refactor_repivots(Backend::builtin, st));
  // the builtin static order with the fallback re-pivots inside gtopt-lu
  st.threshold_fallback = true;
  CHECK_FALSE(acpf::refactor_repivots(Backend::builtin, st));
  sparse_lu::Options th;
  th.pivoting = Pivoting::threshold;
  CHECK(acpf::refactor_repivots(Backend::builtin, th));
  for (const auto b : {Backend::klu, Backend::superlu, Backend::eigen}) {
    CAPTURE(std::string {sparse_lu::backend_name(b)});
    CHECK(acpf::refactor_repivots(b, sparse_lu::Options {}));
    CHECK(acpf::refactor_repivots(b, th));
  }
}

TEST_CASE(
    "AC power flow: a failed static order re-pivots before the dense LU")  // NOLINT
{
  const auto net = acpf_test::cancelling_diagonal();
  const acpf::Options base {
      .method = acpf::Method::newton,
      .tolerance = 1e-11,
  };
  // reference: every builtin pivot flagged, the dense LU solves each step
  sparse_lu::Options dense_only;
  dense_only.pivot_tolerance = 1e9;
  acpf::NewtonWorkspace wd {sparse_lu::Backend::builtin, dense_only};
  auto od = base;
  od.workspace = &wd;
  const auto ref = acpf::solve(net, od);
  REQUIRE(ref.converged);
  REQUIRE(wd.dense_fallbacks > 0);
  REQUIRE(wd.solves == 0);

  SUBCASE("threshold fallback on (the AC check default)")
  {
    sparse_lu::Options o;
    o.threshold_fallback = true;
    acpf::NewtonWorkspace ws {sparse_lu::Backend::builtin, o};
    auto opts = base;
    opts.workspace = &ws;
    const auto r = acpf::solve(net, opts);
    REQUIRE(r.converged);
    REQUIRE(ws.numeric.has_value());
    // the static order failed and gtopt-lu re-pivoted: no dense LU, and
    // no newton_step re-pivot either (the builtin does it itself)
    CHECK(ws.numeric->stats().threshold_fallbacks >= 1);
    CHECK(ws.dense_fallbacks == 0);
    CHECK(ws.repivots == 0);
    CHECK(ws.solves > 0);
    CHECK(r.iterations == ref.iterations);
    CHECK(acpf_test::max_dv(r, ref) < 1e-9);
  }

  SUBCASE("threshold fallback off: straight to the dense LU")
  {
    acpf::NewtonWorkspace ws {sparse_lu::Backend::builtin,
                              sparse_lu::Options {}};
    REQUIRE_FALSE(ws.lu_options.threshold_fallback);
    auto opts = base;
    opts.workspace = &ws;
    const auto r = acpf::solve(net, opts);
    REQUIRE(r.converged);
    CHECK(ws.dense_fallbacks >= 1);
    CHECK(ws.repivots == 0);
    if (ws.numeric) {
      CHECK(ws.numeric->stats().threshold_fallbacks == 0);
    }
    CHECK(r.iterations == ref.iterations);
    CHECK(acpf_test::max_dv(r, ref) < 1e-9);
  }
}

TEST_CASE("AC power flow: the IEEE 14 Jacobian on the pinned LU")  // NOLINT
{
  // the converged Newton Jacobian of IEEE 14 (PV buses, meshed), factored
  // afresh with the library defaults: the static order factors it, no
  // fallback, a backward-stable solve
  const auto net = acpf_test::ieee14();
  acpf::NewtonWorkspace ws {sparse_lu::Backend::builtin};
  const auto r = acpf::solve(net,
                             {
                                 .method = acpf::Method::newton,
                                 .tolerance = 1e-11,
                                 .workspace = &ws,
                             });
  REQUIRE(r.converged);
  REQUIRE(ws.symbolic);
  const auto& p = ws.symbolic->pattern();
  const auto n = static_cast<std::size_t>(p.n);
  auto sym = sparse_lu::analyze(sparse_lu::Backend::builtin, p);
  REQUIRE(sym.has_value());
  sparse_lu::Numeric num(*sym);
  REQUIRE(num.factor(ws.values).has_value());
  CHECK(num.stats().threshold_fallbacks == 0);
  CHECK(num.stats().last_growth < 10.0);
  // b = J·1, x = J⁻¹ b
  std::vector<double> b(n, 0.0);
  double amax = 0.0;
  std::vector<double> rowsum(n, 0.0);
  for (Index c = 0; c < p.n; ++c) {
    for (Index q = p.col_ptr[c]; q < p.col_ptr[c + 1]; ++q) {
      const auto row = static_cast<std::size_t>(p.row_idx[q]);
      b[row] += ws.values[q];
      rowsum[row] += std::abs(ws.values[q]);
    }
  }
  for (const double s : rowsum) {
    amax = std::max(amax, s);
  }
  auto x = b;
  REQUIRE(num.solve(x).has_value());
  std::vector<double> res = b;
  double xmax = 0.0;
  for (Index c = 0; c < p.n; ++c) {
    const auto uc = static_cast<std::size_t>(c);
    xmax = std::max(xmax, std::abs(x[uc]));
    for (Index q = p.col_ptr[c]; q < p.col_ptr[c + 1]; ++q) {
      res[static_cast<std::size_t>(p.row_idx[q])] -= ws.values[q] * x[uc];
    }
  }
  double rmax = 0.0;
  double bmax = 0.0;
  for (std::size_t i = 0; i < n; ++i) {
    rmax = std::max(rmax, std::abs(res[i]));
    bmax = std::max(bmax, std::abs(b[i]));
  }
  CHECK(rmax / ((amax * xmax) + bmax) < 1e-14);
}

TEST_CASE(  // NOLINT
    "AC power flow: the dense fallback solves the original mismatch "
    "(#1214)")
{
  // J = [[d, 1], [1, d]], d = 1e-200, on the builtin static order with no
  // pivot test and no growth limit: the factor takes the pivot d and the
  // sparse solve overflows (l_10 * f_0 = 1e400), leaving a non-finite x
  // in f.  The dense LU must solve the ORIGINAL f = (1e200, 0):
  // x = (-1, 1e200) up to d^2.
  constexpr double d = 1e-200;
  sparse_lu::Options o;
  o.pivot_tolerance = 0.0;
  o.growth_limit = 0.0;
  acpf::NewtonWorkspace ws {sparse_lu::Backend::builtin, o};
  const sparse_lu::Pattern p {
      .n = 2,
      .col_ptr = {0, 2, 4},
      .row_idx = {0, 1, 0, 1},
  };
  auto sym = sparse_lu::analyze(sparse_lu::Backend::builtin, p, o);
  REQUIRE(sym.has_value());
  ws.symbolic = *sym;
  ws.numeric.emplace(ws.symbolic);
  ws.values = {d, 1.0, 1.0, d};

  std::vector<double> f {1e200, 0.0};
  std::string why;
  REQUIRE(acpf::detail::newton_linear_solve(ws, f, -1, why));
  CHECK(ws.dense_fallbacks == 1);
  CHECK(ws.solves == 0);
  CAPTURE(ws.lu_error);
  REQUIRE(std::isfinite(f[0]));
  REQUIRE(std::isfinite(f[1]));
  CHECK(f[0] == doctest::Approx(-1.0));
  CHECK(f[1] == doctest::Approx(1e200));

  SUBCASE("a NaN in J: no re-pivot, and the dense LU refuses it")
  {
    // threshold pivoting re-pivots a failed refactor
    // (refactor_repivots), but not one that failed on a NaN in J
    sparse_lu::Options th;
    th.pivoting = sparse_lu::Pivoting::threshold;
    acpf::NewtonWorkspace wt {sparse_lu::Backend::builtin, th};
    REQUIRE(acpf::refactor_repivots(wt.backend, wt.lu_options));
    auto st = sparse_lu::analyze(sparse_lu::Backend::builtin, p, th);
    REQUIRE(st.has_value());
    wt.symbolic = *st;
    wt.numeric.emplace(wt.symbolic);
    wt.values = {2.0, 1.0, 1.0, 2.0};
    std::vector<double> g {3.0, 3.0};
    std::string why_ok;
    REQUIRE(acpf::detail::newton_linear_solve(wt, g, -1, why_ok));
    CHECK(g[0] == doctest::Approx(1.0));
    wt.values = {std::numeric_limits<double>::quiet_NaN(), 1.0, 1.0, 2.0};
    g = {3.0, 3.0};
    std::string why_nan;
    CHECK_FALSE(acpf::detail::newton_linear_solve(wt, g, -1, why_nan));
    CHECK(wt.repivots == 0);
    CHECK(why_nan.find("dense LU") != std::string::npos);
  }
}

TEST_CASE(  // NOLINT
    "AC power flow: the dense LU rejects relatively singular and "
    "non-finite systems (#1214)")
{
  SUBCASE("a well-conditioned system solves")
  {
    std::vector<double> a {
        4.0,
        1.0,
        2.0,
        3.0,
    };
    std::vector<double> b {
        6.0,
        8.0,
    };
    REQUIRE(acpf::detail::dense_lu_solve(a, b, 2));
    CHECK(b[0] == doctest::Approx(1.0));
    CHECK(b[1] == doctest::Approx(2.0));
  }
  SUBCASE("a pivot 1e-16 relative to max|A| is singular")
  {
    // rows 1e10 * (1, 1) and (1, 1 + 1e-6): kappa ~ 1e16; the second
    // pivot 1e-6 passed the old absolute 1e-300 floor.
    std::vector<double> a {
        1e10,
        1e10,
        1.0,
        1.0 + 1e-6,
    };
    std::vector<double> b {
        1.0,
        1.0,
    };
    CHECK_FALSE(acpf::detail::dense_lu_solve(a, b, 2));
  }
  SUBCASE("a NaN in b or A is refused, never a non-finite x")
  {
    std::vector<double> a {
        1.0,
        0.0,
        0.0,
        1.0,
    };
    std::vector<double> b {
        std::numeric_limits<double>::quiet_NaN(),
        1.0,
    };
    CHECK_FALSE(acpf::detail::dense_lu_solve(a, b, 2));
    std::vector<double> an {
        1.0,
        std::numeric_limits<double>::infinity(),
        0.0,
        1.0,
    };
    std::vector<double> bn {
        1.0,
        1.0,
    };
    CHECK_FALSE(acpf::detail::dense_lu_solve(an, bn, 2));
  }
  SUBCASE("an overflowing x is refused")
  {
    std::vector<double> a {
        1e-300,
        0.0,
        0.0,
        1e-300,
    };
    std::vector<double> b {
        1e300,
        1.0,
    };
    CHECK_FALSE(acpf::detail::dense_lu_solve(a, b, 2));
  }
}
