// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      acpf_alloc_check.cpp
 * @brief     acpf::Workspace makes no heap allocation after warm-up
 *
 * ctest `gtopt_core.acpf_zero_alloc`: a counting global operator new
 * (this program only; linked against gtopt::gtopt_core alone).  After
 * one warm-up solve of a structure, re-solves with new injections and
 * voltage setpoints (Newton with PV buses, distributed slack, Q limits,
 * the polar mismatch, the fixed-Jacobian trial; the sweep with loop
 * compensation) must allocate nothing, and match the one-shot API bit
 * for bit.
 */

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <limits>
#include <new>
#include <print>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/ac_network.hpp>
#include <gtopt/ac_power_flow.hpp>

#include "../source/acpf_test_networks.hpp"

namespace
{
// the counter of the replaced operator new: necessarily a mutable global
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<long> g_allocs {0};
}  // namespace

// NOLINTBEGIN(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
void* operator new(std::size_t n)
{
  g_allocs.fetch_add(1, std::memory_order_relaxed);
  if (void* p = std::malloc(n == 0 ? 1 : n)) {
    return p;
  }
  throw std::bad_alloc {};
}
void* operator new[](std::size_t n)
{
  return ::operator new(n);
}
void* operator new(std::size_t n, std::align_val_t al)
{
  g_allocs.fetch_add(1, std::memory_order_relaxed);
  const auto a = static_cast<std::size_t>(al);
  if (void* p = std::aligned_alloc(a, ((n + a - 1) / a) * a)) {
    return p;
  }
  throw std::bad_alloc {};
}
void* operator new[](std::size_t n, std::align_val_t al)
{
  return ::operator new(n, al);
}
void operator delete(void* p) noexcept
{
  std::free(p);
}
void operator delete[](void* p) noexcept
{
  std::free(p);
}
void operator delete(void* p, std::size_t /*size*/) noexcept
{
  std::free(p);
}
void operator delete[](void* p, std::size_t /*size*/) noexcept
{
  std::free(p);
}
void operator delete(void* p, std::align_val_t /*al*/) noexcept
{
  std::free(p);
}
void operator delete[](void* p, std::align_val_t /*al*/) noexcept
{
  std::free(p);
}
void operator delete(void* p,
                     std::size_t /*size*/,
                     std::align_val_t /*al*/) noexcept
{
  std::free(p);
}
void operator delete[](void* p,
                       std::size_t /*size*/,
                       std::align_val_t /*al*/) noexcept
{
  std::free(p);
}
// NOLINTEND(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)

namespace
{

using namespace gtopt;
namespace nets = gtopt::acpf_test_nets;

[[nodiscard]] bool same(const std::vector<acpf::Complex>& a,
                        const std::vector<acpf::Complex>& b)
{
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::bit_cast<std::uint64_t>(a[i].real())
            != std::bit_cast<std::uint64_t>(b[i].real())
        || std::bit_cast<std::uint64_t>(a[i].imag())
            != std::bit_cast<std::uint64_t>(b[i].imag()))
    {
      return false;
    }
  }
  return true;
}

/// Warm up on the sequence k = 0..9, then count the allocations of the
/// re-solves k = 2..9.
struct RunFlags
{
  bool warm_from_previous {true};
  bool check_bits {true};
};

int run(std::string_view name,
        const acpf::Network& base,
        acpf::Options opts,
        RunFlags flags = {})
{
  acpf::Workspace ws;
  auto net = base;
  std::vector<acpf::Complex> prev;
  prev.reserve(base.s_load.size());
  int failures = 0;
  // warm-up: one pass over the whole sequence (every structure the
  // sequence produces is seen once: Q-limit switching alternates a few
  // PV sets; the buffers reach their steady size), then the same
  // re-solves are counted
  for (int k = 0; k < 10; ++k) {
    nets::perturb(net, base, k);
    opts.v_start = flags.warm_from_previous
        ? std::span<const acpf::Complex> {prev}
        : std::span<const acpf::Complex> {};
    const auto& r = ws.solve(net, opts);
    if (!r.converged) {
      std::println(
          stderr, "{}: warm-up {} did not converge: {}", name, k, r.message);
      return 1;
    }
    prev.assign(r.v.begin(), r.v.end());
  }
  long total = 0;
  for (int k = 2; k < 10; ++k) {
    nets::perturb(net, base, k);
    opts.v_start = flags.warm_from_previous
        ? std::span<const acpf::Complex> {prev}
        : std::span<const acpf::Complex> {};
    const long before = g_allocs.load();
    const auto& r = ws.solve(net, opts);
    const long allocs = g_allocs.load() - before;
    total += allocs;
    if (!r.converged) {
      std::println(stderr, "{}: solve {} did not converge", name, k);
      ++failures;
      continue;
    }
    if (flags.check_bits) {
      const auto ref = acpf::solve(net, opts);
      if (!same(ref.v, r.v) || !same(ref.s_bus, r.s_bus)
          || !same(ref.s_from, r.s_from) || ref.iterations != r.iterations)
      {
        std::println(stderr, "{}: solve {} not bit-identical", name, k);
        ++failures;
      }
    }
    prev.assign(r.v.begin(), r.v.end());
  }
  std::println(
      "{:<34} {} allocations in 8 re-solves (Newton analyses {}, restored "
      "structures {})",
      name,
      total,
      ws.newton().analyses,
      ws.newton().structure_hits);
  if (total != 0) {
    ++failures;
  }
  return failures;
}

/// The span overload of acpf::split_bus_q: no allocation per call
/// (buffers sized once, outside the counted loop).
int run_split_bus_q()
{
  using QRange = std::pair<double, double>;
  const std::array<QRange, 3> ranges {{
      {-20.0, 60.0},
      {-10.0, 20.0},
      {0.0, 5.0},
  }};
  const std::array<QRange, 2> unbounded {{
      {-std::numeric_limits<double>::infinity(), 10.0},
      {-10.0, 10.0},
  }};
  std::array<double, 3> q {};
  std::array<double, 2> q2 {};
  std::array<double, 1> q1 {};
  int beyond = 0;
  const long before = g_allocs.load();
  for (int k = 0; k < 1000; ++k) {
    const double qb = -50.0 + (0.2 * k);
    beyond += acpf::split_bus_q(qb, ranges, q) ? 1 : 0;
    beyond += acpf::split_bus_q(qb, unbounded, q2) ? 1 : 0;
    beyond += acpf::split_bus_q(qb, std::span(ranges).first(1), q1) ? 1 : 0;
    beyond += acpf::split_bus_q(qb, {}, {}) ? 1 : 0;
  }
  const long total = g_allocs.load() - before;
  std::println("{:<34} {} allocations in 4000 splits ({} beyond limits)",
               "split_bus_q, span overload",
               total,
               beyond);
  return total == 0 ? 0 : 1;
}

}  // namespace

namespace
{
int run_all()
{
  int failures = 0;
  const acpf::Options newton {.method = acpf::Method::newton};
  failures += run("newton, PV", nets::meshed(), newton);
  failures += run("newton, flat start",
                  nets::meshed(),
                  newton,
                  {.warm_from_previous = false});
  failures += run(
      "newton, distributed slack", nets::meshed({.distributed = true}), newton);
  auto ql = newton;
  ql.q_limits = true;
  failures +=
      run("newton, Q limits", nets::meshed({.q_limits_tight = true}), ql);
  auto pol = newton;
  pol.polar_mismatch = true;
  failures += run("newton, polar mismatch", nets::meshed(), pol);
  auto fj = newton;
  fj.fixed_jacobian = true;
  failures +=
      run("newton, fixed Jacobian", nets::meshed(), fj, {.check_bits = false});
  failures +=
      run("sweep, radial", nets::radial(), {.method = acpf::Method::sweep});
  failures += run("sweep, ring compensation",
                  nets::meshed({.buses = 12, .pv = false, .shifter = false}),
                  {.method = acpf::Method::sweep});
  failures += run_split_bus_q();
  return failures == 0 ? 0 : 1;
}
}  // namespace

int main()
{
  try {
    return run_all();
  } catch (const std::exception& e) {
    std::ignore = std::fputs("acpf alloc check: ", stderr);
    std::ignore = std::fputs(e.what(), stderr);
  } catch (...) {
    std::ignore = std::fputs("acpf alloc check: unknown exception", stderr);
  }
  return 1;
}
