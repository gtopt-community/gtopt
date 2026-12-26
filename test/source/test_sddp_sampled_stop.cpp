// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Stationary stop of a SAMPLED training forward pass (gtopt 1.5.0,
// `SampledStationaryInputs`).  With `forward_sampling_mode = apertures`
// each iteration's UB is one noisy sample.  Motivating trace: PSR Brazil
// GEP south 2036, cascade level L1 (10 scenes x 10 apertures).  The LB sat
// at 72.01 G; one lucky draw (iteration 128) put the UB at 71.34 G, BELOW
// the LB, and under `stationary_ub_best_filter = none` it stayed the "best
// UB" from then on, so "UB best not improving" held for good and the run
// stopped at the first sample whose gap fell under the then 2 % gap
// ceiling (0.89 %), while the window ran 0.9-12.8 % and the simulation of
// the policy landed 38 % above.  The bounds below are that trace (G$).
// The gap ceiling is gone (2026-12-18, the UB-LB gap is no criterion):
// the `clean` best-UB filter (sampled-pass default) and the default
// `ub_lb` rule (the CURRENT UB must stop moving) refuse this stop.

#include <cmath>
#include <cstddef>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/sddp_convergence_check.hpp>

#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

constexpr double kLb = 72.011702;

/// Training UBs of L1 iterations 128..139 (the last is the stopping one).
[[nodiscard]] std::vector<double> psr_l1_ubs()
{
  return {71.336862,
          74.305255,
          73.268662,
          76.685690,
          79.618026,
          75.386450,
          76.736763,
          73.506317,
          77.512462,
          82.571578,
          77.054457,
          72.657789};
}

[[nodiscard]] SDDPIterationResult iter(double ub, double lb)
{
  SDDPIterationResult ir;
  ir.upper_bound = ub;
  ir.lower_bound = lb;
  ir.gap = compute_convergence_gap(ub, lb);
  return ir;
}

/// The run's options: `ub_best_lb`, window 4, tol 0.5 %.
[[nodiscard]] SDDPOptions psr_opts(UbBestFilter filter)
{
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.min_iterations = 1;
  o.stationary_tol = 0.005;
  o.stationary_window = 4;
  o.stationary_bound = StationaryBound::ub_best_lb;
  o.stationary_ub_best_filter = filter;
  return o;
}

struct Step
{
  SDDPIterationResult ir;
  std::vector<SDDPIterationResult> prior;
};

/// The last point of @p ubs as the current iteration (LB flat at kLb, so
/// `lb_change` = 0), with the solver's `gap_change` / `ub_best_change`.
[[nodiscard]] Step last_step(const std::vector<double>& ubs,
                             const SDDPOptions& o)
{
  Step st;
  for (std::size_t k = 0; k + 1 < ubs.size(); ++k) {
    st.prior.push_back(iter(ubs[k], kLb));
  }
  st.ir = iter(ubs.back(), kLb);
  const auto w = static_cast<std::size_t>(o.stationary_window);
  st.ir.gap_change =
      relative_bound_change(st.ir.upper_bound, ubs[ubs.size() - 1 - w]);
  st.ir.lb_change = 0.0;
  st.ir.ub_best_change = ub_best_signal({}, st.prior, st.ir, w, o).change;
  return st;
}

[[nodiscard]] ConvergenceCheck check_of(
    const Step& st,
    const SDDPOptions& o,
    const SampledStationaryInputs* sampled = nullptr)
{
  return evaluate_convergence_check(
      st.ir,
      IterationIndex {static_cast<int>(st.prior.size())},
      IterationIndex {0},
      o,
      /*own_iterations=*/st.prior.size(),
      /*first_cut_iteration=*/0,
      /*seeded_iterations=*/0,
      /*stateless=*/false,
      sampled);
}

}  // namespace

TEST_CASE("window_mean_gap - mean of the last window own UB samples")
{
  const auto ubs = psr_l1_ubs();
  const auto st = last_step(ubs, psr_opts(UbBestFilter::none));

  // 77.512462, 82.571578, 77.054457, 72.657789
  const double mean = (77.512462 + 82.571578 + 77.054457 + 72.657789) / 4.0;
  CHECK(window_mean_gap(st.prior, st.ir, 4)
        == doctest::Approx((mean - kLb) / mean));
  CHECK(window_mean_gap(st.prior, st.ir, 1)
        == doctest::Approx(st.ir.effective_gap()));

  // Too few own samples: NaN (the stop is refused).
  const std::vector<SDDPIterationResult> two(st.prior.begin(),
                                             st.prior.begin() + 2);
  CHECK(std::isnan(window_mean_gap(two, st.ir, 4)));
  CHECK_FALSE(std::isnan(window_mean_gap(two, st.ir, 3)));
  // A cut-less first iteration never enters the mean.
  CHECK(std::isnan(window_mean_gap(two, st.ir, 3, /*first_cut_iteration=*/1)));
  CHECK(std::isnan(window_mean_gap(st.prior, st.ir, 0)));
}

TEST_CASE("persistent forward pass: per-iteration rule unchanged")
{
  // Without sampled inputs the stop is the pre-1.5.0 rule: on this trace
  // `ub_best_lb` with the `none` filter fires (best UB 71.34 < LB never
  // improves, LB flat) — exactly what the PSR run did.
  const auto o = psr_opts(UbBestFilter::none);
  const auto st = last_step(psr_l1_ubs(), o);
  const auto c = check_of(st, o);
  CHECK(c.ub_best_stalled);
  CHECK(c.lb_stalled);
  CHECK(c.stationary_ok);
  CHECK(c.converged());
  CHECK(std::isnan(c.sampled_gap));
  CHECK_FALSE(c.ci_vetoed);

  // The defaulted parameter and an explicit nullptr are the same call.
  const auto d = evaluate_convergence_check(
      st.ir, IterationIndex {11}, IterationIndex {0}, o, st.prior.size(), 0);
  CHECK(d.stationary_ok == c.stationary_ok);
  CHECK(d.window_full == c.window_full);
  CHECK(d.above_floor == c.above_floor);
  CHECK(d.lb_above_ub == c.lb_above_ub);
}

TEST_CASE(
    "sampled forward pass: a below-LB UB sample + stalled LB must not "
    "stop")
{
  const auto ubs = psr_l1_ubs();

  // 1. The `clean` filter alone (sampled-pass default): the 71.34 sample
  //    below the LB is evicted, the best UB keeps improving.
  {
    const auto o = psr_opts(UbBestFilter::clean);
    const auto st = last_step(ubs, o);
    CHECK(st.ir.ub_best_change > o.stationary_tol);
    const auto c = check_of(st, o);
    CHECK_FALSE(c.ub_best_stalled);
    CHECK_FALSE(c.stationary_ok);
  }

  // 2. The default `ub_lb` rule (filter kept at `none`): the current UB
  //    sample moved 1.2 % over the window, so the UB has not stopped
  //    moving.  The 7.0 % window-mean gap is reported, never tested.
  {
    auto o = psr_opts(UbBestFilter::none);
    o.stationary_bound = StationaryBound::ub_lb;
    const auto st = last_step(ubs, o);
    const SampledStationaryInputs in {
        .window_mean_gap = window_mean_gap(st.prior, st.ir, 4),
    };
    const auto c = check_of(st, o, &in);
    CHECK(c.sampled_gap == doctest::Approx(0.0702).epsilon(1e-2));
    CHECK_FALSE(c.ub_stalled);
    CHECK_FALSE(c.stationary_signal);
    CHECK_FALSE(c.stationary_ok);
    CHECK_FALSE(c.converged());
  }

  // 3. Too few own samples (a level seeded with the previous level's
  //    bounds): refused, whatever the seeded window says.
  {
    const auto o = psr_opts(UbBestFilter::none);
    REQUIRE(o.stationary_window_scope == StationaryWindowScope::cumulative);
    const auto st = last_step(ubs, o);
    const SampledStationaryInputs in {};  // NaN mean
    const auto c = evaluate_convergence_check(st.ir,
                                              IterationIndex {1},
                                              IterationIndex {0},
                                              o,
                                              /*own_iterations=*/1,
                                              /*first_cut_iteration=*/0,
                                              /*seeded_iterations=*/10,
                                              /*stateless=*/false,
                                              &in);
    CHECK(c.stationary_signal);
    CHECK_FALSE(c.window_full);
    CHECK_FALSE(c.stationary_ok);
    // The same counts on a persistent pass: the seed fills the window.
    const auto p = evaluate_convergence_check(
        st.ir, IterationIndex {1}, IterationIndex {0}, o, 1, 0, 10);
    CHECK(p.window_full);
  }
}

TEST_CASE("sampled forward pass: a settled window still stops")
{
  // UB samples within 1 % of the LB over the window: the stop fires.
  const std::vector<double> ubs {73.0, 72.6, 72.9, 72.5, 72.8, 72.7, 72.6};
  const auto o = psr_opts(UbBestFilter::clean);
  const auto st = last_step(ubs, o);
  const SampledStationaryInputs in {
      .window_mean_gap = window_mean_gap(st.prior, st.ir, 4),
  };
  const auto c = check_of(st, o, &in);
  CHECK(c.stationary_signal);
  CHECK(c.window_full);
  CHECK(c.stationary_ok);
  CHECK(c.converged());

  SUBCASE("statistical: the CI test vetoes the stop")
  {
    const SampledStationaryInputs veto {
        .window_mean_gap = in.window_mean_gap,
        .ci_required = true,
        .ci_ok = false,
    };
    const auto v = check_of(st, o, &veto);
    CHECK(v.ci_vetoed);
    CHECK_FALSE(v.stationary_ok);
    CHECK_FALSE(v.converged());
    CHECK(v.stationary_blocked());
  }
  SUBCASE("statistical: the CI test holds")
  {
    const SampledStationaryInputs pass {
        .window_mean_gap = in.window_mean_gap,
        .ci_required = true,
        .ci_ok = true,
    };
    const auto p = check_of(st, o, &pass);
    CHECK_FALSE(p.ci_vetoed);
    CHECK(p.stationary_ok);
  }
  SUBCASE("statistical without a computable CI (one scene): no veto")
  {
    const SampledStationaryInputs one {
        .window_mean_gap = in.window_mean_gap,
        .ci_required = false,
        .ci_ok = false,
    };
    CHECK(check_of(st, o, &one).stationary_ok);
  }
}

TEST_CASE("sampled forward pass: a settled 5 % window-mean gap stops")
{
  // The daily case: the UB samples have settled 5 % above a flat LB.
  // The window-mean gap (~5.4 %) is no criterion: the stop fires.
  const double lb = 94.6;
  const std::vector<double> ubs {
      100.1, 99.9, 100.0, 100.1, 99.95, 100.05, 100.0};
  auto o = psr_opts(UbBestFilter::clean);
  o.stationary_bound = StationaryBound::ub_lb;
  Step st;
  for (std::size_t k = 0; k + 1 < ubs.size(); ++k) {
    st.prior.push_back(iter(ubs[k], lb));
  }
  st.ir = iter(ubs.back(), lb);
  st.ir.gap_change = relative_bound_change(ubs.back(), ubs[ubs.size() - 5]);
  st.ir.lb_change = 0.0;
  const SampledStationaryInputs in {
      .window_mean_gap = window_mean_gap(st.prior, st.ir, 4),
  };
  REQUIRE(in.window_mean_gap > 0.05);
  const auto c = check_of(st, o, &in);
  CHECK(c.ub_stalled);
  CHECK(c.window_full);
  CHECK(c.stationary_ok);
  CHECK(c.converged());
}
