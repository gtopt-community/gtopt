// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_build_microbench.cpp
 * @brief     Micro-benchmarks of the LP build hot path (perf suite)
 *
 * Times the per-column scale resolution of `LinearProblem::add_col`
 * (`VariableScaleMap::lookup` vs the `VariableScaleCache` memo) and a
 * synthetic add_col / add_row loop shaped like the line-loss PWL
 * assembly (two segment ladders, a link row and a loss row per block).
 * Asserts only that the memo returns the same bits; the timings are
 * printed.  Run on an optimised build (RelWithDebInfo / Release).
 */

#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iostream>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/variable_scale.hpp>

using namespace gtopt;

namespace
{

template<typename F>
[[nodiscard]] double lbm_seconds(F&& f)
{
  const auto t0 = std::chrono::steady_clock::now();
  std::forward<F>(f)();
  const auto t1 = std::chrono::steady_clock::now();
  return std::chrono::duration<double>(t1 - t0).count();
}

[[nodiscard]] std::vector<VariableScale> lbm_scales()
{
  return {
      {.class_name = "Bus", .variable = "theta", .scale = 1e-4},
      {.class_name = "Line", .variable = "seg_p", .scale = 2.0},
      {.class_name = "Line", .variable = "flow_n", .uid = 3, .scale = 4.0},
      {.class_name = "Sddp", .variable = "alpha", .scale = 1e7},
  };
}

constexpr std::string_view kLbmLine = "Line";
constexpr std::array<std::string_view, 6> kLbmVars {
    "flow_p",
    "loss_p",
    "seg_p",
    "flow_n",
    "loss_n",
    "seg_n",
};

}  // namespace

TEST_CASE("LP build micro-benchmark: add_col scale resolution"
          * doctest::test_suite("perf"))  // NOLINT
{
  const auto scales = lbm_scales();
  const VariableScaleMap vsm {scales};
  VariableScaleCache cache;
  constexpr int n = 20'000'000;

  double sum_map = 0.0;
  const double t_map = lbm_seconds(
      [&]
      {
        for (int i = 0; i < n; ++i) {
          sum_map += vsm.lookup(
              kLbmLine, kLbmVars[static_cast<std::size_t>(i % 6)], i % 1000);
        }
      });
  double sum_cache = 0.0;
  const double t_cache = lbm_seconds(
      [&]
      {
        for (int i = 0; i < n; ++i) {
          sum_cache += cache.lookup(vsm,
                                    kLbmLine,
                                    kLbmVars[static_cast<std::size_t>(i % 6)],
                                    i % 1000);
        }
      });
  CHECK(std::bit_cast<std::uint64_t>(sum_map)
        == std::bit_cast<std::uint64_t>(sum_cache));
  std::cout << std::format(
      "scale resolution x{}: map lookup {:.1f} ns/col, memo {:.1f} ns/col\n",
      n,
      1e9 * t_map / n,
      1e9 * t_cache / n);
}

TEST_CASE("LP build micro-benchmark: loss-shaped add_col / add_row"
          * doctest::test_suite("perf"))  // NOLINT
{
  const auto scales = lbm_scales();
  constexpr int nlines = 20'000;
  constexpr int nblocks = 16;
  constexpr int nseg = 8;

  LinearProblem lp;
  lp.set_variable_scale_map(VariableScaleMap {scales});
  lp.set_defer_label_check(/*defer=*/true);
  const double t = lbm_seconds(
      [&]
      {
        for (int l = 0; l < nlines; ++l) {
          for (int b = 0; b < nblocks; ++b) {
            for (int dir = 0; dir < 2; ++dir) {
              const auto ctx = make_block_context(make_uid<Scenario>(1),
                                                  make_uid<Stage>(1),
                                                  make_uid<Block>(b + 1));
              const auto flow = lp.add_col({
                  .uppb = 100.0,
                  .class_name = kLbmLine,
                  .variable_name = kLbmVars[3 * static_cast<std::size_t>(dir)],
                  .variable_uid = Uid {l + 1},
                  .context = ctx,
              });
              const auto loss = lp.add_col({
                  .class_name = kLbmLine,
                  .variable_name =
                      kLbmVars[(3 * static_cast<std::size_t>(dir)) + 1],
                  .variable_uid = Uid {l + 1},
                  .context = ctx,
              });
              auto link =
                  SparseRow {
                      .class_name = kLbmLine,
                      .constraint_name = "link",
                      .variable_uid = Uid {l + 1},
                      .context = ctx,
                  }
                      .equal(0);
              auto lrow =
                  SparseRow {
                      .class_name = kLbmLine,
                      .constraint_name = "loss_link",
                      .variable_uid = Uid {l + 1},
                      .context = ctx,
                  }
                      .equal(0);
              link.reserve(std::size_t {nseg} + 1);
              lrow.reserve(std::size_t {nseg} + 1);
              link.set_coeff_back(flow, 1.0);
              lrow.set_coeff_back(loss, 1.0);
              for (int k = 1; k <= nseg; ++k) {
                const auto seg = lp.add_col({
                    .uppb = 12.5,
                    .class_name = kLbmLine,
                    .variable_name =
                        kLbmVars[(3 * static_cast<std::size_t>(dir)) + 2],
                    .variable_uid = Uid {l + 1},
                    .context = make_block_context(make_uid<Scenario>(1),
                                                  make_uid<Stage>(1),
                                                  make_uid<Block>(b + 1),
                                                  k),
                });
                link.set_coeff_back(seg, -1.0);
                lrow.set_coeff_back(seg, -0.01 * k);
              }
              std::ignore = lp.add_row(std::move(link));
              std::ignore = lp.add_row(std::move(lrow));
            }
          }
        }
      });
  const auto ncols = static_cast<double>(lp.get_numcols());
  CHECK(lp.get_numcols() == nlines * nblocks * 2 * (nseg + 2));
  std::cout << std::format(
      "loss-shaped build: {} cols, {} rows in {:.3f} s ({:.1f} ns/col)\n",
      lp.get_numcols(),
      lp.get_numrows(),
      t,
      1e9 * t / ncols);
}
