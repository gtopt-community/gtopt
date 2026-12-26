/**
 * @file      test_mip_start_dive.cpp
 * @brief     Propagation-dive MIP start: feasibility on UC violation families
 * @date      2026-11-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Small synthetic unit-commitment MIPs, one per constraint family that made
 * the legacy round → domain-rules start infeasible on the PCP weekly UC
 * (CPLEX "No solution found from 1 MIP starts"):
 *
 *   - combined-cycle configuration exclusivity  (u_A + u_B <= 1)
 *   - plant-config => unit                      (-cc + u_1 + u_2 >= 0)
 *   - min up time + an operational `u <= 0` row  (legacy run extension
 *                                                  breaks the outage row)
 *   - reserve requirement gated by u            (mixed rows)
 *
 * Each LP has a UNIQUE fractional relaxation, so the legacy candidate is
 * deterministic: the test proves it fails (its fixed-integer LP is
 * infeasible) and that the dive start is VERIFIED feasible.  The solver-free
 * part (`propagation_dive`, `violated_integer_rows`) is tested directly.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/domain_rules.hpp>
#include <gtopt/json/json_monolithic_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/mip_start.hpp>
#include <gtopt/mip_start_dive.hpp>
#include <gtopt/monolithic_options.hpp>
#include <gtopt/scope_exit.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "config_test_helpers.hpp"

using namespace gtopt;

namespace
{

/// Exact MIP solvers to exercise (never CLP: these are MIPs).
[[nodiscard]] std::vector<std::string> dive_mip_solvers()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  std::vector<std::string> out;
  for (const auto* name : {"highs", "cplex"}) {
    if (reg.has_solver(name) && reg.supports_mip(name)) {
      out.emplace_back(name);
    }
  }
  return out;
}

/// Tiny LP builder over `LinearProblem` (raw == physical: no scaling).
struct Builder
{
  LinearProblem lp {};
  int next_uid {0};  ///< unique row metadata (duplicates are rejected)

  ColIndex bin(double cost)
  {
    return lp.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 1.0,
        .cost = cost,
        .is_integer = true,
    });
  }

  ColIndex cont(double lo, double up, double cost)
  {
    return lp.add_col(SparseCol {
        .lowb = lo,
        .uppb = up,
        .cost = cost,
    });
  }

  void row(std::initializer_list<std::pair<ColIndex, double>> terms,
           double lo,
           double up,
           std::string_view cname = "row")
  {
    SparseRow r {
        .lowb = lo,
        .uppb = up,
        .class_name = "Test",
        .constraint_name = cname,
        .variable_uid = Uid {next_uid++},
    };
    for (const auto& [c, a] : terms) {
      r[c] = a;
    }
    (void)lp.add_row(std::move(r));
  }

  [[nodiscard]] FlatLinearProblem flat() { return lp.flatten({}); }
};

constexpr double kInf = SparseRow::DblMax;
constexpr double kPenalty = 1000.0;  // unserved-energy cost

/// Integer columns of a flat LP.
[[nodiscard]] std::vector<int> int_cols_of(const FlatLinearProblem& f)
{
  return {f.colint.begin(), f.colint.end()};
}

/// The legacy start (round 0.5 + default domain rules) of the solved,
/// relaxed `li`, and whether its fixed-integer LP is feasible.
[[nodiscard]] bool legacy_start_feasible(
    LinearInterface& li,
    std::span<const int> ints,
    std::span<const CommitmentRunInfo> commitments = {})
{
  const MipStartOptions opts {};
  const SolverOptions sopts {};
  MipStartContext ctx {
      .li = li,
      .relax_opts = sopts,
      .int_cols = ints,
      .opts = opts,
      .commitments = commitments,
      .injections = {},
  };
  const auto cand = detail::rounded_start_with_rules(ctx, "legacy");
  REQUIRE(!cand.empty());
  return solve_fixed_integer_lp(li, ints, cand, sopts).feasible;
}

/// Run the full family check on `flat` for every MIP solver:
///   1. legacy candidate's fixed-integer LP is INFEASIBLE;
///   2. `apply_mip_start` (dive, default) yields a VERIFIED start;
///   3. the MIP then solves, with optimum <= the start's objective.
void check_family(const FlatLinearProblem& flat,
                  std::span<const CommitmentRunInfo> commitments,
                  bool pure_integer_violation,
                  const MipStartOptions& base = {})
{
  const auto ints = int_cols_of(flat);
  const auto solvers = dive_mip_solvers();
  if (solvers.empty()) {
    MESSAGE("no MIP solver available — skipping");
    return;
  }
  for (const auto& solver : solvers) {
    CAPTURE(solver);
    {
      LinearInterface li(solver, flat);
      (void)li.relax_integers();
      REQUIRE(li.resolve(SolverOptions {}).has_value());
      REQUIRE(li.is_optimal());
      CHECK_FALSE(legacy_start_feasible(li, ints, commitments));
    }
    LinearInterface li(solver, flat);
    MipStartOptions opts = base;
    opts.enabled = true;
    const auto rep =
        apply_mip_start(li, SolverOptions {}, opts, commitments, {}, &flat);
    REQUIRE(rep.has_value());
    CHECK(rep->relaxation_feasible);
    CHECK(rep->source == "dive");
    CHECK(rep->start_verified);
    CHECK(rep->injected);
    if (pure_integer_violation && base.dive.propagate.value_or(true)) {
      CHECK(rep->violated_int_rows_rounded > 0);
      CHECK(rep->violated_int_rows_dive == 0);
    }
    REQUIRE(rep->start_obj.has_value());
    CHECK(rep->start_obj.value_or(0.0) >= rep->relax_obj.value_or(0.0) - 1e-6);
    // Integrality is back and the MIP solves; a feasible start can never beat
    // the optimum.
    for (const int j : ints) {
      CHECK(li.is_integer(ColIndex {j}));
    }
    REQUIRE(li.resolve(SolverOptions {}).has_value());
    REQUIRE(li.is_optimal());
    CHECK(li.get_obj_value() <= rep->start_obj.value_or(0.0) + 1e-6);
  }
}

/// Exclusivity: configs A and B of one plant, u_A + u_B <= 1.  Zone 1
/// (demand 50) is served only by A, zone 2 only by B, p <= 100 u, so the
/// unique relaxation is u_A = u_B = 0.5 — rounding sets both ON.
[[nodiscard]] FlatLinearProblem exclusivity_lp()
{
  Builder b;
  const auto ua = b.bin(1.0);
  const auto ub = b.bin(1.0);
  const auto pa = b.cont(0.0, kInf, 1.0);
  const auto pb = b.cont(0.0, kInf, 1.0);
  const auto fa = b.cont(0.0, kInf, kPenalty);
  const auto fb = b.cont(0.0, kInf, kPenalty);
  b.row({{pa, 1.0}, {fa, 1.0}}, 50.0, 50.0, "balance");
  b.row({{pb, 1.0}, {fb, 1.0}}, 50.0, 50.0, "balance");
  b.row({{pa, 1.0}, {ua, -100.0}}, -kInf, 0.0, "pmax");
  b.row({{pb, 1.0}, {ub, -100.0}}, -kInf, 0.0, "pmax");
  b.row({{ua, 1.0}, {ub, 1.0}}, -kInf, 1.0, "config_exclusivity");
  return b.flat();
}

/// Plant-config => unit: the CC aggregate status cc requires a unit
/// (-cc + u1 + u2 >= 0).  cc serves 60 (cc = 0.6), each unit serves its own
/// 30 (u = 0.3) — rounding turns cc ON with no unit ON.
[[nodiscard]] FlatLinearProblem config_unit_lp()
{
  Builder b;
  const auto cc = b.bin(1.0);
  const auto u1 = b.bin(1.0);
  const auto u2 = b.bin(1.0);
  const auto pc = b.cont(0.0, kInf, 1.0);
  const auto p1 = b.cont(0.0, kInf, 1.0);
  const auto p2 = b.cont(0.0, kInf, 1.0);
  const auto fc = b.cont(0.0, kInf, kPenalty);
  const auto f1 = b.cont(0.0, kInf, kPenalty);
  const auto f2 = b.cont(0.0, kInf, kPenalty);
  b.row({{pc, 1.0}, {fc, 1.0}}, 60.0, 60.0, "balance");
  b.row({{p1, 1.0}, {f1, 1.0}}, 30.0, 30.0, "balance");
  b.row({{p2, 1.0}, {f2, 1.0}}, 30.0, 30.0, "balance");
  b.row({{pc, 1.0}, {cc, -100.0}}, -kInf, 0.0, "pmax");
  b.row({{p1, 1.0}, {u1, -100.0}}, -kInf, 0.0, "pmax");
  b.row({{p2, 1.0}, {u2, -100.0}}, -kInf, 0.0, "pmax");
  b.row({{cc, -1.0}, {u1, 1.0}, {u2, 1.0}}, 0.0, kInf, "config_unit");
  return b.flat();
}

/// Min up time 3 periods (4 periods, initially off) with an operational
/// outage row u2 <= 0.  Demand 50 at t0 only.  Unique relaxation:
/// u = (0.5, 1, 0, 0.5), v = (0.5, 0.5, 0, 0).  Rounding gives u = (1,1,0,1);
/// the legacy MinUpDownRule then extends the 2-period run through t2,
/// breaking the `u2 <= 0` row.
struct MinUpLp
{
  FlatLinearProblem flat;
  CommitmentRunInfo info;
};

[[nodiscard]] MinUpLp min_up_outage_lp()
{
  Builder b;
  constexpr int T = 4;
  std::vector<ColIndex> u;
  std::vector<ColIndex> v;
  std::vector<ColIndex> w;
  for (int t = 0; t < T; ++t) {
    u.push_back(b.bin(1.0));
    v.push_back(b.bin(0.1));
    w.push_back(b.bin(0.0));
  }
  const auto p0 = b.cont(0.0, kInf, 1.0);
  const auto f0 = b.cont(0.0, kInf, kPenalty);
  b.row({{p0, 1.0}, {f0, 1.0}}, 50.0, 50.0, "balance");
  b.row({{p0, 1.0}, {u[0], -100.0}}, -kInf, 0.0, "pmax");
  // Logic: u_t - u_{t-1} - v_t + w_t = 0, u_{-1} = 0.
  b.row({{u[0], 1.0}, {v[0], -1.0}, {w[0], 1.0}}, 0.0, 0.0, "logic");
  for (int t = 1; t < T; ++t) {
    b.row({{u[t], 1.0}, {u[t - 1], -1.0}, {v[t], -1.0}, {w[t], 1.0}},
          0.0,
          0.0,
          "logic");
  }
  // Min up (commitment_lp.cpp C6): Σ_{q=t}^{t+UT-1} u_q - UT·v_t >= 0.
  b.row({{u[0], 1.0}, {u[1], 1.0}, {u[2], 1.0}, {v[0], -3.0}},
        0.0,
        kInf,
        "min_up");
  b.row({{u[1], 1.0}, {u[2], 1.0}, {u[3], 1.0}, {v[1], -3.0}},
        0.0,
        kInf,
        "min_up");
  b.row({{u[2], 1.0}, {u[3], 1.0}, {v[2], -2.0}}, 0.0, kInf, "min_up");
  // Operational outage row (uc_operational.pampl shape): u2 <= 0.
  b.row({{u[2], 1.0}}, -kInf, 0.0, "operational");

  MinUpLp out {.flat = b.flat(), .info = {}};
  out.info.min_up_hours = 3.0;
  out.info.initial_status = 0.0;
  for (int t = 0; t < T; ++t) {
    out.info.status_cols.push_back(static_cast<int>(u[t]));
    out.info.startup_cols.push_back(static_cast<int>(v[t]));
    out.info.shutdown_cols.push_back(static_cast<int>(w[t]));
    out.info.durations.push_back(1.0);
  }
  return out;
}

/// Reserve gated by u: three units, r_i <= 30 u_i, r_i <= 12 (ramp), and a
/// HARD requirement Σ r >= 36 — every unit must be ON, but the unique
/// relaxation is u_i = 0.4, which rounds to all OFF (no reserve at all).
[[nodiscard]] FlatLinearProblem reserve_lp()
{
  Builder b;
  std::vector<ColIndex> u;
  std::vector<ColIndex> r;
  for (int i = 0; i < 3; ++i) {
    u.push_back(b.bin(10.0));
    r.push_back(b.cont(0.0, 12.0, 0.0));
  }
  for (int i = 0; i < 3; ++i) {
    b.row({{r[i], 1.0}, {u[i], -30.0}}, -kInf, 0.0, "reserve_gate");
  }
  b.row({{r[0], 1.0}, {r[1], 1.0}, {r[2], 1.0}}, 36.0, kInf, "requirement");
  return b.flat();
}

/// g >= 0.3 needs x; x stops y, which needs z, which stops w, which needs t.
/// Columns: g, x, y, z, w, t.  The relaxation keeps x = 0.3, y = 0.7, w = 1.
[[nodiscard]] FlatLinearProblem switching_chain_lp()
{
  Builder b;
  const auto g = b.cont(0.3, 1.0, 0.0);
  const auto x = b.bin(1.0);
  const auto y = b.bin(-1.0);
  const auto z = b.bin(0.1);
  const auto w = b.bin(-1.0);
  const auto t = b.bin(0.1);
  b.row({{g, 1.0}, {x, -1.0}}, -kInf, 0.0, "gate");
  b.row({{x, 1.0}, {y, 1.0}}, -kInf, 1.0, "exclusion");
  b.row({{y, 1.0}, {z, 1.0}}, 0.5, kInf, "need_z");
  b.row({{z, 1.0}, {w, 1.0}}, -kInf, 1.5, "exclusion");
  b.row({{w, 1.0}, {t, 1.0}}, 0.5, kInf, "need_t");
  return b.flat();
}

/// 1.2 from unit a (1.0), its option a2 (2.0) and unit b (0.3).  a2 needs h1
/// and h2, which exclude each other: a2 = 0.1 holds in an LP only.  b needs
/// four more cells, so the elastic LP moves a2 first.  The requirement is the
/// sum of two rows with t1 - t2, both free, so propagation cannot see it.
[[nodiscard]] FlatLinearProblem split_option_lp()
{
  Builder b;
  const auto g1 = b.cont(0.0, 1.0, 0.0);
  const auto g2 = b.cont(0.0, 2.0, 0.0);
  const auto g3 = b.cont(0.0, 0.3, 0.0);
  const auto t1 = b.cont(-kInf, kInf, 0.0);
  const auto t2 = b.cont(-kInf, kInf, 0.0);
  const auto a1 = b.bin(1.0);
  const auto a2 = b.bin(3.0);
  const auto h1 = b.bin(0.01);
  const auto h2 = b.bin(0.01);
  const auto u = b.bin(20.0);
  b.row({{g1, 1.0}, {a1, -1.0}}, -kInf, 0.0, "gate");
  b.row({{g2, 1.0}, {a2, -2.0}}, -kInf, 0.0, "gate");
  b.row({{g3, 1.0}, {u, -0.3}}, -kInf, 0.0, "gate");
  b.row({{g1, 1.0}, {g2, 1.0}, {g3, 1.0}, {t1, 1.0}, {t2, -1.0}},
        1.2,
        kInf,
        "requirement");
  b.row({{g1, 1.0}, {g2, 1.0}, {g3, 1.0}, {t1, -1.0}, {t2, 1.0}},
        1.2,
        kInf,
        "requirement");
  b.row({{a2, 1.0}, {h1, -1.0}}, -kInf, 0.0, "needs");
  b.row({{a2, 1.0}, {h2, -1.0}}, -kInf, 0.0, "needs");
  b.row({{h1, 1.0}, {h2, 1.0}}, -kInf, 1.0, "exclusion");
  for (int i = 0; i < 4; ++i) {
    const auto k = b.bin(0.1);
    b.row({{u, 1.0}, {k, -1.0}}, -kInf, 0.0, "needs");
  }
  return b.flat();
}

}  // namespace

TEST_CASE("propagation_dive enforces exclusivity and config rows")  // NOLINT
{
  SUBCASE("exclusivity: both targets ON -> one forced OFF")
  {
    const auto flat = exclusivity_lp();
    const auto ints = int_cols_of(flat);
    const auto n = static_cast<std::size_t>(flat.ncols);
    std::vector<double> target(n, 0.0);
    std::vector<double> prio(n, 0.0);
    for (const int j : ints) {
      target[static_cast<std::size_t>(j)] = 1.0;  // rounded 0.5 -> 1
    }
    CHECK(
        violated_integer_rows(flat, flat.rowlb, flat.rowub, ints, target, 1e20)
            .size()
        == 1);
    const auto out = propagation_dive(DiveInput {
        .flat = &flat,
        .col_low = flat.collb,
        .col_upp = flat.colub,
        .row_low = flat.rowlb,
        .row_upp = flat.rowub,
        .int_cols = ints,
        .target = target,
        .priority = prio,
        .infinity = 1e20,
    });
    CHECK(out.deferred == 0);
    CHECK(out.forced >= 1);
    CHECK(violated_integer_rows(
              flat, flat.rowlb, flat.rowub, ints, out.values, 1e20)
              .empty());
    double on = 0.0;
    for (const int j : ints) {
      on += out.values[static_cast<std::size_t>(j)];
    }
    CHECK(on == doctest::Approx(1.0));
  }

  SUBCASE("live LP with columns appended after flatten")
  {
    // E.g. a future-cost alpha column added after the flat snapshot: the
    // extra columns have no flat entries and keep their bounds/targets.
    const auto flat = exclusivity_lp();
    auto ints = int_cols_of(flat);
    const auto n = static_cast<std::size_t>(flat.ncols);
    std::vector<double> col_low(flat.collb.begin(), flat.collb.end());
    std::vector<double> col_upp(flat.colub.begin(), flat.colub.end());
    col_low.push_back(0.0);  // extra continuous column
    col_upp.push_back(1e20);
    col_low.push_back(0.0);  // extra integer column
    col_upp.push_back(1.0);
    ints.push_back(static_cast<int>(n + 1));
    std::vector<double> target(n + 2, 0.0);
    const std::vector<double> prio(n + 2, 0.0);
    for (const int j : ints) {
      target[static_cast<std::size_t>(j)] = 1.0;
    }
    target[n] = 7.5;
    const auto out = propagation_dive(DiveInput {
        .flat = &flat,
        .col_low = col_low,
        .col_upp = col_upp,
        .row_low = flat.rowlb,
        .row_upp = flat.rowub,
        .int_cols = ints,
        .target = target,
        .priority = prio,
        .infinity = 1e20,
    });
    REQUIRE(out.values.size() == n + 2);
    CHECK(out.values[n] == doctest::Approx(7.5));
    CHECK(out.values[n + 1] == doctest::Approx(1.0));
    CHECK(violated_integer_rows(
              flat, flat.rowlb, flat.rowub, ints, out.values, 1e20)
              .empty());
  }

  SUBCASE("mixed reserve rows force every unit ON at the root")
  {
    const auto flat = reserve_lp();
    const auto ints = int_cols_of(flat);
    const auto n = static_cast<std::size_t>(flat.ncols);
    const std::vector<double> target(n, 0.0);  // rounded 0.4 -> 0
    const std::vector<double> prio(n, 0.0);
    const auto out = propagation_dive(DiveInput {
        .flat = &flat,
        .col_low = flat.collb,
        .col_upp = flat.colub,
        .row_low = flat.rowlb,
        .row_upp = flat.rowub,
        .int_cols = ints,
        .target = target,
        .priority = prio,
        .infinity = 1e20,
    });
    CHECK(out.forced == 3);
    for (const int j : ints) {
      CHECK(out.values[static_cast<std::size_t>(j)] == doctest::Approx(1.0));
    }
  }

  SUBCASE("min-up + outage: an integral relaxation cell that cannot hold")
  {
    // u1 = 1 is integral in the relaxation, yet no integer start can keep it
    // (any run through t1 needs 3 periods, t2 is out) — the dive drops it.
    const auto m = min_up_outage_lp();
    const auto& flat = m.flat;
    const auto ints = int_cols_of(flat);
    const auto n = static_cast<std::size_t>(flat.ncols);
    std::vector<double> target(n, 0.0);
    std::vector<double> prio(n, 0.0);
    target[static_cast<std::size_t>(m.info.status_cols[1])] = 1.0;
    prio[static_cast<std::size_t>(m.info.status_cols[1])] = 1.0;
    const auto out = propagation_dive(DiveInput {
        .flat = &flat,
        .col_low = flat.collb,
        .col_upp = flat.colub,
        .row_low = flat.rowlb,
        .row_upp = flat.rowub,
        .int_cols = ints,
        .target = target,
        .priority = prio,
        .infinity = 1e20,
    });
    CHECK(out.values[static_cast<std::size_t>(m.info.status_cols[1])]
          == doctest::Approx(0.0));
    CHECK(out.deferred == 0);  // flipped or forced by root propagation
    CHECK(violated_integer_rows(
              flat, flat.rowlb, flat.rowub, ints, out.values, 1e20)
              .empty());
  }
}

TEST_CASE("dive MIP start: CC configuration exclusivity")  // NOLINT
{
  check_family(exclusivity_lp(), {}, /*pure_integer_violation=*/true);
}

TEST_CASE("dive MIP start: plant config requires a unit")  // NOLINT
{
  check_family(config_unit_lp(), {}, /*pure_integer_violation=*/true);
}

TEST_CASE("dive MIP start: min up time with operational u <= 0")  // NOLINT
{
  const auto m = min_up_outage_lp();
  const std::vector<CommitmentRunInfo> comm {m.info};
  check_family(m.flat, comm, /*pure_integer_violation=*/true);
}

TEST_CASE("dive MIP start: reserve requirement gated by u")  // NOLINT
{
  check_family(reserve_lp(), {}, /*pure_integer_violation=*/false);
}

TEST_CASE("dive MIP start: elastic repair without propagation")  // NOLINT
{
  // No propagation: the dive degrades to round + rules, and the elastic LP
  // repair must lift the reserve units back ON.
  MipStartOptions base;
  base.dive.propagate = false;
  check_family(reserve_lp(), {}, /*pure_integer_violation=*/false, base);
}

TEST_CASE("dive MIP start: elastic repair under every elastic_algorithm")
// NOLINT
{
  // No propagation ⇒ the fixed LP of the round + rules candidate is
  // infeasible and the elastic LP must repair it.  The repair works with the
  // cold barrier default and with the warm simplex choices alike.
  const auto flat = reserve_lp();
  for (const auto algo :
       {
           LPAlgo::barrier,
           LPAlgo::primal,
           LPAlgo::dual,
           LPAlgo::default_algo,
       })
  {
    const std::string algo_name {enum_name(algo)};
    CAPTURE(algo_name);
    for (const auto& solver : dive_mip_solvers()) {
      CAPTURE(solver);
      LinearInterface li(solver, flat);
      MipStartOptions opts;
      opts.enabled = true;
      opts.dive.propagate = false;
      opts.dive.elastic_algorithm = algo;
      const auto rep =
          apply_mip_start(li, SolverOptions {}, opts, {}, {}, &flat);
      REQUIRE(rep.has_value());
      CHECK(rep->start_verified);
      CHECK(rep->repair_rounds >= 1);
      CHECK(rep->injected);
    }
  }
}

TEST_CASE("elastic_lp_options maps dive.elastic_algorithm")  // NOLINT
{
  SolverOptions lp;
  lp.algorithm = LPAlgo::dual;
  lp.advanced_basis = true;
  lp.max_fallbacks = 0;
  lp.threads = 3;

  SUBCASE("unset = cold barrier without crossover (default)")
  {
    const auto o = elastic_lp_options(lp, MipStartDive {});
    CHECK(o.algorithm == LPAlgo::barrier);
    CHECK(o.crossover == CrossoverMode::none);
    CHECK_FALSE(o.force_barrier_crossover);
    CHECK_FALSE(o.advanced_basis);
    CHECK(o.threads == 3);
    CHECK(o.max_fallbacks == 0);
  }
  SUBCASE("primal = warm primal simplex (previous behaviour)")
  {
    const auto o = elastic_lp_options(
        lp, MipStartDive {.elastic_algorithm = LPAlgo::primal});
    CHECK(o.algorithm == LPAlgo::primal);
    CHECK_FALSE(o.force_barrier_crossover);
    CHECK(o.advanced_basis);
  }
  SUBCASE("dual = warm dual simplex")
  {
    const auto o = elastic_lp_options(
        lp, MipStartDive {.elastic_algorithm = LPAlgo::dual});
    CHECK(o.algorithm == LPAlgo::dual);
    CHECK_FALSE(o.force_barrier_crossover);
    CHECK(o.advanced_basis);
  }
  SUBCASE("default = backend choice, cold")
  {
    const auto o = elastic_lp_options(
        lp, MipStartDive {.elastic_algorithm = LPAlgo::default_algo});
    CHECK(o.algorithm == LPAlgo::default_algo);
    CHECK_FALSE(o.force_barrier_crossover);
    CHECK_FALSE(o.advanced_basis);
  }
  SUBCASE("explicit barrier equals the default")
  {
    const auto o = elastic_lp_options(
        lp, MipStartDive {.elastic_algorithm = LPAlgo::barrier});
    CHECK(o.algorithm == LPAlgo::barrier);
    CHECK(o.crossover == CrossoverMode::none);
    CHECK_FALSE(o.force_barrier_crossover);
    CHECK_FALSE(o.advanced_basis);
  }
  SUBCASE("elastic_crossover = true: forced barrier + crossover (previous)")
  {
    const auto o =
        elastic_lp_options(lp, MipStartDive {.elastic_crossover = true});
    CHECK(o.algorithm == LPAlgo::barrier);
    CHECK(o.force_barrier_crossover);
    // Explicit primal crossover: an inherited `none` must not cancel it.
    CHECK(o.crossover == CrossoverMode::primal);
    CHECK_FALSE(o.advanced_basis);
    CHECK(o.max_fallbacks == 0);
  }
  SUBCASE("elastic_crossover = true overrides an inherited crossover none")
  {
    auto base = lp;
    base.crossover = CrossoverMode::none;
    const auto o =
        elastic_lp_options(base, MipStartDive {.elastic_crossover = true});
    CHECK(o.force_barrier_crossover);
    CHECK(o.crossover == CrossoverMode::primal);
  }
  SUBCASE("elastic_crossover leaves the warm simplex choices alone")
  {
    for (const auto algo : {LPAlgo::primal, LPAlgo::dual}) {
      const auto o = elastic_lp_options(lp,
                                        MipStartDive {
                                            .elastic_algorithm = algo,
                                            .elastic_crossover = false,
                                        });
      CHECK(o.algorithm == algo);
      CHECK(o.crossover == lp.crossover);
      CHECK_FALSE(o.force_barrier_crossover);
      CHECK(o.advanced_basis);
    }
  }
  SUBCASE("verify_crossover does not change the elastic options")
  {
    const auto o =
        elastic_lp_options(lp, MipStartDive {.verify_crossover = true});
    CHECK(o.crossover == CrossoverMode::none);
    CHECK_FALSE(o.force_barrier_crossover);
  }
}

TEST_CASE("make_verify_lp_options: barrier without crossover by default")
// NOLINT
{
  SolverOptions relax;
  relax.algorithm = LPAlgo::dual;
  relax.crossover = CrossoverMode::automatic;
  relax.advanced_basis = true;
  relax.max_fallbacks = 2;
  relax.param_file = "cplex.prm";
  relax.threads = 3;

  SUBCASE("unset = cold barrier, no crossover")
  {
    const auto o = make_verify_lp_options(relax, MipStartDive {});
    CHECK(o.algorithm == LPAlgo::barrier);
    CHECK(o.crossover == CrossoverMode::none);
    CHECK_FALSE(o.force_barrier_crossover);
    CHECK_FALSE(o.advanced_basis);
    CHECK(o.max_fallbacks == 0);
    CHECK_FALSE(o.param_file.has_value());
    CHECK(o.threads == 3);
  }
  SUBCASE("explicit false equals the default")
  {
    const auto o =
        make_verify_lp_options(relax, MipStartDive {.verify_crossover = false});
    CHECK(o.algorithm == LPAlgo::barrier);
    CHECK(o.crossover == CrossoverMode::none);
    CHECK_FALSE(o.force_barrier_crossover);
    CHECK_FALSE(o.advanced_basis);
  }
  SUBCASE("true = forced barrier + primal crossover (previous behaviour)")
  {
    const auto o =
        make_verify_lp_options(relax, MipStartDive {.verify_crossover = true});
    CHECK(o.algorithm == LPAlgo::dual);  // overridden by the forced barrier
    CHECK(o.force_barrier_crossover);
    CHECK(o.crossover == CrossoverMode::primal);
    CHECK_FALSE(o.advanced_basis);
    CHECK(o.max_fallbacks == 0);
    CHECK_FALSE(o.param_file.has_value());
  }
  SUBCASE("true overrides a relaxation crossover none (case JSON)")
  {
    // gtopt-daily writes `mip_start.relax.solver_options.crossover = none`
    // into the case: the forced verify crossover must still run (it was
    // skipped on CPLEX, SolutionType NONBASIC, leaving no verify basis).
    auto none = relax;
    none.crossover = CrossoverMode::none;
    const auto o =
        make_verify_lp_options(none, MipStartDive {.verify_crossover = true});
    CHECK(o.force_barrier_crossover);
    CHECK(o.crossover == CrossoverMode::primal);
  }
  SUBCASE("the elastic options are independent of verify_crossover")
  {
    const auto a = elastic_lp_options(relax, MipStartDive {});
    const auto b =
        elastic_lp_options(relax, MipStartDive {.verify_crossover = true});
    CHECK(a.algorithm == b.algorithm);
    CHECK(a.force_barrier_crossover == b.force_barrier_crossover);
    CHECK(a.crossover == b.crossover);
  }
}

TEST_CASE(
    "solve_fixed_integer_lp: an unclear verify is not feasible and is not "
    "retried by default")  // NOLINT
{
  // A barrier stopped by a (tiny) time limit ends neither optimal nor
  // proven infeasible.  Default (unclear_retry false): never feasible
  // without being optimal, and marked unclear so the caller repairs.
  // unclear_retry true: the crossover re-solve decides, `unclear` stays
  // false.  A solver that still finishes within the limit must report a
  // plain feasible result.
  const auto flat = reserve_lp();
  const auto ints = int_cols_of(flat);
  const auto ncols = static_cast<std::size_t>(flat.ncols);
  std::vector<double> on(ncols, 0.0);
  for (const int j : ints) {
    on[static_cast<std::size_t>(j)] = 1.0;
  }
  auto tight = make_verify_lp_options(SolverOptions {}, MipStartDive {});
  tight.time_limit = 1e-9;
  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    LinearInterface li(solver, flat);
    (void)li.relax_integers();
    const auto a = solve_fixed_integer_lp(li, ints, on, tight);
    CHECK(a.feasible != a.unclear);
    if (a.unclear) {
      CHECK(a.solution.empty());
      CHECK_FALSE(a.obj.has_value());
    }
    const auto b =
        solve_fixed_integer_lp(li, ints, on, tight, /*unclear_retry=*/true);
    CHECK_FALSE(b.unclear);
    // Bounds restored after both.
    REQUIRE(li.resolve(SolverOptions {}).has_value());
    CHECK(li.is_optimal());
  }
}

TEST_CASE(
    "solve_fixed_integer_lp: an unclear point is accepted by its measured "
    "primal feasibility")  // NOLINT
{
  // A barrier stopped by a tiny time limit is unclear.  With quality accept
  // off (tol 0) it is never `accepted_by_quality`; with a huge tolerance an
  // unclear solve that still returned a measurable point is accepted and
  // carries a solution and an objective; an optimal solve is unaffected.
  const auto flat = reserve_lp();
  const auto ints = int_cols_of(flat);
  const auto ncols = static_cast<std::size_t>(flat.ncols);
  std::vector<double> on(ncols, 0.0);
  for (const int j : ints) {
    on[static_cast<std::size_t>(j)] = 1.0;
  }
  auto tight = make_verify_lp_options(SolverOptions {}, MipStartDive {});
  tight.time_limit = 1e-9;
  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    LinearInterface li(solver, flat);
    (void)li.relax_integers();
    const auto off = solve_fixed_integer_lp(
        li, ints, on, tight, /*unclear_retry=*/false, 0.0);
    CHECK_FALSE(off.accepted_by_quality);
    const auto acc = solve_fixed_integer_lp(
        li, ints, on, tight, /*unclear_retry=*/false, 1e30);
    if (acc.accepted_by_quality) {
      CHECK(acc.feasible);
      CHECK(acc.obj.has_value());
      CHECK(acc.solution.size() == ncols);
      // Never optimal: no duals, so `reuse_verify_solution` cannot
      // publish it as the final solution.
      CHECK_FALSE(acc.duals.has_value());
    }
    CHECK_FALSE((acc.unclear && acc.feasible));
    // Bounds restored.
    REQUIRE(li.resolve(SolverOptions {}).has_value());
    CHECK(li.is_optimal());
  }
}

TEST_CASE(
    "fixed_lp_point_acceptable: stalled feasible points pass, diverged "
    "ones never do")  // NOLINT
{
  // Measured on CEN 168 h weeks (CPLEX barrier without crossover).
  const double tol = dive_default_verify_accept_tol;
  const auto point = [](double infeas, double comp, double max_x, double obj)
  {
    return SolutionQuality {
        .primal_infeas = infeas,
        .comp_slack = comp,
        .max_x = max_x,
        .obj = obj,
    };
  };
  CHECK(
      fixed_lp_point_acceptable(point(7.28e-3, 7.42e-5, 1.78e6, 8.17e5), tol));
  CHECK(fixed_lp_point_acceptable(point(5.9e-5, 1e-5, 1.8e6, 8.2e5), tol));
  // Infeasible LPs; the first one passed when max|x| was not capped.
  CHECK_FALSE(
      fixed_lp_point_acceptable(point(1.29e3, 7.12e12, 3.66e12, 6.2e11), tol));
  CHECK_FALSE(
      fixed_lp_point_acceptable(point(4.22e5, 2.7e20, 5.07e6, 9.4e6), tol));
  // Each test alone: feasible but far from optimal; a NaN.
  CHECK_FALSE(fixed_lp_point_acceptable(point(0.0, 1e3, 1e6, 1e6), tol));
  CHECK_FALSE(fixed_lp_point_acceptable(
      point(std::numeric_limits<double>::quiet_NaN(), 0.0, 1.0, 1.0), tol));
  // Backends without complementarity: the primal test decides.
  SolutionQuality bare {.primal_infeas = 1e-9, .max_x = 1.0};
  CHECK(fixed_lp_point_acceptable(bare, tol));
}

TEST_CASE(
    "SolverBackend::solution_quality of an optimal LP is clean")  // NOLINT
{
  const auto flat = reserve_lp();
  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    LinearInterface li(solver, flat);
    (void)li.relax_integers();
    REQUIRE(li.resolve(SolverOptions {}).has_value());
    REQUIRE(li.is_optimal());
    const auto q = li.solution_quality();
    if (q.has_value()) {
      CHECK(q->primal_infeas <= 1e-5);
      CHECK(q->scaled_primal_infeas <= 1e-5);
      CHECK(q->dual_infeas <= 1e-5);
      CHECK(std::isfinite(q->max_x));
    }
  }
}

TEST_CASE(
    "start_serves_relaxation_load: decided from the start's primal")  // NOLINT
{
  MipStartReport rep;
  const std::vector<int> cols {1, 3};
  rep.relax_served_load = {10.0, 20.0};
  CHECK_FALSE(start_serves_relaxation_load(rep, cols, 1e-3));  // no start
  rep.start_solution = {0.0, 10.0, 0.0, 20.0};
  CHECK(start_serves_relaxation_load(rep, cols, 1e-6));
  rep.start_solution = {0.0, 9.9995, 0.0, 20.0};
  CHECK(start_serves_relaxation_load(rep, cols, 1e-3));
  CHECK_FALSE(start_serves_relaxation_load(rep, cols, 1e-6));
  rep.start_solution = {0.0, 10.0, 0.0, 19.0};
  CHECK_FALSE(start_serves_relaxation_load(rep, cols, 1e-3));
  rep.relax_served_load = {10.0};  // size mismatch
  CHECK_FALSE(start_serves_relaxation_load(rep, cols, 1.0));
  CHECK(mip_start_default_floor_tolerance >= 1e-3);
}

TEST_CASE("MipStartDive JSON: verify_accept_tol round-trips")  // NOLINT
{
  constexpr std::string_view json = R"({"dive": {"verify_accept_tol": 3e-6}})";
  const auto opts = daw::json::from_json<MipStartOptions>(json);
  CHECK(opts.dive.verify_accept_tol.value_or(-1.0) == doctest::Approx(3e-6));
  const auto back =
      daw::json::from_json<MipStartOptions>(daw::json::to_json(opts));
  CHECK(back.dive.verify_accept_tol.value_or(-1.0) == doctest::Approx(3e-6));
  CHECK_FALSE(MipStartDive {}.verify_accept_tol.has_value());
}

TEST_CASE("MipStartDive JSON: verify_unclear_retry round-trips")  // NOLINT
{
  constexpr std::string_view json =
      R"({"dive": {"verify_unclear_retry": true}})";
  const auto opts = daw::json::from_json<MipStartOptions>(json);
  CHECK(opts.dive.verify_unclear_retry.value_or(false));
  const auto back =
      daw::json::from_json<MipStartOptions>(daw::json::to_json(opts));
  CHECK(back.dive.verify_unclear_retry.value_or(false));
  // Default: an unclear verify is repaired, not retried.
  CHECK_FALSE(MipStartDive {}.verify_unclear_retry.value_or(false));
}

TEST_CASE(
    "solve_fixed_integer_lp: no-crossover verify classifies like the "
    "crossover one")  // NOLINT
{
  // reserve_lp: all three units ON is feasible (Σ r = 36), all OFF is
  // infeasible (no reserve).  The barrier-without-crossover verify must
  // agree with the forced-crossover one on both, with the same objective.
  const auto flat = reserve_lp();
  const auto ints = int_cols_of(flat);
  const auto ncols = static_cast<std::size_t>(flat.ncols);
  std::vector<double> on(ncols, 0.0);
  std::vector<double> off(ncols, 0.0);
  for (const int j : ints) {
    on[static_cast<std::size_t>(j)] = 1.0;
  }
  const auto no_x = make_verify_lp_options(SolverOptions {}, MipStartDive {});
  const auto with_x = make_verify_lp_options(
      SolverOptions {}, MipStartDive {.verify_crossover = true});
  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    LinearInterface li(solver, flat);
    (void)li.relax_integers();
    const auto a = solve_fixed_integer_lp(li, ints, on, no_x);
    const auto b = solve_fixed_integer_lp(li, ints, on, with_x);
    REQUIRE(a.feasible);
    REQUIRE(b.feasible);
    CHECK(a.obj.value_or(-1.0) == doctest::Approx(b.obj.value_or(-2.0)));
    REQUIRE(a.solution.size() == ncols);
    double reserve = 0.0;
    for (std::size_t j = 0; j < ncols; ++j) {
      if (std::ranges::find(ints, static_cast<int>(j)) == ints.end()) {
        reserve += a.solution[j];
      }
    }
    CHECK(reserve >= 36.0 - 1e-6);
    CHECK_FALSE(solve_fixed_integer_lp(li, ints, off, no_x).feasible);
    CHECK_FALSE(solve_fixed_integer_lp(li, ints, off, with_x).feasible);
    // Bounds restored: the relaxed LP is still solvable.
    REQUIRE(li.resolve(SolverOptions {}).has_value());
    CHECK(li.is_optimal());
  }
}

TEST_CASE("solve_elastic_lp: no-crossover repair moves the same cells")
// NOLINT
{
  // reserve_lp with every unit OFF is infeasible (no reserve).  The pure
  // feasibility elastic LP has the unique optimum u_i = 0.4 (r_i = 12): all
  // three integer cells move up, with and without crossover alike.
  const auto flat = reserve_lp();
  const auto ints = int_cols_of(flat);
  const auto ncols = static_cast<std::size_t>(flat.ncols);
  const std::vector<double> off(ncols, 0.0);
  SolverOptions base;
  base.algorithm = LPAlgo::dual;
  base.max_fallbacks = 0;
  const auto no_x = elastic_lp_options(base, MipStartDive {});
  const auto with_x =
      elastic_lp_options(base, MipStartDive {.elastic_crossover = true});
  REQUIRE(no_x.crossover == CrossoverMode::none);
  REQUIRE(with_x.force_barrier_crossover);
  const auto moved = [&](std::span<const double> el)
  {
    std::vector<int> cells;
    for (const int j : ints) {
      if (std::abs(el[static_cast<std::size_t>(j)]
                   - off[static_cast<std::size_t>(j)])
          > 1e-6)
      {
        cells.push_back(j);
      }
    }
    return cells;
  };
  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    LinearInterface li(solver, flat);
    (void)li.relax_integers();
    REQUIRE(li.resolve(SolverOptions {}).has_value());
    const auto a = solve_elastic_lp(li, ints, off, 0.0, no_x);
    const auto b = solve_elastic_lp(li, ints, off, 0.0, with_x);
    REQUIRE(a.size() == ncols);
    REQUIRE(b.size() == ncols);
    const auto ma = moved(a);
    CHECK(ma == moved(b));
    CHECK(ma.size() == ints.size());
    for (const int j : ints) {
      const auto k = static_cast<std::size_t>(j);
      CHECK(a[k] == doctest::Approx(0.4).epsilon(1e-5));
      CHECK(b[k] == doctest::Approx(0.4).epsilon(1e-5));
    }
  }
}

TEST_CASE("stopped_by_time_limit: measured time decides")  // NOLINT
{
  CHECK(stopped_by_time_limit(119.0, 120.0));  // slack 6 s
  CHECK(stopped_by_time_limit(114.0, 120.0));
  CHECK_FALSE(stopped_by_time_limit(113.0, 120.0));
  CHECK(stopped_by_time_limit(28.5, 30.0));  // slack 2 s floor
  CHECK_FALSE(stopped_by_time_limit(5.0, std::nullopt));
  CHECK_FALSE(stopped_by_time_limit(5.0, 0.0));
  CHECK(time_limit_slack_s(1.0) == doctest::Approx(0.5));
}

TEST_CASE("solve_elastic_lp: a time-out makes exactly one solve")  // NOLINT
{
  // An elastic LP stopped by its time limit goes straight to the next stage:
  // no barrier + crossover re-solve (it would double the limit).  A solve
  // that ends optimal is one solve too.
  const auto flat = reserve_lp();
  const auto ints = int_cols_of(flat);
  const auto ncols = static_cast<std::size_t>(flat.ncols);
  const std::vector<double> off(ncols, 0.0);
  SolverOptions base;
  base.algorithm = LPAlgo::dual;
  base.max_fallbacks = 0;
  auto cut = elastic_lp_options(base, MipStartDive {});
  REQUIRE(cut.crossover == CrossoverMode::none);
  cut.time_limit = 1e-9;
  const auto free = elastic_lp_options(base, MipStartDive {});
  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    LinearInterface li(solver, flat);
    (void)li.relax_integers();
    REQUIRE(li.resolve(SolverOptions {}).has_value());
    ElasticLpStats st;
    const auto a = solve_elastic_lp(li, ints, off, 0.0, cut, &st);
    CHECK(st.solves == 1);
    if (a.empty()) {
      CHECK(st.timed_out);
    }
    ElasticLpStats st2;
    const auto b = solve_elastic_lp(li, ints, off, 0.0, free, &st2);
    REQUIRE(b.size() == ncols);
    CHECK(st2.solves == 1);
    CHECK_FALSE(st2.timed_out);
  }
}

TEST_CASE("solve_elastic_lp: a feasible point needs no crossover re-solve")
// NOLINT
{
  // HiPO on a CEN 24 h unit commitment: primal violations below 2e-6, dual
  // ones of 0.03, status "Unknown".  The repair reads the column values
  // only, so the point is used as it is.
  const auto flat = reserve_lp();
  const auto ints = int_cols_of(flat);
  const auto ncols = static_cast<std::size_t>(flat.ncols);
  const std::vector<double> off(ncols, 0.0);
  SolverOptions base;
  base.algorithm = LPAlgo::dual;
  base.max_fallbacks = 0;
  const auto no_x = elastic_lp_options(base, MipStartDive {});
  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    LinearInterface li(solver, flat);
    (void)li.relax_integers();
    REQUIRE(li.resolve(SolverOptions {}).has_value());

    ElasticLpStats plain;
    const auto ref = solve_elastic_lp(li, ints, off, 0.0, no_x, &plain);
    REQUIRE(ref.size() == ncols);
    CHECK(plain.solves == 1);
    CHECK_FALSE(plain.accepted_by_quality);

    const gtopt::test::config::ScopedEnv env {
        "GTOPT_TEST_FORCE_ELASTIC_UNCLEAR",
        "1",
    };
    ElasticLpStats strict;
    const auto again = solve_elastic_lp(li, ints, off, 0.0, no_x, &strict);
    CHECK(again.size() == ncols);
    CHECK_FALSE(strict.accepted_by_quality);
    if (strict.solves == 1) {
      MESSAGE("GTOPT_TEST_HOOKS compiled out (Release): hook skipped");
      continue;
    }
    CHECK(strict.solves == 2);  // tolerance off: the crossover re-solve

    ElasticLpStats st;
    const auto el = solve_elastic_lp(
        li, ints, off, 0.0, no_x, &st, dive_default_verify_accept_tol);
    REQUIRE(el.size() == ncols);
    if (st.accepted_by_quality) {
      CHECK(st.solves == 1);
    } else {
      // Only a backend that cannot measure its solution re-solves.
      CHECK(st.solves == 2);
      CHECK(solver != "highs");
    }
    for (const int j : ints) {
      const auto k = static_cast<std::size_t>(j);
      CHECK(el[k] == doctest::Approx(ref[k]).epsilon(1e-5));
    }
  }
}

TEST_CASE("solve_relaxation_lp: an unclear barrier is re-solved to a vertex")
// NOLINT
{
  // HiPO on a CEN 24 h unit commitment: optimal, but the postsolved duals
  // missed the tolerance.  The fallback ladder then ran a cold simplex
  // without presolve; the crossover comes first now, and leaves a basis.
  const auto flat = reserve_lp();
  SolverOptions opts;
  opts.algorithm = LPAlgo::barrier;
  opts.crossover = CrossoverMode::none;
  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    LinearInterface li(solver, flat);
    (void)li.relax_integers();
    REQUIRE(solve_relaxation_lp(li, opts).has_value());
    REQUIRE(li.is_optimal());
    const double obj = li.get_obj_value();
    if (solver == "highs") {
      CHECK_FALSE(li.get_basis().has_value());  // interior point
    }

    const gtopt::test::config::ScopedEnv env {
        "GTOPT_TEST_FORCE_ELASTIC_UNCLEAR",
        "1",
    };
    REQUIRE(solve_relaxation_lp(li, opts).has_value());
    REQUIRE(li.is_optimal());
    CHECK(li.get_obj_value() == doctest::Approx(obj).epsilon(1e-6));
#ifdef GTOPT_TEST_HOOKS
    if (solver == "highs") {
      CHECK(li.get_basis().has_value());  // vertex of the re-solve
    }
#endif

    // Other methods: one plain solve, whatever the hook says.
    SolverOptions dual;
    dual.algorithm = LPAlgo::dual;
    REQUIRE(solve_relaxation_lp(li, dual).has_value());
    CHECK(li.get_obj_value() == doctest::Approx(obj).epsilon(1e-6));
  }
}

TEST_CASE("MIP start: a stop request is never an infeasible verdict")
// NOLINT
{
  // A SIGTERM during the daily UC's fixed-integer LP was classified
  // "infeasible", and the pipeline ran the elastic repair, the sub-MIP, an
  // unverified fallback and a second dive before the MIP saw the stop.  A
  // stop request now ends every stage at once, with no start.
  ProcessControl::instance().reset_for_testing();
  const ScopeExit reset {[]
                         { ProcessControl::instance().reset_for_testing(); }};
  const auto flat = reserve_lp();
  const auto ints = int_cols_of(flat);
  const auto ncols = static_cast<std::size_t>(flat.ncols);
  const std::vector<double> off(ncols, 0.0);  // infeasible candidate
  const auto vopts = make_verify_lp_options(SolverOptions {}, MipStartDive {});

  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    {  // no stop: the infeasible candidate is classified infeasible
      REQUIRE_FALSE(mip_start_stop_requested());
      LinearInterface li(solver, flat);
      (void)li.relax_integers();
      const auto fx = solve_fixed_integer_lp(li, ints, off, vopts);
      CHECK_FALSE(fx.feasible);
      CHECK_FALSE(fx.interrupted);
    }
    {  // stop: the verify is interrupted, not infeasible
      LinearInterface li(solver, flat);
      (void)li.relax_integers();
      (void)ProcessControl::instance().request_stop(StopLevel::graceful,
                                                    "test");
      REQUIRE(mip_start_stop_requested());
      const auto fx = solve_fixed_integer_lp(li, ints, off, vopts);
      CHECK_FALSE(fx.feasible);
      CHECK(fx.interrupted);
      CHECK(fx.solution.empty());
      // Bounds restored after the interrupted verify.
      ProcessControl::instance().reset_for_testing();
      REQUIRE(li.resolve(SolverOptions {}).has_value());
      CHECK(li.is_optimal());
    }
    {  // stop before the verify: the dive returns no start
      LinearInterface li(solver, flat);
      (void)li.relax_integers();
      REQUIRE(li.resolve(SolverOptions {}).has_value());
      MipStartOptions opts;
      opts.enabled = true;
      opts.dive.propagate = false;  // the verify would need repair
      const SolverOptions sopts {};
      MipStartContext ctx {
          .li = li,
          .relax_opts = sopts,
          .int_cols = ints,
          .opts = opts,
          .commitments = {},
          .injections = {},
      };
      (void)ProcessControl::instance().request_stop(StopLevel::graceful,
                                                    "test");
      DiveSummary sm;
      const auto start = dive_mip_start(ctx, sm);
      CHECK_FALSE(start.has_value());
      CHECK(sm.interrupted);
      CHECK_FALSE(sm.verified);
      CHECK(sm.repair_rounds == 0);  // no elastic repair after the stop
      CHECK_FALSE(sm.sub_mip_time_limit.has_value());  // no sub-MIP
      ProcessControl::instance().reset_for_testing();
    }
    {  // stop before the pipeline: apply_mip_start injects nothing
      LinearInterface li(solver, flat);
      MipStartOptions opts;
      opts.enabled = true;
      // `on_infeasible = stop` (the default) must not turn the stop into
      // an error.
      (void)ProcessControl::instance().request_stop(StopLevel::graceful,
                                                    "test");
      const auto rep =
          apply_mip_start(li, SolverOptions {}, opts, {}, {}, &flat);
      REQUIRE(rep.has_value());
      CHECK(rep->interrupted);
      CHECK_FALSE(rep->injected);
      CHECK_FALSE(rep->start_verified);
      CHECK(rep->repair_rounds == 0);
      CHECK_FALSE(rep->guard_rerun);
      for (const int j : ints) {
        CHECK(li.is_integer(ColIndex {j}));  // integrality untouched
      }
      ProcessControl::instance().reset_for_testing();
    }
  }
}

TEST_CASE("dive MIP start: verified start under both elastic_crossover modes")
// NOLINT
{
  for (const bool ex : {false, true}) {
    CAPTURE(ex);
    MipStartOptions base;
    base.dive.propagate = false;
    base.dive.elastic_crossover = ex;
    check_family(reserve_lp(), {}, /*pure_integer_violation=*/false, base);
  }
}

TEST_CASE("dive MIP start: verified start under both verify_crossover modes")
// NOLINT
{
  // No propagation ⇒ the first verify is infeasible, the elastic repair
  // runs and a second verify accepts the repaired start, with the default
  // (no crossover) and the previous forced crossover alike.
  for (const bool vx : {false, true}) {
    CAPTURE(vx);
    MipStartOptions base;
    base.dive.propagate = false;
    base.dive.verify_crossover = vx;
    check_family(reserve_lp(), {}, /*pure_integer_violation=*/false, base);
  }
}

TEST_CASE("make_polish_lp_options: warm dual simplex from the basis")
// NOLINT
{
  SolverOptions relax;
  relax.algorithm = LPAlgo::barrier;
  relax.crossover = CrossoverMode::automatic;
  relax.force_barrier_crossover = true;
  relax.advanced_basis = false;
  relax.max_fallbacks = 2;
  relax.param_file = "cplex.prm";
  relax.threads = 3;
  const auto o = make_polish_lp_options(relax);
  CHECK(o.algorithm == LPAlgo::dual);
  CHECK(o.advanced_basis);
  CHECK(o.crossover == CrossoverMode::none);
  CHECK_FALSE(o.force_barrier_crossover);
  CHECK(o.max_fallbacks == 0);
  CHECK_FALSE(o.param_file.has_value());
  CHECK(o.threads == 3);  // the relaxation's threads are kept
}

TEST_CASE("make_polish_lp_options: every polish_algorithm")  // NOLINT
{
  SolverOptions relax;
  relax.algorithm = LPAlgo::barrier;
  relax.crossover = CrossoverMode::none;
  relax.force_barrier_crossover = false;
  relax.advanced_basis = false;
  relax.max_fallbacks = 2;
  relax.param_file = "cplex.prm";
  relax.threads = 7;

  SUBCASE("primal: warm simplex from the basis")
  {
    const auto o = make_polish_lp_options(relax, LPAlgo::primal);
    CHECK(o.algorithm == LPAlgo::primal);
    CHECK(o.advanced_basis);
    CHECK(o.crossover == CrossoverMode::none);
    CHECK_FALSE(o.force_barrier_crossover);
  }
  SUBCASE("barrier: cold, forced crossover, the relaxation's threads")
  {
    const auto o = make_polish_lp_options(relax, LPAlgo::barrier);
    CHECK(o.algorithm == LPAlgo::barrier);
    CHECK_FALSE(o.advanced_basis);
    CHECK(o.crossover == CrossoverMode::automatic);
    CHECK(o.force_barrier_crossover);
    CHECK(o.threads == 7);
    CHECK(o.max_fallbacks == 0);
    CHECK_FALSE(o.param_file.has_value());
  }
  SUBCASE("default: cold, backend choice")
  {
    const auto o = make_polish_lp_options(relax, LPAlgo::default_algo);
    CHECK(o.algorithm == LPAlgo::default_algo);
    CHECK_FALSE(o.advanced_basis);
    CHECK(o.max_fallbacks == 0);
  }
  CHECK(polish_uses_basis(LPAlgo::dual));
  CHECK(polish_uses_basis(LPAlgo::primal));
  CHECK_FALSE(polish_uses_basis(LPAlgo::barrier));
  CHECK_FALSE(polish_uses_basis(LPAlgo::default_algo));
}

TEST_CASE("dive MIP start: every polish_algorithm gives the same vertex")
// NOLINT
{
  const auto flat = reserve_lp();
  const auto solvers = dive_mip_solvers();
  if (solvers.empty()) {
    MESSAGE("no MIP solver available — skipping");
    return;
  }
  for (const auto& solver : solvers) {
    CAPTURE(solver);
    std::optional<double> ref;
    for (const auto algo :
         {
             LPAlgo::dual,
             LPAlgo::primal,
             LPAlgo::barrier,
             LPAlgo::default_algo,
         })
    {
      CAPTURE(enum_name(algo));
      LinearInterface li(solver, flat);
      MipStartOptions opts;
      opts.enabled = true;
      opts.dive.propagate = false;
      opts.dive.polish_vertex = true;
      opts.dive.polish_algorithm = algo;
      const auto rep =
          apply_mip_start(li, SolverOptions {}, opts, {}, {}, &flat);
      REQUIRE(rep.has_value());
      REQUIRE(rep->start_verified);
      CHECK(rep->injected);
      CHECK(rep->start_vertex);
      CHECK(rep->polish_seconds.has_value());
      REQUIRE(rep->start_obj.has_value());
      if (!ref) {
        ref = rep->start_obj;
      } else {
        CHECK(rep->start_obj.value_or(0.0)
              == doctest::Approx(ref.value_or(-1.0)).epsilon(1e-6));
      }
    }
  }
}

TEST_CASE("dive MIP start: polish_vertex injects the exact vertex")  // NOLINT
{
  // No propagation ⇒ the elastic repair runs; the verified barrier start is
  // then polished by a warm dual simplex into the optimal vertex of its
  // fixed-integer LP, and goes in with check_feasibility (accepted).
  const auto flat = reserve_lp();
  const auto ints = int_cols_of(flat);
  const auto solvers = dive_mip_solvers();
  if (solvers.empty()) {
    MESSAGE("no MIP solver available — skipping");
    return;
  }
  for (const auto& solver : solvers) {
    CAPTURE(solver);
    std::optional<double> barrier_obj;
    for (const bool polish : {false, true}) {
      CAPTURE(polish);
      LinearInterface li(solver, flat);
      MipStartOptions opts;
      opts.enabled = true;
      opts.dive.propagate = false;
      opts.dive.polish_vertex = polish;
      const auto rep =
          apply_mip_start(li, SolverOptions {}, opts, {}, {}, &flat);
      REQUIRE(rep.has_value());
      REQUIRE(rep->start_verified);
      CHECK(rep->injected);
      CHECK(rep->start_vertex == polish);
      CHECK(rep->polish_seconds.has_value() == polish);
      REQUIRE(rep->start_obj.has_value());
      if (!polish) {
        barrier_obj = rep->start_obj;
      } else {
        // Same fixed-integer LP, now solved to a vertex: same optimum.
        CHECK(rep->start_obj.value_or(0.0)
              == doctest::Approx(barrier_obj.value_or(-1.0)).epsilon(1e-6));
      }
      for (const int j : ints) {
        CHECK(li.is_integer(ColIndex {j}));
      }
      REQUIRE(li.resolve(SolverOptions {}).has_value());
      REQUIRE(li.is_optimal());
      CHECK(li.get_obj_value() <= rep->start_obj.value_or(0.0) + 1e-6);
    }
  }
}

TEST_CASE("dive MIP start: an explicit inject.effort wins over the vertex")
// NOLINT
{
  const auto flat = reserve_lp();
  const auto solvers = dive_mip_solvers();
  if (solvers.empty()) {
    MESSAGE("no MIP solver available — skipping");
    return;
  }
  for (const auto& solver : solvers) {
    CAPTURE(solver);
    LinearInterface li(solver, flat);
    MipStartOptions opts;
    opts.enabled = true;
    opts.dive.propagate = false;
    opts.dive.polish_vertex = true;
    opts.inject.effort = MipStartEffort::solve_fixed;
    const auto rep = apply_mip_start(li, SolverOptions {}, opts, {}, {}, &flat);
    REQUIRE(rep.has_value());
    CHECK(rep->start_vertex);
    CHECK(rep->injected);
    REQUIRE(li.resolve(SolverOptions {}).has_value());
    CHECK(li.is_optimal());
  }
}

TEST_CASE("dive MIP start: repair disabled injects an unverified start")
// NOLINT
{
  MipStartOptions base;
  base.dive.propagate = false;
  base.dive.repair_rounds = 0;
  // Zero elastic rounds ⇒ no trouble cells ⇒ no sub-MIP: the unverified
  // candidate is injected for backend repair.
  const auto flat = reserve_lp();
  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    LinearInterface li(solver, flat);
    MipStartOptions opts = base;
    opts.enabled = true;
    const auto rep = apply_mip_start(li, SolverOptions {}, opts, {}, {}, &flat);
    REQUIRE(rep.has_value());
    CHECK_FALSE(rep->start_verified);
    CHECK(rep->repair_rounds == 0);
    CHECK(rep->injected);
  }
}

TEST_CASE("dive MIP start: sub-MIP repair when elastic rounds run out")
// NOLINT
{
  // Without propagation the legacy rules extend the min-up run through the
  // outage (an `operational` u <= 0 row stays violated).  With no elastic
  // rounds, the bounded sub-MIP over the columns of the violated
  // pure-integer rows (+ short-row neighbours) must repair it.
  const auto m = min_up_outage_lp();
  const std::vector<CommitmentRunInfo> comm {m.info};
  MipStartOptions base;
  base.dive.propagate = false;
  base.dive.repair_rounds = 0;
  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    LinearInterface li(solver, m.flat);
    MipStartOptions opts = base;
    opts.enabled = true;
    const auto rep =
        apply_mip_start(li, SolverOptions {}, opts, comm, {}, &m.flat);
    REQUIRE(rep.has_value());
    CHECK(rep->start_verified);
    CHECK(rep->repair_rounds == 0);
    CHECK(rep->sub_mip_used);
  }

  SUBCASE("one elastic round: verified, by the round or by the sub-MIP")
  {
    // Which one depends on the elastic LP vertex the backend returns.
    base.dive.repair_rounds = 1;
    for (const auto& solver : dive_mip_solvers()) {
      CAPTURE(solver);
      LinearInterface li(solver, m.flat);
      MipStartOptions opts = base;
      opts.enabled = true;
      const auto rep =
          apply_mip_start(li, SolverOptions {}, opts, comm, {}, &m.flat);
      REQUIRE(rep.has_value());
      CHECK(rep->start_verified);
      CHECK(rep->repair_rounds == 1);
    }
  }
}

TEST_CASE("widen_free_cells: one short row further per call")  // NOLINT
{
  const auto flat = switching_chain_lp();
  const std::vector<char> is_int {0, 1, 1, 1, 1, 1};
  std::vector<char> free_mask {0, 1, 0, 0, 0, 0};  // x
  const std::vector<std::vector<char>> steps {
      {0, 1, 1, 0, 0, 0},
      {0, 1, 1, 1, 0, 0},
      {0, 1, 1, 1, 1, 0},
      {0, 1, 1, 1, 1, 1},
  };
  for (const auto& step : steps) {
    CHECK(widen_free_cells(flat, is_int, free_mask));
    CHECK(free_mask == step);
  }
  CHECK_FALSE(widen_free_cells(flat, is_int, free_mask));  // nothing left
  CHECK_FALSE(widen_free_cells(FlatLinearProblem {}, is_int, free_mask));
}

TEST_CASE("dive MIP start: a sub-MIP proven too small is widened")  // NOLINT
{
  // The elastic round moves x and y only; z violates a pure-integer row, w is
  // its neighbour, and t, one row further, stays fixed at 0 in the first
  // sub-MIP, which is infeasible.  The start needs all five to change.
  const auto flat = switching_chain_lp();
  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    LinearInterface li(solver, flat);
    MipStartOptions opts;
    opts.enabled = true;
    opts.dive.propagate = false;
    opts.dive.repair_rounds = 1;
    const auto rep = apply_mip_start(li, SolverOptions {}, opts, {}, {}, &flat);
    REQUIRE(rep.has_value());
    CHECK(rep->start_verified);
    CHECK(rep->sub_mip_used);
    CHECK(rep->sub_mip_widenings == 1);
    CHECK(rep->start_obj.value_or(-1.0) == doctest::Approx(1.2));
  }
}

TEST_CASE("dive MIP start: cells proven useless are held")  // NOLINT
{
  // Every elastic round moves a2, h1 and h2, which no integer choice can use;
  // the sub-MIP over them is infeasible.  Held, they leave unit b.
  const auto flat = split_option_lp();
  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    LinearInterface li(solver, flat);
    MipStartOptions opts;
    opts.enabled = true;
    const auto rep = apply_mip_start(li, SolverOptions {}, opts, {}, {}, &flat);
    REQUIRE(rep.has_value());
    CHECK(rep->start_verified);
    CHECK_FALSE(rep->sub_mip_used);
    CHECK(rep->held_cells == 3);
    CHECK(rep->start_obj.value_or(-1.0) == doctest::Approx(21.4));
  }
}

TEST_CASE("repair_sub_mip_time_limit scales with the relaxation")  // NOLINT
{
  // Unset: max(120 s, 4 x relaxation).  CEN PCP day 2026-11-09: relaxation
  // 127 s, sub-MIP root LP 98-119 s — the fixed 120 s limit ended the
  // sub-MIP before its root LP was solved, every time.
  CHECK(repair_sub_mip_time_limit(std::nullopt, 0.0)
        == doctest::Approx(kSubMipTimeLimitFloor));
  CHECK(repair_sub_mip_time_limit(std::nullopt, 10.0)
        == doctest::Approx(kSubMipTimeLimitFloor));
  CHECK(repair_sub_mip_time_limit(std::nullopt, 127.0)
        == doctest::Approx(kSubMipRelaxFactor * 127.0));
  CHECK(repair_sub_mip_time_limit(std::nullopt, 127.0) > 127.0);
  CHECK(repair_sub_mip_time_limit(std::nullopt,
                                  std::numeric_limits<double>::infinity())
        == doctest::Approx(kSubMipTimeLimitFloor));
  // An explicit dive.sub_mip_time_limit is the user's: kept as is.
  CHECK(repair_sub_mip_time_limit(30.0, 127.0) == doctest::Approx(30.0));
  CHECK(repair_sub_mip_time_limit(600.0, 1.0) == doctest::Approx(600.0));
}

TEST_CASE(  // NOLINT
    "dive MIP start: the repair sub-MIP gets a limit above its root LP time")
{
  // The min-up / outage UC ends in the repair sub-MIP (no propagation, no
  // elastic rounds).  A relaxation that took 50 s gives the sub-MIP 200 s,
  // not the fixed 120 s; an explicit limit is kept.
  const auto m = min_up_outage_lp();
  const std::vector<CommitmentRunInfo> comm {m.info};
  const auto ints = int_cols_of(m.flat);
  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    const auto run = [&](std::optional<double> configured, double relax_s)
    {
      LinearInterface li(solver, m.flat);
      (void)li.relax_integers();
      const SolverOptions sopts {};
      REQUIRE(li.resolve(sopts).has_value());
      REQUIRE(li.is_optimal());
      MipStartOptions opts;
      opts.enabled = true;
      opts.dive.propagate = false;
      opts.dive.repair_rounds = 0;
      opts.dive.sub_mip_time_limit = configured;
      MipStartContext ctx {
          .li = li,
          .relax_opts = sopts,
          .int_cols = ints,
          .opts = opts,
          .commitments = comm,
          .injections = {},
          .flat_lp = &m.flat,
          .relax_seconds = relax_s,
      };
      DiveSummary sm;
      const auto start = dive_mip_start(ctx, sm);
      REQUIRE(start.has_value());
      CHECK(sm.verified);
      CHECK(sm.sub_mip_used);
      return sm.sub_mip_time_limit;
    };
    CHECK(run(std::nullopt, 50.0).value_or(0.0) == doctest::Approx(200.0));
    CHECK(run(std::nullopt, 1.0).value_or(0.0)
          == doctest::Approx(kSubMipTimeLimitFloor));
    CHECK(run(30.0, 50.0).value_or(0.0) == doctest::Approx(30.0));

    // Through apply_mip_start: the relaxation is timed and reported.
    LinearInterface li(solver, m.flat);
    MipStartOptions opts;
    opts.enabled = true;
    opts.dive.propagate = false;
    opts.dive.repair_rounds = 0;
    const auto rep =
        apply_mip_start(li, SolverOptions {}, opts, comm, {}, &m.flat);
    REQUIRE(rep.has_value());
    CHECK(rep->relax_seconds >= 0.0);
    CHECK(rep->sub_mip_used);
    CHECK(rep->sub_mip_time_limit.value_or(0.0)
          == doctest::Approx(
              repair_sub_mip_time_limit(std::nullopt, rep->relax_seconds)));
  }
}

TEST_CASE("repair_elastic_lp_time_limit: own budget, capped by time_limit")
// NOLINT
{
  // Unset: max(120 s, 2 x relaxation), capped by the solve's time_limit.
  // CEN PCP week 05-17 (HiGHS): relaxation 1328 s, time_limit 14400 s; the
  // elastic LP inherited the whole 14400 s and stalled for 13073 s.
  CHECK(
      repair_elastic_lp_time_limit(std::nullopt, 1328.0, 14400.0).value_or(0.0)
      == doctest::Approx(kElasticRelaxFactor * 1328.0));
  CHECK(
      repair_elastic_lp_time_limit(std::nullopt, 1328.0, 14400.0).value_or(1e9)
      < 14400.0);
  CHECK(repair_elastic_lp_time_limit(std::nullopt, 10.0, 14400.0).value_or(0.0)
        == doctest::Approx(kElasticTimeLimitFloor));
  CHECK(repair_elastic_lp_time_limit(
            std::nullopt, std::numeric_limits<double>::infinity(), std::nullopt)
            .value_or(0.0)
        == doctest::Approx(kElasticTimeLimitFloor));
  // No solve time_limit: the own limit alone.
  CHECK(repair_elastic_lp_time_limit(std::nullopt, 100.0, std::nullopt)
            .value_or(0.0)
        == doctest::Approx(200.0));
  CHECK(repair_elastic_lp_time_limit(std::nullopt, 100.0, 0.0).value_or(0.0)
        == doctest::Approx(200.0));
  // Never above the solve's whole budget.
  CHECK(repair_elastic_lp_time_limit(std::nullopt, 1000.0, 600.0).value_or(0.0)
        == doctest::Approx(600.0));
  CHECK(repair_elastic_lp_time_limit(900.0, 1.0, 600.0).value_or(0.0)
        == doctest::Approx(600.0));
  // Explicit > 0: the user's value.
  CHECK(repair_elastic_lp_time_limit(30.0, 1328.0, 14400.0).value_or(0.0)
        == doctest::Approx(30.0));
  CHECK(repair_elastic_lp_time_limit(30.0, 1328.0, std::nullopt).value_or(0.0)
        == doctest::Approx(30.0));
  // Explicit <= 0: no own limit, the inherited time_limit (old behaviour).
  CHECK(repair_elastic_lp_time_limit(0.0, 1328.0, 14400.0).value_or(0.0)
        == doctest::Approx(14400.0));
  CHECK(repair_elastic_lp_time_limit(-1.0, 1328.0, 14400.0).value_or(0.0)
        == doctest::Approx(14400.0));
  CHECK_FALSE(
      repair_elastic_lp_time_limit(0.0, 1328.0, std::nullopt).has_value());
}

TEST_CASE(  // NOLINT
    "dive MIP start: the elastic LP runs under its own time limit")
{
  // Without propagation the reserve UC's candidate is infeasible, so the
  // dive runs elastic rounds; each one must get dive.elastic_time_limit's
  // budget, not the relaxation's whole time_limit.
  const auto flat = reserve_lp();
  const auto ints = int_cols_of(flat);
  for (const auto& solver : dive_mip_solvers()) {
    CAPTURE(solver);
    const auto run = [&](std::optional<double> configured,
                         std::optional<double> solve_tl,
                         double relax_s)
    {
      LinearInterface li(solver, flat);
      (void)li.relax_integers();
      SolverOptions sopts {};
      sopts.time_limit = solve_tl;
      REQUIRE(li.resolve(sopts).has_value());
      REQUIRE(li.is_optimal());
      MipStartOptions opts;
      opts.enabled = true;
      opts.dive.propagate = false;
      opts.dive.elastic_time_limit = configured;
      MipStartContext ctx {
          .li = li,
          .relax_opts = sopts,
          .int_cols = ints,
          .opts = opts,
          .commitments = {},
          .injections = {},
          .flat_lp = &flat,
          .relax_seconds = relax_s,
      };
      DiveSummary sm;
      const auto start = dive_mip_start(ctx, sm);
      REQUIRE(start.has_value());
      CHECK(sm.verified);
      REQUIRE(sm.repair_rounds >= 1);
      return sm.elastic_time_limit;
    };
    // Default: 2 x relaxation, below the solve's 14400 s.
    CHECK(run(std::nullopt, 14400.0, 300.0).value_or(0.0)
          == doctest::Approx(600.0));
    CHECK(run(std::nullopt, std::nullopt, 1.0).value_or(0.0)
          == doctest::Approx(kElasticTimeLimitFloor));
    // Explicit value; explicit 0 = the relaxation's time_limit.
    CHECK(run(45.0, 14400.0, 300.0).value_or(0.0) == doctest::Approx(45.0));
    CHECK(run(0.0, 14400.0, 300.0).value_or(0.0) == doctest::Approx(14400.0));
    CHECK_FALSE(run(0.0, std::nullopt, 300.0).has_value());
  }
}

TEST_CASE("dive MIP start: dive.enabled=false keeps the legacy generator")
// NOLINT
{
  MipStartOptions opts;
  opts.dive.enabled = false;
  CHECK(make_mip_start_generator(opts)->name() == "warmstart");
  opts.dive.enabled = true;
  CHECK(make_mip_start_generator(opts)->name() == "dive");
}

TEST_CASE("MipStartDive JSON round-trip and merge")  // NOLINT
{
  constexpr std::string_view json = R"({
    "enabled": true,
    "dive": {
      "enabled": true,
      "propagate": false,
      "verify": true,
      "repair_rounds": 5,
      "sub_mip": false,
      "sub_mip_time_limit": 30.0,
      "penalty": 250.0,
      "elastic_algorithm": "primal",
      "verify_crossover": true,
      "elastic_crossover": true,
      "polish_vertex": true,
      "polish_algorithm": "barrier",
      "elastic_time_limit": 90.0
    }
  })";
  auto opts = daw::json::from_json<MipStartOptions>(json);
  CHECK(opts.dive.enabled.value_or(false));
  CHECK_FALSE(opts.dive.propagate.value_or(true));
  CHECK(opts.dive.verify.value_or(false));
  CHECK(opts.dive.repair_rounds.value_or(0) == 5);
  CHECK_FALSE(opts.dive.sub_mip.value_or(true));
  CHECK(opts.dive.sub_mip_time_limit.value_or(0.0) == doctest::Approx(30.0));
  CHECK(opts.dive.penalty.value_or(0.0) == doctest::Approx(250.0));
  CHECK(opts.dive.elastic_algorithm.value_or(LPAlgo::barrier)
        == LPAlgo::primal);

  const auto back =
      daw::json::from_json<MipStartOptions>(daw::json::to_json(opts));
  CHECK(back.dive.repair_rounds.value_or(0) == 5);
  CHECK(back.dive.penalty.value_or(0.0) == doctest::Approx(250.0));
  CHECK(back.dive.elastic_algorithm.value_or(LPAlgo::barrier)
        == LPAlgo::primal);
  CHECK(opts.dive.polish_algorithm.value_or(LPAlgo::dual) == LPAlgo::barrier);
  CHECK(back.dive.polish_algorithm.value_or(LPAlgo::dual) == LPAlgo::barrier);
  CHECK(opts.dive.verify_crossover.value_or(false));
  CHECK(back.dive.verify_crossover.value_or(false));
  CHECK(opts.dive.elastic_crossover.value_or(false));
  CHECK(back.dive.elastic_crossover.value_or(false));
  CHECK(opts.dive.polish_vertex.value_or(false));
  CHECK(back.dive.polish_vertex.value_or(false));
  CHECK(opts.dive.elastic_time_limit.value_or(0.0) == doctest::Approx(90.0));
  CHECK(back.dive.elastic_time_limit.value_or(0.0) == doctest::Approx(90.0));

  MipStartOptions over;
  over.dive.repair_rounds = 1;
  over.dive.propagate = true;
  opts.merge(std::move(over));
  CHECK(opts.dive.repair_rounds.value_or(0) == 1);
  CHECK(opts.dive.propagate.value_or(false));
  CHECK(opts.dive.penalty.value_or(0.0) == doctest::Approx(250.0));
  // Unset in the overlay ⇒ the base value survives; set ⇒ it wins.
  CHECK(opts.dive.elastic_algorithm.value_or(LPAlgo::barrier)
        == LPAlgo::primal);
  MipStartOptions over2;
  over2.dive.elastic_algorithm = LPAlgo::dual;
  opts.merge(std::move(over2));
  CHECK(opts.dive.elastic_algorithm.value_or(LPAlgo::barrier) == LPAlgo::dual);
  CHECK(opts.dive.verify_crossover.value_or(false));  // base survives
  MipStartOptions over3;
  over3.dive.verify_crossover = false;
  opts.merge(std::move(over3));
  CHECK_FALSE(opts.dive.verify_crossover.value_or(true));
  CHECK(opts.dive.elastic_crossover.value_or(false));  // base survives
  CHECK(opts.dive.polish_vertex.value_or(false));  // base survives
  MipStartOptions over4;
  over4.dive.polish_vertex = false;
  opts.merge(std::move(over4));
  CHECK_FALSE(opts.dive.polish_vertex.value_or(true));
  // elastic_time_limit: the base survives an unset overlay, a set one wins.
  CHECK(opts.dive.elastic_time_limit.value_or(0.0) == doctest::Approx(90.0));
  MipStartOptions over5;
  over5.dive.elastic_time_limit = 0.0;
  opts.merge(std::move(over5));
  CHECK(opts.dive.elastic_time_limit.value_or(-1.0) == doctest::Approx(0.0));
}

TEST_CASE("MipStartDive JSON: unset elastic_algorithm stays unset")  // NOLINT
{
  const auto opts =
      daw::json::from_json<MipStartOptions>(R"({"dive": {"verify": true}})");
  CHECK_FALSE(opts.dive.elastic_algorithm.has_value());
  CHECK_FALSE(opts.dive.verify_crossover.has_value());
  CHECK_FALSE(opts.dive.elastic_crossover.has_value());
  const auto back =
      daw::json::from_json<MipStartOptions>(daw::json::to_json(opts));
  CHECK_FALSE(back.dive.elastic_algorithm.has_value());
  CHECK_FALSE(opts.dive.elastic_time_limit.has_value());
  CHECK_FALSE(back.dive.elastic_time_limit.has_value());
  CHECK_THROWS((void)daw::json::from_json<MipStartOptions>(
      R"({"dive": {"elastic_algorithm": "sifting"}})"));
}

namespace
{

/// One unit over `nt` blocks: u at [0, nt), v at [nt, 2nt), w at [2nt, 3nt).
CommitmentRunInfo unit_cols(int nt, double initial_status)
{
  CommitmentRunInfo u {.initial_status = initial_status};
  for (int t = 0; t < nt; ++t) {
    u.status_cols.push_back(t);
    u.startup_cols.push_back(nt + t);
    u.shutdown_cols.push_back((2 * nt) + t);
  }
  return u;
}

/// u[t] - u[t-1] == v[t] - w[t] at every block, u[-1] = initial status.
bool logic_holds(const CommitmentRunInfo& u, std::span<const double> x)
{
  double prev = u.initial_status;
  for (std::size_t t = 0; t < u.status_cols.size(); ++t) {
    const auto ut = x[static_cast<std::size_t>(u.status_cols[t])];
    const auto vt = x[static_cast<std::size_t>(u.startup_cols[t])];
    const auto wt = x[static_cast<std::size_t>(u.shutdown_cols[t])];
    if (std::abs((ut - prev) - (vt - wt)) > 1e-9 || vt + wt > 1.0 + 1e-9) {
      return false;
    }
    prev = ut;
  }
  return true;
}

}  // namespace

TEST_CASE(
    "unit_repair_targets: fractional ramp-down becomes one run")  // NOLINT
{
  // The CEN PCP week pattern: the elastic LP starts the unit at 15 % and
  // ramps it down by fractional shutdowns.  Per cell, ceil set u and w of
  // the same hours to 1; per unit, u = 1 1 1 0 0 with one start and one stop.
  constexpr std::size_t nt = 5;
  const std::vector units {unit_cols(static_cast<int>(nt), 0.0)};
  const std::vector<double> cand(3 * nt, 0.0);
  std::vector<double> el(3 * nt, 0.0);
  el[0] = 0.1497;  // u
  el[1] = 0.107;
  el[2] = 0.0493;
  el[nt + 0] = 0.1497;  // v
  el[(2 * nt) + 1] = 0.0427;  // w
  el[(2 * nt) + 2] = 0.0576;
  el[(2 * nt) + 3] = 0.0493;
  std::vector<double> target(cand);
  std::vector<double> priority(3 * nt, 0.0);
  std::vector<char> handled(3 * nt, 0);

  CHECK(unit_repair_targets(units, cand, el, target, priority, handled) == 1);
  const std::vector<double> want {
      1,
      1,
      1,
      0,
      0,  // u
      1,
      0,
      0,
      0,
      0,  // v
      0,
      0,
      0,
      1,
      0,  // w
  };
  for (std::size_t j = 0; j < want.size(); ++j) {
    CAPTURE(j);
    CHECK(target[j] == doctest::Approx(want[j]));
    CHECK(handled[j] == 1);
    CHECK(priority[j] == doctest::Approx(2.1497));
  }
  CHECK(logic_holds(units[0], target));
}

TEST_CASE("unit_repair_targets: a lowered status opens a gap")  // NOLINT
{
  constexpr std::size_t nt = 5;
  const std::vector units {unit_cols(static_cast<int>(nt), 1.0)};
  std::vector<double> cand(3 * nt, 0.0);
  for (std::size_t t = 0; t < nt; ++t) {
    cand[t] = 1.0;
  }
  auto el = cand;
  el[2] = 0.6;  // the elastic LP lowers u at block 2
  std::vector<double> target(cand);
  std::vector<double> priority(3 * nt, 0.0);
  std::vector<char> handled(3 * nt, 0);

  CHECK(unit_repair_targets(units, cand, el, target, priority, handled) == 1);
  CHECK(target[2] == doctest::Approx(0.0));
  CHECK(target[(2 * nt) + 2] == doctest::Approx(1.0));  // stop at 2
  CHECK(target[nt + 3] == doctest::Approx(1.0));  // restart at 3
  CHECK(target[nt + 0] == doctest::Approx(0.0));  // initially on: no start
  CHECK(logic_holds(units[0], target));
  CHECK(priority[0] == doctest::Approx(2.4));
}

TEST_CASE("unit_repair_targets: units left to the per-cell rounding")  // NOLINT
{
  constexpr std::size_t nt = 3;
  const std::vector units {unit_cols(static_cast<int>(nt), 0.0)};
  const std::vector<double> cand(3 * nt, 0.0);
  std::vector<double> target(cand);
  std::vector<double> priority(3 * nt, 0.0);
  std::vector<char> handled(3 * nt, 0);

  SUBCASE("no move")
  {
    CHECK(unit_repair_targets(units, cand, cand, target, priority, handled)
          == 0);
  }
  SUBCASE("only startup / shutdown move, u stays")
  {
    auto el = cand;
    el[nt + 1] = 0.3;
    el[(2 * nt) + 1] = 0.3;
    CHECK(unit_repair_targets(units, cand, el, target, priority, handled) == 0);
  }
  SUBCASE("move below the tolerance")
  {
    auto el = cand;
    el[1] = 1e-8;
    CHECK(unit_repair_targets(units, cand, el, target, priority, handled) == 0);
  }
  CHECK(std::ranges::all_of(handled, [](char h) { return h == 0; }));
  CHECK(target == cand);
}

TEST_CASE("unit_repair_targets: missing v / w and foreign columns")  // NOLINT
{
  // A unit without startup / shutdown columns (< 0) still gets its u
  // rounded; a second unit's out-of-range column is skipped, and cells of
  // other integers (index 3) are never touched.
  CommitmentRunInfo a {.initial_status = 0.0};
  a.status_cols = {0, 1, 2};
  a.startup_cols = {-1, -1, -1};
  a.shutdown_cols = {};  // shorter than status_cols: treated as absent
  CommitmentRunInfo b {.initial_status = 0.0};
  b.status_cols = {99};
  const std::vector units {a, b};
  const std::vector<double> cand {0.0, 0.0, 0.0, 0.0};
  const std::vector<double> el {0.0, 0.2, 0.0, 0.7};
  std::vector<double> target(cand);
  std::vector<double> priority(cand.size(), 0.0);
  std::vector<char> handled(cand.size(), 0);

  CHECK(unit_repair_targets(units, cand, el, target, priority, handled) == 1);
  CHECK(target[1] == doctest::Approx(1.0));
  CHECK(target[0] == doctest::Approx(0.0));
  CHECK(handled[0] == 1);
  CHECK(handled[3] == 0);
  CHECK(target[3] == doctest::Approx(0.0));
}

TEST_CASE("MipStartDive JSON: repair_by_unit round-trip and merge")  // NOLINT
{
  auto opts = daw::json::from_json<MipStartOptions>(
      R"({"dive": {"repair_by_unit": false}})");
  CHECK_FALSE(opts.dive.repair_by_unit.value_or(true));
  const auto back =
      daw::json::from_json<MipStartOptions>(daw::json::to_json(opts));
  CHECK_FALSE(back.dive.repair_by_unit.value_or(true));

  MipStartOptions unset;
  CHECK_FALSE(unset.dive.repair_by_unit.has_value());
  opts.merge(std::move(unset));
  CHECK_FALSE(opts.dive.repair_by_unit.value_or(true));

  MipStartOptions over;
  over.dive.repair_by_unit = true;
  opts.merge(std::move(over));
  CHECK(opts.dive.repair_by_unit.value_or(false));
}

TEST_CASE("repair_move_tol: resolve and per-cell target")  // NOLINT
{
  CHECK(resolve_repair_move_tol(std::nullopt)
        == doctest::Approx(k_default_repair_move_tol));
  CHECK(resolve_repair_move_tol(0.0)
        == doctest::Approx(k_default_repair_move_tol));
  CHECK(resolve_repair_move_tol(-1.0)
        == doctest::Approx(k_default_repair_move_tol));
  CHECK(resolve_repair_move_tol(std::numeric_limits<double>::quiet_NaN())
        == doctest::Approx(k_default_repair_move_tol));
  CHECK(resolve_repair_move_tol(1e-6) == doctest::Approx(1e-6));

  SUBCASE("barrier residual keeps the candidate")
  {
    // A cell the elastic LP keeps at 0 or 1, a few 1e-6 off (cuOpt week).
    CHECK(repair_cell_target(0.0, 4e-6, 1e-4) == doctest::Approx(0.0));
    CHECK(repair_cell_target(1.0, 1.0 - 9e-6, 1e-4) == doctest::Approx(1.0));
    CHECK(repair_cell_target(0.0, 1e-4, 1e-4) == doctest::Approx(0.0));
  }
  SUBCASE("the old 1e-6 threshold rounded the residual")
  {
    CHECK(repair_cell_target(0.0, 4e-6, 1e-6) == doctest::Approx(1.0));
    CHECK(repair_cell_target(1.0, 1.0 - 9e-6, 1e-6) == doctest::Approx(0.0));
  }
  SUBCASE("real moves are rounded away from the candidate")
  {
    CHECK(repair_cell_target(0.0, 0.018, 1e-4) == doctest::Approx(1.0));
    CHECK(repair_cell_target(1.0, 0.85, 1e-4) == doctest::Approx(0.0));
    CHECK(repair_cell_target(2.0, 3.4, 1e-4) == doctest::Approx(4.0));
    CHECK(repair_cell_target(3.0, 1.2, 1e-4) == doctest::Approx(1.0));
    // An integer reached exactly is not overshot.
    CHECK(repair_cell_target(0.0, 1.0, 1e-4) == doctest::Approx(1.0));
  }
}

TEST_CASE("unit_repair_targets: residual below move_tol is no move")  // NOLINT
{
  // One unit, four hours, candidate off-off-on-on.  The elastic LP keeps
  // it (residual 5e-6 on every cell): with move_tol 1e-4 nothing is
  // rounded; with the old 1e-6 the unit is rewritten.
  const std::vector units {unit_cols(4, 0.0)};
  const std::vector<double> cand {0, 0, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0};
  std::vector<double> el(cand.size());
  for (std::size_t j = 0; j < cand.size(); ++j) {
    el[j] = (cand[j] > 0.5) ? cand[j] - 5e-6 : cand[j] + 5e-6;
  }
  std::vector<double> target(cand.size(), -1.0);
  std::vector<double> priority(cand.size(), 0.0);
  std::vector<char> handled(cand.size(), 0);
  CHECK(unit_repair_targets(units, cand, el, target, priority, handled, 1e-4)
        == 0);
  CHECK(std::ranges::count(handled, 1) == 0);

  std::ranges::fill(handled, 0);
  CHECK(unit_repair_targets(units, cand, el, target, priority, handled, 1e-6)
        == 1);

  SUBCASE("a real move above move_tol is still rounded")
  {
    auto el2 = el;
    el2[1] = 0.15;  // hour 1 raised: the unit starts one hour earlier
    std::ranges::fill(handled, 0);
    CHECK(unit_repair_targets(units, cand, el2, target, priority, handled, 1e-4)
          == 1);
    CHECK(target[0] == doctest::Approx(0.0));
    CHECK(target[1] == doctest::Approx(1.0));
    CHECK(target[2] == doctest::Approx(1.0));
    CHECK(target[3] == doctest::Approx(1.0));
    CHECK(target[5] == doctest::Approx(1.0));  // startup moves to hour 1
    CHECK(target[6] == doctest::Approx(0.0));
  }
}

TEST_CASE("MipStartDive JSON: repair_move_tol round-trip and merge")  // NOLINT
{
  auto opts = daw::json::from_json<MipStartOptions>(
      R"({"dive": {"repair_move_tol": 1e-6}})");
  CHECK(opts.dive.repair_move_tol.value_or(-1.0) == doctest::Approx(1e-6));
  const auto back =
      daw::json::from_json<MipStartOptions>(daw::json::to_json(opts));
  CHECK(back.dive.repair_move_tol.value_or(-1.0) == doctest::Approx(1e-6));

  MipStartOptions unset;
  CHECK_FALSE(unset.dive.repair_move_tol.has_value());
  opts.merge(std::move(unset));
  CHECK(opts.dive.repair_move_tol.value_or(-1.0) == doctest::Approx(1e-6));

  MipStartOptions over;
  over.dive.repair_move_tol = 1e-3;
  opts.merge(std::move(over));
  CHECK(opts.dive.repair_move_tol.value_or(-1.0) == doctest::Approx(1e-3));
}
