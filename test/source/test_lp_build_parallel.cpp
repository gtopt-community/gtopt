// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_build_parallel.cpp
 * @brief     Chunked flatten / Ruiz (`lp_matrix_options.lp_build_threads`)
 *
 * The chunked CSC passes of `LinearProblem::flatten` and the chunked Ruiz
 * iterations must be bit-identical to the serial loops for any thread
 * count: CSC arrays, bounds, objective, column / row scales, stats and
 * the non-finite report.  Checked on random LPs (every equilibration
 * method, eps filtering, row / column scales, pinned rows / columns) and
 * on a LinDistFlow feeder built through `SystemLP`.
 */

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_lp_matrix_options.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_build_parallel.hpp>
#include <gtopt/lp_equilibration.hpp>
#include <gtopt/lp_fingerprint.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{

/// Bitwise equality of two double vectors (no NaN-vs-NaN or -0 surprises).
[[nodiscard]] bool same_bits(std::span<const double> a,
                             std::span<const double> b)
{
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::bit_cast<std::uint64_t>(a[i])
        != std::bit_cast<std::uint64_t>(b[i]))
    {
      return false;
    }
  }
  return true;
}

void check_same_flat(const FlatLinearProblem& a, const FlatLinearProblem& b)
{
  CHECK(a.ncols == b.ncols);
  CHECK(a.nrows == b.nrows);
  CHECK(a.matbeg == b.matbeg);
  CHECK(a.matind == b.matind);
  CHECK(same_bits(a.matval, b.matval));
  CHECK(same_bits(a.collb, b.collb));
  CHECK(same_bits(a.colub, b.colub));
  CHECK(same_bits(a.objval, b.objval));
  CHECK(same_bits(a.rowlb, b.rowlb));
  CHECK(same_bits(a.rowub, b.rowub));
  CHECK(same_bits(a.col_scales, b.col_scales));
  CHECK(same_bits(a.row_scales, b.row_scales));
  CHECK(a.colint == b.colint);
  CHECK(a.stats_nnz == b.stats_nnz);
  CHECK(a.stats_zeroed == b.stats_zeroed);
  CHECK(std::bit_cast<std::uint64_t>(a.stats_max_abs)
        == std::bit_cast<std::uint64_t>(b.stats_max_abs));
  CHECK(std::bit_cast<std::uint64_t>(a.stats_min_abs)
        == std::bit_cast<std::uint64_t>(b.stats_min_abs));
  CHECK(a.stats_max_col == b.stats_max_col);
  CHECK(a.stats_min_col == b.stats_min_col);
  CHECK(a.stats_tiny == b.stats_tiny);
  CHECK(a.non_finite.count == b.non_finite.count);
  REQUIRE(a.non_finite.entries.size() == b.non_finite.entries.size());
  for (std::size_t i = 0; i < a.non_finite.entries.size(); ++i) {
    CHECK(a.non_finite.entries[i].kind == b.non_finite.entries[i].kind);
    CHECK(a.non_finite.entries[i].location == b.non_finite.entries[i].location);
  }
  CHECK(flat_lp_hash(a) == flat_lp_hash(b));
}

struct RandomLpSpec
{
  int ncols {300};
  int nrows {200};
  int max_row_nnz {12};
  bool with_scales {true};
  bool with_pins {true};
  int n_bad_coeffs {0};  ///< non-finite coefficients spread over the rows
};

/// A random LP; equal seeds give equal problems.
[[nodiscard]] LinearProblem random_lp(std::uint32_t seed,
                                      const RandomLpSpec& spec)
{
  std::mt19937 rng {seed};
  std::uniform_real_distribution<double> mag {-6.0, 6.0};
  std::uniform_real_distribution<double> unit {0.0, 1.0};
  const auto coeff = [&]
  {
    const double v = std::pow(10.0, mag(rng));
    return unit(rng) < 0.5 ? -v : v;
  };

  LinearProblem lp("random");
  std::vector<ColIndex> cols;
  for (int j = 0; j < spec.ncols; ++j) {
    SparseCol col {
        .lowb = unit(rng) < 0.2 ? -DblMax : -10.0 * unit(rng),
        .uppb = unit(rng) < 0.2 ? DblMax : 1000.0 * unit(rng),
        .cost = coeff(),
    };
    if (spec.with_scales && unit(rng) < 0.3) {
      col.scale = std::pow(10.0, mag(rng) / 2.0);
    }
    if (spec.with_pins && unit(rng) < 0.05) {
      col.is_integer = true;
      col.lowb = 0.0;
      col.uppb = 1.0;
    }
    cols.push_back(lp.add_col(std::move(col)));
  }
  int bad_left = spec.n_bad_coeffs;
  for (int i = 0; i < spec.nrows; ++i) {
    SparseRow row;
    const auto nnz = 1 + static_cast<int>(rng() % spec.max_row_nnz);
    for (int k = 0; k < nnz; ++k) {
      row[cols[rng() % cols.size()]] = coeff();
    }
    // A few exact zeros and tiny values for the eps filter.
    if (unit(rng) < 0.1) {
      row[cols[rng() % cols.size()]] = 0.0;
    }
    if (unit(rng) < 0.1) {
      row[cols[rng() % cols.size()]] = 1e-12;
    }
    if (bad_left > 0 && unit(rng) < 0.5) {
      row[cols[rng() % cols.size()]] = (bad_left % 2 == 0)
          ? std::numeric_limits<double>::infinity()
          : std::numeric_limits<double>::quiet_NaN();
      --bad_left;
    }
    if (unit(rng) < 0.3) {
      row.greater_equal(coeff());
    } else if (unit(rng) < 0.5) {
      row.less_equal(coeff());
    } else {
      row.bound(-std::abs(coeff()), std::abs(coeff()));
    }
    if (spec.with_scales && unit(rng) < 0.2) {
      row.scale = std::pow(10.0, mag(rng) / 3.0);
    }
    if (spec.with_pins && unit(rng) < 0.05) {
      row.pin_scale = true;
    }
    std::ignore = lp.add_row(std::move(row));
  }
  return lp;
}

[[nodiscard]] FlatLinearProblem flatten_with(std::uint32_t seed,
                                             const RandomLpSpec& spec,
                                             LpEquilibrationMethod method,
                                             int threads,
                                             double eps)
{
  auto lp = random_lp(seed, spec);
  LpMatrixOptions opts;
  opts.eps = eps;
  opts.compute_stats = true;
  opts.equilibration_method = method;
  opts.pin_logic_rows = true;
  opts.ruiz_max_iterations = 8;
  opts.lp_build_threads = threads;
  opts.lp_build_min_nnz_per_thread = 1;
  return lp.flatten(opts);
}

}  // namespace

TEST_CASE("lp_build_parallel - chunk_range partitions [0, n)")  // NOLINT
{
  for (const std::size_t n : {0UZ, 1UZ, 5UZ, 64UZ, 1001UZ}) {
    for (const std::size_t k : {1UZ, 2UZ, 3UZ, 7UZ, 16UZ}) {
      std::size_t next = 0;
      for (std::size_t c = 0; c < k; ++c) {
        const auto [b, e] = chunk_range(n, k, c);
        CHECK(b == next);
        CHECK(e >= b);
        CHECK(e - b <= (n / k) + 1);
        next = e;
      }
      CHECK(next == n);
    }
  }
  CHECK(lp_build_chunks(1, 1'000'000, 1) == 1);
  CHECK(lp_build_chunks(0, 1'000'000, 1) == 1);
  CHECK(lp_build_chunks(-3, 1'000'000, 1) == 1);
  CHECK(lp_build_chunks(8, 1'000'000, 1) == 8);
  CHECK(lp_build_chunks(8, 1'000, 400) == 2);
  CHECK(lp_build_chunks(8, 100, 400) == 1);
  CHECK(lp_build_chunks(8, 100, 0) == 8);
}

TEST_CASE("lp_build_parallel - parallel_chunks runs each chunk once")  // NOLINT
{
  std::vector<int> hits(9, 0);
  parallel_chunks(hits.size(), [&](std::size_t c) { ++hits[c]; });
  CHECK(hits == std::vector<int>(9, 1));

  // The first failing chunk's exception surfaces after every join.
  CHECK_THROWS_WITH_AS(
      parallel_chunks(4,
                      [](std::size_t c)
                      {
                        if (c >= 2) {
                          throw std::runtime_error(std::format("chunk {}", c));
                        }
                      }),
      "chunk 2",
      std::runtime_error);
}

TEST_CASE(
    "lp_build_parallel - flatten is bit-identical for any thread "
    "count")  // NOLINT
{
  const RandomLpSpec spec {};
  for (const auto method : {LpEquilibrationMethod::none,
                            LpEquilibrationMethod::row_max,
                            LpEquilibrationMethod::ruiz})
  {
    for (const double eps : {0.0, -1.0, 1e-9}) {
      for (const std::uint32_t seed : {1U, 2U, 3U}) {
        CAPTURE(seed);
        CAPTURE(eps);
        const auto serial = flatten_with(seed, spec, method, 1, eps);
        for (const int threads : {2, 3, 4, 7}) {
          CAPTURE(threads);
          check_same_flat(serial,
                          flatten_with(seed, spec, method, threads, eps));
        }
      }
    }
  }
}

TEST_CASE("lp_build_parallel - degenerate shapes")  // NOLINT
{
  // More threads than rows / columns, and a single row.
  for (const auto& spec :
       {
           RandomLpSpec {.ncols = 3, .nrows = 2, .max_row_nnz = 3},
           RandomLpSpec {.ncols = 50, .nrows = 1, .max_row_nnz = 40},
           RandomLpSpec {.ncols = 1, .nrows = 30, .max_row_nnz = 1},
       })
  {
    const auto serial =
        flatten_with(9, spec, LpEquilibrationMethod::ruiz, 1, 0.0);
    check_same_flat(
        serial, flatten_with(9, spec, LpEquilibrationMethod::ruiz, 16, 0.0));
  }
}

TEST_CASE("lp_build_parallel - non-finite report is the serial one")  // NOLINT
{
  // More offenders than `NonFinite::k_max_entries`, spread over chunks:
  // count and the first 16 (in row order) must match the serial scan.
  const RandomLpSpec spec {.ncols = 200, .nrows = 400, .n_bad_coeffs = 40};
  const auto serial =
      flatten_with(5, spec, LpEquilibrationMethod::none, 1, 0.0);
  REQUIRE(serial.non_finite.count
          > FlatLinearProblem::NonFinite::k_max_entries);
  for (const int threads : {2, 5, 8}) {
    check_same_flat(
        serial,
        flatten_with(5, spec, LpEquilibrationMethod::none, threads, 0.0));
  }
}

TEST_CASE("lp_build_parallel - apply_ruiz_scaling chunks agree")  // NOLINT
{
  // Direct call on a random CSC matrix (pinned rows / columns, infinite
  // bounds) — same scales and arrays for every chunk count.
  std::mt19937 rng {77};  // NOLINT(bugprone-random-generator-seed)
  std::uniform_real_distribution<double> mag {-5.0, 5.0};
  const int ncols = 500;
  const int nrows = 300;
  std::vector<std::int32_t> matbeg {0};
  std::vector<std::int32_t> matind;
  std::vector<double> matval;
  for (int j = 0; j < ncols; ++j) {
    std::vector<int> rows_j;
    rows_j.reserve(6);
    const auto nnz = 1 + static_cast<int>(rng() % 6);
    for (int k = 0; k < nnz; ++k) {
      rows_j.push_back(static_cast<int>(rng() % nrows));
    }
    std::ranges::sort(rows_j);
    const auto [first, last] = std::ranges::unique(rows_j);
    rows_j.erase(first, last);
    for (const auto r : rows_j) {
      matind.push_back(r);
      matval.push_back((rng() % 2 == 0 ? 1.0 : -1.0)
                       * std::pow(10.0, mag(rng)));
    }
    matbeg.push_back(static_cast<std::int32_t>(matind.size()));
  }
  const auto make_vec = [&](std::size_t n, double inf_share)
  {
    std::vector<double> v(n);
    for (auto& x : v) {
      x = (static_cast<double>(rng() % 1000) / 1000.0 < inf_share)
          ? DblMax
          : std::pow(10.0, mag(rng));
    }
    return v;
  };
  const auto rowlb0 = make_vec(nrows, 0.3);
  const auto rowub0 = make_vec(nrows, 0.3);
  const auto collb0 = make_vec(ncols, 0.0);
  const auto colub0 = make_vec(ncols, 0.4);
  const auto obj0 = make_vec(ncols, 0.0);
  const std::vector<std::int32_t> colpin {0, 7, 99, 400};
  const std::vector<std::int32_t> rowpin {3, 150};

  struct Out
  {
    std::vector<double> matval, rowlb, rowub, collb, colub, obj, cs, rs;
  };
  const auto run = [&](std::size_t nchunks)
  {
    Out o {
        .matval = matval,
        .rowlb = rowlb0,
        .rowub = rowub0,
        .collb = collb0,
        .colub = colub0,
        .obj = obj0,
        .cs = std::vector<double>(ncols, 1.0),
        .rs = {},
    };
    o.rs = apply_ruiz_scaling(matbeg,
                              matind,
                              o.matval,
                              o.rowlb,
                              o.rowub,
                              o.collb,
                              o.colub,
                              o.obj,
                              o.cs,
                              colpin,
                              DblMax,
                              FastSqrtMethod::ieee_halve,
                              10,
                              1e-6,
                              rowpin,
                              nchunks);
    return o;
  };
  const auto serial = run(1);
  for (const std::size_t nchunks : {2UZ, 3UZ, 8UZ, 64UZ}) {
    CAPTURE(nchunks);
    const auto par = run(nchunks);
    CHECK(same_bits(serial.matval, par.matval));
    CHECK(same_bits(serial.rowlb, par.rowlb));
    CHECK(same_bits(serial.rowub, par.rowub));
    CHECK(same_bits(serial.collb, par.collb));
    CHECK(same_bits(serial.colub, par.colub));
    CHECK(same_bits(serial.obj, par.obj));
    CHECK(same_bits(serial.cs, par.cs));
    CHECK(same_bits(serial.rs, par.rs));
  }
}

TEST_CASE("lp_build_parallel - lp_build_threads option")  // NOLINT
{
  const auto unset = daw::json::from_json<LpMatrixOptions>("{}");
  CHECK_FALSE(unset.lp_build_threads.has_value());
  const auto set =
      daw::json::from_json<LpMatrixOptions>(R"({"lp_build_threads": 3})");
  CHECK(set.lp_build_threads.value_or(0) == 3);
  const auto rt =
      daw::json::from_json<LpMatrixOptions>(daw::json::to_json(set));
  CHECK(rt.lp_build_threads == set.lp_build_threads);
  LpMatrixOptions filled;
  filled.fill_unset_from(set);
  CHECK(filled.lp_build_threads == set.lp_build_threads);
  CHECK(LpMatrixOptions {}.lp_build_min_nnz_per_thread
        == LpMatrixOptions::default_lp_build_min_nnz_per_thread);
}

TEST_CASE(
    "lp_build_parallel - LinDistFlow feeder flat LP is identical")  // NOLINT
{
  // A meshed 30-bus LinDistFlow feeder over 12 blocks, Ruiz on: the flat
  // LP the solver receives (fingerprint level 3: SHA-256 of every array,
  // scales included) is the same for 1 and N threads.
  constexpr int nbus = 30;
  System system;
  system.name = "ldf_parallel";
  for (int b = 1; b <= nbus; ++b) {
    Bus bus;
    bus.uid = Uid {b};
    bus.name = std::format("b{}", b);
    bus.voltage = 23.0;
    if (b == 1) {
      bus.reference_theta = 0.0;
    }
    system.bus_array.push_back(std::move(bus));
  }
  {
    Generator g;
    g.uid = Uid {1};
    g.name = "src";
    g.bus = Uid {1};
    g.gcost = 40.0;
    g.pmax = 500.0;
    g.capacity = 500.0;
    g.qmin = -300.0;
    g.qmax = 300.0;
    system.generator_array.push_back(std::move(g));
  }
  int line_uid = 0;
  const auto add_line = [&](int a, int b, double r, double x)
  {
    Line l;
    l.uid = Uid {++line_uid};
    l.name = std::format("l{}_{}", a, b);
    l.bus_a = Uid {a};
    l.bus_b = Uid {b};
    l.voltage = 23.0;
    l.resistance = r;
    l.reactance = x;
    l.tmax_ab = 200.0;
    l.tmax_ba = 200.0;
    system.line_array.push_back(std::move(l));
  };
  for (int b = 2; b <= nbus; ++b) {
    add_line(b - 1, b, 0.05 + (0.01 * (b % 7)), 0.1 + (0.02 * (b % 5)));
    Demand d;
    d.uid = Uid {b};
    d.name = std::format("d{}", b);
    d.bus = Uid {b};
    d.lmax = 2.0 + (b % 4);
    d.power_factor = 0.9;
    system.demand_array.push_back(std::move(d));
  }
  add_line(5, 20, 0.2, 0.4);
  add_line(10, 28, 0.3, 0.5);

  Simulation simulation;
  for (int k = 1; k <= 12; ++k) {
    simulation.block_array.push_back(Block {
        .uid = Uid {k},
        .duration = 1,
    });
  }
  simulation.stage_array = {
      {.uid = Uid {1}, .first_block = 0, .count_block = 12},
  };
  simulation.scenario_array = {{.uid = Uid {1}}};

  PlanningOptions po;
  po.model_options.use_single_bus = false;
  po.model_options.use_kirchhoff = true;
  po.model_options.network_model = OptName {"lindistflow"};
  po.model_options.scale_objective = 1000.0;
  po.model_options.demand_fail_cost = 1000.0;
  po.lp_matrix_options.equilibration_method = LpEquilibrationMethod::ruiz;
  const PlanningOptionsLP options(po);

  const auto build = [&](int threads)
  {
    SimulationLP sim_lp(simulation, options);
    LpMatrixOptions bo;
    bo.compute_fingerprint = true;
    bo.fingerprint_level = 3;
    bo.lp_build_threads = threads;
    bo.lp_build_min_nnz_per_thread = 1;
    SystemLP sys_lp(system, sim_lp, bo);
    REQUIRE(sys_lp.linear_interface().get_numrows() > 100);
    return sys_lp.fingerprint().flat_hash;
  };
  const auto serial = build(1);
  REQUIRE_FALSE(serial.empty());
  CHECK(build(2) == serial);
  CHECK(build(5) == serial);
}
