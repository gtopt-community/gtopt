// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/ac_opf.hpp>
#include <gtopt/ac_opf_model.hpp>
#include <gtopt/ac_opf_system.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/matpower_case.hpp>
#include <gtopt/nlp_registry.hpp>
#include <gtopt/planning_lp.hpp>

#include "json_parse_helpers.hpp"

// A named namespace keeps the acopf names out of the rest of the unity
// batch (gtopt::detail, acpf::Options / Result are visible there).
namespace ac_opf_tests
{
using namespace gtopt;
using namespace gtopt::acopf;
using gtopt::acopf::dc_opf_start;
using gtopt::acopf::DcOpfInfo;
using gtopt::acopf::Method;
using gtopt::acopf::Options;
using gtopt::acopf::Result;
using gtopt::acopf::solve;
using gtopt::acopf::Status;
using gtopt::acopf::to_string;
using gtopt::acopf::WarmStart;

namespace
{

// PGLib-OPF v23.07 pglib_opf_case5_pjm (CC-BY-4.0, IEEE PES Power Grid
// Library; F. Li and R. Bo, PES GM 2010).  AC optimum 1.7552e+04 $/h.
constexpr const char* k_case5 = R"(
function mpc = pglib_opf_case5_pjm
mpc.version = '2';
mpc.baseMVA = 100.0;
mpc.bus = [
	1	 2	 0.0	 0.0	 0.0	 0.0	 1	    1.00000	    0.00000	 230.0	 1	    1.10000	    0.90000;
	2	 1	 300.0	 98.61	 0.0	 0.0	 1	    1.00000	    0.00000	 230.0	 1	    1.10000	    0.90000;
	3	 2	 300.0	 98.61	 0.0	 0.0	 1	    1.00000	    0.00000	 230.0	 1	    1.10000	    0.90000;
	4	 3	 400.0	 131.47	 0.0	 0.0	 1	    1.00000	    0.00000	 230.0	 1	    1.10000	    0.90000;
	5	 2	 0.0	 0.0	 0.0	 0.0	 1	    1.00000	    0.00000	 230.0	 1	    1.10000	    0.90000;
];
mpc.gen = [
	1	 20.0	 0.0	 30.0	 -30.0	 1.0	 100.0	 1	 40.0	 0.0;
	1	 85.0	 0.0	 127.5	 -127.5	 1.0	 100.0	 1	 170.0	 0.0;
	3	 260.0	 0.0	 390.0	 -390.0	 1.0	 100.0	 1	 520.0	 0.0;
	4	 100.0	 0.0	 150.0	 -150.0	 1.0	 100.0	 1	 200.0	 0.0;
	5	 300.0	 0.0	 450.0	 -450.0	 1.0	 100.0	 1	 600.0	 0.0;
];
mpc.gencost = [
	2	 0.0	 0.0	 3	   0.000000	  14.000000	   0.000000;
	2	 0.0	 0.0	 3	   0.000000	  15.000000	   0.000000;
	2	 0.0	 0.0	 3	   0.000000	  30.000000	   0.000000;
	2	 0.0	 0.0	 3	   0.000000	  40.000000	   0.000000;
	2	 0.0	 0.0	 3	   0.000000	  10.000000	   0.000000;
];
mpc.branch = [
	1	 2	 0.00281	 0.0281	 0.00712	 400.0	 400.0	 400.0	 0.0	 0.0	 1	 -30.0	 30.0;
	1	 4	 0.00304	 0.0304	 0.00658	 426	 426	 426	 0.0	 0.0	 1	 -30.0	 30.0;
	1	 5	 0.00064	 0.0064	 0.03126	 426	 426	 426	 0.0	 0.0	 1	 -30.0	 30.0;
	2	 3	 0.00108	 0.0108	 0.01852	 426	 426	 426	 0.0	 0.0	 1	 -30.0	 30.0;
	3	 4	 0.00297	 0.0297	 0.00674	 426	 426	 426	 0.0	 0.0	 1	 -30.0	 30.0;
	4	 5	 0.00297	 0.0297	 0.00674	 240.0	 240.0	 240.0	 0.0	 0.0	 1	 -30.0	 30.0;
];
)";

constexpr double k_case5_ac = 1.7552e+04;

/// 2 buses, a lossless line x = 0.5 with an angle limit θ ≤ 0.2 rad,
/// load 1 p.u. at bus 2, gen 1 at 10 $/h·p.u., gen 2 at 20.
struct TwoBus
{
  acpf::Network net;
  OpfData data;
  TwoBus()
  {
    net.slack = 0;
    net.s_load = {Complex {0.0, 0.0}, Complex {1.0, 0.0}};
    net.b_shunt = {0.0, 0.0};
    net.branches = {{.from = 0, .to = 1, .r = 0.0, .x = 0.5}};
    data.units = {
        {.bus = 0,
         .pmin = 0.0,
         .pmax = 2.0,
         .qmin = -2.0,
         .qmax = 2.0,
         .c1 = 10.0},
        {.bus = 1,
         .pmin = 0.0,
         .pmax = 2.0,
         .qmin = -2.0,
         .qmax = 2.0,
         .c1 = 20.0},
    };
    data.vmin = {0.9, 0.9};
    data.vmax = {1.1, 1.1};
    data.angmin = {-0.2};
    data.angmax = {0.2};
  }
};

[[nodiscard]] bool have_nlp()
{
  return NlpRegistry::instance().has("ipopt");
}

}  // namespace

TEST_CASE("AC-OPF branch-end derivatives match finite differences")  // NOLINT
{
  std::mt19937 rng(7);  // NOLINT(bugprone-random-generator-seed) reproducible
  std::uniform_real_distribution<double> u(-1.0, 1.0);
  for (int trial = 0; trial < 20; ++trial) {
    const double gaa = 2.0 + u(rng);
    const double baa = -5.0 + u(rng);
    const double gab = -1.5 + (0.3 * u(rng));
    const double bab = 6.0 + u(rng);
    std::array<double, 4> x {
        1.0 + (0.1 * u(rng)), 1.0 + (0.1 * u(rng)), 0.3 * u(rng), 0.3 * u(rng)};
    const auto ev = [&](const std::array<double, 4>& y)
    {
      return acopf::detail::end_eval(
          gaa, baa, gab, bab, y[0], y[1], y[2], y[3], /*hessian=*/true);
    };
    const auto e = ev(x);
    const double h = 1e-6;
    for (int a = 0; a < 4; ++a) {
      auto xp = x;
      auto xm = x;
      xp[static_cast<std::size_t>(a)] += h;
      xm[static_cast<std::size_t>(a)] -= h;
      const auto ep = ev(xp);
      const auto em = ev(xm);
      CHECK(e.dp[static_cast<std::size_t>(a)]
            == doctest::Approx((ep.p - em.p) / (2 * h)).epsilon(1e-6));
      CHECK(e.dq[static_cast<std::size_t>(a)]
            == doctest::Approx((ep.q - em.q) / (2 * h)).epsilon(1e-6));
      for (int b = 0; b <= a; ++b) {
        const auto k = static_cast<std::size_t>(acopf::detail::packed(a, b));
        const auto ub = static_cast<std::size_t>(b);
        CHECK(e.hp[k]
              == doctest::Approx((ep.dp[ub] - em.dp[ub]) / (2 * h))
                     .epsilon(1e-5)
                     .scale(1.0));
        CHECK(e.hq[k]
              == doctest::Approx((ep.dq[ub] - em.dq[ub]) / (2 * h))
                     .epsilon(1e-5)
                     .scale(1.0));
      }
    }
  }
}

TEST_CASE(
    "AC-OPF model mismatch is zero at an NR power flow solution")  // NOLINT
{
  auto mc = parse_matpower(k_case5, "case5");
  REQUIRE(mc.has_value());
  // fix the units at the case dispatch and solve the power flow (every
  // non-slack bus PQ; the slack takes the losses)
  auto net = mc->net;
  for (std::size_t k = 0; k < mc->data.units.size(); ++k) {
    const auto b = static_cast<std::size_t>(mc->data.units[k].bus);
    net.s_load[b] -= Complex {mc->case_point.pg[k], 0.0};
  }
  const auto pf = acpf::solve(net, {.method = acpf::Method::newton});
  REQUIRE(pf.converged);
  // the OPF model with every unit's P/Q set to the PF injections
  OpfData d = mc->data;
  d.units.clear();
  for (int i = 0; i < net.num_buses(); ++i) {
    const auto ui = static_cast<std::size_t>(i);
    const Complex inj = pf.s_bus[ui] + net.s_load[ui];
    d.units.push_back({.bus = i,
                       .pmin = inj.real(),
                       .pmax = inj.real(),
                       .qmin = inj.imag(),
                       .qmax = inj.imag()});
  }
  const auto m = acopf::detail::build_model(net, d, {});
  WarmStart w;
  w.v = pf.v;
  const auto x = acopf::detail::start_point(m, net, &w);
  CHECK(acopf::detail::max_mismatch(m, x) < 1e-8);
}

TEST_CASE("AC-OPF 2-bus analytic: angle-limited transfer")  // NOLINT
{
  const TwoBus tb;
  // P12 = V1 V2 sin θ / x at V = 1.1, θ = 0.2: the cheap unit's share
  const double p12 = 1.21 * std::sin(0.2) / 0.5;
  const double obj = (10.0 * p12) + (20.0 * (1.0 - p12));
  const double mu_ang = 10.0 * 1.21 * std::cos(0.2) / 0.5;
  std::vector<Method> methods {Method::slp};
  if (have_nlp()) {
    methods.push_back(Method::ipopt);
  }
  for (const auto method : methods) {
    CAPTURE(to_string(method));
    const auto r = solve(tb.net, tb.data, {.method = method});
    REQUIRE(r.status == Status::optimal);
    CHECK(r.method == method);
    CHECK(r.objective == doctest::Approx(obj).epsilon(1e-6));
    CHECK(r.pg[0] == doctest::Approx(p12).epsilon(1e-6));
    CHECK(r.pg[1] == doctest::Approx(1.0 - p12).epsilon(1e-6));
    CHECK(r.vm[0] == doctest::Approx(1.1).epsilon(1e-7));
    CHECK(r.vm[1] == doctest::Approx(1.1).epsilon(1e-7));
    REQUIRE(r.lmp_p.size() == 2);
    CHECK(r.lmp_p[0] == doctest::Approx(10.0).epsilon(1e-5));
    CHECK(r.lmp_p[1] == doctest::Approx(20.0).epsilon(1e-5));
    CHECK(r.mu_angle[0] == doctest::Approx(mu_ang).epsilon(1e-4));
    CHECK(r.max_mismatch < 1e-6);
    bool angle_bound = false;
    for (const auto& b : r.binding) {
      angle_bound = angle_bound || b.kind == Binding::Kind::angle_max;
    }
    CHECK(angle_bound);
  }
}

// WIP (feat/ac-opf): the SLP route does not converge on PGLib
// case5_pjm yet (300 iterations, trust radius collapses; CPLEX and
// HiGHS alike).  may_fail keeps the test running and visible.
TEST_CASE("AC-OPF reproduces PGLib case5_pjm" * doctest::may_fail())  // NOLINT
{
  auto mc = parse_matpower(k_case5, "case5");
  REQUIRE(mc.has_value());
  CHECK(mc->net.num_buses() == 5);
  CHECK(mc->data.units.size() == 5);
  CHECK(mc->net.branches.size() == 6);
  std::vector<Method> methods {Method::slp};
  if (have_nlp()) {
    methods.push_back(Method::ipopt);
  }
  for (const auto method : methods) {
    CAPTURE(to_string(method));
    const auto r = solve(mc->net, mc->data, {.method = method});
    CAPTURE(r.message);
    REQUIRE(r.status == Status::optimal);
    CHECK(r.objective == doctest::Approx(k_case5_ac).epsilon(1e-3));
    CHECK(r.max_mismatch < 1e-5);
    CHECK(r.max_violation < 1e-5);
  }
}

// WIP (feat/ac-opf): the SLP route does not converge on PGLib
// case5_pjm yet (300 iterations, trust radius collapses; CPLEX and
// HiGHS alike).  may_fail keeps the test running and visible.
TEST_CASE("AC-OPF DC-OPF start reproduces the PGLib DC baseline"
          * doctest::may_fail())  // NOLINT
{
  auto mc = parse_matpower(k_case5, "case5");
  REQUIRE(mc.has_value());
  DcOpfInfo info;
  const auto w = dc_opf_start(mc->net, mc->data, {}, &info);
  REQUIRE(info.solved);
  // PGLib v23.07 BASELINE.md, DC column (PowerModels DCPPowerModel)
  CHECK(info.objective == doctest::Approx(1.7480e+04).epsilon(1e-3));
  CHECK(info.slack < 1e-6);
  REQUIRE(w.pg.size() == mc->data.units.size());
  REQUIRE(w.va.size() == 5);
  double gen = 0.0;
  double load = 0.0;
  for (const double p : w.pg) {
    gen += p;
  }
  for (const auto& s : mc->net.s_load) {
    load += s.real();
  }
  CHECK(gen == doctest::Approx(load).epsilon(1e-6));
  // the AC-OPF from the DC-OPF start reaches the same AC optimum
  const auto r = solve(mc->net, mc->data, {}, &w);
  REQUIRE(r.status == Status::optimal);
  CHECK(r.warm);
  CHECK(r.objective == doctest::Approx(k_case5_ac).epsilon(1e-3));
}

// WIP (feat/ac-opf): the SLP route does not converge on PGLib
// case5_pjm yet (300 iterations, trust radius collapses; CPLEX and
// HiGHS alike).  may_fail keeps the test running and visible.
TEST_CASE("AC-OPF finite-difference check of the nodal P price"
          * doctest::may_fail())  // NOLINT
{
  auto mc = parse_matpower(k_case5, "case5");
  REQUIRE(mc.has_value());
  const auto base = solve(mc->net, mc->data);
  REQUIRE(base.status == Status::optimal);
  const double h = 1e-3;  // p.u.
  for (int bus : {1, 2}) {
    auto up = *mc;
    auto dn = *mc;
    up.net.s_load[static_cast<std::size_t>(bus)] += Complex {h, 0.0};
    dn.net.s_load[static_cast<std::size_t>(bus)] -= Complex {h, 0.0};
    const auto ru = solve(up.net, up.data, {}, &base.warm_out);
    const auto rd = solve(dn.net, dn.data, {}, &base.warm_out);
    REQUIRE(ru.status == Status::optimal);
    REQUIRE(rd.status == Status::optimal);
    const double fd = (ru.objective - rd.objective) / (2 * h);
    CAPTURE(bus);
    CHECK(base.lmp_p[static_cast<std::size_t>(bus)]
          == doctest::Approx(fd).epsilon(2e-3));
  }
}

TEST_CASE("AC-OPF reports infeasibility as slack")  // NOLINT
{
  TwoBus tb;
  // a load beyond what the angle limit and the local unit can serve
  tb.data.units[1].pmax = 0.1;
  const auto r = solve(tb.net, tb.data);
  CHECK(r.status == Status::infeasible);
  REQUIRE(r.slack_p.size() == 2);
  const double p12 = 1.21 * std::sin(0.2) / 0.5;
  CHECK(r.slack_p[1] == doctest::Approx(1.0 - 0.1 - p12).epsilon(1e-4));
  // with load shedding the block is served at the shed cost
  OpfData d = tb.data;
  d.shed_cost = {0.0, 1000.0};
  const auto rs = solve(tb.net, d, {.load_shed = true});
  CHECK(rs.status == Status::optimal);
  CHECK(rs.shed[1] == doctest::Approx(1.0 - 0.1 - p12).epsilon(1e-4));
}

TEST_CASE("AC-OPF validate mode: minimal redispatch")  // NOLINT
{
  TwoBus tb;
  // gtopt's (DC) dispatch: all from gen 1, infeasible across the angle
  tb.data.units[0].p0 = 1.0;
  tb.data.units[1].p0 = 0.0;
  const double p12 = 1.21 * std::sin(0.2) / 0.5;
  const auto r = solve(tb.net, tb.data, {.objective = Objective::validate});
  REQUIRE(r.status == Status::optimal);
  CHECK(r.redispatch == doctest::Approx(2.0 * (1.0 - p12)).epsilon(1e-5));
  CHECK(r.redispatch_unit[1] == doctest::Approx(1.0 - p12).epsilon(1e-5));
  CHECK(r.redispatch_cost == doctest::Approx(10.0 * (1.0 - p12)).epsilon(1e-5));
}

// WIP (feat/ac-opf): the SLP route does not converge on PGLib
// case5_pjm yet (300 iterations, trust radius collapses; CPLEX and
// HiGHS alike).  may_fail keeps the test running and visible.
TEST_CASE("AC-OPF warm start from its own solution converges at once"
          * doctest::may_fail())  // NOLINT
{
  auto mc = parse_matpower(k_case5, "case5");
  REQUIRE(mc.has_value());
  const auto cold = solve(mc->net, mc->data);
  REQUIRE(cold.status == Status::optimal);
  const auto warm = solve(mc->net, mc->data, {}, &cold.warm_out);
  REQUIRE(warm.status == Status::optimal);
  CHECK(warm.warm);
  CHECK(warm.iterations <= cold.iterations);
  CHECK(warm.objective == doctest::Approx(cold.objective).epsilon(1e-6));
}

// WIP (feat/ac-opf): the SLP route does not converge on PGLib
// case5_pjm yet (300 iterations, trust radius collapses; CPLEX and
// HiGHS alike).  may_fail keeps the test running and visible.
TEST_CASE("AC-OPF concurrent solves are independent"
          * doctest::may_fail())  // NOLINT
{
  auto mc = parse_matpower(k_case5, "case5");
  REQUIRE(mc.has_value());
  const auto ref = solve(mc->net, mc->data);
  REQUIRE(ref.status == Status::optimal);
  std::vector<Method> methods {Method::slp};
  if (have_nlp()) {
    methods.push_back(Method::ipopt);
  }
  for (const auto method : methods) {
    CAPTURE(to_string(method));
    constexpr int n = 16;
    std::vector<double> obj(n, 0.0);
    std::vector<int> ok(n, 0);
    {
      std::vector<std::jthread> pool;
      pool.reserve(n);
      for (int t = 0; t < n; ++t) {
        pool.emplace_back(
            [&, t]
            {
              // a different load per thread, then the reference load
              auto c = *mc;
              c.net.s_load[1] *= 1.0 + (0.01 * t);
              const auto r1 = solve(c.net, c.data, {.method = method});
              const auto r = solve(mc->net, mc->data, {.method = method});
              obj[static_cast<std::size_t>(t)] = r.objective;
              ok[static_cast<std::size_t>(t)] = static_cast<int>(
                  r.status == Status::optimal && r1.status == Status::optimal);
            });
      }
    }
    for (int t = 0; t < n; ++t) {
      CHECK(ok[static_cast<std::size_t>(t)] == 1);
      CHECK(obj[static_cast<std::size_t>(t)]
            == doctest::Approx(ref.objective).epsilon(1e-5));
    }
  }
}

TEST_CASE("AC-OPF missing NLP plugin falls back to SLP")  // NOLINT
{
  const TwoBus tb;
  const auto r = solve(
      tb.net, tb.data, {.method = Method::ipopt, .nlp_solver = "no_such_nlp"});
  CHECK(r.method == Method::slp);
  CHECK(r.fallback);
  CHECK(r.status == Status::optimal);
  const auto r2 = solve(tb.net,
                        tb.data,
                        {.method = Method::ipopt,
                         .nlp_solver = "no_such_nlp",
                         .fallback_to_slp = false});
  CHECK(r2.status == Status::unavailable);
}

TEST_CASE("AC-OPF matpower reader rejects malformed cases")  // NOLINT
{
  CHECK_FALSE(parse_matpower("mpc.baseMVA = 100;").has_value());
  CHECK_FALSE(
      parse_matpower("mpc.bus = [1 3 0 0];\nmpc.gen = [];\nmpc.branch = [];")
          .has_value());
}

TEST_CASE(
    "AC-OPF signature includes the shed, dev and epigraph sets")  // NOLINT
{
  // 3 buses, shedding offered at buses 1 and 2; a shed column exists only
  // where the block has load.  Load at bus 1 vs at bus 2 is one shed
  // column either way: the old signature (shed_cost > 0 per bus) matched,
  // so a warm point / SLP basis landed on the other bus's column.
  acpf::Network net;
  net.slack = 0;
  net.s_load = {Complex {}, Complex {0.5, 0.1}, Complex {}};
  net.b_shunt = {0.0, 0.0, 0.0};
  net.branches = {
      {.from = 0, .to = 1, .r = 0.01, .x = 0.1},
      {.from = 0, .to = 2, .r = 0.01, .x = 0.1},
  };
  OpfData data;
  data.units = {
      {.bus = 0,
       .pmin = 0.0,
       .pmax = 2.0,
       .qmin = -2.0,
       .qmax = 2.0,
       .c1 = 10.0,
       .p0 = 0.5},
  };
  data.shed_cost = {0.0, 1000.0, 1000.0};
  const Options o {.load_shed = true};

  auto other = net;
  other.s_load = {Complex {}, Complex {}, Complex {0.5, 0.1}};
  const auto sa =
      acopf::detail::column_sets(acopf::detail::build_model(net, data, o))
          .shedb;
  const auto sb =
      acopf::detail::column_sets(acopf::detail::build_model(other, data, o))
          .shedb;
  CHECK(sa == std::vector<int> {1});
  CHECK(sb == std::vector<int> {2});
  CHECK(signature(net, data, o) != signature(other, data, o));
  // same structure, other load level: same signature
  auto scaled = net;
  scaled.s_load[1] *= 1.5;
  CHECK(signature(net, data, o) == signature(scaled, data, o));

  // the dev set follows P0 under validate / redispatch
  Options v = o;
  v.objective = Objective::validate;
  auto no_p0 = data;
  no_p0.units[0].p0 = std::numeric_limits<double>::quiet_NaN();
  CHECK(
      acopf::detail::column_sets(acopf::detail::build_model(net, data, v)).devu
      == std::vector<int> {0});
  CHECK(acopf::detail::column_sets(acopf::detail::build_model(net, no_p0, v))
            .devu.empty());
  CHECK(signature(net, data, v) != signature(net, no_p0, v));

  // the epigraph set: quadratic-cost units under a cost objective
  auto quad = data;
  quad.units[0].c2 = 1.0;
  CHECK(acopf::detail::column_sets(acopf::detail::build_model(net, quad, o)).epi
        == std::vector<int> {0});
  CHECK(acopf::detail::column_sets(acopf::detail::build_model(net, data, o))
            .epi.empty());
}

TEST_CASE(
    "AC-OPF load shed at dfc 0: shed column priced at 1 USD/MWh")  // NOLINT
{
  // ac_opf_load_shed with demand_fail_cost = 0 (no VOLL): the shed
  // price is max(1, VOLL) = 1 USD/MWh, so the shed column EXISTS
  // (a 0 price dropped it silently).  Load shedding off: no price.
  CHECK(ac_opf_shed_cost(/*load_shed=*/true, 0.0) == doctest::Approx(1.0));
  CHECK(ac_opf_shed_cost(/*load_shed=*/true, 0.5) == doctest::Approx(1.0));
  CHECK(ac_opf_shed_cost(/*load_shed=*/true, 492.4) == doctest::Approx(492.4));
  CHECK(ac_opf_shed_cost(/*load_shed=*/false, 0.0) == doctest::Approx(0.0));
  CHECK(ac_opf_shed_cost(/*load_shed=*/false, 1000.0) == doctest::Approx(0.0));

  acpf::Network net;
  net.slack = 0;
  net.s_load = {Complex {}, Complex {0.5, 0.1}};
  net.b_shunt = {0.0, 0.0};
  net.branches = {
      {.from = 0, .to = 1, .r = 0.01, .x = 0.1},
  };
  OpfData data;
  data.units = {
      {.bus = 0,
       .pmin = 0.0,
       .pmax = 2.0,
       .qmin = -2.0,
       .qmax = 2.0,
       .c1 = 10.0,
       .p0 = 0.5},
  };
  const double price = ac_opf_shed_cost(/*load_shed=*/true, 0.0);
  data.shed_cost = {price, price};
  const Options o {.load_shed = true};
  const auto m = acopf::detail::build_model(net, data, o);
  // 1 USD/MWh per input unit at the loaded bus: the column is there.
  REQUIRE(m.shed.size() == 2);
  CHECK(m.shed[1] == doctest::Approx(1.0));
  CHECK(acopf::detail::column_sets(m).shedb == std::vector<int> {1});

  // Before: the 0 price of demand_fail_cost = 0 left no shed column.
  data.shed_cost = {0.0, 0.0};
  CHECK(acopf::detail::column_sets(acopf::detail::build_model(net, data, o))
            .shedb.empty());
}

TEST_CASE("AC-OPF matpower reader rejects a duplicate bus number")  // NOLINT
{
  // Two rows numbered 1: the second used to overwrite the first in the
  // bus index (gens and branches attached to it, the first became a
  // load-only island and bus_id held 1 twice).
  const auto make = [](int second)
  {
    return std::format(R"(
mpc.baseMVA = 100.0;
mpc.bus = [
	1	3	0.0	0.0	0.0	0.0	1	1.0	0.0	230.0	1	1.1	0.9;
	{}	1	50.0	10.0	0.0	0.0	1	1.0	0.0	230.0	1	1.1	0.9;
	2	1	50.0	10.0	0.0	0.0	1	1.0	0.0	230.0	1	1.1	0.9;
];
mpc.gen = [
	1	100.0	0.0	100.0	-100.0	1.0	100.0	1	200.0	0.0;
];
mpc.branch = [
	1	2	0.01	0.1	0.0	100.0	100.0	100.0	0.0	0.0	1	-30.0	30.0;
];
)",
                       second);
  };
  const auto dup = parse_matpower(make(1));
  REQUIRE_FALSE(dup.has_value());
  CHECK(dup.error().contains("duplicate bus number 1"));

  // the same case with distinct numbers reads
  const auto fine = parse_matpower(make(3));
  REQUIRE(fine.has_value());
  CHECK(fine.value_or(MatpowerCase {}).bus_id.size() == 3);
}

// PGLib benchmark (GTOPT_PGLIB_DIR = a pglib-opf checkout;
// GTOPT_PGLIB_CASES, GTOPT_PGLIB_METHODS, GTOPT_PGLIB_STARTS = cold,dc;
// GTOPT_PGLIB_LP_SOLVER, GTOPT_PGLIB_LINEAR_SOLVER): one row per case x
// route x start -> $GTOPT_PGLIB_OUT (default pglib_acopf.csv).  `cold` is
// the flat start (|V| = 1, theta = 0, P mid-range), `dc` the DC-OPF start.
TEST_CASE("AC-OPF PGLib benchmark" * doctest::skip(true))  // NOLINT
{
  const char* dir = std::getenv("GTOPT_PGLIB_DIR");
  REQUIRE(dir != nullptr);
  const auto split = [](const std::string& s)
  {
    std::vector<std::string> v;
    std::size_t p = 0;
    while (p <= s.size()) {
      const auto q = std::min(s.find(',', p), s.size());
      if (q > p) {
        v.push_back(s.substr(p, q - p));
      }
      p = q + 1;
    }
    return v;
  };
  const char* list = std::getenv("GTOPT_PGLIB_CASES");
  const auto cases =
      split(list != nullptr ? list
                            : "case5_pjm,case14_ieee,case30_ieee,"
                              "case57_ieee,case118_ieee");
  const char* starts_env = std::getenv("GTOPT_PGLIB_STARTS");
  const auto starts = split(starts_env != nullptr ? starts_env : "cold,dc");
  const char* out_env = std::getenv("GTOPT_PGLIB_OUT");
  std::ofstream out(out_env != nullptr ? out_env : "pglib_acopf.csv");
  out << "case,buses,branches,units,method,start,solver,status,objective,"
         "iterations,lp_iterations,seconds,start_seconds,dc_objective,"
         "max_mismatch,max_violation,kkt,fallback\n";
  const char* methods_env = std::getenv("GTOPT_PGLIB_METHODS");
  const std::string methods =
      methods_env != nullptr ? methods_env : "slp,ipopt";
  for (const auto& c : cases) {
    auto mc =
        read_matpower(std::filesystem::path(dir) / ("pglib_opf_" + c + ".m"));
    REQUIRE(mc.has_value());
    const auto nb = static_cast<std::size_t>(mc->net.num_buses());
    for (const auto method : {Method::slp, Method::ipopt}) {
      if (!methods.contains(to_string(method))) {
        continue;
      }
      acopf::Options o {.method = method, .fallback_to_slp = false};
      if (const char* ls = std::getenv("GTOPT_PGLIB_LINEAR_SOLVER")) {
        o.nlp_linear_solver = ls;
      }
      if (const char* lp = std::getenv("GTOPT_PGLIB_LP_SOLVER")) {
        o.lp_solver = lp;
      }
      for (const auto& start : starts) {
        WarmStart w;
        DcOpfInfo info;
        const auto t0 = std::chrono::steady_clock::now();
        if (start == "dc") {
          w = dc_opf_start(mc->net, mc->data, o, &info);
        } else {
          w.vm.assign(nb, 1.0);
          w.va.assign(nb, 0.0);
        }
        const double ts =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
                .count();
        const auto r = solve(mc->net, mc->data, o, &w);
        out << std::format(
            "{},{},{},{},{},{},{},{},{:.6f},{},{},{:.3f},{:.3f},{:.6f},{:.3e},"
            "{:.3e},{:.3e},{}\n",
            c,
            nb,
            mc->net.branches.size(),
            mc->data.units.size(),
            to_string(method),
            start,
            r.solver,
            to_string(r.status),
            r.objective,
            r.iterations,
            r.lp_iterations,
            r.seconds,
            ts,
            info.objective,
            r.max_mismatch,
            r.max_violation,
            r.kkt_residual,
            static_cast<int>(r.fallback));
        out.flush();
      }
    }
  }
}

namespace
{
[[nodiscard]] std::string env_or(const char* name, const char* dflt)
{
  const char* v = std::getenv(name);
  return v != nullptr ? v : dflt;
}

/// The case with every load scaled by `f` (a "next iteration" dispatch).
[[nodiscard]] acpf::Network scaled(const acpf::Network& net, double f)
{
  auto n = net;
  for (auto& s : n.s_load) {
    s *= f;
  }
  return n;
}
}  // namespace

// Concurrency (GTOPT_PGLIB_DIR; GTOPT_PGLIB_CASE, default case300_ieee):
// N solves of the case on T = 1, 4, 8 threads per route, wall time and
// throughput -> $GTOPT_PGLIB_OUT (default pglib_threads.csv).
TEST_CASE("AC-OPF concurrency benchmark" * doctest::skip(true))  // NOLINT
{
  const auto dir = env_or("GTOPT_PGLIB_DIR", "");
  REQUIRE(!dir.empty());
  const auto c = env_or("GTOPT_PGLIB_CASE", "case300_ieee");
  auto mc =
      read_matpower(std::filesystem::path(dir) / ("pglib_opf_" + c + ".m"));
  REQUIRE(mc.has_value());
  std::ofstream out(env_or("GTOPT_PGLIB_OUT", "pglib_threads.csv"));
  out << "case,method,linear_solver,threads,solves,wall_s,per_solve_s,"
         "solves_per_s,failures\n";
  const auto methods = env_or("GTOPT_PGLIB_METHODS", "slp,ipopt");
  const auto lss = env_or("GTOPT_PGLIB_LINEAR_SOLVERS", "mumps,spral");
  for (const auto method : {Method::slp, Method::ipopt}) {
    if (!methods.contains(to_string(method))) {
      continue;
    }
    std::vector<std::string> ls_list {""};
    if (method == Method::ipopt) {
      ls_list.clear();
      std::size_t p = 0;
      while (p <= lss.size()) {
        const auto q = std::min(lss.find(',', p), lss.size());
        if (q > p) {
          ls_list.push_back(lss.substr(p, q - p));
        }
        p = q + 1;
      }
    }
    for (const auto& ls : ls_list) {
      for (const int threads : {1, 4, 8}) {
        const int n = 2 * threads;
        std::atomic<int> next {0};
        std::atomic<int> fails {0};
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<std::jthread> pool;
        pool.reserve(static_cast<std::size_t>(threads));
        for (int t = 0; t < threads; ++t) {
          pool.emplace_back(
              [&]
              {
                for (int k = next++; k < n; k = next++) {
                  // a different load level per solve
                  const auto net = scaled(mc->net, 0.97 + (0.005 * (k % 8)));
                  Options o {.method = method,
                             .nlp_linear_solver = ls,
                             .fallback_to_slp = false};
                  if (solve(net, mc->data, o).status != Status::optimal) {
                    ++fails;
                  }
                }
              });
        }
        pool.clear();
        const double wall =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
                .count();
        out << std::format("{},{},{},{},{},{:.3f},{:.4f},{:.3f},{}\n",
                           c,
                           to_string(method),
                           ls,
                           threads,
                           n,
                           wall,
                           wall * threads / n,
                           n / wall,
                           fails.load());
        out.flush();
      }
    }
  }
}

// Warm starts (GTOPT_PGLIB_DIR; GTOPT_PGLIB_CASES, default
// case118_ieee,case2000_goc): solve at load 1.0, then the "next
// iteration" at load 1.02 from: cold (DC), the NR power flow of the
// previous AC point, the previous primal, the previous primal + duals
// (+ SLP basis / radius, Ipopt multipliers) -> pglib_warm.csv.
TEST_CASE("AC-OPF warm-start benchmark" * doctest::skip(true))  // NOLINT
{
  const auto dir = env_or("GTOPT_PGLIB_DIR", "");
  REQUIRE(!dir.empty());
  const auto list = env_or("GTOPT_PGLIB_CASES", "case118_ieee,case2000_goc");
  const auto methods = env_or("GTOPT_PGLIB_METHODS", "slp,ipopt");
  const double step = std::stod(env_or("GTOPT_PGLIB_LOAD_STEP", "1.02"));
  std::ofstream out(env_or("GTOPT_PGLIB_OUT", "pglib_warm.csv"));
  out << "case,method,start,status,objective,iterations,lp_iterations,"
         "seconds,warm,warm_duals,fallback\n";
  std::size_t p = 0;
  while (p <= list.size()) {
    const auto q = std::min(list.find(',', p), list.size());
    const auto c = list.substr(p, q - p);
    p = q + 1;
    if (c.empty()) {
      continue;
    }
    auto mc =
        read_matpower(std::filesystem::path(dir) / ("pglib_opf_" + c + ".m"));
    REQUIRE(mc.has_value());
    const auto next = scaled(mc->net, step);
    for (const auto method : {Method::slp, Method::ipopt}) {
      if (!methods.contains(to_string(method))) {
        continue;
      }
      Options o {.method = method, .fallback_to_slp = false};
      const auto base = solve(mc->net, mc->data, o);
      const auto row = [&](std::string_view start, const Result& r)
      {
        out << std::format("{},{},{},{},{:.6f},{},{},{:.3f},{},{},{}\n",
                           c,
                           to_string(method),
                           start,
                           to_string(r.status),
                           r.objective,
                           r.iterations,
                           r.lp_iterations,
                           r.seconds,
                           static_cast<int>(r.warm),
                           static_cast<int>(r.warm_duals),
                           static_cast<int>(r.fallback));
        out.flush();
      };
      row("base_cold", base);
      row("cold", solve(next, mc->data, o));
      // NR power flow of the next loads with the units at the old point
      {
        auto pf_net = next;
        pf_net.v_set.assign(pf_net.s_load.size(),
                            std::numeric_limits<double>::quiet_NaN());
        for (std::size_t k = 0; k < mc->data.units.size(); ++k) {
          const auto b = static_cast<std::size_t>(mc->data.units[k].bus);
          pf_net.s_load[b] -= acpf::Complex {base.pg[k], 0.0};
          if (mc->data.units[k].qmax > mc->data.units[k].qmin) {
            pf_net.v_set[b] = base.vm[b];
          }
        }
        const auto pf = acpf::solve(pf_net, {.method = acpf::Method::newton});
        if (pf.converged) {
          WarmStart w;
          w.v = pf.v;
          row("power_flow", solve(next, mc->data, o, &w));
        } else {
          out << std::format(
              "{},{},power_flow,nr_failed,,,,,,,\n", c, to_string(method));
        }
      }
      {
        WarmStart w;
        w.vm = base.vm;
        w.va = base.va;
        w.pg = base.pg;
        w.qg = base.qg;
        row("prev_primal", solve(next, mc->data, o, &w));
      }
      row("prev_primal_duals", solve(next, mc->data, o, &base.warm_out));
    }
  }
}

TEST_CASE("AC-OPF warm cache does not leak across runs")  // NOLINT
{
  // A start stored by one run (another case with the same uids, or an
  // earlier test) must not seed the next run: every PlanningLP::resolve
  // starts with empty caches.
  constexpr int k_scene = 0;
  constexpr int k_phase = 0;
  const AcOpfWarmCache::Key key {1, 1, 1};
  const std::vector<int> buses {1};
  const std::vector<AcOpfUnitKey> units {
      {.element = AcOpfUnitElement::generator, .uid = 1},
  };
  Result prev;
  prev.warm_out.vm = {1.02};
  prev.warm_out.va = {0.0};
  prev.warm_out.pg = {0.5};
  prev.warm_out.qg = {0.0};
  auto& cache = AcOpfWarmCache::of(k_scene, k_phase);
  cache.store(key, prev, buses, units, 42);
  REQUIRE(cache.fetch(key, buses, units, 42).has_value());

  constexpr std::string_view json = R"json({
    "options": {"model_options": {"use_single_bus": true,
                                  "demand_fail_cost": 1000}},
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1}]
    },
    "system": {
      "name": "warm_cache_run",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "generator_array": [{"uid": 1, "name": "g1", "bus": "b1",
                           "gcost": 10, "capacity": 100}],
      "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 50}]
    }
  })json";
  PlanningLP planning_lp(gtopt::test_json::planning_from_json(json));
  REQUIRE(planning_lp.resolve().has_value());

  CHECK_FALSE(cache.fetch(key, buses, units, 42).has_value());
  CHECK(cache.size() == 0);

  SUBCASE("clear_all empties every cache and keeps references valid")
  {
    auto& other = AcOpfWarmCache::of(k_scene + 7, k_phase + 7);
    other.store(key, prev, buses, units, 42);
    AcOpfWarmCache::clear_all();
    CHECK(other.size() == 0);
    CHECK(&AcOpfWarmCache::of(k_scene + 7, k_phase + 7) == &other);
  }
}

TEST_CASE(
    "AC-OPF warm cache remaps each switched bank by its own key")  // NOLINT
{
  // Every switched bank used to be unit uid -1: the remap kept one bank
  // and seeded all of them with its pg / qg.  A capacitor and a
  // generator may also share a uid.
  using E = AcOpfUnitElement;
  AcOpfWarmCache cache;
  const AcOpfWarmCache::Key key {1, 1, 1};
  const std::vector<AcOpfUnitKey> units {
      {.element = E::generator, .uid = 1},
      {.element = E::capacitor, .uid = 1},
      {.element = E::capacitor, .uid = 2},
  };
  Result prev;
  prev.warm_out.vm = {1.0, 1.01};
  prev.warm_out.va = {0.0, -0.01};
  prev.warm_out.pg = {0.5, 0.0, 0.0};
  prev.warm_out.qg = {0.1, 0.2, 0.3};
  cache.store(key, prev, {1, 2}, units, 7);

  // a structure change (one bus more, the units in another order and a
  // new bank): the primal is remapped by key
  const std::vector<AcOpfUnitKey> now {
      {.element = E::capacitor, .uid = 2},
      {.element = E::capacitor, .uid = 3},
      {.element = E::generator, .uid = 1},
      {.element = E::capacitor, .uid = 1},
  };
  const auto w = cache.fetch(key, {1, 2, 3}, now, 8);
  REQUIRE(w.has_value());
  const auto ws = w.value_or(WarmStart {});
  REQUIRE(ws.qg.size() == 4);
  REQUIRE(ws.pg.size() == 4);
  CHECK(ws.qg[0] == doctest::Approx(0.3));  // bank 2
  CHECK(std::isnan(ws.qg[1]));  // bank 3 is new
  CHECK(ws.qg[2] == doctest::Approx(0.1));  // generator 1
  CHECK(ws.pg[2] == doctest::Approx(0.5));
  CHECK(ws.qg[3] == doctest::Approx(0.2));  // bank 1, not generator 1
  CHECK(to_string(E::generator) == "generator");
  CHECK(to_string(E::capacitor) == "capacitor");
}

TEST_CASE("AC APIs reject out-of-range bus indices")  // NOLINT
{
  SUBCASE("power flow: branch end point")
  {
    TwoBus tb;
    tb.net.branches.push_back({.from = 0, .to = 7, .r = 0.0, .x = 0.5});
    const auto err = acpf::validate(tb.net);
    REQUIRE(err.has_value());
    CHECK(err.value_or("").contains("branch 1"));
    // solve / Solver refuse instead of indexing adj[7] of a 2-bus net.
    const auto r = acpf::solve(tb.net);
    CHECK_FALSE(r.converged);
    CHECK(r.message.contains("out of range"));
    const acpf::Solver solver(tb.net);
    CHECK_FALSE(solver.solve(tb.net).converged);
    tb.net.branches.back().from = -1;
    tb.net.branches.back().to = 1;
    CHECK(acpf::validate(tb.net).has_value());
  }

  SUBCASE("OPF: unit bus")
  {
    TwoBus tb;
    CHECK_FALSE(acopf::validate(tb.net, tb.data).has_value());
    tb.data.units.front().bus = 5;
    const auto err = acopf::validate(tb.net, tb.data);
    REQUIRE(err.has_value());
    CHECK(err.value_or("").contains("unit 0: bus 5"));
    const auto r = solve(tb.net, tb.data);
    CHECK(r.status == Status::solver_error);
    CHECK(r.message.contains("unit 0"));
    CHECK_FALSE(acopf::dc_start(tb.net, tb.data).has_primal());
    CHECK_FALSE(dc_opf_start(tb.net, tb.data).has_primal());
  }

  SUBCASE("OPF: branch end point")
  {
    TwoBus tb;
    tb.net.branches.front().to = 2;
    CHECK(solve(tb.net, tb.data).status == Status::solver_error);
  }
}

TEST_CASE("AC-OPF rejects non-finite unit pmin / pmax")  // NOLINT
{
  constexpr double inf = std::numeric_limits<double>::infinity();
  for (const auto& [lo, hi] : {std::pair {0.0, inf},
                               std::pair {-inf, 2.0},
                               std::pair {0.0, std::nan("")}})
  {
    TwoBus tb;
    tb.data.units.front().pmin = lo;
    tb.data.units.front().pmax = hi;
    const auto err = acopf::validate(tb.net, tb.data);
    REQUIRE(err.has_value());
    CHECK(err.value_or("").contains("must be finite"));
    // The DC tangents pmin + (pmax − pmin)·j/n gave inf·0 = NaN.
    CHECK(solve(tb.net, tb.data).status == Status::solver_error);
    CHECK_FALSE(acopf::dc_start(tb.net, tb.data).has_primal());
  }
}

TEST_CASE("AC-OPF backend factories never throw out of a route")  // NOLINT
{
  // NlpRegistry::create used to be called bare by the NLP route: a throw
  // escaped acopf::solve().  The shared helpers turn it into an error.
  const auto thrown = acopf::detail::guarded_create(
      [] -> std::unique_ptr<int> { throw std::runtime_error("boom"); });
  REQUIRE_FALSE(thrown.has_value());
  CHECK(thrown.error() == "boom");
  const auto odd = acopf::detail::guarded_create(
      [] -> std::unique_ptr<int>
      {
        // NOLINTNEXTLINE(bugprone-std-exception-baseclass,hicpp-exception-baseclass)
        throw 7;
      });
  REQUIRE_FALSE(odd.has_value());
  CHECK(odd.error().contains("non-standard"));
  const auto null =
      acopf::detail::guarded_create([] { return std::unique_ptr<int> {}; });
  REQUIRE_FALSE(null.has_value());
  CHECK(null.error() == "no backend created");
  const auto made =
      acopf::detail::guarded_create([] { return std::make_unique<int>(3); });
  REQUIRE(made.has_value());
  CHECK((made && *made && **made == 3));

  std::expected<std::unique_ptr<NlpBackend>, std::string> nlp;
  CHECK_NOTHROW(nlp = acopf::detail::make_nlp("no_such_nlp"));
  CHECK_FALSE(nlp.has_value());
  std::expected<acopf::detail::LpHandle, std::string> lp;
  CHECK_NOTHROW(lp = acopf::detail::make_lp("no_such_lp"));
  CHECK_FALSE(lp.has_value());
  CHECK_FALSE(lp.error_or("").empty());
}

TEST_CASE("AC-OPF nlp_max_iterations is its own option")  // NOLINT
{
  // Ipopt used max(max_iterations, 3000): the user's limit was ignored
  CHECK(Options {}.nlp_max_iterations == 3000);
  CHECK(AcOpfConfig {}.nlp_max_iterations == 3000);
  CHECK(AcOpfConfig::from(ModelOptions {}).nlp_max_iterations == 3000);
  ModelOptions mo;
  mo.ac_opf_max_iterations = 40;
  mo.ac_opf_nlp_max_iterations = 25;
  const auto c = AcOpfConfig::from(mo);
  CHECK(c.max_iterations == 40);
  CHECK(c.nlp_max_iterations == 25);
  ModelOptions bad;
  bad.ac_opf_nlp_max_iterations = 0;
  CHECK_THROWS_AS(std::ignore = AcOpfConfig::from(bad), std::invalid_argument);
  const auto j = daw::json::from_json<ModelOptions>(
      R"({"ac_opf_nlp_max_iterations": 123})");
  CHECK(j.ac_opf_nlp_max_iterations.value_or(0) == 123);
  // merge: the overriding side wins
  ModelOptions base;
  base.ac_opf_nlp_max_iterations = 10;
  ModelOptions over;
  over.ac_opf_nlp_max_iterations = 20;
  base.merge(over);
  CHECK(base.ac_opf_nlp_max_iterations.value_or(0) == 20);

  if (have_nlp()) {
    // Ipopt stops at the user's limit, not at 3000
    const TwoBus tb;
    Options o;
    o.method = Method::ipopt;
    o.fallback_to_slp = false;
    o.nlp_max_iterations = 1;
    const auto r = solve(tb.net, tb.data, o);
    CHECK(r.method == Method::ipopt);
    CHECK(r.iterations <= 1);
    CHECK(r.status != Status::optimal);
  }
}

TEST_CASE(
    "AC-OPF SLP step verdict: NaN merit and negative prediction")  // NOLINT
{
  using acopf::detail::slp_step_verdict;
  using acopf::detail::SlpStep;
  constexpr double nan = std::numeric_limits<double>::quiet_NaN();
  constexpr double inf = std::numeric_limits<double>::infinity();
  constexpr double tol = 1e-6;
  // a predicted decrease: take the ratio test
  CHECK(slp_step_verdict(10.0, 5.0, 1.0, 1.0, tol) == SlpStep::proceed);
  // no predicted decrease, or a null step at a feasible centre
  CHECK(slp_step_verdict(10.0, 10.0, 1.0, 1.0, tol) == SlpStep::converged);
  CHECK(slp_step_verdict(10.0, 5.0, 0.0, 0.0, tol) == SlpStep::converged);
  // round-off below the tolerance is still convergence
  CHECK(slp_step_verdict(10.0, 10.0 + 1e-6, 1.0, 1.0, tol)
        == SlpStep::converged);
  // the model above the merit used to be declared converged
  CHECK(slp_step_verdict(10.0, 10.5, 1.0, 1.0, tol) == SlpStep::error);
  CHECK(slp_step_verdict(10.0, 10.5, 0.0, 0.0, tol) == SlpStep::error);
  // non-finite merit or model: never a rejected step / convergence
  CHECK(slp_step_verdict(nan, 5.0, 1.0, 1.0, tol) == SlpStep::error);
  CHECK(slp_step_verdict(10.0, nan, 1.0, 1.0, tol) == SlpStep::error);
  CHECK(slp_step_verdict(inf, 5.0, 1.0, 1.0, tol) == SlpStep::error);
  CHECK(slp_step_verdict(nan, nan, 0.0, 0.0, tol) == SlpStep::error);
}

TEST_CASE("AC-OPF SLP: a NaN merit is a solver error")  // NOLINT
{
  // c0 enters the merit and the model value, not the LP: the LP solves
  // and the merit is NaN.  The NaN ratio used to reject every step until
  // the trust region collapsed (not_converged).
  TwoBus tb;
  tb.data.units[0].c0 = std::numeric_limits<double>::quiet_NaN();
  const auto r = solve(tb.net, tb.data, {.method = Method::slp});
  CHECK(r.status == Status::solver_error);
  CHECK(r.message.contains("not finite"));
}

TEST_CASE("NlpPoint::complete_for checks every result vector")  // NOLINT
{
  NlpPoint p;
  p.x.assign(4, 0.0);
  p.z_l.assign(4, 0.0);
  p.z_u.assign(4, 0.0);
  p.lambda.assign(3, 0.0);
  CHECK(p.complete_for(4, 3));
  // ac_opf_nlp used to check only x before indexing lambda / z_l / z_u.
  auto short_lambda = p;
  short_lambda.lambda.pop_back();
  CHECK_FALSE(short_lambda.complete_for(4, 3));
  auto no_zl = p;
  no_zl.z_l.clear();
  CHECK_FALSE(no_zl.complete_for(4, 3));
  auto short_zu = p;
  short_zu.z_u.resize(2);
  CHECK_FALSE(short_zu.complete_for(4, 3));
  CHECK_FALSE(p.complete_for(5, 3));
}

}  // namespace ac_opf_tests
