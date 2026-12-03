// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Invariant: no line-loss model may price BELOW the lossless optimum.
//
// Every loss model books its losses as extra withdrawals ℓ ≥ 0 on the
// bus balances (the loss columns, the PWL segment loss factors and the
// tangent rows are all non-negative).  The optimal cost V(d) of the
// lossless DC dispatch is convex in the bus withdrawals d, with the
// lossless LMPs λ as a subgradient, so for any booked loss vector ℓ ≥ 0
//
//     V(ℓ) ≥ V(0) + λᵀℓ ≥ V(0)        whenever λ ≥ 0.
//
// Hence on a network whose lossless LMPs are all non-negative, EVERY
// mode × segment count × layout must return an objective ≥ the lossless
// optimum, and total generation ≥ total load (net booked loss ≥ 0).  A
// signed linear loss correction that goes negative breaks exactly this:
// on IEEE 300 such a correction (an AC-check loss booking without an LP
// loss model) gave phantom generation, an LMP of −20.7 $/MWh and an
// objective below the lossless DC optimum.
//
// With NEGATIVE lossless LMPs (negative offers, KVL counter-flow
// congestion) the bound is not implied even for exact losses: an extra
// withdrawal at a negative-price bus lowers the cost.  Those regimes are
// covered by test_line_losses_negative_lmp_*.cpp; here the second
// fixture only checks that the net booked loss stays ≥ 0 there too.

#include <array>
#include <format>
#include <string>
#include <string_view>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>

#include "log_capture.hpp"

using namespace gtopt;

namespace
{
namespace lossless_bound_test
{

struct BoundKnobs
{
  std::string_view mode {"none"};
  int segments {1};
  std::string_view layout {"uniform"};
  /// unset → gtopt's default ε; else an explicit value (0 disables it).
  double eps {-1.0};
  /// Cost of the b3 unit; negative makes b3 a negative-price bus.
  double g3_cost {20.0};
  /// tmax of the 3-4 line (small → binding, KVL counter-flow prices).
  double tmax34 {400.0};
};

[[nodiscard]] std::string bound_line(
    int uid, int a, int b, double tmax, const BoundKnobs& k)
{
  return std::format(
      R"({{"uid": {0}, "name": "l{0}", "bus_a": {1}, "bus_b": {2},
          "voltage": 100, "resistance": 2, "reactance": 20,
          "tmax_ab": {3}, "tmax_ba": {3}, "line_losses_mode": "{4}",
          "loss_segments": {5}, "loss_pwl_layout": "{6}"}})",
      uid,
      a,
      b,
      tmax,
      k.mode,
      k.segments,
      k.layout);
}

/// 4-bus ring 1-2-3-4-1 with a 1-3 chord; units at b1 (10 $/MWh) and
/// b3; loads 150 MW at b2 and 100 MW at b4.
[[nodiscard]] std::string bound_json(const BoundKnobs& k)
{
  const std::string eps =
      k.eps >= 0.0 ? std::format(R"(, "loss_cost_eps": {})", k.eps) : "";
  return std::format(
      R"({{"options": {{"annual_discount_rate": 0.0,
           "model_options": {{"use_single_bus": false,
             "use_kirchhoff": true, "use_line_losses": true,
             "scale_objective": 1, "demand_fail_cost": 1000{0}}}}},
         "simulation": {{"block_array": [{{"uid": 1, "duration": 1}}],
           "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
           "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
         "system": {{"name": "lossless_bound",
           "bus_array": [{{"uid": 1, "name": "b1"}}, {{"uid": 2, "name": "b2"}},
                         {{"uid": 3, "name": "b3"}}, {{"uid": 4, "name": "b4"}}],
           "generator_array": [
             {{"uid": 1, "name": "g1", "bus": 1, "pmin": 0, "pmax": 500,
               "gcost": 10, "capacity": 500}},
             {{"uid": 3, "name": "g3", "bus": 3, "pmin": 0, "pmax": 500,
               "gcost": {1}, "capacity": 500}}],
           "demand_array": [{{"uid": 2, "name": "d2", "bus": 2, "lmax": 150}},
                            {{"uid": 4, "name": "d4", "bus": 4, "lmax": 100}}],
           "line_array": [{2}, {3}, {4}, {5}, {6}]}}}})",
      eps,
      k.g3_cost,
      bound_line(1, 1, 2, 400.0, k),
      bound_line(2, 2, 3, 400.0, k),
      bound_line(3, 3, 4, k.tmax34, k),
      bound_line(4, 4, 1, 400.0, k),
      bound_line(5, 1, 3, 400.0, k));
}

struct BoundResult
{
  double obj {0.0};
  double gen {0.0};
  double unserved {0.0};
};

constexpr double kBoundLoad = 250.0;

[[nodiscard]] BoundResult bound_solve(const BoundKnobs& k)
{
  auto planning =
      daw::json::from_json<Planning>(bound_json(k), StrictParsePolicy);
  LpMatrixOptions flat;
  flat.col_with_names = true;
  flat.col_with_name_map = true;
  PlanningLP plp(std::move(planning), flat);
  REQUIRE(plp.resolve().has_value());
  auto& li = plp.systems().front().front().linear_interface();
  BoundResult r;
  r.obj = li.get_obj_value();
  const auto sol = li.get_col_sol();
  for (const auto& [name, idx] : li.col_name_map()) {
    if (name.starts_with("generator_generation_")) {
      r.gen += sol[idx];
    } else if (name.starts_with("demand_fail_")) {
      r.unserved += sol[idx];
    }
  }
  return r;
}

constexpr auto kBoundModes = std::to_array<std::string_view>({
    "linear",
    "piecewise",
    "bidirectional",
    "adaptive",
    "dynamic",
    "piecewise_direct",
    "tangent_signed_flow",
});
constexpr auto kBoundSegments = std::to_array({1, 2, 3, 4, 8, 12});
constexpr auto kBoundLayouts = std::to_array<std::string_view>({
    "uniform",
    "midpoint",
    "equal_error",
    "tangent",
});
constexpr auto kBoundEps = std::to_array({-1.0, 0.0});

}  // namespace lossless_bound_test
}  // namespace

TEST_CASE(  // NOLINT
    "line losses: every mode keeps the objective >= the lossless optimum")
{
  using namespace lossless_bound_test;
  const auto lossless = bound_solve(BoundKnobs {.mode = "none"});
  // the fixture is uncongested with one marginal unit: λ = 10 > 0 at
  // every bus, the precondition of the bound
  REQUIRE(lossless.obj == doctest::Approx(10.0 * kBoundLoad));
  REQUIRE(lossless.gen == doctest::Approx(kBoundLoad));

  for (const auto mode : kBoundModes) {
    for (const auto seg : kBoundSegments) {
      for (const auto layout : kBoundLayouts) {
        for (const auto eps : kBoundEps) {
          const BoundKnobs k {
              .mode = mode,
              .segments = seg,
              .layout = layout,
              .eps = eps,
          };
          const auto r = bound_solve(k);
          CAPTURE(mode);
          CAPTURE(seg);
          CAPTURE(layout);
          CAPTURE(eps);
          CAPTURE(r.obj);
          CHECK(r.obj >= lossless.obj * (1.0 - 1e-9));
          // net booked loss >= 0 (no phantom generation)
          CHECK(r.gen + r.unserved >= kBoundLoad - 1e-7);
          CHECK(r.unserved == doctest::Approx(0.0));
        }
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "line losses: booked loss stays >= 0 under negative lossless LMPs")
{
  using namespace lossless_bound_test;
  // Negative offer at b3 and a binding 3-4 limit: negative and
  // counter-flow prices, where the objective bound does not apply.
  for (const auto mode : kBoundModes) {
    for (const auto seg : kBoundSegments) {
      for (const auto layout : kBoundLayouts) {
        const BoundKnobs k {
            .mode = mode,
            .segments = seg,
            .layout = layout,
            .eps = 0.0,
            .g3_cost = -5.0,
            .tmax34 = 30.0,
        };
        const auto r = bound_solve(k);
        CAPTURE(mode);
        CAPTURE(seg);
        CAPTURE(layout);
        CHECK(r.gen + r.unserved >= kBoundLoad - 1e-7);
      }
    }
  }
}

namespace
{
namespace secant_warn_test
{

/// Two buses, one line named @p line: R = 10 Ω, V = 100 kV, so the
/// single-secant loss factor is R·tmax/V² = tmax / 1000.
[[nodiscard]] std::string secant_json(std::string_view line,
                                      double tmax,
                                      int segments)
{
  return std::format(
      R"({{"options": {{"annual_discount_rate": 0.0,
           "model_options": {{"use_single_bus": false,
             "use_kirchhoff": true, "use_line_losses": true,
             "line_losses_mode": "piecewise", "loss_segments": {2},
             "scale_objective": 1, "demand_fail_cost": 1000}}}},
         "simulation": {{"block_array": [{{"uid": 1, "duration": 1}}],
           "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
           "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
         "system": {{"name": "secant_warn",
           "bus_array": [{{"uid": 1, "name": "b1"}}, {{"uid": 2, "name": "b2"}}],
           "generator_array": [
             {{"uid": 1, "name": "g1", "bus": 1, "pmin": 0, "pmax": 500,
               "gcost": 10, "capacity": 500}}],
           "demand_array": [{{"uid": 2, "name": "d2", "bus": 2, "lmax": 50}}],
           "line_array": [{{"uid": 1, "name": "{0}", "bus_a": 1, "bus_b": 2,
             "reactance": 20, "resistance": 10, "voltage": 100,
             "tmax_ab": {1}, "tmax_ba": {1}}}]}}}})",
      line,
      tmax,
      segments);
}

void secant_solve(std::string_view line, double tmax, int segments)
{
  auto planning = daw::json::from_json<Planning>(
      secant_json(line, tmax, segments), StrictParsePolicy);
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().has_value());
}

}  // namespace secant_warn_test
}  // namespace

TEST_CASE(  // NOLINT
    "line losses: single secant on an unrated line warns")
{
  using namespace secant_warn_test;
  gtopt::test::LogCapture logs;

  // tmax 1000 MW for a 50 MW flow: loss factor 1.0 -> warns
  secant_solve("secant_unrated_k1", 1000.0, 1);
  CHECK(logs.contains("line 'secant_unrated_k1' uses a single loss secant"));

  // a rated line (tmax 60 MW: loss factor 0.06) stays silent
  secant_solve("secant_rated_k1", 60.0, 1);
  CHECK_FALSE(logs.contains("'secant_rated_k1'"));

  // the same unrated line with 4 segments is not a secant: silent
  secant_solve("secant_unrated_k4", 1000.0, 4);
  CHECK_FALSE(logs.contains("'secant_unrated_k4'"));
}
