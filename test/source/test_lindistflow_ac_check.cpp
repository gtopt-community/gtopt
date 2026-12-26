// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_ac_check.cpp
 * @brief     In-process AC check / sequential LP of the LinDistFlow model
 *            (`model_options.ldf_ac_check`)
 *
 * Same two-bus feeder as test_lindistflow_ac_terms.cpp: slack `s`
 * (10 kV) —1 Ω + j2 Ω→ `b` with 1 MW + 0.75 MVAr.  Exact AC point:
 * w_b = 0.9491769185, ℓ = 1.646163 p.u. (0.0164616 kA²); plain
 * LinDistFlow w_b = 0.95.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/lindistflow_ac.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/parallel_chunks.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "solver_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace ldf_ac_check_test
{
namespace
{

constexpr double w_exact = 0.9491769184597666;

std::string json(const std::string& opts,
                 const std::string& extra_bus = {},
                 const std::string& extra = {})
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "network_model": "lindistflow",
      "scale_objective": 1, "demand_fail_cost": 1000{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ldf_ac_check",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0}},
      {{"uid": 2, "name": "b", "voltage": 10{}}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": 2, "lmax": [[1, 0.5]],
        "power_factor": 0.8}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2, "voltage": 10,
        "resistance": 1.0, "reactance": 2.0}}
    ]{}
  }}
}})",
      opts,
      extra_bus,
      extra);
}

struct Out
{
  int ncols {};
  int nrows {};
  double obj {};
  double w_b1 {};  ///< LP w of bus b, block 1
  LdfAcStats stats {};
  std::string error {};
};

Out run(const std::string& text, const std::string& solver = {})
{
  auto planning = gtopt::test_json::planning_from_json_strict(text);
  if (!solver.empty()) {
    planning.options.lp_matrix_options.solver_name = solver;
  }
  const auto dir = gtopt::test::unique_test_dir("ldf_ac_check");
  planning.options.output_directory = dir.string();
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  Out r;
  r.ncols = static_cast<int>(lp.get_numcols());
  r.nrows = static_cast<int>(lp.get_numrows());
  REQUIRE(lp.resolve().has_value());
  REQUIRE(lp.is_optimal());
  const auto st = ldf_ac_refine(system_lp, SolverOptions {});
  if (!st) {
    r.error = st.error().message;
    return r;
  }
  r.stats = *st;
  r.obj = lp.get_obj_value();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto sol = lp.get_col_sol();
  for (const auto& bus : system_lp.elements<BusLP>()) {
    if (bus.uid() == Uid {2}) {
      const auto& w = bus.vsq_cols_at(scenario, stage);
      r.w_b1 = sol[w.at(make_uid<Block>(1))];
    }
  }
  return r;
}

}  // namespace
}  // namespace ldf_ac_check_test

using namespace ldf_ac_check_test;

TEST_CASE("LinDistFlow AC check: options")  // NOLINT
{
  ModelOptions mo;
  const auto d = LdfAcConfig::from(mo);
  CHECK(d.mode == LdfAcMode::off);
  CHECK(d.method == acpf::Method::automatic);
  CHECK(d.max_iterations == 8);
  CHECK(d.fix_integers);
  CHECK(d.scale_fractional);
  mo.ldf_ac_check = "slp";
  mo.ldf_ac_method = "newton";
  mo.ldf_ac_fractional = "skip";
  mo.ldf_slp_damping = 0.5;
  const auto c = LdfAcConfig::from(mo);
  CHECK(c.mode == LdfAcMode::slp);
  CHECK(c.method == acpf::Method::newton);
  CHECK_FALSE(c.scale_fractional);
  CHECK(c.damping == doctest::Approx(0.5));
  for (const auto& [field, bad] :
       {std::pair {&ModelOptions::ldf_ac_check, "on"},
        std::pair {&ModelOptions::ldf_ac_method, "gauss"},
        std::pair {&ModelOptions::ldf_ac_fractional, "round"},
        std::pair {&ModelOptions::ldf_ac_slack, "everyone"}})
  {
    ModelOptions m;
    m.*field = bad;
    CHECK_THROWS_AS(std::ignore = LdfAcConfig::from(m), std::invalid_argument);
  }
  ModelOptions m;
  m.ldf_slp_damping = 0.0;
  CHECK_THROWS_AS(std::ignore = LdfAcConfig::from(m), std::invalid_argument);
  ModelOptions st;
  st.ldf_ac_block_stride = 0;
  CHECK_THROWS_AS(std::ignore = LdfAcConfig::from(st), std::invalid_argument);
  ModelOptions sl;
  sl.ldf_ac_slack = "marginal";
  CHECK(LdfAcConfig::from(sl).slack == LdfAcSlack::marginal);
}

TEST_CASE("LinDistFlow AC check: off leaves the LP alone")  // NOLINT
{
  const auto plain = run(json(""));
  const auto off = run(json(R"(, "ldf_ac_check": "off")"));
  const auto rep = run(json(R"(, "ldf_ac_check": "report")"));
  CHECK(off.ncols == plain.ncols);
  CHECK(off.nrows == plain.nrows);
  CHECK(rep.ncols == plain.ncols);
  CHECK(rep.nrows == plain.nrows);
  CHECK(plain.stats.blocks == 0);
  CHECK(plain.w_b1 == doctest::Approx(0.95));
}

TEST_CASE("LinDistFlow AC check: report mode measures the LDF error")  // NOLINT
{
  const auto r = run(json(R"(, "ldf_ac_check": "report")"));
  REQUIRE(r.error.empty());
  CHECK(r.stats.blocks == 2);
  CHECK(r.stats.iterations == 0);
  // block 1 (full load) is the worst: |√0.95 − √w_exact|
  CHECK(r.stats.max_dv
        == doctest::Approx(std::sqrt(0.95) - std::sqrt(w_exact)).epsilon(1e-6));
  CHECK(r.w_b1 == doctest::Approx(0.95));  // the LP is not re-solved
  CHECK(r.obj == doctest::Approx(50.0 * 1.5));
  // horizon: both blocks, AC losses r·ℓ (block 1: 0.01646 MW) against
  // none in the lossless LP
  CHECK(r.stats.horizon_blocks == 2);
  CHECK(r.stats.converged_blocks == 2);
  CHECK(r.stats.loss_ac_mwh > 0.0164);
  CHECK(r.stats.loss_ac_mwh < 0.0164 * 1.3);
  CHECK(r.stats.loss_ldf_mwh == doctest::Approx(0.0));
  CHECK(r.stats.overload_blocks == 0);

  SUBCASE("stride 2 checks every other block; threads do not matter")
  {
    const auto s2 =
        run(json(R"(, "ldf_ac_check": "report", "ldf_ac_block_stride": 2)"));
    CHECK(s2.stats.horizon_blocks == 1);
    const auto t4 =
        run(json(R"(, "ldf_ac_check": "report", "ldf_ac_threads": 4)"));
    CHECK(t4.stats.max_dv == doctest::Approx(r.stats.max_dv));
    CHECK(t4.stats.loss_ac_mwh == doctest::Approx(r.stats.loss_ac_mwh));
  }
  SUBCASE("a distributed slack over the one unit: same voltages")
  {
    const auto d =
        run(json(R"(, "ldf_ac_check": "report", "ldf_ac_slack": "headroom")"));
    CHECK(d.stats.converged_blocks == 2);
    CHECK(d.stats.max_dv == doctest::Approx(r.stats.max_dv).epsilon(1e-6));
    CHECK(d.stats.beyond_limit_blocks == 0);
  }
  SUBCASE("a rating below the AC flow is an overload")
  {
    auto text = json(R"(, "ldf_ac_check": "report")");
    const std::string ln = R"("resistance": 1.0, "reactance": 2.0)";
    text.replace(text.find(ln), ln.size(), ln + R"(, "tmax_ab": 1.28)");
    const auto o = run(text);
    REQUIRE(o.error.empty());
    CHECK(o.stats.overload_blocks == 1);  // the 1 MW block only
  }
}

TEST_CASE(  // NOLINT
    "LinDistFlow AC check: a unit without pmax has no slack weight")
{
  // `src` has no pmax, so its column is open: weight 0, and the small unit
  // at b (at its pmax of 0.2 MW) covers the losses beyond its limit.  With
  // the infinity of the solver (1e20, 1e30) as a size, `src` took all.
  auto text = json(R"(, "ldf_ac_check": "report", "ldf_ac_slack": "pmax")");
  const std::string src = R"("pmax": 100,
        "qmin": -100, "qmax": 100})";
  REQUIRE(text.contains(src));
  text.replace(text.find(src), src.size(), R"("qmin": -100, "qmax": 100},
      {"uid": 2, "name": "small", "bus": 2, "gcost": 1, "pmax": 0.2})");
  for (const auto& solver : solver_test::infinity_solvers()) {
    CAPTURE(solver);
    const auto r = run(text, solver);
    REQUIRE(r.error.empty());
    CHECK(r.stats.converged_blocks == 2);
    CHECK(r.stats.beyond_limit_blocks == 2);
  }
}

TEST_CASE("LinDistFlow AC check: SLP converges to the AC point")  // NOLINT
{
  const auto r = run(json(R"(, "ldf_ac_check": "slp")"));
  REQUIRE(r.error.empty());
  CHECK(r.stats.converged);
  CHECK(r.stats.iterations >= 1);
  CHECK(r.stats.iterations <= 3);
  CHECK(r.stats.max_dv < 1e-6);
  CHECK(r.w_b1 == doctest::Approx(w_exact).epsilon(1e-7));
  // the source now also pays the AC losses r·ℓ of both blocks
  CHECK(r.obj > 50.0 * 1.5);

  SUBCASE("damped, with a trust region: same fixed point")
  {
    const auto d = run(json(
        R"(, "ldf_ac_check": "slp", "ldf_slp_damping": 0.5,
             "ldf_slp_trust_region": 0.01, "ldf_slp_iterations": 40)"));
    REQUIRE(d.error.empty());
    CHECK(d.stats.converged);
    CHECK(d.w_b1 == doctest::Approx(w_exact).epsilon(1e-4));
  }
  SUBCASE("Newton oracle gives the same point")
  {
    const auto n =
        run(json(R"(, "ldf_ac_check": "slp", "ldf_ac_method": "newton")"));
    REQUIRE(n.error.empty());
    CHECK(n.stats.converged);
    CHECK(n.w_b1 == doctest::Approx(w_exact).epsilon(1e-7));
  }
  SUBCASE("zero iterations = report")
  {
    const auto z =
        run(json(R"(, "ldf_ac_check": "slp", "ldf_slp_iterations": 0)"));
    REQUIRE(z.error.empty());
    CHECK_FALSE(z.stats.converged);
    CHECK(z.stats.iterations == 0);
    CHECK(z.w_b1 == doctest::Approx(0.95));
  }
}

TEST_CASE(  // NOLINT
    "LinDistFlow AC check: SLP with reactive-loss secants books the AC "
    "loss once")
{
  // ldf_q_loss_segments needs a finite line rating.
  const auto rated = [](std::string text)
  {
    const std::string from = R"("reactance": 2.0})";
    const auto pos = text.find(from);
    REQUIRE(pos != std::string::npos);
    text.replace(
        pos, from.size(), R"("reactance": 2.0, "tmax_ab": 5, "tmax_ba": 5})");
    return text;
  };
  const auto plain = run(rated(json(R"(, "ldf_ac_check": "slp")")));
  REQUIRE(plain.error.empty());
  REQUIRE(plain.stats.converged);

  for (const int segments : {1, 4, 16}) {
    CAPTURE(segments);
    const auto q = run(rated(json(std::format(
        R"(, "ldf_ac_check": "slp", "ldf_q_loss_segments": {})", segments))));
    REQUIRE(q.error.empty());
    CHECK(q.stats.converged);
    CHECK(q.stats.max_dv < 1e-6);
    // the same AC point ...
    CHECK(q.w_b1 == doctest::Approx(w_exact).epsilon(1e-7));
    CHECK(q.stats.loss_ac_mwh
          == doctest::Approx(plain.stats.loss_ac_mwh).epsilon(1e-9));
    // ... and the source pays the AC loss r·ℓ once: the secants' own
    // r·Q²/V² draw is part of the line's LP loss that the SLP replaces,
    // not an extra bus load on top of it (it used to cost 50·r·Q²/V²
    // more, ~5e-3 relative here).
    CHECK(q.obj == doctest::Approx(plain.obj).epsilon(1e-9));
  }
}

TEST_CASE(  // NOLINT
    "LinDistFlow AC check: report loads the demand only, not the LP losses")
{
  // The AC flow computes the losses itself: the loss withdrawals of the
  // LP (piecewise r·P²/V², reactive-loss secants r·Q²/V²) are line terms,
  // not bus loads.  Loaded as demand they raise the AC loss of the feeder
  // and lower its voltages.
  const auto with = [](const std::string& opts, bool p_losses)
  {
    auto text = json(R"(, "ldf_ac_check": "report")" + opts);
    const std::string line = R"("reactance": 2.0})";
    text.replace(text.find(line),
                 line.size(),
                 R"("reactance": 2.0, "tmax_ab": 5, "tmax_ba": 5})");
    if (p_losses) {
      const std::string off = R"("use_line_losses": false)";
      text.replace(text.find(off),
                   off.size(),
                   R"("use_line_losses": true, "line_losses_mode": "piecewise",
             "loss_segments": 16, "loss_thermal_cost": 0.0)");
    }
    return text;
  };
  const auto plain = run(with("", false));
  REQUIRE(plain.error.empty());
  CHECK(plain.stats.loss_ldf_mwh == doctest::Approx(0.0));

  for (const bool p_losses : {false, true}) {
    for (const int q_segments : {0, 16}) {
      if (!p_losses && q_segments == 0) {
        continue;
      }
      CAPTURE(p_losses);
      CAPTURE(q_segments);
      const auto r = run(with(
          std::format(R"(, "ldf_q_loss_segments": {})", q_segments), p_losses));
      REQUIRE(r.error.empty());
      CHECK(r.stats.converged_blocks == 2);
      // the LP does book losses ...
      CHECK(r.stats.loss_ldf_mwh > 1e-3);
      // ... and the AC flow still sees the 1 + 0.5 MW demand
      CHECK(r.stats.loss_ac_mwh
            == doctest::Approx(plain.stats.loss_ac_mwh).epsilon(1e-7));
    }
  }
}

TEST_CASE("LinDistFlow AC check: a bus shunt")  // NOLINT
{
  // a 0.3 MVAr shunt at b (the LP injects 0.3·w, AC 0.3·|V|²)
  const auto r = run(json(R"(, "ldf_ac_check": "slp")", R"(, "shunt_q": 0.3)"));
  REQUIRE(r.error.empty());
  CHECK(r.stats.converged);
  CHECK(r.stats.max_dv < 1e-6);
  const auto rep =
      run(json(R"(, "ldf_ac_check": "report")", R"(, "shunt_q": 0.3)"));
  // the shunt lifts the voltage: a smaller LDF error than without it
  CHECK(rep.stats.max_dv > 0.0);
  CHECK(rep.stats.max_dv < std::sqrt(0.95) - std::sqrt(w_exact));
}

TEST_CASE("LinDistFlow AC check: writes the summary file")  // NOLINT
{
  auto planning = gtopt::test_json::planning_from_json_strict(
      json(R"(, "ldf_ac_check": "slp")"));
  const auto dir = gtopt::test::unique_test_dir("ldf_ac_check_csv");
  planning.options.output_directory = dir.string();
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  REQUIRE(ldf_ac_refine(system_lp, SolverOptions {}).has_value());
  const auto csv = dir / "ac_check_s0_p0.csv";
  bool found = std::filesystem::exists(csv);
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    found = found || e.path().filename().string().starts_with("ac_check_s");
  }
  CHECK(found);
  std::filesystem::remove_all(dir);
}

TEST_CASE("LinDistFlow AC check: calibrated drop coefficients")  // NOLINT
{
  // four blocks (enough AC samples for the per-line fit)
  auto four = [](const std::string& opts)
  {
    auto s = json(opts);
    const std::string blocks =
        R"([{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}])";
    const std::string four_blocks =
        R"([{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1},
            {"uid": 3, "duration": 1}, {"uid": 4, "duration": 1}])";
    s.replace(s.find(blocks), blocks.size(), four_blocks);
    const std::string cnt = R"("count_block": 2)";
    s.replace(s.find(cnt), cnt.size(), R"("count_block": 4)");
    const std::string lmax = "[[1, 0.5]]";
    s.replace(s.find(lmax), lmax.size(), "[[1, 0.8, 0.6, 0.4]]");
    return s;
  };
  const auto plain = run(four(R"(, "ldf_ac_check": "slp")"));
  const auto cal =
      run(four(R"(, "ldf_ac_check": "slp", "ldf_calibrate": true)"));
  REQUIRE(plain.error.empty());
  REQUIRE(cal.error.empty());
  CHECK(cal.stats.converged);
  CHECK(cal.stats.blocks == 4);
  CHECK(cal.stats.max_dv < 1e-6);
  // same AC fixed point and objective with and without calibration
  CHECK(cal.w_b1 == doctest::Approx(w_exact).epsilon(1e-7));
  CHECK(cal.obj == doctest::Approx(plain.obj).epsilon(1e-9));
  CHECK(cal.stats.iterations <= plain.stats.iterations + 1);
}

TEST_CASE("run_chunked rethrows a worker exception after the join")  // NOLINT
{
  // The AC check runs its power flows on jthreads; an exception inside a
  // chunk must reach the caller (ldf_ac_refine returns an Error) instead
  // of escaping the thread function and calling std::terminate.
  constexpr std::size_t n = 40;
  for (const std::size_t nthreads : {1UZ, 4UZ}) {
    CAPTURE(nthreads);
    std::vector<int> seen(n, 0);
    CHECK_THROWS_WITH_AS(run_chunked(n,
                                     nthreads,
                                     [&](std::size_t lo, std::size_t hi)
                                     {
                                       for (auto i = lo; i < hi; ++i) {
                                         seen[i] = 1;
                                       }
                                       if (lo == 0) {
                                         throw std::runtime_error("chunk 0");
                                       }
                                     }),
                         "chunk 0",
                         std::runtime_error);
    if (nthreads > 1) {
      // the other chunks ran to completion before the rethrow
      CHECK(std::ranges::count(seen, 1) == static_cast<long>(n));
    }
  }

  std::vector<int> all(n, 0);
  run_chunked(n,
              3,
              [&](std::size_t lo, std::size_t hi)
              {
                for (auto i = lo; i < hi; ++i) {
                  all[i] += 1;
                }
              });
  CHECK(std::ranges::count(all, 1) == static_cast<long>(n));
}
