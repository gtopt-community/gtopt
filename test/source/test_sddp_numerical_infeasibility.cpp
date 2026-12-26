// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_numerical_infeasibility.cpp
 * @brief     The elastic filter repairs numerical infeasibilities in the
 *            SDDP forward pass and in the backward apertures
 *            (NUMERICAL_ACCEPT)
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Owner design (2026-12-18): a numerical infeasibility goes through the
 * same machinery as a real one.  When the solver declares a forward phase
 * or an aperture infeasible, the elastic repair V tells the two apart: a
 * repair V_unit within the floor max(c·eps·|rhs|, k·feasible_eps)
 * (`elastic_tolerance_gap`; c = forward_roundoff_factor, k =
 * forward_tolerance_factor) means the LP is feasible to tolerance.  The
 * real-cost elastic solve (`elastic_accept_solve`) is then the LP's
 * solution: installed on the forward phase, the value cut of the
 * aperture.  No feasibility cut, no backtrack, no re-solve.
 *
 * Unit level (LP `vfin = y + f − g`, g ≥ 30 at cost 1, vfin ≥ B + 50 at
 * value −0.5, y pinned at the trial; feasible iff y + f ≥ B + 80, then
 * Q(y) = 45 − 0.5·(y + f)):
 *  1. `install_solution` is served by every getter and dropped by a
 *     mutation and by the next solve.
 *  2. a feasible LP's real-cost clone installs exactly its own solution
 *     (objective, primal, duals, the fixed state's reduced cost), also
 *     with scale_objective = 1000 and a state col_scale of 10.
 *  3. a numerically infeasible LP is taken at its true cost.
 *  4. the floor: V at 0.5×floor accepted, at 2×floor not; the roundoff
 *     term dominates at |rhs| ≈ 1e6; c = k = 0 turns the accept off.
 *  5. apertures: a numerically infeasible aperture gets no fcut (even a
 *     non-null one) and is valued at its clean cost; the expected cut
 *     equals the all-clean one at the trial; 2×floor → a real fcut;
 *     roundoff at |rhs| ≈ 1e6; c = k = 0 → the fcut path.
 *
 * SDDP level (3-phase reservoir, `set_forward_infeasibility_injector`
 * flags a feasible phase infeasible as a numerically unlucky solver
 * would):
 *  6. one numerical infeasibility: no fcut, no backtrack, the same
 *     bounds / phase costs / states as the clean run, counted once;
 *     also with scale_objective = 1000 and a reservoir energy scale 10.
 *  7. repeated on every iteration and phase: forward_max_attempts =
 *     number of phases is never exhausted, never a scene infeasible.
 *  8. c = k = 0: the old path, no crash, nothing counted.
 *  9. truly infeasible (forced-infeasibility fixture): a real fcut and a
 *     backtrack; a floor raised above its V accepts it (the floor is
 *     the only criterion).
 * 10. a state worth more than its slack price (internal #1252): the
 *     repair of `forward_accept_elastic` has the size of the shortfall,
 *     small or large; a forward numerical accept with two plain
 *     reservoirs gives the clean run; the aperture value cut, which has
 *     no such limit, stays valid.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/basis.hpp>
#include <gtopt/benders_cut.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_elastic_accept.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>

#include "require_value.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace numinf_test
{
namespace
{

constexpr ColIndex ni_source {99};  ///< x on phase s-1
constexpr ColIndex ni_alpha {98};  ///< α of phase s-1

/// The LP of the file header.  @p base shifts every volume (|rhs| of the
/// cut grows with it), @p y_scale is the state's col_scale and
/// @p scale_obj the LP's scale_objective.
struct AcceptLp
{
  LinearInterface li {};
  ColIndex y {unknown_index};
  ColIndex f {unknown_index};
  ColIndex g {unknown_index};
  ColIndex vfin {unknown_index};
  RowIndex balance {unknown_index};
  double base {0.0};
  double inflow {0.0};
  double trial {0.0};
  std::vector<StateVarLink> links {};

  AcceptLp(double base_v,
           double inflow_v,
           double trial_v,
           double y_scale = 1.0,
           double scale_obj = 1.0)
      : base(base_v)
      , inflow(inflow_v)
      , trial(trial_v)
  {
    LinearProblem lp;
    y = lp.add_col({
        .lowb = 0.0,
        .uppb = base + 200.0,
        .scale = y_scale,
    });
    f = lp.add_col({
        .lowb = inflow,
        .uppb = inflow,
    });
    g = lp.add_col({
        .lowb = 30.0,
        .uppb = base + 1000.0,
        .cost = 1.0,
    });
    vfin = lp.add_col({
        .lowb = base + 50.0,
        .uppb = base + 2000.0,
        .cost = -0.5,
    });
    SparseRow bal;  // vfin − y − f + g = 0
    bal[vfin] = 1.0;
    bal[y] = -1.0;
    bal[f] = -1.0;
    bal[g] = 1.0;
    bal.lowb = 0.0;
    bal.uppb = 0.0;
    balance = lp.add_row(std::move(bal));
    LpMatrixOptions opts;
    opts.scale_objective = scale_obj;
    li.load_flat(lp.flatten(opts));
    // Solve once at a feasible state (backend warm), then pin the trial.
    li.set_col(y, base + 150.0);
    REQUIRE(li.initial_solve().has_value());
    REQUIRE(li.is_optimal());
    li.set_col(y, trial);
    links = {
        {
            .source_col = ni_source,
            .dependent_col = y,
            .target_phase_index = PhaseIndex {1},
            .trial_value = trial / li.get_col_scale(y),
            .source_low = 0.0,
            .source_upp = base + 200.0,
        },
    };
  }

  /// Clean cost-to-go at physical state @p x (feasible states only).
  [[nodiscard]] double clean_cost(double x) const
  {
    return 45.0 - (0.5 * (x + inflow));
  }
};

/// Implied α bound of an optimality cut α − g·x ≥ r at state x.
[[nodiscard]] double implied_alpha(const SparseRow& cut, double x)
{
  return cut.lowb - (cut.get_coeff(ni_source) * x);
}

/// V_unit of the Phase-1 repair of @p fx (unit-cut units).
[[nodiscard]] double phase1_v_unit(AcceptLp& fx, const SolverOptions& opts)
{
  auto elastic_opt = elastic_filter_solve(fx.li, fx.links, 1.0, opts);
  auto& elastic = test_support::require_value(elastic_opt);
  REQUIRE(elastic.solved);
  return elastic_tolerance_gap(elastic, fx.links, 0.0, 0.0, 1.0).v_unit;
}

/// V_unit of the aperture builder's own Phase-1 repair of @p fx (read
/// from `ApertureFcutRelaxOut::tolerance_gap`; no α column, so the
/// accept branch cannot run).
[[nodiscard]] double aperture_v_unit(AcceptLp& fx, const SolverOptions& opts)
{
  ApertureFcutRelaxOut out;
  std::ignore = try_build_aperture_feasibility_cut(fx.li,
                                                   fx.links,
                                                   1.0,
                                                   opts,
                                                   1e-12,
                                                   ApertureFcutRelax {
                                                       .tolerance_factor = 1.0,
                                                       .feasible_eps = 1.0,
                                                   },
                                                   &out);
  return out.tolerance_gap.v_unit;
}

}  // namespace
}  // namespace numinf_test

// ─── 1. install_solution ────────────────────────────────────────────────

TEST_CASE(  // NOLINT
    "install_solution - served by every getter, dropped by a mutation and "
    "by the next solve")
{
  namespace t = numinf_test;
  t::AcceptLp fx {0.0, 60.0, 40.0};
  REQUIRE(fx.li.resolve().has_value());
  REQUIRE(fx.li.is_optimal());
  const auto sol_s = fx.li.get_col_sol_raw();
  const std::vector<double> sol(sol_s.begin(), sol_s.end());
  const auto rc_s = fx.li.get_col_cost_raw();
  const std::vector<double> rc(rc_s.begin(), rc_s.end());
  const auto dual_s = fx.li.get_row_dual_raw();
  const std::vector<double> dual(dual_s.begin(), dual_s.end());
  const double obj_raw = fx.li.get_obj_value_raw();
  const double obj = fx.li.get_obj_value();
  CHECK(obj == doctest::Approx(fx.clean_cost(40.0)));

  // Size mismatch / non-finite: nothing installed.
  CHECK_FALSE(
      fx.li.install_solution(std::span(sol).first(1), rc, dual, obj_raw));
  CHECK_FALSE(fx.li.install_solution(
      sol, rc, dual, std::numeric_limits<double>::quiet_NaN()));
  CHECK_FALSE(fx.li.solution_installed());

  // A mutation drops the backend's optimum; the installed solution is
  // then the LP's solution for every reader.
  fx.li.set_col(fx.y, 40.0);
  REQUIRE(fx.li.install_solution(sol, rc, dual, obj_raw));
  CHECK(fx.li.solution_installed());
  CHECK(fx.li.is_optimal());
  CHECK(fx.li.get_status() == 0);
  CHECK(fx.li.get_obj_value() == doctest::Approx(obj));
  CHECK(fx.li.get_col_sol()[fx.y] == doctest::Approx(40.0));
  CHECK(fx.li.get_col_sol()[fx.vfin] == doctest::Approx(70.0));
  CHECK(fx.li.get_col_cost_raw()[fx.y] == doctest::Approx(rc[fx.y]));
  CHECK(fx.li.get_row_dual_raw()[fx.balance]
        == doctest::Approx(dual[fx.balance]));

  // A structural mutation invalidates it.
  fx.li.set_col(fx.y, 40.0);
  CHECK_FALSE(fx.li.solution_installed());

  // The next solve drops it too and serves its own solution.
  REQUIRE(fx.li.install_solution(sol, rc, dual, obj_raw + 1.0));
  REQUIRE(fx.li.resolve().has_value());
  CHECK_FALSE(fx.li.solution_installed());
  CHECK(fx.li.get_obj_value() == doctest::Approx(obj));
}

// ─── 2. elastic accept of a feasible LP ─────────────────────────────────

TEST_CASE(  // NOLINT
    "elastic accept - a feasible LP's real-cost clone installs exactly its "
    "own solution")
{
  namespace t = numinf_test;
  struct Units
  {
    double y_scale;
    double scale_obj;
  };
  for (const auto& u :
       {
           Units {.y_scale = 1.0, .scale_obj = 1.0},
           Units {.y_scale = 10.0, .scale_obj = 1000.0},
       })
  {
    CAPTURE(u.y_scale);
    CAPTURE(u.scale_obj);
    // Interior trial: y + f = 100 > 80, unique primal and duals.
    t::AcceptLp fx {0.0, 60.0, 40.0, u.y_scale, u.scale_obj};
    REQUIRE(fx.li.resolve().has_value());
    REQUIRE(fx.li.is_optimal());
    const double obj = fx.li.get_obj_value();
    const double rc_y = fx.li.get_col_cost()[fx.y];
    const double dual_bal = fx.li.get_row_dual()[fx.balance];
    const double vfin = fx.li.get_col_sol()[fx.vfin];
    CHECK(obj == doctest::Approx(fx.clean_cost(40.0)));
    // ∂Q/∂y = −0.5 per physical unit, × scale_objective⁻¹ folded in the
    // physical view: the state price is −0.5 $ per unit.
    CHECK(rc_y == doctest::Approx(-0.5));

    auto accepted_opt =
        elastic_accept_solve(fx.li, fx.links, 1.0, SolverOptions {});
    auto& accepted = test_support::require_value(accepted_opt);
    CHECK(accepted.max_move == doctest::Approx(0.0));
    CHECK(accepted.repair_cost == doctest::Approx(0.0));
    CHECK(accepted.value == doctest::Approx(obj));

    REQUIRE(install_elastic_accept_solution(fx.li, fx.links, accepted));
    CHECK(fx.li.solution_installed());
    CHECK(fx.li.get_obj_value() == doctest::Approx(obj));
    CHECK(fx.li.get_col_sol()[fx.y] == doctest::Approx(40.0));
    CHECK(fx.li.get_col_sol()[fx.vfin] == doctest::Approx(vfin));
    // The fixed state column carries the fixing row's dual: its price.
    CHECK(fx.li.get_col_cost()[fx.y] == doctest::Approx(rc_y));
    CHECK(fx.li.get_row_dual()[fx.balance] == doctest::Approx(dual_bal));
  }
}

TEST_CASE(  // NOLINT
    "elastic accept - the clone's vertex basis projects onto a basis of "
    "the LP, optimal when the LP is feasible")
{
  namespace t = numinf_test;
  // Interior trial (feasible LP) and a numerically infeasible one.
  for (const double inflow : {60.0, 40.0 - 1e-9}) {
    CAPTURE(inflow);
    t::AcceptLp fx {0.0, inflow, 40.0};
    auto accepted_opt =
        elastic_accept_solve(fx.li, fx.links, 1.0, SolverOptions {});
    auto& accepted = test_support::require_value(accepted_opt);
    const double value = accepted.value;
    const auto projected = elastic_accept_basis(fx.li, fx.links, accepted);
    const auto ncols = static_cast<std::size_t>(fx.li.get_numcols());
    const auto nrows = static_cast<std::size_t>(fx.li.get_numrows());
    if (!accepted.elastic.clone.get_basis().has_value()) {
      // Only a backend without basis access projects nothing.
      CHECK_FALSE(projected.has_value());
      continue;
    }
    REQUIRE(projected.has_value());
    const Basis& basis = projected.value_or(Basis {});
    REQUIRE(basis.num_cols() == ncols);
    REQUIRE(basis.num_rows() == nrows);
    // Square: one basic variable per LP row.
    const auto n_basic =
        std::ranges::count(basis.col_status, BasisStatus::basic)
        + std::ranges::count(basis.row_status, BasisStatus::basic);
    CHECK(std::cmp_equal(n_basic, nrows));
    // The backend takes it as a basis of the LP.
    REQUIRE(fx.li.set_basis(basis));
    if (inflow < 40.0) {
      continue;  // the LP itself is (numerically) infeasible
    }
    // Seeded on the feasible LP it is optimal as is: the warm dual
    // simplex keeps it and returns the clone's value.
    REQUIRE(fx.li
                .resolve(SolverOptions {
                    .algorithm = LPAlgo::dual,
                    .presolve = false,
                    .advanced_basis = true,
                })
                .has_value());
    REQUIRE(fx.li.is_optimal());
    CHECK(fx.li.get_obj_value() == doctest::Approx(value));
    const auto after = fx.li.get_basis();
    REQUIRE(after.has_value());
    const auto basic_set = [](const Basis& b)
    {
      std::vector<bool> v;
      v.reserve(b.num_cols() + b.num_rows());
      for (const auto s : b.col_status) {
        v.push_back(s == BasisStatus::basic);
      }
      for (const auto s : b.row_status) {
        v.push_back(s == BasisStatus::basic);
      }
      return v;
    };
    CHECK(basic_set(after.value_or(Basis {})) == basic_set(basis));
  }
}

// ─── 3. numerically infeasible LP ───────────────────────────────────────

TEST_CASE(  // NOLINT
    "elastic accept - a numerically infeasible LP is taken at its true "
    "cost")
{
  namespace t = numinf_test;
  constexpr double delta = 1e-9;  // y + f = 80 − δ
  for (const double scale_obj : {1.0, 1000.0}) {
    CAPTURE(scale_obj);
    t::AcceptLp fx {0.0, 40.0 - delta, 40.0, 1.0, scale_obj};
    auto elastic_opt =
        elastic_filter_solve(fx.li, fx.links, 1.0, SolverOptions {});
    auto& elastic = test_support::require_value(elastic_opt);
    REQUIRE(elastic.solved);
    const auto gap = elastic_tolerance_gap(elastic, fx.links, 1e3, 10.0, 1e-6);
    CHECK(gap.within);

    auto accepted_opt =
        elastic_accept_solve(fx.li, fx.links, 1.0, SolverOptions {});
    auto& accepted = test_support::require_value(accepted_opt);
    CHECK(accepted.max_move <= 1e-6);
    REQUIRE(install_elastic_accept_solution(fx.li, fx.links, accepted));
    // The clean cost at the boundary state y + f = 80.
    CHECK(fx.li.get_obj_value()
          == doctest::Approx(fx.clean_cost(40.0 + delta)).epsilon(1e-6));
    CHECK(fx.li.get_col_sol()[fx.y] == doctest::Approx(40.0));
    CHECK(fx.li.get_col_sol()[fx.g] == doctest::Approx(30.0));
  }
  // A real infeasibility (δ = 1) is far above the floor.
  t::AcceptLp real {0.0, 39.0, 40.0};
  auto elastic_opt =
      elastic_filter_solve(real.li, real.links, 1.0, SolverOptions {});
  auto& elastic = test_support::require_value(elastic_opt);
  REQUIRE(elastic.solved);
  CHECK_FALSE(
      elastic_tolerance_gap(elastic, real.links, 1e3, 10.0, 1e-6).within);
}

// ─── 4. the floor ───────────────────────────────────────────────────────

TEST_CASE(  // NOLINT
    "numerical accept floor - 0.5x floor accepted, 2x floor rejected, "
    "roundoff dominates at |rhs| 1e6, c = k = 0 off")
{
  namespace t = numinf_test;
  const SolverOptions tight {
      .feasible_eps = 1e-9,
  };
  SUBCASE("solver-tolerance term k: V at 0.5x and 2x the floor")
  {
    t::AcceptLp fx {0.0, 40.0 - 1e-4, 40.0};
    const double v = t::phase1_v_unit(fx, tight);
    REQUIRE(v > 0.0);
    auto elastic_opt = elastic_filter_solve(fx.li, fx.links, 1.0, tight);
    auto& elastic = test_support::require_value(elastic_opt);
    REQUIRE(elastic.solved);
    // floor = k·feasible_eps with feasible_eps = V: k = 2 → V = 0.5 floor.
    const auto below = elastic_tolerance_gap(elastic, fx.links, 0.0, 2.0, v);
    CHECK(below.floor == doctest::Approx(2.0 * v));
    CHECK(below.within);
    const auto above = elastic_tolerance_gap(elastic, fx.links, 0.0, 0.5, v);
    CHECK(above.floor == doctest::Approx(0.5 * v));
    CHECK_FALSE(above.within);
  }
  SUBCASE("roundoff term c dominates at |rhs| ~ 1e6")
  {
    constexpr double base = 1e6;
    constexpr double delta = 1e-7;
    t::AcceptLp big {base, 40.0 - delta, base + 40.0};
    auto big_opt = elastic_filter_solve(big.li, big.links, 1.0, tight);
    auto& big_el = test_support::require_value(big_opt);
    REQUIRE(big_el.solved);
    const auto big_gap =
        elastic_tolerance_gap(big_el, big.links, 1e3, 0.0, 1e-9);
    CHECK(big_gap.rhs_abs > 0.5 * base);
    CHECK(big_gap.floor
          == doctest::Approx(1e3 * std::numeric_limits<double>::epsilon()
                             * big_gap.rhs_abs));
    CHECK(big_gap.within);
    // The same δ at |rhs| ~ 40: c·eps·|rhs| ~ 1e-11 < V.
    t::AcceptLp small {0.0, 40.0 - delta, 40.0};
    auto small_opt = elastic_filter_solve(small.li, small.links, 1.0, tight);
    auto& small_el = test_support::require_value(small_opt);
    REQUIRE(small_el.solved);
    CHECK_FALSE(
        elastic_tolerance_gap(small_el, small.links, 1e3, 0.0, 1e-9).within);
  }
  SUBCASE("c = k = 0 turns the accept off")
  {
    t::AcceptLp fx {0.0, 40.0 - 1e-12, 40.0};
    auto elastic_opt =
        elastic_filter_solve(fx.li, fx.links, 1.0, SolverOptions {});
    auto& elastic = test_support::require_value(elastic_opt);
    REQUIRE(elastic.solved);
    const auto off = elastic_tolerance_gap(elastic, fx.links, 0.0, 0.0, 1e-6);
    CHECK(off.floor == doctest::Approx(0.0));
    CHECK_FALSE(off.within);
  }
}

// ─── 4b. a state worth more than its slack price (internal #1252) ──────

TEST_CASE(  // NOLINT
    "elastic accept - a state worth more than its slack price moves by the "
    "shortfall only")
{
  namespace t = numinf_test;
  // One more unit of y is worth 0.5 in the objective and its slack costs
  // 0.1: with the objective in the clone and no limit, y goes to the top
  // of its box (160 above the trial) for any shortfall.
  constexpr double price = 0.1;
  for (const double shortfall : {1e-4, 30.0}) {
    for (const double y_scale : {1.0, 10.0}) {
      for (const double scale_obj : {1.0, 1000.0}) {
        CAPTURE(shortfall);
        CAPTURE(y_scale);
        CAPTURE(scale_obj);
        t::AcceptLp fx {0.0, 40.0 - shortfall, 40.0, y_scale, scale_obj};
        const double tol = 1e-5 * y_scale;
        const auto repair =
            elastic_accept_repair(fx.li, fx.links, price, SolverOptions {});
        REQUIRE(repair.has_value());
        const auto rep = repair.value_or(ElasticAcceptRepair {});
        CHECK(rep.n_moved == 1);
        CHECK(rep.moved_phys >= shortfall - tol);
        CHECK(rep.moved_phys <= shortfall + tol);
        CHECK(rep.penalty <= price * (shortfall + tol));
        REQUIRE(rep.values.size() == 1);
        // Without a state variable the trial is the fixture's own value (LP
        // units), so compare the move from it.
        CHECK(rep.values.front() - link_trial_value(fx.links.front())
              == doctest::Approx(shortfall));
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "aperture value cut - valid when the clone moves a state further than "
    "the repair needs")
{
  namespace t = numinf_test;
  for (const double shortfall : {1e-6, 30.0}) {
    CAPTURE(shortfall);
    t::AcceptLp fx {0.0, 40.0 - shortfall, 40.0};
    const auto cut_opt = build_aperture_elastic_value_cut(
        fx.li, fx.links, t::ni_alpha, 0.1, SolverOptions {}, 1e-12);
    REQUIRE(cut_opt.has_value());
    const SparseRow cut = cut_opt.value_or(SparseRow {});
    // An under-estimate at every feasible state, never above the cost.
    for (const double x : {40.0 + shortfall, 100.0, 150.0, 200.0}) {
      CAPTURE(x);
      CHECK(t::implied_alpha(cut, x) <= fx.clean_cost(x) + 1e-6);
    }
  }
}

// ─── 5. apertures ───────────────────────────────────────────────────────

TEST_CASE(  // NOLINT
    "aperture numerical accept - no fcut, valued at the clean cost, the "
    "expected cut equals the all-clean one")
{
  namespace t = numinf_test;
  constexpr double delta = 1e-10;
  for (const double scale_obj : {1.0, 1000.0}) {
    CAPTURE(scale_obj);
    // a2: y + f = 80 − δ at the trial y = 40 (numerically infeasible).
    t::AcceptLp a2 {0.0, 40.0 - delta, 40.0, 1.0, scale_obj};
    ApertureFcutRelaxOut out;
    const auto built =
        try_build_aperture_feasibility_cut(a2.li,
                                           a2.links,
                                           1.0,
                                           SolverOptions {},
                                           1e-12,
                                           ApertureFcutRelax {
                                               .alpha_col = t::ni_alpha,
                                               .roundoff_factor = 1e3,
                                               .tolerance_factor = 10.0,
                                               .feasible_eps = 1e-6,
                                           },
                                           &out);
    REQUIRE_FALSE(built.has_value());  // no feasibility cut
    CHECK(built.error() == ApertureFcutFailure::numerical_accept);
    CHECK(out.numerically_feasible);
    CHECK(out.tolerance_gap.within);
    CHECK(out.tolerance_gap.v_unit <= out.tolerance_gap.floor);
    REQUIRE(out.null_value_cut.has_value());
    const SparseRow cut2 = out.null_value_cut.value_or(SparseRow {});
    CHECK(cut2.get_coeff(t::ni_alpha) == doctest::Approx(1.0));
    // Valued at the clean cost of the aperture at the trial.
    const double q2 = a2.clean_cost(40.0 + delta);
    CHECK(t::implied_alpha(cut2, 40.0) == doctest::Approx(q2).epsilon(1e-6));
    // Valid at every feasible state (x ≥ 40 + δ).
    for (const double x : {41.0, 100.0, 200.0}) {
      CAPTURE(x);
      CHECK(t::implied_alpha(cut2, x) <= a2.clean_cost(x) + 1e-6);
    }

    // a1: a clean aperture (y + f = 100), its optimality cut from its own
    // solve: α ≥ Q1 + rc·(x − x̂).
    t::AcceptLp a1 {0.0, 60.0, 40.0, 1.0, scale_obj};
    REQUIRE(a1.li.resolve().has_value());
    REQUIRE(a1.li.is_optimal());
    const double q1 = a1.li.get_obj_value();
    CHECK(q1 == doctest::Approx(a1.clean_cost(40.0)));

    // Expected cut at the trial, both apertures at 1/2: the numerically
    // infeasible aperture enters at its clean cost, so the expectation
    // equals the all-clean one.
    const double expected = (0.5 * q1) + (0.5 * t::implied_alpha(cut2, 40.0));
    const double all_clean = (0.5 * q1) + (0.5 * q2);
    CHECK(expected == doctest::Approx(all_clean).epsilon(1e-6));
  }
}

TEST_CASE(  // NOLINT
    "aperture numerical accept - floor boundary, roundoff at |rhs| 1e6, "
    "c = k = 0 off")
{
  namespace t = numinf_test;
  const SolverOptions tight {
      .feasible_eps = 1e-9,
  };
  // δ = 1e-4: the fcut is NOT null (separation 1e-4 > eps 1e-12), so a
  // NUMERICAL_ACCEPT here is the floor's decision, not a null cut.
  constexpr double delta = 1e-4;
  const auto build = [&](t::AcceptLp& fx,
                         double c,
                         double k,
                         double feas_eps,
                         ApertureFcutRelaxOut& out)
  {
    return try_build_aperture_feasibility_cut(fx.li,
                                              fx.links,
                                              1.0,
                                              tight,
                                              1e-12,
                                              ApertureFcutRelax {
                                                  .alpha_col = t::ni_alpha,
                                                  .roundoff_factor = c,
                                                  .tolerance_factor = k,
                                                  .feasible_eps = feas_eps,
                                              },
                                              &out);
  };
  SUBCASE("V at 0.5x the floor: NUMERICAL_ACCEPT, no fcut")
  {
    t::AcceptLp fx {0.0, 40.0 - delta, 40.0};
    const double v = t::aperture_v_unit(fx, tight);
    REQUIRE(v > 0.0);
    ApertureFcutRelaxOut out;
    const auto built = build(fx, 0.0, 2.0, v, out);
    REQUIRE_FALSE(built.has_value());
    CHECK(built.error() == ApertureFcutFailure::numerical_accept);
    CHECK(out.tolerance_gap.floor == doctest::Approx(2.0 * v));
    CHECK(out.numerically_feasible);
    REQUIRE(out.null_value_cut.has_value());
    // Valued at (about) its cost at the repaired state, never at a floor.
    const SparseRow cut = out.null_value_cut.value_or(SparseRow {});
    CHECK(t::implied_alpha(cut, 40.0) >= fx.clean_cost(40.0 + delta) - 1e-6);
  }
  SUBCASE("V at 2x the floor: a real fcut, not NUMERICAL_ACCEPT")
  {
    t::AcceptLp fx {0.0, 40.0 - delta, 40.0};
    const double v = t::aperture_v_unit(fx, tight);
    REQUIRE(v > 0.0);
    ApertureFcutRelaxOut out;
    const auto built = build(fx, 0.0, 0.5, v, out);
    REQUIRE(built.has_value());
    CHECK_FALSE(out.numerically_feasible);
    // The fcut path keeps the measured gap (it was reset to V = 0).
    CHECK(out.tolerance_gap.v_unit == doctest::Approx(v));
    CHECK(out.tolerance_gap.floor == doctest::Approx(0.5 * v));
    CHECK_FALSE(out.null_value_cut.has_value());
    const SparseRow fcut = built.value_or(SparseRow {});
    const double pi = fcut.get_coeff(t::ni_source);
    REQUIRE(pi > 0.0);
    CHECK(fcut.lowb / pi == doctest::Approx(40.0 + delta).epsilon(1e-7));
  }
  SUBCASE("roundoff term at |rhs| ~ 1e6 accepts a repair k alone rejects")
  {
    constexpr double base = 1e6;
    constexpr double d = 1e-7;
    t::AcceptLp big {base, 40.0 - d, base + 40.0};
    ApertureFcutRelaxOut out_big;
    const auto built_big = build(big, 1e3, 0.0, 1e-9, out_big);
    REQUIRE_FALSE(built_big.has_value());
    CHECK(built_big.error() == ApertureFcutFailure::numerical_accept);
    CHECK(out_big.tolerance_gap.rhs_abs > 0.5 * base);
    CHECK(out_big.tolerance_gap.floor
          == doctest::Approx(1e3 * std::numeric_limits<double>::epsilon()
                             * out_big.tolerance_gap.rhs_abs));
    // Same δ at |rhs| ~ 40: below the roundoff floor of the big case,
    // above its own — the fcut path.
    t::AcceptLp small {0.0, 40.0 - d, 40.0};
    ApertureFcutRelaxOut out_small;
    std::ignore = build(small, 1e3, 0.0, 1e-9, out_small);
    CHECK_FALSE(out_small.numerically_feasible);
  }
  SUBCASE("c = k = 0: the old path (fcut), no crash, never accepted")
  {
    t::AcceptLp fx {0.0, 40.0 - delta, 40.0};
    ApertureFcutRelaxOut out;
    const auto built = build(fx, 0.0, 0.0, 1e-6, out);
    REQUIRE(built.has_value());
    CHECK_FALSE(out.numerically_feasible);
    CHECK_FALSE(out.null_value_cut.has_value());
  }
}

TEST_CASE(  // NOLINT
    "aperture numerical accept - a truly infeasible aperture gets a real "
    "fcut, never the floor value")
{
  namespace t = numinf_test;
  // y + f = 50 at the trial: 30 short, far above any floor.
  t::AcceptLp fx {0.0, 10.0, 40.0};
  ApertureFcutRelaxOut out;
  const auto built =
      try_build_aperture_feasibility_cut(fx.li,
                                         fx.links,
                                         1.0,
                                         SolverOptions {},
                                         1e-8,
                                         ApertureFcutRelax {
                                             .alpha_col = t::ni_alpha,
                                             .value_floor = 0.0,
                                             .roundoff_factor = 1e3,
                                             .tolerance_factor = 10.0,
                                             .feasible_eps = 1e-6,
                                         },
                                         &out);
  REQUIRE(built.has_value());
  CHECK_FALSE(out.numerically_feasible);
  CHECK_FALSE(out.null_value_cut.has_value());
  const SparseRow fcut = built.value_or(SparseRow {});
  const double pi = fcut.get_coeff(t::ni_source);
  REQUIRE(pi > 0.0);
  CHECK(fcut.lowb / pi == doctest::Approx(70.0));
}

// ─── SDDP forward pass ──────────────────────────────────────────────────

namespace numinf_test
{
namespace
{

/// Per-(phase, iteration) forward solve counts and the run's results.
struct ForwardRun
{
  std::vector<SDDPIterationResult> results {};
  std::map<std::pair<Index, Index>, int> solves {};
  std::vector<double> phase_objectives {};
  std::vector<std::vector<double>> phase_states {};
  int feasibility_cuts {0};
  bool ok {false};
};

/// Build @p planning, solve it with @p opts and an injector flagging the
/// (phase, iteration) pairs @p inject says (every solve is counted).
template<typename Inject>
[[nodiscard]] ForwardRun run_forward(Planning planning,
                                     const SDDPOptions& opts,
                                     Inject inject)
{
  PlanningLP planning_lp(std::move(planning));
  SDDPMethod sddp(planning_lp, opts);
  ForwardRun run;
  std::mutex mtx;
  sddp.set_forward_infeasibility_injector(
      [&](SceneIndex /*scene*/, PhaseIndex phase, IterationIndex iter)
      {
        const std::scoped_lock lock(mtx);
        ++run.solves[{static_cast<Index>(phase), static_cast<Index>(iter)}];
        return inject(static_cast<Index>(phase), static_cast<Index>(iter));
      });
  auto res = sddp.solve();
  run.ok = res.has_value();
  if (res.has_value()) {
    run.results = *res;
  }
  for (const auto& st : sddp.phase_states()) {
    run.phase_objectives.push_back(st.forward_objective);
    run.phase_states.push_back(st.training_state_values);
  }
  for (const auto& c : sddp.stored_cuts()) {
    run.feasibility_cuts += c.type == CutType::Feasibility ? 1 : 0;
  }
  return run;
}

[[nodiscard]] SDDPOptions forward_opts(int iterations)
{
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = iterations;
  o.min_iterations = iterations;
  o.convergence_tol = 1e-12;
  o.enable_api = false;
  return o;
}

[[nodiscard]] Planning scaled_hydro(bool scaled)
{
  auto planning = make_3phase_hydro_planning();
  if (scaled) {
    planning.options.model_options.scale_objective = OptReal {1000.0};
    planning.options.variable_scales.push_back(VariableScale {
        .class_name = "Reservoir",
        .variable = "energy",
        .uid = Uid {1},
        .scale = 10.0,
    });
  }
  return planning;
}

[[nodiscard]] int total_numerical_accepts(const ForwardRun& run)
{
  int n = 0;
  for (const auto& ir : run.results) {
    n += ir.forward_numerical_accepts;
  }
  return n;
}

}  // namespace
}  // namespace numinf_test

TEST_CASE(  // NOLINT
    "SDDP forward numerical accept - no fcut, no backtrack, the clean "
    "solution, counted once")
{
  namespace t = numinf_test;
  constexpr int iters = 3;
  for (const bool scaled : {false, true}) {
    CAPTURE(scaled);
    const auto opts = t::forward_opts(iters);
    const auto clean = t::run_forward(
        t::scaled_hydro(scaled), opts, [](Index, Index) { return false; });
    REQUIRE(clean.ok);
    // Phase 1 (0-based) flagged infeasible once, at iteration 0.
    const auto acc = t::run_forward(t::scaled_hydro(scaled),
                                    opts,
                                    [](Index phase, Index iter)
                                    { return phase == 1 && iter == 0; });
    REQUIRE(acc.ok);
    REQUIRE(acc.results.size() == clean.results.size());

    // No feasibility cut installed, no backtrack: every phase solved as
    // often as in the clean run (phase 0 once per pass).
    CHECK(acc.feasibility_cuts == 0);
    CHECK(acc.solves == clean.solves);
    CHECK(acc.solves.at({0, 0}) == 1);

    // Counted once, in iteration 0.
    REQUIRE_FALSE(acc.results.empty());
    CHECK(acc.results.front().forward_numerical_accepts == 1);
    CHECK(t::total_numerical_accepts(acc) == 1);
    CHECK(t::total_numerical_accepts(clean) == 0);

    // The same bounds, phase costs and states as the clean run.
    for (std::size_t i = 0; i < clean.results.size(); ++i) {
      CAPTURE(i);
      CHECK(acc.results[i].upper_bound
            == doctest::Approx(clean.results[i].upper_bound).epsilon(1e-7));
      CHECK(acc.results[i].lower_bound
            == doctest::Approx(clean.results[i].lower_bound).epsilon(1e-7));
      CHECK(acc.results[i].scene_feasible == clean.results[i].scene_feasible);
    }
    REQUIRE(acc.phase_objectives.size() == clean.phase_objectives.size());
    for (std::size_t p = 0; p < clean.phase_objectives.size(); ++p) {
      CAPTURE(p);
      CHECK(acc.phase_objectives[p]
            == doctest::Approx(clean.phase_objectives[p]).epsilon(1e-7));
      REQUIRE(acc.phase_states[p].size() == clean.phase_states[p].size());
      for (std::size_t k = 0; k < clean.phase_states[p].size(); ++k) {
        CHECK(acc.phase_states[p][k]
              == doctest::Approx(clean.phase_states[p][k]).epsilon(1e-7));
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP forward numerical accept - two plain reservoirs, water worth more "
    "than its slack price: the clean solution")
{
  namespace t = numinf_test;
  // No agreement element: rsv1 (1 MWh per unit) and rsv2 (0.1), and too
  // little thermal, so water of rsv1 is worth the VOLL.  The slacks are
  // priced at the mean energy factor, about half of that value.
  const auto planning = []
  {
    auto p = make_3phase_hydro_planning();
    auto& sys = p.system;
    sys.generator_array[1].capacity = 60.0;
    auto gen = sys.generator_array[0];
    gen.uid = Uid {3};
    gen.name = "hydro_gen2";
    sys.generator_array.push_back(gen);
    auto junction = sys.junction_array[0];
    junction.uid = Uid {3};
    junction.name = "j_up2";
    sys.junction_array.push_back(junction);
    auto waterway = sys.waterway_array[0];
    waterway.uid = Uid {2};
    waterway.name = "ww2";
    waterway.junction_a = Uid {3};
    sys.waterway_array.push_back(waterway);
    auto reservoir = sys.reservoir_array[0];
    reservoir.uid = Uid {2};
    reservoir.name = "rsv2";
    reservoir.junction = Uid {3};
    sys.reservoir_array.push_back(reservoir);
    auto turbine = sys.turbine_array[0];
    turbine.uid = Uid {2};
    turbine.name = "tur2";
    turbine.waterway = Uid {2};
    turbine.generator = Uid {3};
    turbine.production_factor = 0.1;
    sys.turbine_array.push_back(turbine);
    return p;
  };
  const auto opts = t::forward_opts(3);
  const auto clean =
      t::run_forward(planning(), opts, [](Index, Index) { return false; });
  REQUIRE(clean.ok);
  const auto acc = t::run_forward(
      planning(), opts, [](Index phase, Index) { return phase == 1; });
  REQUIRE(acc.ok);
  CHECK(t::total_numerical_accepts(acc) >= 1);
  REQUIRE(acc.results.size() == clean.results.size());
  for (std::size_t i = 0; i < clean.results.size(); ++i) {
    CAPTURE(i);
    CHECK(acc.results[i].upper_bound
          == doctest::Approx(clean.results[i].upper_bound).epsilon(1e-6));
    CHECK(acc.results[i].lower_bound
          == doctest::Approx(clean.results[i].lower_bound).epsilon(1e-6));
  }
}

TEST_CASE(  // NOLINT
    "SDDP forward numerical accept - repeated on every iteration never "
    "exhausts forward_max_attempts nor declares a scene infeasible")
{
  namespace t = numinf_test;
  constexpr int iters = 4;
  auto opts = t::forward_opts(iters);
  // 3 phases: one solve each, no room for a re-solve or a backtrack.
  opts.forward_max_attempts = 3;
  const auto clean = t::run_forward(t::scaled_hydro(/*scaled=*/false),
                                    opts,
                                    [](Index, Index) { return false; });
  REQUIRE(clean.ok);
  const auto acc = t::run_forward(t::scaled_hydro(/*scaled=*/false),
                                  opts,
                                  [](Index phase, Index) { return phase > 0; });
  REQUIRE(acc.ok);
  REQUIRE(acc.results.size() == clean.results.size());
  CHECK(acc.feasibility_cuts == 0);
  for (const auto& ir : acc.results) {
    for (const auto feasible : ir.scene_feasible) {
      CHECK(feasible == 1);
    }
  }
  // Two numerically infeasible phases per training pass.
  for (int i = 0; i < iters; ++i) {
    CAPTURE(i);
    CHECK(acc.results[static_cast<std::size_t>(i)].forward_numerical_accepts
          == 2);
    CHECK(acc.results[static_cast<std::size_t>(i)].upper_bound
          == doctest::Approx(
                 clean.results[static_cast<std::size_t>(i)].upper_bound)
                 .epsilon(1e-7));
  }
}

TEST_CASE(  // NOLINT
    "SDDP forward numerical accept - c = k = 0 takes the old path without "
    "a crash")
{
  namespace t = numinf_test;
  auto opts = t::forward_opts(2);
  opts.forward_tolerance_factor = 0.0;
  opts.forward_roundoff_factor = 0.0;
  const auto run = t::run_forward(t::scaled_hydro(/*scaled=*/false),
                                  opts,
                                  [](Index phase, Index iter)
                                  { return phase == 1 && iter == 0; });
  // The scene may be declared infeasible in iteration 0 (a zero repair
  // cuts nothing off); never a NUMERICAL_ACCEPT.
  CHECK(t::total_numerical_accepts(run) == 0);
  CHECK(run.solves.at({1, 0}) >= 1);
}

TEST_CASE(  // NOLINT
    "SDDP forward - a truly infeasible phase gets a real fcut and a "
    "backtrack, a floor above its V accepts it")
{
  namespace t = numinf_test;
  SUBCASE("default floor: fcut on p-1 and a backtrack")
  {
    const auto run = t::run_forward(make_forced_infeasibility_planning(),
                                    t::forward_opts(2),
                                    [](Index, Index) { return false; });
    CHECK(run.feasibility_cuts > 0);
    // Phase 0 re-solved within iteration 0 after the cut: a backtrack.
    CHECK(run.solves.at({0, 0}) >= 2);
    CHECK(t::total_numerical_accepts(run) == 0);
  }
  SUBCASE("floor raised above V: NUMERICAL_ACCEPT, no fcut")
  {
    auto opts = t::forward_opts(2);
    // floor = k · 1e-6 = 1e12, far above the repair's V.
    opts.forward_tolerance_factor = 1e18;
    const auto run = t::run_forward(make_forced_infeasibility_planning(),
                                    opts,
                                    [](Index, Index) { return false; });
    CHECK(run.feasibility_cuts == 0);
    CHECK(run.solves.at({0, 0}) == 1);
    REQUIRE_FALSE(run.results.empty());
    CHECK(run.results.front().forward_numerical_accepts >= 1);
  }
}
