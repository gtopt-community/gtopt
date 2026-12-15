// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      acpf_test_networks.hpp
 * @brief     Deterministic synthetic networks for the acpf::Workspace
 *            tests (gtoptTests and the core zero-allocation check)
 *
 * A meshed transmission-like grid (a ring with chords, taps, a phase
 * shifter, line charging, shunts, PV buses with Q limits, an optional
 * distributed slack) and a radial feeder (sweep path), both from a
 * fixed-seed generator, so every run and both test binaries see the
 * same numbers.
 */

#pragma once

#include <complex>
#include <cstdint>
#include <vector>

#include <gtopt/ac_power_flow.hpp>

namespace gtopt::acpf_test_nets
{

/// splitmix64: fixed-seed, platform-independent (std distributions are
/// not specified bit for bit).
struct Rng
{
  std::uint64_t s;
  std::uint64_t next() noexcept
  {
    std::uint64_t z = (s += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27U)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31U);
  }
  /// uniform in [lo, hi)
  double uniform(double lo, double hi) noexcept
  {
    const auto u = static_cast<double>(next() >> 11U) * 0x1.0p-53;
    return lo + ((hi - lo) * u);
  }
};

struct MeshOptions
{
  int buses {40};
  bool pv {true};
  bool distributed {false};
  bool q_limits_tight {false};
  bool shifter {true};
  std::uint64_t seed {1};
  double load_scale {1.0};  ///< multiplies every load
};

/// Meshed grid: ring 0-1-...-n-1-0, chords every 5 buses, a parallel
/// circuit, taps on a few branches; loads at every non-slack bus.
inline acpf::Network meshed(const MeshOptions& o = {})
{
  Rng rng {.s = o.seed};
  const auto n = static_cast<std::size_t>(o.buses);
  acpf::Network net;
  net.slack = 0;
  net.v_slack = 1.02;
  net.s_load.assign(n, acpf::Complex {});
  net.b_shunt.assign(n, 0.0);
  const auto line = [&](int a, int b, double tap)
  {
    net.branches.push_back({
        .from = a,
        .to = b,
        .r = rng.uniform(0.002, 0.01),
        .x = rng.uniform(0.02, 0.08),
        .tap = tap,
        .b = rng.uniform(0.0, 0.05),
    });
  };
  for (int i = 0; i < o.buses; ++i) {
    line(i, (i + 1) % o.buses, i % 7 == 3 ? 1.025 : 1.0);
  }
  for (int i = 0; i + 5 < o.buses; i += 5) {
    line(i, i + 5, 1.0);
  }
  line(1, 2, 1.0);  // a parallel circuit
  if (o.shifter) {
    net.branches.back().shift = 0.02;
  }
  for (std::size_t i = 1; i < n; ++i) {
    net.s_load[i] =
        acpf::Complex {rng.uniform(0.05, 0.3), rng.uniform(0.0, 0.1)}
        * o.load_scale;
    if (i % 9 == 4) {
      net.b_shunt[i] = 0.05;
    }
  }
  if (o.pv) {
    net.v_set.assign(n, std::numeric_limits<double>::quiet_NaN());
    net.q_min.assign(n, std::numeric_limits<double>::quiet_NaN());
    net.q_max.assign(n, std::numeric_limits<double>::quiet_NaN());
    for (std::size_t i = 6; i < n; i += 8) {
      net.v_set[i] = 1.01;
      net.s_load[i] -= acpf::Complex {0.8, 0.0};  // a generator
      net.q_min[i] = o.q_limits_tight ? -0.01 : -2.0;
      net.q_max[i] = o.q_limits_tight ? 0.01 : 2.0;
    }
  }
  if (o.distributed) {
    net.participation.assign(n, 0.0);
    net.participation[0] = 2.0;
    for (std::size_t i = 6; i < n; i += 8) {
      net.participation[i] = 1.0;
    }
  }
  return net;
}

/// Radial feeder (a chain with laterals): no PV, sweep-capable.
inline acpf::Network radial(int buses = 30, std::uint64_t seed = 7)
{
  Rng rng {.s = seed};
  const auto n = static_cast<std::size_t>(buses);
  acpf::Network net;
  net.slack = 0;
  net.v_slack = 1.0;
  net.s_load.assign(n, acpf::Complex {});
  net.b_shunt.assign(n, 0.0);
  for (int i = 1; i < buses; ++i) {
    const int parent = i % 4 == 0 ? i - 3 : i - 1;
    net.branches.push_back({
        .from = parent,
        .to = i,
        .r = rng.uniform(0.002, 0.008),
        .x = rng.uniform(0.003, 0.01),
    });
    net.s_load[static_cast<std::size_t>(i)] = {rng.uniform(0.005, 0.02),
                                               rng.uniform(0.0, 0.01)};
  }
  return net;
}

/// The k-th load / setpoint perturbation of @p base (k = 0: unchanged):
/// what a re-solve of the same structure sees (new injections, new V
/// setpoints).
inline void perturb(acpf::Network& net,
                    const acpf::Network& base,
                    int k,
                    double scale = 0.05)
{
  Rng rng {.s = 1000U + static_cast<std::uint64_t>(k)};
  for (std::size_t i = 0; i < net.s_load.size(); ++i) {
    const double f = 1.0 + (k == 0 ? 0.0 : rng.uniform(-scale, scale));
    net.s_load[i] = base.s_load[i] * f;
  }
  for (std::size_t i = 0; i < net.v_set.size(); ++i) {
    if (std::isfinite(base.v_set[i])) {
      net.v_set[i] = base.v_set[i] + (k == 0 ? 0.0 : rng.uniform(-0.01, 0.01));
    }
  }
}

}  // namespace gtopt::acpf_test_nets
