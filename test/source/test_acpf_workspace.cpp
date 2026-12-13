// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_acpf_workspace.cpp
 * @brief     acpf::Workspace: bit-identity with the one-shot API, cache
 *            invalidation, warm-start aliasing, the fixed-Jacobian
 *            trial, threads
 */

#include <bit>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <numbers>
#include <thread>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/ac_power_flow.hpp>

#include "acpf_test_networks.hpp"

using namespace gtopt;
using acpf::Complex;
namespace nets = gtopt::acpf_test_nets;

namespace
{

[[nodiscard]] bool acws_same_bits(double a, double b) noexcept
{
  return std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b);
}

[[nodiscard]] bool acws_same_bits(const std::vector<Complex>& a,
                                  const std::vector<Complex>& b) noexcept
{
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (!acws_same_bits(a[i].real(), b[i].real())
        || !acws_same_bits(a[i].imag(), b[i].imag()))
    {
      return false;
    }
  }
  return true;
}

/// Every field of two results, bit for bit.
void acws_check_identical(const acpf::Result& a, const acpf::Result& b)
{
  CHECK(a.converged == b.converged);
  CHECK(a.iterations == b.iterations);
  CHECK(a.used == b.used);
  CHECK(a.loops == b.loops);
  CHECK(a.message == b.message);
  CHECK(a.q_limited == b.q_limited);
  CHECK(a.q_switch_rounds == b.q_switch_rounds);
  CHECK(a.mismatch_bus == b.mismatch_bus);
  CHECK(acws_same_bits(a.max_mismatch, b.max_mismatch));
  CHECK(acws_same_bits(a.slack_p, b.slack_p));
  CHECK(acws_same_bits(a.v, b.v));
  CHECK(acws_same_bits(a.current, b.current));
  CHECK(acws_same_bits(a.s_from, b.s_from));
  CHECK(acws_same_bits(a.loss, b.loss));
  CHECK(acws_same_bits(a.s_bus, b.s_bus));
  CHECK(acws_same_bits(a.s_from_term, b.s_from_term));
  CHECK(acws_same_bits(a.s_to_term, b.s_to_term));
  CHECK(acws_same_bits(a.best_v, b.best_v));
}

/// A sequence of re-solves of @p base (perturbed loads / setpoints, warm
/// started from the previous point) through one Workspace and through
/// the one-shot API: identical every time.
void acws_check_sequence(const acpf::Network& base,
                         acpf::Options opts,
                         int n = 6)
{
  acpf::Workspace ws;
  auto net = base;
  std::vector<Complex> prev;
  for (int k = 0; k < n; ++k) {
    CAPTURE(k);
    nets::perturb(net, base, k);
    opts.v_start = prev;
    const auto ref = acpf::solve(net, opts);
    const auto& got = ws.solve(net, opts);
    REQUIRE(ref.converged);
    acws_check_identical(ref, got);
    prev = ref.v;
  }
}

}  // namespace

TEST_CASE("acpf::Workspace is bit-identical to acpf::solve")  // NOLINT
{
  SUBCASE("meshed, PV buses, Newton")
  {
    acws_check_sequence(nets::meshed(), {.method = acpf::Method::newton});
  }
  SUBCASE("meshed, automatic method")
  {
    acws_check_sequence(
        nets::meshed({.pv = false, .shifter = false, .load_scale = 0.2}), {});
  }
  SUBCASE("distributed slack")
  {
    acws_check_sequence(nets::meshed({.distributed = true}),
                        {.method = acpf::Method::newton});
  }
  SUBCASE("Q limits switch PV buses")
  {
    acws_check_sequence(nets::meshed({.q_limits_tight = true}),
                        {.method = acpf::Method::newton, .q_limits = true});
  }
  SUBCASE("radial feeder, sweep")
  {
    acws_check_sequence(nets::radial(), {.method = acpf::Method::sweep});
  }
  SUBCASE("ring with loop compensation (sweep)")
  {
    acws_check_sequence(
        nets::meshed({.buses = 12, .pv = false, .shifter = false}),
        {.method = acpf::Method::sweep});
  }
  SUBCASE("DC cold start, no warm start")
  {
    acpf::Workspace ws;
    const auto net = nets::meshed();
    const acpf::Options o {.method = acpf::Method::newton,
                           .cold_start = acpf::ColdStart::dc};
    for (int k = 0; k < 3; ++k) {
      acws_check_identical(acpf::solve(net, o), ws.solve(net, o));
    }
  }
  SUBCASE("a failing solve, then a good one")
  {
    acpf::Workspace ws;
    auto bad = nets::meshed();
    bad.s_load[5] = {50.0, 30.0};  // far beyond the loadability
    const acpf::Options o {.method = acpf::Method::newton, .max_iterations = 8};
    const auto ref_bad = acpf::solve(bad, o);
    CHECK_FALSE(ref_bad.converged);
    acws_check_identical(ref_bad, ws.solve(bad, o));
    const auto good = nets::meshed();
    acws_check_identical(acpf::solve(good, o), ws.solve(good, o));
  }
}

TEST_CASE("acpf::Workspace caches and invalidates the structure")  // NOLINT
{
  acpf::Workspace ws;
  const acpf::Options o {.method = acpf::Method::newton};
  auto net = nets::meshed();
  acws_check_identical(acpf::solve(net, o), ws.solve(net, o));
  CHECK(ws.newton().analyses == 1);
  nets::perturb(net, nets::meshed(), 1);
  acws_check_identical(acpf::solve(net, o), ws.solve(net, o));
  CHECK(ws.newton().analyses == 1);  // same structure: analysis kept

  SUBCASE("an opened branch rebuilds")
  {
    net.branches.erase(net.branches.begin() + 3);
    acws_check_identical(acpf::solve(net, o), ws.solve(net, o));
    CHECK(ws.newton().analyses == 2);
  }
  SUBCASE("a changed tap re-reads the tree, same Newton structure")
  {
    net.branches[3].tap = 0.975;
    acws_check_identical(acpf::solve(net, o), ws.solve(net, o));
    CHECK(ws.newton().analyses == 1);
  }
  SUBCASE("a PV bus turned PQ changes the Jacobian structure")
  {
    net.v_set[6] = std::numeric_limits<double>::quiet_NaN();
    acws_check_identical(acpf::solve(net, o), ws.solve(net, o));
    CHECK(ws.newton().analyses == 2);
  }
  SUBCASE("another network size")
  {
    const auto small = nets::meshed({.buses = 15});
    acws_check_identical(acpf::solve(small, o), ws.solve(small, o));
    acws_check_identical(acpf::solve(net, o), ws.solve(net, o));
  }
  SUBCASE("clear() drops everything")
  {
    ws.clear();
    CHECK(ws.newton().analyses == 0);
    acws_check_identical(acpf::solve(net, o), ws.solve(net, o));
    CHECK(ws.newton().analyses == 1);
  }
  SUBCASE("a moved workspace keeps its cache")
  {
    acpf::Workspace moved {std::move(ws)};
    acws_check_identical(acpf::solve(net, o), moved.solve(net, o));
    CHECK(moved.newton().analyses == 1);
  }
}

TEST_CASE("acpf::Workspace warm start from its own result")  // NOLINT
{
  // v_start pointing into the workspace's result, which the solve
  // resets first: the workspace copies it, the start is honoured
  const auto base = nets::meshed();
  auto net = base;
  const acpf::Options o {.method = acpf::Method::newton};
  acpf::Workspace ws;
  const auto& first = ws.solve(net, o);
  REQUIRE(first.converged);
  const std::vector<Complex> start = first.v;
  nets::perturb(net, base, 2);
  auto with = o;
  with.v_start = start;
  const auto ref = acpf::solve(net, with);
  with.v_start = ws.solve(net, o).v;  // alias of the next result storage
  nets::perturb(net, base, 2);
  // the previous solve (perturbation 2, flat) left its v in the result;
  // solve again from the first point's copy and from the aliased one
  acpf::Workspace ws2;
  auto with2 = o;
  with2.v_start = ws2.solve(base, o).v;
  const auto& got = ws2.solve(net, with2);
  acws_check_identical(ref, got);
  CHECK(got.iterations < acpf::solve(net, o).iterations + 1);
}

TEST_CASE("acpf::Workspace vs acpf::Solver (Newton)")  // NOLINT
{
  const auto base = nets::meshed();
  const acpf::Solver solver {base};
  acpf::Workspace ws;
  auto net = base;
  for (int k = 0; k < 4; ++k) {
    CAPTURE(k);
    nets::perturb(net, base, k);
    const acpf::Options o {.method = acpf::Method::newton};
    acws_check_identical(solver.solve(net, o), ws.solve(net, o));
  }
}

TEST_CASE("acpf::Workspace fixed-Jacobian trial")  // NOLINT
{
  const auto base = nets::meshed();
  auto net = base;
  acpf::Workspace ws;
  const acpf::Options honest {.method = acpf::Method::newton,
                              .tolerance = 1e-11};
  REQUIRE(ws.solve(net, honest).converged);
  const std::vector<Complex> v0 = ws.solve(net, honest).v;

  SUBCASE("off by default")
  {
    CHECK_FALSE(acpf::Options {}.fixed_jacobian);
    nets::perturb(net, base, 1, 0.001);
    std::ignore = ws.solve(net, honest);
    CHECK(ws.newton().fixed_jacobian_accepted == 0);
    CHECK(ws.newton().fixed_jacobian_rejected == 0);
  }
  SUBCASE("a small change is accepted, at 1e-12")
  {
    nets::perturb(net, base, 1, 0.001);
    auto o = honest;
    o.fixed_jacobian = true;
    o.v_start = v0;
    const auto& got = ws.solve(net, o);
    REQUIRE(got.converged);
    CHECK(ws.newton().fixed_jacobian_accepted == 1);
    CHECK(got.max_mismatch < 1e-12);
    auto h = honest;
    h.v_start = v0;
    const auto ref = acpf::solve(net, h);
    for (std::size_t i = 0; i < ref.v.size(); ++i) {
      CHECK(std::abs(ref.v[i] - got.v[i]) < 1e-10);
    }
  }
  SUBCASE("a large change is rejected and solved by full Newton, bit-identical")
  {
    for (auto& s : net.s_load) {
      s *= 2.5;
    }
    auto o = honest;
    o.fixed_jacobian = true;
    o.max_fixed_jacobian_iterations = 2;
    o.v_start = v0;
    auto h = honest;
    h.v_start = v0;
    acpf::Workspace ref_ws;
    std::ignore = ref_ws.solve(base, honest);
    const acpf::Result ref = ref_ws.solve(net, h);
    const auto& got = ws.solve(net, o);
    CHECK(ws.newton().fixed_jacobian_rejected == 1);
    acws_check_identical(ref, got);
  }
}

TEST_CASE(
    "cos / sin are even / odd bit for bit (Jacobian trig sharing)")  // NOLINT
{
  // solve_newton computes cos and sin of θ_i − θ_k once per branch and
  // uses cos(x), −sin(x) for θ_k − θ_i = −x: the one-shot results stay
  // bit-identical to the former per-entry std::cos / std::sin only if
  // the libm is exactly symmetric.
  nets::Rng rng {.s = 42};
  int bad = 0;
  for (int i = 0; i < 200000; ++i) {
    const double x = rng.uniform(-std::numbers::pi, std::numbers::pi)
        * (i % 3 == 0 ? 1e-6 : 1.0);
    if (!acws_same_bits(std::cos(-x), std::cos(x))
        || !acws_same_bits(std::sin(-x), -std::sin(x)))
    {
      ++bad;
    }
  }
  CHECK(bad == 0);
}

TEST_CASE("acpf::Workspace, one per thread")  // NOLINT
{
  // TSan filter: -tc="acpf::Workspace, one per thread"
  const auto base = nets::meshed({.distributed = true});
  constexpr int k_threads = 4;
  constexpr int k_solves = 8;
  std::vector<std::vector<acpf::Result>> got(k_threads);
  {
    std::vector<std::jthread> pool;
    pool.reserve(k_threads);
    for (int t = 0; t < k_threads; ++t) {
      pool.emplace_back(
          [&, t]
          {
            acpf::Workspace ws;
            auto net = base;
            for (int k = 0; k < k_solves; ++k) {
              nets::perturb(net, base, k);
              got[static_cast<std::size_t>(t)].push_back(
                  ws.solve(net, {.method = acpf::Method::newton}));
            }
          });
    }
  }
  auto net = base;
  for (int k = 0; k < k_solves; ++k) {
    nets::perturb(net, base, k);
    const auto ref = acpf::solve(net, {.method = acpf::Method::newton});
    for (int t = 0; t < k_threads; ++t) {
      CAPTURE(t);
      CAPTURE(k);
      acws_check_identical(
          ref, got[static_cast<std::size_t>(t)][static_cast<std::size_t>(k)]);
    }
  }
}

TEST_CASE("acpf polar mismatch (shared sin/cos) agrees to round-off")  // NOLINT
{
  for (const bool dist : {false, true}) {
    CAPTURE(dist);
    const auto net = nets::meshed({.distributed = dist});
    const acpf::Options rect {.method = acpf::Method::newton,
                              .tolerance = 1e-11};
    auto pol = rect;
    pol.polar_mismatch = true;
    CHECK_FALSE(acpf::Options {}.polar_mismatch);
    const auto a = acpf::solve(net, rect);
    acpf::Workspace ws;
    const auto& b = ws.solve(net, pol);
    REQUIRE(a.converged);
    REQUIRE(b.converged);
    CHECK(std::abs(a.iterations - b.iterations) <= 1);
    for (std::size_t i = 0; i < a.v.size(); ++i) {
      CHECK(std::abs(a.v[i] - b.v[i]) < 1e-10);
      CHECK(std::abs(a.s_bus[i] - b.s_bus[i]) < 1e-9);
    }
    // the workspace re-solve with the polar form = its one-shot
    acws_check_identical(acpf::solve(net, pol), ws.solve(net, pol));
  }
}
