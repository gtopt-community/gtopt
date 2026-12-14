// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_ac_network.cpp
 * @brief     The one planning → AC network conversion and π stamp
 * (P0-1 / P0-2 of the gtopt-stability
 *            integration: round-trip tests T2 and T3)
 */

#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <numbers>
#include <random>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <daw/daw_read_file.h>
#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/ac_network.hpp>
#include <gtopt/ac_power_flow.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace ac_network_test
{
namespace
{

using acpf::Complex;

/// Bit-identical, except that +0 and -0 count as equal: the old power
/// flow stamped 0 - y (+0 parts), the old AC-OPF -y (-0 parts), so no
/// single stamp can match both in the sign of a zero, and the sign of a
/// zero never changes a Y-bus sum.
[[nodiscard]] bool same_bits(double a, double b) noexcept
{
  return std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b)
      || (a == 0.0 && b == 0.0);
}

[[nodiscard]] bool same_bits(Complex a, Complex b) noexcept
{
  return same_bits(a.real(), b.real()) && same_bits(a.imag(), b.imag());
}

/// The power flow's historical stamp (ac_power_flow.cpp before P0-2).
struct OldPf
{
  Complex yff_series, yft, ytf, ys;
  double b_from, b_to;
};

OldPf old_pf(const acpf::Branch& br)
{
  Complex z {br.r, br.x};
  if (std::abs(z) < 1e-9) {
    z = {0.0, 1e-9};
  }
  const Complex ys = 1.0 / z;
  const Complex r =
      br.shift == 0.0 ? Complex {br.tap, 0.0} : std::polar(br.tap, br.shift);
  Complex off_ft {};
  Complex off_tf {};
  off_ft -= ys / std::conj(r);
  off_tf -= ys / r;
  return {
      .yff_series = ys / std::norm(r),
      .yft = off_ft,
      .ytf = off_tf,
      .ys = ys,
      .b_from = 0.5 * br.b / (br.tap * br.tap),
      .b_to = 0.5 * br.b,
  };
}

/// The AC-OPF's historical stamp (ac_opf_model.cpp before P0-2).
std::array<Complex, 4> old_opf(const acpf::Branch& b, double sigma)
{
  const Complex z {b.r * sigma, b.x * sigma};
  const Complex ys = std::abs(z) > 0.0 ? 1.0 / z : Complex {0.0, 0.0};
  const double bc = b.b / sigma;
  const double tau = b.tap > 0.0 ? b.tap : 1.0;
  const Complex t = std::polar(tau, b.shift);
  return {
      (ys + Complex {0.0, bc / 2.0}) / (tau * tau),
      -ys / std::conj(t),
      -ys / t,
      ys + Complex {0.0, bc / 2.0},
  };
}

}  // namespace
}  // namespace ac_network_test

using namespace ac_network_test;

TEST_CASE("acpf branch_blocks bit-identical to old stamps (T3)")  // NOLINT
{
  const std::array<double, 4> rs {0.0, 1e-4, 0.01, 0.37};
  const std::array<double, 4> xs {0.0, 1e-5, 0.08, 1.3};
  const std::array<double, 3> bs {0.0, 0.02, 0.9};
  const std::array<double, 4> taps {1.0, 0.95, 1.0125, 1.1};
  const std::array<double, 3> shifts {0.0, 0.1, -0.52};
  const std::array<double, 3> sigmas {1.0, 100.0, 7.3};
  int cases = 0;
  for (const double r : rs) {
    for (const double x : xs) {
      for (const double b : bs) {
        for (const double tap : taps) {
          for (const double shift : shifts) {
            const acpf::Branch br {
                .from = 0,
                .to = 1,
                .r = r,
                .x = x,
                .tap = tap,
                .b = b,
                .shift = shift,
            };
            const auto bb = acpf::branch_blocks(br);
            const auto pf = old_pf(br);
            CHECK(same_bits(bb.yff_series, pf.yff_series));
            CHECK(same_bits(bb.ys, pf.ys));
            CHECK(same_bits(bb.yft, pf.yft));
            CHECK(same_bits(bb.ytf, pf.ytf));
            CHECK(same_bits(bb.b_from, pf.b_from));
            CHECK(same_bits(bb.b_to, pf.b_to));
            for (const double sigma : sigmas) {
              const auto ob = acpf::branch_blocks(
                  acpf::Branch {
                      .from = 0,
                      .to = 1,
                      .r = r * sigma,
                      .x = x * sigma,
                      .tap = tap,
                      .b = b / sigma,
                      .shift = shift,
                  },
                  acpf::ZeroImpedanceMode::open);
              const auto opf = old_opf(br, sigma);
              CHECK(same_bits(ob.yff, opf[0]));
              CHECK(same_bits(ob.yft, opf[1]));
              CHECK(same_bits(ob.ytf, opf[2]));
              CHECK(same_bits(ob.ytt, opf[3]));
              ++cases;
            }
          }
        }
      }
    }
  }
  CHECK(cases == 4 * 4 * 3 * 4 * 3 * 3);
}

TEST_CASE("acpf branch_blocks: the composite and split stamps agree")  // NOLINT
{
  const acpf::Branch br {
      .from = 0,
      .to = 1,
      .r = 0.01,
      .x = 0.1,
      .tap = 1.05,
      .b = 0.2,
      .shift = 0.2,
  };
  const auto bb = acpf::branch_blocks(br);
  const Complex yff = bb.yff_series + Complex {0.0, bb.b_from};
  CHECK(yff.real() == doctest::Approx(bb.yff.real()).epsilon(1e-14));
  CHECK(yff.imag() == doctest::Approx(bb.yff.imag()).epsilon(1e-14));
  CHECK(bb.ytt.imag() == doctest::Approx(bb.ys.imag() + 0.1));
  // a zero impedance: a near short (power flow) or open (AC-OPF)
  const acpf::Branch zero {.from = 0, .to = 1};
  CHECK(std::abs(acpf::branch_blocks(zero).ys)
        == doctest::Approx(1.0 / acpf::k_min_branch_z));
  CHECK(std::abs(acpf::branch_blocks(zero, acpf::ZeroImpedanceMode::open).ys)
        == doctest::Approx(0.0));
  // a non-positive tap is taken as 1
  const acpf::Branch bad {.from = 0, .to = 1, .x = 0.1, .tap = 0.0};
  CHECK(acpf::branch_blocks(bad).t.real() == doctest::Approx(1.0));
}

TEST_CASE("acpf validate refuses bad taps and a mis-sized g_shunt")  // NOLINT
{
  acpf::Network net;
  net.s_load.assign(2, Complex {});
  net.b_shunt.assign(2, 0.0);
  net.branches.push_back({.from = 0, .to = 1, .x = 0.1});
  CHECK_FALSE(acpf::validate(net).has_value());
  net.branches.front().tap = 0.0;
  CHECK(acpf::validate(net).value_or("").contains("tap"));
  net.branches.front().tap = std::numeric_limits<double>::infinity();
  CHECK(acpf::validate(net).value_or("").contains("tap"));
  net.branches.front().tap = 1.0;
  net.g_shunt.assign(3, 0.0);
  CHECK(acpf::validate(net).value_or("").contains("g_shunt"));
  const auto res = acpf::solve(net);
  CHECK_FALSE(res.converged);
  net.g_shunt.assign(2, 0.0);
  CHECK_FALSE(acpf::validate(net).has_value());
}

TEST_CASE("acpf g_shunt: a constant conductance consumes g V^2")  // NOLINT
{
  // slack b0 (1.0 p.u.) → b1 (PQ load 0.4 + j0.1) with a conductance
  // 0.25 at b1; reference: fold g|V|² into the load until it settles
  // (gtopt-stability's former loop)
  acpf::Network net;
  net.s_load = {Complex {}, Complex {0.4, 0.1}};
  net.b_shunt = {0.0, 0.05};
  net.branches.push_back({.from = 0, .to = 1, .r = 0.02, .x = 0.1});
  acpf::Options opts;
  opts.method = acpf::Method::newton;
  opts.tolerance = 1e-13;

  SUBCASE("empty and all-zero g_shunt are identical")
  {
    const auto a = acpf::solve(net, opts);
    auto net0 = net;
    net0.g_shunt.assign(2, 0.0);
    const auto b = acpf::solve(net0, opts);
    REQUIRE(a.converged);
    REQUIRE(b.converged);
    CHECK(same_bits(a.v[1], b.v[1]));
    CHECK(same_bits(a.s_bus[0], b.s_bus[0]));
  }

  for (const auto method : {acpf::Method::newton, acpf::Method::sweep}) {
    CAPTURE(static_cast<int>(method));
    opts.method = method;
    auto with_g = net;
    with_g.g_shunt = {0.0, 0.25};
    const auto res = acpf::solve(with_g, opts);
    REQUIRE(res.converged);

    auto folded = net;
    acpf::Result ref;
    for (int round = 0; round < 200; ++round) {
      ref = acpf::solve(folded, opts);
      REQUIRE(ref.converged);
      const Complex load = Complex {0.4, 0.1} + (0.25 * std::norm(ref.v[1]));
      if (std::abs(load - folded.s_load[1]) < 1e-14) {
        break;
      }
      folded.s_load[1] = load;
    }
    CHECK(std::abs(res.v[1] - ref.v[1]) < 1e-10);
    // the slack supplies load + g|V|² + series losses
    CHECK(res.s_bus[0].real()
          == doctest::Approx(ref.s_bus[0].real()).epsilon(1e-9));
    CHECK(res.s_bus[0].real() > 0.4 + (0.25 * 0.8));
  }
}

TEST_CASE("acpf Bus.shunt_p feeds g_shunt and changes the power flow")
{
  // Two 220 kV buses: b1 the slack, b2 a 40 + j10 MW PQ load behind a
  // 4.84 Ω + j48.4 Ω line — i.e. 0.01 + j0.1 p.u. on 100 MVA — with a
  // constant-conductance shunt of 8 MW at 1 p.u. (Bus.shunt_p).  The
  // reference network below is hand-built in p.u. on the same base:
  // g = 8/100, the load (0.4 + j0.1), the branch (0.01 + j0.1).
  constexpr std::string_view k_shunt_case = R"({
  "options": {
    "model_options": {"use_single_bus": false, "use_kirchhoff": true,
                      "scale_objective": 1, "demand_fail_cost": 1000}
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "shunt_p",
    "bus_array": [
      {"uid": 10, "name": "b1", "voltage": 220, "reference_theta": 0},
      {"uid": 20, "name": "b2", "voltage": 220, "shunt_p": 8}
    ],
    "demand_array": [
      {"uid": 1, "name": "d2", "bus": "b2", "lmax": [[40]], "qload": [[10]]}
    ],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 10, "bus_b": 20, "voltage": 220,
       "resistance": 4.84, "reactance": 48.4,
       "tmax_ab": 300, "tmax_ba": 300}
    ]
  }
})";
  auto planning = gtopt::test_json::planning_from_json_strict(k_shunt_case);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  const auto& stage = simulation_lp.stages().front();
  const auto net =
      acpf::network_from_system(system_lp, stage, {.s_base_mva = 100.0});

  // the planning conversion feeds g_shunt (p.u. on S_base), like shunt_q
  REQUIRE(net.g_shunt.size() == 2);
  CHECK(net.g_shunt[0] == 0.0);
  CHECK(net.g_shunt[1] == doctest::Approx(8.0 / 100.0));

  // the power-flow input built from the conversion: the demand and the
  // converted branch (0.01 + j0.1 p.u.), the shunt the conversion fed
  acpf::Network pf;
  pf.s_load = {Complex {}, Complex {0.4, 0.1}};
  pf.b_shunt = net.b_shunt;
  pf.g_shunt = net.g_shunt;
  for (const auto& lb : net.branches) {
    pf.branches.push_back(lb.br);
  }
  acpf::Options opts;
  opts.method = acpf::Method::newton;
  opts.tolerance = 1e-13;
  const auto res = acpf::solve(pf, opts);
  REQUIRE(res.converged);

  // the hand-built reference: same Y-bus, the shunt as raw g_shunt
  acpf::Network ref;
  ref.s_load = {Complex {}, Complex {0.4, 0.1}};
  ref.g_shunt = {0.0, 0.08};
  ref.branches.push_back({.from = 0, .to = 1, .r = 0.01, .x = 0.1});
  const auto expected = acpf::solve(ref, opts);
  REQUIRE(expected.converged);
  CHECK(std::abs(res.v[1] - expected.v[1]) < 1e-10);
  CHECK(res.s_bus[0].real()
        == doctest::Approx(expected.s_bus[0].real()).epsilon(1e-9));

  // physics: at a PQ bus the net injection is exactly -s_load (the
  // shunt current leaves through the bus admittance, so its g·|V|²
  // shows up at the slack, not here); the global balance is
  // slack = load + g·|V|² + series loss
  CHECK(res.s_bus[1].real() == doctest::Approx(-0.4).epsilon(1e-10));
  CHECK(res.s_bus[1].imag() == doctest::Approx(-0.1).epsilon(1e-10));
  CHECK(res.s_bus[0].real()
        == doctest::Approx(0.4 + (0.08 * std::norm(res.v[1]))
                           + res.loss[0].real())
               .epsilon(1e-9));
  // without the shunt the slack feeds strictly less (on the same net)
  auto no_g = pf;
  no_g.g_shunt = {};
  const auto res0 = acpf::solve(no_g, opts);
  REQUIRE(res0.converged);
  CHECK(res.s_bus[0].real() > res0.s_bus[0].real());
  CHECK(res0.s_bus[0].real() == doctest::Approx(0.4).epsilon(0.05));
}

TEST_CASE("acpf impedance_base: Ohm and p.u. round trip (T2)")  // NOLINT
{
  for (const double s_base : {1.0, 100.0}) {
    for (const double vkv : {13.8, 220.0, 500.0}) {
      CAPTURE(s_base);
      CAPTURE(vkv);
      const acpf::NetworkBase base {.s_base_mva = s_base};
      const double zb = acpf::impedance_base(vkv, base);
      CHECK(zb == doctest::Approx(vkv * vkv / s_base));
      for (const double ohm : {0.37, 12.5, 480.0}) {
        const double pu = ohm / zb;
        CHECK(pu * zb == doctest::Approx(ohm).epsilon(1e-15));
        // b: MVAr at nominal voltage ↔ p.u. on S_base
        const double mvar = 35.0;
        CHECK((mvar / s_base) * s_base == doctest::Approx(mvar));
      }
    }
    // a per-unit line (no voltage) on 100 MVA
    const acpf::NetworkBase base {.s_base_mva = s_base, .pu_base_mva = 100.0};
    CHECK(acpf::impedance_base(std::nullopt, base)
          == doctest::Approx(100.0 / s_base));
    CHECK(acpf::impedance_base(0.0, base) == doctest::Approx(100.0 / s_base));
  }
}

namespace ac_network_test
{
namespace
{

constexpr std::string_view k_case = R"({
  "options": {
    "model_options": {"use_single_bus": false, "use_kirchhoff": true,
                      "scale_objective": 1, "demand_fail_cost": 1000}
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "ac_network",
    "bus_array": [
      {"uid": 10, "name": "b1", "voltage": 220, "reference_theta": 0},
      {"uid": 20, "name": "b2", "voltage": 220, "shunt_q": 15,
       "shunt_p": 10},
      {"uid": 30, "name": "b3", "voltage": 220},
      {"uid": 40, "name": "b4", "voltage": 220}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 10, "gcost": 10, "pmax": 500}
    ],
    "demand_array": [
      {"uid": 1, "name": "d2", "bus": "b2", "lmax": [[100]]}
    ],
    "line_array": [
      {"uid": 1, "name": "ohm", "bus_a": 10, "bus_b": 20, "voltage": 220,
       "resistance": 4.84, "reactance": 48.4, "shunt_q": 20,
       "tmax_ab": 300, "tmax_ba": 300},
      {"uid": 2, "name": "pu", "bus_a": 20, "bus_b": 30,
       "resistance": 0.01, "reactance": 0.1, "tap_ratio": 1.05,
       "phase_shift_deg": 30, "tmax_ab": 300, "tmax_ba": 300},
      {"uid": 3, "name": "hvdc", "bus_a": 10, "bus_b": 30,
       "tmax_ab": 50, "tmax_ba": 50},
      {"uid": 4, "name": "x34", "bus_a": 30, "bus_b": 40, "voltage": 220,
       "reactance": 96.8, "tmax_ab": 300, "tmax_ba": 300}
    ]
  }
})";

}  // namespace
}  // namespace ac_network_test

TEST_CASE("acpf network_from_system: physical units to p.u. (T2)")  // NOLINT
{
  auto planning = gtopt::test_json::planning_from_json_strict(k_case);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  const auto& stage = simulation_lp.stages().front();

  for (const double s_base : {1.0, 100.0}) {
    CAPTURE(s_base);
    const auto net = acpf::network_from_system(
        system_lp, stage, {.s_base_mva = s_base, .pu_base_mva = 100.0});
    REQUIRE(net.buses.size() == 4);
    CHECK(net.buses(SingleId {Uid {30}}) == 2);
    CHECK(net.buses(SingleId {Name {"b2"}}) == 1);
    CHECK(net.buses(SingleId {Uid {99}}) == -1);
    // the HVDC link (no reactance) is not an AC branch
    REQUIRE(net.branches.size() == 3);
    const auto& ohm = net.branches[0];
    CHECK(ohm.line == 0);
    CHECK(ohm.vkv == doctest::Approx(220.0));
    // 48.4 Ω on 220 kV: x = 48.4 / (220² / S) = 0.001·S
    CHECK(ohm.br.x == doctest::Approx(0.001 * s_base));
    CHECK(ohm.br.r == doctest::Approx(0.0001 * s_base));
    CHECK(ohm.br.b == doctest::Approx(20.0 / s_base));
    const auto& pu = net.branches[1];
    CHECK(pu.line == 1);
    // 0.1 p.u. on 100 MVA → 0.1·S/100
    CHECK(pu.br.x == doctest::Approx(0.1 * s_base / 100.0));
    CHECK(pu.br.tap == doctest::Approx(1.05));
    CHECK(pu.br.shift == doctest::Approx(std::numbers::pi / 6.0));
    CHECK(net.branches[2].line == 3);
    CHECK(net.branches[2].br.r == doctest::Approx(0.0));
    REQUIRE(net.b_shunt.size() == 4);
    CHECK(net.b_shunt[1] == doctest::Approx(15.0 / s_base));
    REQUIRE(net.g_shunt.size() == 4);
    CHECK(net.g_shunt[1] == doctest::Approx(10.0 / s_base));
    CHECK(net.g_shunt[0] == 0.0);
    CHECK(net.g_shunt[2] == 0.0);
    CHECK(net.g_shunt[3] == 0.0);
    // the same branch through the single-line entry point
    const auto& lines = system_lp.elements<LineLP>();
    const auto one =
        acpf::line_branch(lines[0], stage, system_lp.options(), 0, 1, net.base);
    REQUIRE(one.has_value());
    CHECK(same_bits(one.value_or(acpf::Branch {}).x, ohm.br.x));
    CHECK_FALSE(
        acpf::line_branch(lines[2], stage, system_lp.options(), 0, 2, net.base)
            .has_value());
  }
}

namespace ac_network_test
{
namespace
{

/// The historical branch loop of the AC check / AC-OPF (before P0-1),
/// verbatim: the reference the shared conversion must reproduce.
std::vector<acpf::LineBranch> old_branches(const SystemLP& sys,
                                           const StageLP& stage,
                                           double base_mva)
{
  std::vector<acpf::LineBranch> out;
  const acpf::BusIndex bus_of {sys};
  const auto suid = stage.uid();
  const auto& lines = sys.elements<LineLP>();
  const auto& opts = sys.options();
  for (std::size_t k = 0; k < lines.size(); ++k) {
    const auto& line = lines[k];
    if (!line.is_active(stage)) {
      continue;
    }
    const int a = bus_of(line.line().bus_a);
    const int b = bus_of(line.line().bus_b);
    if (a < 0 || b < 0 || a == b) {
      continue;
    }
    const auto xs = line.param_reactance(suid);
    const auto vopt = line.param_voltage(suid);
    const double vline = vopt.value_or(1.0);
    if (opts.classify_line_reactance(xs, vline) == LineKvlKind::dc) {
      continue;
    }
    const double zbase =
        vopt.has_value() && *vopt > 0.0 ? vline * vline : base_mva;
    out.push_back({
        .line = k,
        .br =
            {
                .from = a,
                .to = b,
                .r = line.param_resistance(suid).value_or(0.0) / zbase,
                .x = xs.value_or(0.0) / zbase,
                .tap = line.param_tap_ratio(suid).value_or(1.0),
                .b = line.line().shunt_q.value_or(0.0),
                .shift = line.param_phase_shift_deg(suid).value_or(0.0)
                    * std::numbers::pi / 180.0,
            },
        .vkv = vopt.value_or(1.0),
    });
  }
  return out;
}

void check_against_old(const std::string& text)
{
  auto planning = gtopt::test_json::planning_from_json_strict(text);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  for (const auto& stage : simulation_lp.stages()) {
    for (const double base_mva : {100.0, 37.5}) {
      const auto ref = old_branches(system_lp, stage, base_mva);
      const auto net = acpf::network_from_system(
          system_lp, stage, {.s_base_mva = 1.0, .pu_base_mva = base_mva});
      REQUIRE(net.branches.size() == ref.size());
      for (std::size_t k = 0; k < ref.size(); ++k) {
        const auto& a = net.branches[k];
        const auto& b = ref[k];
        CHECK(a.line == b.line);
        CHECK(a.br.from == b.br.from);
        CHECK(a.br.to == b.br.to);
        CHECK(same_bits(a.br.r, b.br.r));
        CHECK(same_bits(a.br.x, b.br.x));
        CHECK(same_bits(a.br.b, b.br.b));
        CHECK(same_bits(a.br.tap, b.br.tap));
        CHECK(same_bits(a.br.shift, b.br.shift));
        CHECK(same_bits(a.vkv, b.vkv));
      }
    }
  }
}

}  // namespace
}  // namespace ac_network_test

TEST_CASE("acpf network_from_system bit-identical to the old loop")  // NOLINT
{
  SUBCASE("synthetic Ohm, p.u., tap, shift and HVDC lines")
  {
    check_against_old(std::string {k_case});
  }
  SUBCASE("ieee_14b")
  {
    std::ifstream in(std::filesystem::path {GTOPT_TEST_CASES_DIR} / "ieee_14b"
                     / "ieee_14b.json");
    REQUIRE(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    check_against_old(ss.str());
  }
}

namespace ac_network_test
{
namespace
{

/// Two buses at 220 kV, one line written in Ω/kV or in p.u. on 100 MVA.
std::string two_bus(bool per_unit, double x_ohm, std::string_view extra = {})
{
  const double x = per_unit ? x_ohm / 484.0 : x_ohm;
  const double r = per_unit ? 4.84 / 484.0 : 4.84;
  const std::string v = per_unit ? "" : R"("voltage": 220, )";
  return std::format(R"({{
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {{
    "name": "fp",
    "bus_array": [{{"uid": 1, "name": "b1", "voltage": 220}},
                  {{"uid": 2, "name": "b2", "voltage": 220}}],
    "generator_array": [{{"uid": 1, "name": "g1", "bus": 1, "pmax": 10,
                          "gcost": 1}}],
    "line_array": [{{"uid": 5, "name": "l12", "bus_a": 1, "bus_b": 2, {}
                     "resistance": {}, "reactance": {}, "shunt_q": 12,
                     "tmax_ab": 100, "tmax_ba": 100}}{}]
  }}
}})",
                     v,
                     r,
                     x,
                     extra);
}

acpf::NetworkFingerprint fingerprint_of(const std::string& text)
{
  auto planning = gtopt::test_json::planning_from_json_strict(text);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  return acpf::network_fingerprint(
      system_lp, simulation_lp.stages().front(), 100.0);
}

}  // namespace
}  // namespace ac_network_test

TEST_CASE("network fingerprint: physical units, any convention")  // NOLINT
{
  const auto ohm = fingerprint_of(two_bus(/*per_unit=*/false, 48.4));
  const auto pu = fingerprint_of(two_bus(/*per_unit=*/true, 48.4));
  CHECK(ohm.sha256.size() == 64);
  CHECK(ohm.buses == 2);
  CHECK(ohm.ac_lines == 1);
  CHECK(ohm.dc_lines == 0);
  // the same line in Ω on 220 kV and in p.u. on 100 MVA
  CHECK(ohm.sha256 == pu.sha256);
  // a real change of X (1e-6 relative) changes the hash
  CHECK(fingerprint_of(two_bus(false, 48.4 * (1.0 + 1e-6))).sha256
        != ohm.sha256);
  // a DC link is part of the network
  const auto dc = fingerprint_of(
      two_bus(/*per_unit=*/false,
              48.4,
              R"(, {"uid": 6, "name": "hvdc", "bus_a": 1, "bus_b": 2,
            "tmax_ab": 10, "tmax_ba": 10})"));
  CHECK(dc.dc_lines == 1);
  CHECK(dc.sha256 != ohm.sha256);
}

TEST_CASE("network fingerprint: canonical rows")  // NOLINT
{
  const acpf::NetworkRow row {
      .kind = "ac",
      .uid = Uid {7},
      .bus_a = Uid {1},
      .bus_b = Uid {2},
      .r = 1e-4,
      .x = 1e-3,
      .b = 20.0,
      .tap = 1.0,
      .shift_deg = -0.0,
  };
  CHECK(acpf::canonical_row(row)
        == "ac 7 1 2 1.000000e-04 1.000000e-03 2.000000e+01 "
           "1.000000e+00 0.000000e+00 0.000000e+00");
}

TEST_CASE(
    "network fingerprint: one builder, p.u. <-> Ohm round trips")  // NOLINT
{
  // the review's case (gtopt-integration-review §3.1): 66 kV, R =
  // 51.81500378538001 Ω gave 1.189508811e-02 from Ω and 1.189508810e-02
  // from p.u. on 100 MVA at 10 digits
  const auto rows = [](double kv, double r_ohm, double x_ohm, double b_mvar)
  {
    // gtopt: Ω on the line kV -> p.u. on 1 MVA
    const double z1 = kv * kv;
    const acpf::Branch ohm {
        .r = r_ohm / z1,
        .x = x_ohm / z1,
        .b = b_mvar,
    };
    // a stability case: p.u. on 100 MVA, converted by its own exporter
    const double z100 = kv * kv / 100.0;
    const acpf::Branch pu {
        .r = r_ohm / z100,
        .x = x_ohm / z100,
        .b = b_mvar / 100.0,
    };
    return std::pair {
        acpf::canonical_row(
            acpf::branch_row_per_unit(Uid {1}, Uid {1}, Uid {2}, ohm, 1.0)),
        acpf::canonical_row(
            acpf::branch_row_per_unit(Uid {1}, Uid {1}, Uid {2}, pu, 100.0)),
    };
  };
  {
    const auto [a, b] = rows(66.0, 51.81500378538001, 120.0, 3.0);
    CHECK(a == b);
    CHECK(a.find(" 1.189509e-02 ") != std::string::npos);
  }
  // 2·10⁵ random lines (fixed seed): no flip
  // NOLINTNEXTLINE(bugprone-random-generator-seed): reproducible test
  std::mt19937_64 rng {957};  // NOLINT(bugprone-random-generator-seed)
  const std::array<double, 9> kvs {
      13.8, 23.0, 33.0, 66.0, 110.0, 154.0, 220.0, 345.0, 500.0};
  std::uniform_real_distribution<double> r_dist {0.01, 80.0};
  std::uniform_real_distribution<double> b_dist {0.0, 400.0};
  std::uniform_int_distribution<std::size_t> kv_dist {0, kvs.size() - 1};
  int flips = 0;
  for (int i = 0; i < 200'000; ++i) {
    const auto [a, b] =
        rows(kvs[kv_dist(rng)], r_dist(rng), 10.0 * r_dist(rng), b_dist(rng));
    flips += a == b ? 0 : 1;
  }
  CHECK(flips == 0);
  // the bus builder: a shunt in p.u. on 100 MVA is the same MVAr
  CHECK(acpf::canonical_row(acpf::bus_row_per_unit(Uid {3}, 0.3, 220.0, 100.0))
        == acpf::canonical_row(
            acpf::bus_row_per_unit(Uid {3}, 30.0, 220.0, 1.0)));
  CHECK(acpf::canonical_row(acpf::dc_row(Uid {4}, Uid {1}, Uid {3}))
        == "dc 4 1 3 0.000000e+00 0.000000e+00 0.000000e+00 1.000000e+00 "
           "0.000000e+00 0.000000e+00");
}

TEST_CASE("network fingerprint: file order does not matter (T5)")  // NOLINT
{
  // the same elements split in two planning files, merged in both orders
  const auto dir = gtopt::test::unique_test_dir("network_fp");
  const auto a = dir / "a.json";
  const auto b = dir / "b.json";
  {
    std::ofstream(a) << two_bus(/*per_unit=*/false, 48.4);
    std::ofstream(b) << R"({"system": {
      "bus_array": [{"uid": 3, "name": "b3", "voltage": 220}],
      "line_array": [{"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3,
                      "voltage": 220, "reactance": 30, "tmax_ab": 50,
                      "tmax_ba": 50}]}})";
  }
  const auto hash = [](const std::vector<std::string>& files)
  {
    auto planning = parse_planning_files(files);
    REQUIRE(planning.has_value());
    const PlanningOptionsLP options_lp(planning->options);
    SimulationLP simulation_lp(planning->simulation, options_lp);
    SystemLP system_lp(planning->system, simulation_lp);
    return acpf::network_fingerprint(
               system_lp, simulation_lp.stages().front(), 100.0)
        .sha256;
  };
  const auto ab = hash({a.string(), b.string()});
  const auto ba = hash({b.string(), a.string()});
  CHECK(ab == ba);
  CHECK(ab != fingerprint_of(two_bus(false, 48.4)).sha256);
  std::filesystem::remove_all(dir);
}

TEST_CASE("acpf network_from_system: zero-impedance policy")  // NOLINT
{
  // b1 = b2 by a closed coupler (a tie, X = 0), b2 - b3 a 220 kV line
  const std::string text = R"({
  "options": {"model_options": {"tiny_reactance_mode": "tie"}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "zi",
    "bus_array": [{"uid": 1, "name": "b1", "voltage": 220, "shunt_q": 5},
                  {"uid": 2, "name": "b2", "voltage": 220, "shunt_q": 7},
                  {"uid": 3, "name": "b3", "voltage": 220}],
    "generator_array": [{"uid": 1, "name": "g1", "bus": 1, "pmax": 10,
                         "gcost": 1}],
    "line_array": [
      {"uid": 1, "name": "cpl", "bus_a": 1, "bus_b": 2, "voltage": 220,
       "reactance": 0, "tmax_ab": 100, "tmax_ba": 100},
      {"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, "voltage": 220,
       "resistance": 4.84, "reactance": 48.4, "tmax_ab": 100,
       "tmax_ba": 100}]
  }
})";
  auto planning = gtopt::test_json::planning_from_json_strict(text);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  const auto& stage = simulation_lp.stages().front();

  // the callers' defaults keep the branch (the stamp decides)
  const auto kept = acpf::network_from_system(system_lp, stage, {});
  CHECK(kept.branches.size() == 2);
  CHECK(kept.zero_impedance_branches == 1);
  CHECK(kept.bus_map.empty());
  const auto opened = acpf::network_from_system(
      system_lp, stage, {.zero_impedance = acpf::ZeroImpedanceMode::open});
  CHECK(opened.branches.size() == 2);

  // merge: one bus, the shunts summed, the line re-ended
  const auto merged = acpf::network_from_system(
      system_lp, stage, {.zero_impedance = acpf::ZeroImpedanceMode::merge});
  CHECK(merged.zero_impedance_branches == 1);
  REQUIRE(merged.branches.size() == 1);
  CHECK(merged.branches[0].br.from == 0);
  CHECK(merged.branches[0].br.to == 2);
  CHECK(merged.bus_map == std::vector<int> {0, 0, 2});
  CHECK(merged.b_shunt[0] == doctest::Approx(12.0));
  CHECK(merged.b_shunt[1] == 0.0);

  const auto fp = acpf::network_fingerprint(system_lp, stage, 100.0);
  CHECK(fp.zero_impedance_branches == 1);
  CHECK(acpf::zero_impedance_mode_name(acpf::ZeroImpedanceMode::merge)
        == "merge");
}

TEST_CASE("acpf split_bus_q: the one Q split of gtopt and stability")  // NOLINT
{
  using QRange = std::pair<double, double>;
  SUBCASE("the review's bus: only the PV unit holds the voltage")
  {
    // PV unit Q in [-50, 50]; the PQ unit's Q = 10 is already out of the
    // bus total, so the PV share is the whole 40 MVAr
    const std::array<QRange, 1> pv {{{-50.0, 50.0}}};
    const auto s = acpf::split_bus_q(40.0, pv);
    REQUIRE(s.q.size() == 1);
    CHECK(s.q[0] == doctest::Approx(40.0));
    CHECK_FALSE(s.beyond_limits);
  }
  SUBCASE("the same fraction of every range; the parts sum to the bus")
  {
    const std::array<QRange, 2> r {{{-20.0, 60.0}, {-10.0, 20.0}}};
    const auto s = acpf::split_bus_q(25.0, r);
    // f = (25 + 30) / 110 = 0.5
    CHECK(s.q[0] == doctest::Approx(20.0));
    CHECK(s.q[1] == doctest::Approx(5.0));
    CHECK(s.q[0] + s.q[1] == doctest::Approx(25.0));
    CHECK_FALSE(s.beyond_limits);
  }
  SUBCASE("beyond the summed range: unclamped, flagged")
  {
    const std::array<QRange, 2> r {{{-20.0, 60.0}, {-10.0, 20.0}}};
    const auto s = acpf::split_bus_q(100.0, r);
    CHECK(s.beyond_limits);
    CHECK(s.q[0] + s.q[1] == doctest::Approx(100.0));
    CHECK(s.q[0] > 60.0);
  }
  SUBCASE("an unbounded range: equal parts")
  {
    const std::array<QRange, 2> r {{
        {-std::numeric_limits<double>::infinity(), 10.0},
        {-10.0, 10.0},
    }};
    const auto s = acpf::split_bus_q(12.0, r);
    CHECK(s.q[0] == doctest::Approx(6.0));
    CHECK(s.q[1] == doctest::Approx(6.0));
    CHECK_FALSE(s.beyond_limits);
  }
  SUBCASE("no holder")
  {
    CHECK(acpf::split_bus_q(0.0, {}).q.empty());
    CHECK(acpf::split_bus_q(5.0, {}).beyond_limits);
  }
}

TEST_CASE(  // NOLINT
    "acpf split_bus_q: span overload and vector wrapper give the same bits")
{
  using QRange = std::pair<double, double>;
  constexpr double inf = std::numeric_limits<double>::infinity();
  std::mt19937_64 rng {957};  // NOLINT(bugprone-random-generator-seed)
  std::uniform_real_distribution<double> lo_d {-100.0, 50.0};
  std::uniform_real_distribution<double> w_d {0.0, 120.0};
  std::uniform_int_distribution<int> n_d {0, 6};
  std::uniform_int_distribution<int> kind_d {0, 9};
  int beyond_seen = 0;
  int within_seen = 0;
  int single_seen = 0;
  for (int t = 0; t < 2000; ++t) {
    const auto n = static_cast<std::size_t>(n_d(rng));
    std::vector<QRange> r(n);
    for (auto& [lo, hi] : r) {
      lo = lo_d(rng);
      switch (kind_d(rng)) {
        case 0:
          hi = inf;  // unbounded
          break;
        case 1:
          hi = lo;  // zero width
          break;
        case 2:
          hi = lo - 5.0;  // inverted: clamps to zero width
          break;
        default:
          hi = lo + w_d(rng);
      }
    }
    double lo_sum = 0.0;
    double hi_sum = 0.0;
    for (const auto& [lo, hi] : r) {
      lo_sum += lo;
      hi_sum += std::isfinite(hi) ? hi : lo + 100.0;
    }
    // inside, at the edges and outside the summed range
    const std::array<double, 6> qs {
        lo_sum,
        hi_sum,
        0.5 * (lo_sum + hi_sum),
        lo_sum - 37.5,
        hi_sum + 41.25,
        0.0,
    };
    for (const double qb : qs) {
      const auto ref = acpf::split_bus_q(qb, r);
      std::vector<double> out(n, -1.0);
      const bool beyond = acpf::split_bus_q(qb, r, out);
      CHECK(beyond == ref.beyond_limits);
      REQUIRE(ref.q.size() == n);
      for (std::size_t k = 0; k < n; ++k) {
        CHECK(std::bit_cast<std::uint64_t>(out[k])
              == std::bit_cast<std::uint64_t>(ref.q[k]));
      }
      (beyond ? beyond_seen : within_seen) += 1;
      single_seen += n == 1 ? 1 : 0;
    }
  }
  CHECK(beyond_seen > 100);
  CHECK(within_seen > 100);
  CHECK(single_seen > 100);

  SUBCASE("single unit: the whole bus Q, flagged only outside its range")
  {
    const std::array<QRange, 1> one {{{-50.0, 50.0}}};
    std::array<double, 1> q {};
    CHECK_FALSE(acpf::split_bus_q(40.0, one, q));
    CHECK(q[0] == doctest::Approx(40.0));
    CHECK(acpf::split_bus_q(70.0, one, q));
    CHECK(q[0] == doctest::Approx(70.0));
  }
  SUBCASE("size mismatch: NaN parts, beyond limits")
  {
    const std::array<QRange, 2> two {{{-1.0, 1.0}, {-1.0, 1.0}}};
    std::array<double, 3> q {};
    CHECK(acpf::split_bus_q(0.5, two, q));
    for (const double v : q) {
      CHECK(std::isnan(v));
    }
    CHECK(acpf::split_bus_q(0.0, {}, q));
  }
}

// ── shared C++/Python golden of the row builder ──────────────────────────

namespace ac_network_test
{
// External linkage for the daw contracts below.
// NOLINTBEGIN(misc-use-internal-linkage)
struct RowsGoldenBranch
{
  int uid {};
  std::string r;
  std::string x;
  std::string b;
  std::string tap;
  std::string shift_rad;
  std::string s_base_mva;
  std::string row;
};

struct RowsGoldenBus
{
  int uid {};
  std::string b;
  std::string kv;
  std::string s_base_mva;
  std::string row;
};

struct RowsGoldenDc
{
  int uid {};
  std::string row;
};

struct RowsGolden
{
  std::string doc;
  std::vector<RowsGoldenBranch> branches;
  std::vector<RowsGoldenBus> buses;
  std::vector<RowsGoldenDc> dc;
};
// NOLINTEND(misc-use-internal-linkage)
}  // namespace ac_network_test

namespace daw::json
{

template<>
struct json_data_contract<ac_network_test::RowsGoldenBranch>
{
  using type = json_member_list<json_number<"uid", int>,
                                json_string<"r", std::string>,
                                json_string<"x", std::string>,
                                json_string<"b", std::string>,
                                json_string<"tap", std::string>,
                                json_string<"shift_rad", std::string>,
                                json_string<"s_base_mva", std::string>,
                                json_string<"row", std::string>>;
};

template<>
struct json_data_contract<ac_network_test::RowsGoldenBus>
{
  using type = json_member_list<json_number<"uid", int>,
                                json_string<"b", std::string>,
                                json_string<"kv", std::string>,
                                json_string<"s_base_mva", std::string>,
                                json_string<"row", std::string>>;
};

template<>
struct json_data_contract<ac_network_test::RowsGoldenDc>
{
  using type = json_member_list<json_number<"uid", int>,
                                json_string<"row", std::string>>;
};

template<>
struct json_data_contract<ac_network_test::RowsGolden>
{
  using type = json_member_list<
      json_string<"doc", std::string>,
      json_array<"branches",
                 ac_network_test::RowsGoldenBranch,
                 std::vector<ac_network_test::RowsGoldenBranch>>,
      json_array<"buses",
                 ac_network_test::RowsGoldenBus,
                 std::vector<ac_network_test::RowsGoldenBus>>,
      json_array<"dc",
                 ac_network_test::RowsGoldenDc,
                 std::vector<ac_network_test::RowsGoldenDc>>>;
};

}  // namespace daw::json

namespace ac_network_test
{
namespace
{
/// A C99 hex float (Python `float.hex`), exactly.
double rows_golden_hex(const std::string& text)
{
  char* end = nullptr;
  const double v = std::strtod(text.c_str(), &end);
  REQUIRE(end == text.c_str() + text.size());
  return v;
}
}  // namespace
}  // namespace ac_network_test

TEST_CASE("network rows: shared C++/Python golden, byte for byte")  // NOLINT
{
  using ac_network_test::rows_golden_hex;
  const auto path = std::filesystem::path {GTOPT_TEST_FIXTURES_DIR}
      / "network_rows_golden.json";
  const auto content = daw::read_file(path.string());
  REQUIRE(content.has_value());
  const auto golden =
      daw::json::from_json<ac_network_test::RowsGolden>(content.value_or("{}"));
  REQUIRE(golden.branches.size() > 200);
  REQUIRE(golden.buses.size() == 4);
  REQUIRE(golden.dc.size() == 1);

  int mismatches = 0;
  for (const auto& e : golden.branches) {
    const acpf::Branch br {
        .r = rows_golden_hex(e.r),
        .x = rows_golden_hex(e.x),
        .tap = rows_golden_hex(e.tap),
        .b = rows_golden_hex(e.b),
        .shift = rows_golden_hex(e.shift_rad),
    };
    const auto row = acpf::canonical_row(
        acpf::branch_row_per_unit(Uid {e.uid},
                                  Uid {e.uid + 1000},
                                  Uid {e.uid + 2000},
                                  br,
                                  rows_golden_hex(e.s_base_mva)));
    if (row != e.row) {
      ++mismatches;
      MESSAGE(row << " != " << e.row);
    }
  }
  CHECK(mismatches == 0);
  for (const auto& e : golden.buses) {
    CHECK(acpf::canonical_row(
              acpf::bus_row_per_unit(Uid {e.uid},
                                     rows_golden_hex(e.b),
                                     rows_golden_hex(e.kv),
                                     rows_golden_hex(e.s_base_mva)))
          == e.row);
  }
  CHECK(acpf::canonical_row(acpf::dc_row(Uid {7}, Uid {1}, Uid {2}))
        == golden.dc.front().row);
}
