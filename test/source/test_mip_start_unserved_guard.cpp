/**
 * @file      test_mip_start_unserved_guard.cpp
 * @brief     MIP-start unserved-energy guard
 * @date      2026-11-28
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * the rounded MIP start switched off a unit the LP relaxation
 * needed; the start was still feasible because the shortfall went to the
 * demand-failure variables, and at a 1 % MIP gap the solver accepted that
 * incumbent, so the run reported load shedding a feasible commitment avoids.
 *
 * The fixture reproduces it with two units and one 100 MW load:
 *   - A: 60 MW, 10 $/MWh, no no-load cost  → relaxation u_A ≥ 0.6;
 *   - B: 100 MW, 20 $/MWh, 500 $/h no-load → relaxation u_B = 0.4, which
 *     rounds to 0 at the default 0.5 threshold.
 * The plain start therefore serves 60 MW and sheds 40 MW; the guard must
 * produce the start with B on, which serves all 100 MW.
 */

#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/generator.hpp>
#include <gtopt/json/json_monolithic_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/mip_start.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace mip_start_unserved_guard_test  // NOLINT(misc-use-anonymous-namespace)
{

namespace
{

// Objectives of the two candidate commitments (fixture in the file header).
// Served load carries cost −1000 per MW (failure cost 1000, no constant).
constexpr double shed_start_obj = (10.0 * 60.0) - (1000.0 * 60.0);
constexpr double served_start_obj =
    (10.0 * 60.0) + (20.0 * 40.0) + 500.0 - (1000.0 * 100.0);

struct GuardLp
{
  LinearInterface li;
  ColIndex u_a {};
  ColIndex u_b {};
  ColIndex load {};
};

/// The two-unit fixture as a raw LP.  `exclusive` adds `u_A + u_B ≤ 1.7`,
/// which leaves the relaxation shed-free (u_B ≤ 0.7) but lets no integer
/// commitment run both units — shedding is then unavoidable for the MIP
/// (B alone: 60 MW pmax with `b_pmax = 60`).
[[nodiscard]] GuardLp make_guard_lp(bool exclusive = false,
                                    double b_pmax = 100.0)
{
  GuardLp g;
  auto& li = g.li;
  g.u_a = li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1.0,
      .cost = 0.0,
  });
  g.u_b = li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1.0,
      .cost = 500.0,
  });
  const auto p_a = li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 60.0,
      .cost = 10.0,
  });
  const auto p_b = li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = b_pmax,
      .cost = 20.0,
  });
  g.load = li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
      .cost = -1000.0,
  });
  li.set_integer(g.u_a);
  li.set_integer(g.u_b);

  const auto balance = li.add_row(SparseRow {
      .lowb = 0.0,
      .uppb = 0.0,
  });
  li.set_coeff(balance, p_a, 1.0);
  li.set_coeff(balance, p_b, 1.0);
  li.set_coeff(balance, g.load, -1.0);

  const auto cap_a = li.add_row(SparseRow {
      .lowb = -SparseRow::DblMax,
      .uppb = 0.0,
  });
  li.set_coeff(cap_a, p_a, 1.0);
  li.set_coeff(cap_a, g.u_a, -60.0);

  const auto cap_b = li.add_row(SparseRow {
      .lowb = -SparseRow::DblMax,
      .uppb = 0.0,
  });
  li.set_coeff(cap_b, p_b, 1.0);
  li.set_coeff(cap_b, g.u_b, -b_pmax);

  if (exclusive) {
    const auto excl = li.add_row(SparseRow {
        .lowb = -SparseRow::DblMax,
        .uppb = 1.7,
    });
    li.set_coeff(excl, g.u_a, 1.0);
    li.set_coeff(excl, g.u_b, 1.0);
  }
  return g;
}

/// The `make_guard_lp(true, b_pmax)` fixture as a flat LP (for the
/// propagation dive, which needs the matrix).  @return {flat, load col}.
[[nodiscard]] std::pair<FlatLinearProblem, int> guard_flat_lp(double b_pmax)
{
  LinearProblem lp;
  const auto u_a = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1.0,
      .cost = 0.0,
      .is_integer = true,
  });
  const auto u_b = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1.0,
      .cost = 500.0,
      .is_integer = true,
  });
  const auto p_a = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 60.0,
      .cost = 10.0,
  });
  const auto p_b = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = b_pmax,
      .cost = 20.0,
  });
  const auto load = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
      .cost = -1000.0,
  });
  int uid = 0;
  const auto row = [&](std::initializer_list<std::pair<ColIndex, double>> terms,
                       double lo,
                       double up)
  {
    SparseRow r {
        .lowb = lo,
        .uppb = up,
        .class_name = "Test",
        .constraint_name = "row",
        .variable_uid = Uid {uid++},
    };
    for (const auto& [c, a] : terms) {
      r[c] = a;
    }
    (void)lp.add_row(std::move(r));
  };
  constexpr double inf = SparseRow::DblMax;
  row({{p_a, 1.0}, {p_b, 1.0}, {load, -1.0}}, 0.0, 0.0);
  row({{p_a, 1.0}, {u_a, -60.0}}, -inf, 0.0);
  row({{p_b, 1.0}, {u_b, -b_pmax}}, -inf, 0.0);
  row({{u_a, 1.0}, {u_b, 1.0}}, -inf, 1.7);
  return {lp.flatten({}), static_cast<int>(load)};
}

[[nodiscard]] bool have_mip_solver()
{
  return SolverRegistry::instance().has_mip_solver();
}

/// First loaded solver that can solve a MIP (never CLP), or "".
[[nodiscard]] std::string pick_mip_solver()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  for (const auto* name : {"cplex", "highs", "cbc", "scip", "gurobi"}) {
    if (reg.has_solver(name) && reg.supports_mip(name)) {
      return name;
    }
  }
  return {};
}

}  // namespace

TEST_CASE("unserved_guard options: JSON round-trip and merge")  // NOLINT
{
  SUBCASE("JSON round-trip")
  {
    MipStartOptions opts;
    opts.unserved_guard.enabled = false;
    opts.unserved_guard.drop_on_fail = true;
    opts.unserved_guard.tolerance = 0.25;
    opts.unserved_guard.repair_rounds = 5;
    opts.unserved_guard.rerun_unguarded = true;
    const auto back =
        daw::json::from_json<MipStartOptions>(daw::json::to_json(opts));
    CHECK(back.unserved_guard.rerun_unguarded.value_or(false));
    CHECK(back.unserved_guard.enabled.value_or(true) == false);
    CHECK(back.unserved_guard.drop_on_fail.value_or(false) == true);
    CHECK(back.unserved_guard.tolerance.value_or(-1.0)
          == doctest::Approx(0.25));
    CHECK(back.unserved_guard.repair_rounds.value_or(-1) == 5);
  }

  SUBCASE("parsed from a monolithic_options block")
  {
    constexpr std::string_view json = R"({
      "mip_start": {
        "enabled": true,
        "unserved_guard": { "enabled": false, "drop_on_fail": true }
      }
    })";
    const auto mono = daw::json::from_json<MonolithicOptions>(json);
    const auto ms = mono.mip_start.value_or(MipStartOptions {});
    CHECK(ms.unserved_guard.enabled.value_or(true) == false);
    CHECK(ms.unserved_guard.drop_on_fail.value_or(false) == true);
    CHECK_FALSE(ms.unserved_guard.tolerance.has_value());
  }

  SUBCASE("merge: set fields override, unset fields keep")
  {
    MipStartOptions base;
    base.unserved_guard.enabled = true;
    base.unserved_guard.tolerance = 1e-3;
    MipStartOptions over;
    over.unserved_guard.enabled = false;
    base.merge(std::move(over));
    CHECK(base.unserved_guard.enabled.value_or(true) == false);
    CHECK(base.unserved_guard.tolerance.value_or(-1.0)
          == doctest::Approx(1e-3));
  }

  SUBCASE("defaults are unset (guard on at the consume site)")
  {
    const MipStartOptions opts;
    CHECK_FALSE(opts.unserved_guard.enabled.has_value());
    CHECK_FALSE(opts.unserved_guard.drop_on_fail.has_value());
    CHECK_FALSE(opts.unserved_guard.rerun_unguarded.has_value());
  }
}

TEST_CASE(  // NOLINT
    "unserved_guard: dive start no longer sheds load the relaxation serves")
{
  if (!have_mip_solver()) {
    MESSAGE("Skipping — no MIP solver available");
    return;
  }
  const SolverOptions sopts {.log_level = 0};

  SUBCASE("guard off (earlier behaviour): the verified start sheds 40 MW")
  {
    auto g = make_guard_lp();
    const std::vector<int> served {static_cast<int>(g.load)};
    MipStartOptions opts;
    opts.enabled = true;
    opts.unserved_guard.enabled = false;
    const auto rep =
        apply_mip_start(g.li, sopts, opts, {}, {}, nullptr, served);
    REQUIRE(rep.has_value());
    CHECK(rep->relaxation_feasible);
    CHECK(rep->start_verified);
    CHECK(rep->start_obj.value_or(0.0) == doctest::Approx(shed_start_obj));
    CHECK_FALSE(rep->unserved_guard_ok.has_value());
  }

  SUBCASE("no served-load columns: guard is a no-op")
  {
    auto g = make_guard_lp();
    MipStartOptions opts;
    opts.enabled = true;
    const auto rep = apply_mip_start(g.li, sopts, opts);
    REQUIRE(rep.has_value());
    CHECK(rep->start_obj.value_or(0.0) == doctest::Approx(shed_start_obj));
    CHECK_FALSE(rep->unserved_guard_ok.has_value());
  }

  SUBCASE("guard on (default): the start commits B and serves 100 MW")
  {
    auto g = make_guard_lp();
    const std::vector<int> served {static_cast<int>(g.load)};
    MipStartOptions opts;
    opts.enabled = true;
    const auto rep =
        apply_mip_start(g.li, sopts, opts, {}, {}, nullptr, served);
    REQUIRE(rep.has_value());
    CHECK(rep->injected);
    CHECK(rep->start_verified);
    CHECK(rep->start_obj.value_or(0.0) == doctest::Approx(served_start_obj));
    CHECK(rep->unserved_guard_ok.value_or(false));
    // The floors are lifted again: the MIP keeps its original bounds.
    CHECK(g.li.get_col_low_raw()[static_cast<std::size_t>(g.load)]
          == doctest::Approx(0.0));
    CHECK(g.li.is_integer(g.u_b));
  }
}

TEST_CASE(  // NOLINT
    "unserved_guard: legacy warmstart candidate is repaired to serve load")
{
  if (!have_mip_solver()) {
    MESSAGE("Skipping — no MIP solver available");
    return;
  }
  const SolverOptions sopts {.log_level = 0};

  SUBCASE("guard on: elastic repair commits B, start verified")
  {
    auto g = make_guard_lp();
    const std::vector<int> served {static_cast<int>(g.load)};
    MipStartOptions opts;
    opts.enabled = true;
    opts.dive.enabled = false;
    const auto rep =
        apply_mip_start(g.li, sopts, opts, {}, {}, nullptr, served);
    REQUIRE(rep.has_value());
    CHECK(rep->source == "warmstart");
    CHECK(rep->injected);
    CHECK(rep->start_verified);
    CHECK(rep->start_obj.value_or(0.0) == doctest::Approx(served_start_obj));
    CHECK(rep->unserved_guard_ok.value_or(false));
    CHECK(g.li.get_col_low_raw()[static_cast<std::size_t>(g.load)]
          == doctest::Approx(0.0));
  }

  SUBCASE("guard off: unverified rounded candidate, as before")
  {
    auto g = make_guard_lp();
    const std::vector<int> served {static_cast<int>(g.load)};
    MipStartOptions opts;
    opts.enabled = true;
    opts.dive.enabled = false;
    opts.unserved_guard.enabled = false;
    const auto rep =
        apply_mip_start(g.li, sopts, opts, {}, {}, nullptr, served);
    REQUIRE(rep.has_value());
    CHECK(rep->source == "warmstart");
    CHECK_FALSE(rep->start_verified);
    CHECK_FALSE(rep->unserved_guard_ok.has_value());
  }

  SUBCASE("zero repair rounds, rerun_unguarded: legacy unguarded fallback")
  {
    // rerun_unguarded = true keeps the earlier path: the guard fails and
    // the whole pipeline re-runs without the floors, which (dive off)
    // yields the unverified rounded warmstart candidate.
    auto g = make_guard_lp();
    const std::vector<int> served {static_cast<int>(g.load)};
    MipStartOptions opts;
    opts.enabled = true;
    opts.dive.enabled = false;
    opts.unserved_guard.repair_rounds = 0;
    opts.unserved_guard.rerun_unguarded = true;
    const auto rep =
        apply_mip_start(g.li, sopts, opts, {}, {}, nullptr, served);
    REQUIRE(rep.has_value());
    CHECK(rep->source == "warmstart");
    CHECK(rep->guard_rerun);
    CHECK_FALSE(rep->start_verified);
    CHECK_FALSE(rep->unserved_guard_ok.value_or(true));
  }

  SUBCASE("zero repair rounds, default: candidate verified without floors")
  {
    // Default (rerun_unguarded unset = false): the guarded rounded
    // candidate (A on, B off) is feasible once the floors are lifted, so
    // it is injected as a verified start that sheds 40 MW, with no rerun.
    auto g = make_guard_lp();
    const std::vector<int> served {static_cast<int>(g.load)};
    MipStartOptions opts;
    opts.enabled = true;
    opts.dive.enabled = false;
    opts.unserved_guard.repair_rounds = 0;
    const auto rep =
        apply_mip_start(g.li, sopts, opts, {}, {}, nullptr, served);
    REQUIRE(rep.has_value());
    CHECK(rep->source == "warmstart");
    CHECK_FALSE(rep->guard_rerun);
    CHECK(rep->injected);
    CHECK(rep->start_verified);
    CHECK(rep->start_obj.value_or(0.0) == doctest::Approx(shed_start_obj));
    CHECK_FALSE(rep->unserved_guard_ok.value_or(true));
    // Floors lifted, integrality back.
    CHECK(g.li.get_col_low_raw()[static_cast<std::size_t>(g.load)]
          == doctest::Approx(0.0));
    CHECK(g.li.is_integer(g.u_b));
  }
}

TEST_CASE(  // NOLINT
    "unserved_guard: shedding forced by integrality falls back or drops")
{
  if (!have_mip_solver()) {
    MESSAGE("Skipping — no MIP solver available");
    return;
  }
  const SolverOptions sopts {.log_level = 0};
  // u_A + u_B ≤ 1.7 with two 60 MW units: the relaxation serves 100 MW
  // (u_B = 0.67), no integer commitment can — the guard cannot succeed.
  constexpr double b_pmax = 60.0;

  const auto run = [&](bool dive, bool drop)
  {
    CAPTURE(dive);
    CAPTURE(drop);
    auto g = make_guard_lp(/*exclusive=*/true, b_pmax);
    const std::vector<int> served {static_cast<int>(g.load)};
    MipStartOptions opts;
    opts.enabled = true;
    opts.dive.enabled = dive;
    opts.unserved_guard.drop_on_fail = drop;
    const auto rep =
        apply_mip_start(g.li, sopts, opts, {}, {}, nullptr, served);
    REQUIRE(rep.has_value());
    CHECK(rep->relaxation_feasible);
    CHECK_FALSE(rep->unserved_guard_ok.value_or(true));
    if (drop) {
      CHECK_FALSE(rep->injected);
    } else if (dive) {
      // The unguarded dive verifies a (shedding) start and injects it.
      CHECK(rep->injected);
      CHECK(rep->start_verified);
    }
    // Floors lifted and integrality restored whatever the outcome, so the
    // MIP solve finds the (shedding) optimum: one unit on, 60 MW served.
    CHECK(g.li.get_col_low_raw()[static_cast<std::size_t>(g.load)]
          == doctest::Approx(0.0));
    CHECK(g.li.is_integer(g.u_a));
    CHECK(g.li.is_integer(g.u_b));
    REQUIRE(g.li.resolve(sopts).has_value());
    CHECK(g.li.get_col_sol_raw()[static_cast<std::size_t>(g.load)]
          == doctest::Approx(60.0).epsilon(1e-6));
  };
  run(/*dive=*/true, /*drop=*/false);
  run(/*dive=*/true, /*drop=*/true);
  run(/*dive=*/false, /*drop=*/false);
  run(/*dive=*/false, /*drop=*/true);
}

TEST_CASE(  // NOLINT
    "unserved_guard: a guard-independent failure is not re-run unguarded")
{
  if (!have_mip_solver()) {
    MESSAGE("Skipping — no MIP solver available");
    return;
  }
  const SolverOptions sopts {.log_level = 0};
  // u_A + u_B <= 1.7, B 60 MW: the relaxation (u_A = 1, u_B = 0.67) serves
  // 100 MW, no integer commitment does, so the guard always fails.

  SUBCASE("candidate infeasible without the floors: no rerun")
  {
    // No propagation, no repair: the dive candidate is the rounding
    // (1, 1), which breaks the pure-integer row u_A + u_B <= 1.7 with or
    // without the floors (CEN PCP 2026-11-09: the rerun repeated the same
    // dive, repair rounds and sub-MIP, failing on the same rows).
    const auto run = [&](bool rerun)
    {
      CAPTURE(rerun);
      auto g = make_guard_lp(/*exclusive=*/true, 60.0);
      const std::vector<int> served {static_cast<int>(g.load)};
      MipStartOptions opts;
      opts.enabled = true;
      opts.dive.propagate = false;
      opts.dive.repair_rounds = 0;
      opts.dive.sub_mip = false;
      if (rerun) {
        opts.unserved_guard.rerun_unguarded = true;
      }
      const auto rep =
          apply_mip_start(g.li, sopts, opts, {}, {}, nullptr, served);
      REQUIRE(rep.has_value());
      CHECK_FALSE(rep->unserved_guard_ok.value_or(true));
      CHECK(rep->guard_rerun == rerun);
      CHECK_FALSE(rep->start_verified);
      CHECK(rep->injected);
      // Floors lifted, integrality back: the MIP finds the shedding optimum.
      CHECK(g.li.get_col_low_raw()[static_cast<std::size_t>(g.load)]
            == doctest::Approx(0.0));
      CHECK(g.li.is_integer(g.u_a));
      CHECK(g.li.is_integer(g.u_b));
      REQUIRE(g.li.resolve(sopts).has_value());
      CHECK(g.li.get_col_sol_raw()[static_cast<std::size_t>(g.load)]
            == doctest::Approx(60.0).epsilon(1e-6));
    };
    run(/*rerun=*/false);
    run(/*rerun=*/true);
  }

  SUBCASE("the floors changed the dive: unguarded rerun")
  {
    // With the matrix, the floors (load = 100) propagate u_A = u_B = 1 at
    // the root, which breaks u_A + u_B <= 1.7; without them the dive fixes
    // u_A = 1 and propagates u_B = 0.  The dives differ, so the pipeline is
    // re-run without the floors and verifies the shedding start.
    const auto solver = pick_mip_solver();
    const auto [flat, load_col] = guard_flat_lp(60.0);
    LinearInterface li(solver, flat);
    const std::vector<int> served {load_col};
    MipStartOptions opts;
    opts.enabled = true;
    opts.dive.repair_rounds = 0;
    opts.dive.sub_mip = false;
    const auto rep = apply_mip_start(li, sopts, opts, {}, {}, &flat, served);
    REQUIRE(rep.has_value());
    CHECK_FALSE(rep->unserved_guard_ok.value_or(true));
    CHECK(rep->guard_rerun);
    CHECK(rep->start_verified);
    CHECK(rep->injected);
    CHECK(rep->start_obj.value_or(0.0) == doctest::Approx(shed_start_obj));
  }

  SUBCASE("candidate feasible without the floors: verified, no rerun")
  {
    // Two-unit fixture (no exclusivity), no repair: the guarded candidate
    // is the rounding (A on, B off), which only fails the floors.  It is
    // verified without them (60 MW served, 40 MW shed) instead of re-running
    // the pipeline.
    auto g = make_guard_lp();
    const std::vector<int> served {static_cast<int>(g.load)};
    MipStartOptions opts;
    opts.enabled = true;
    opts.dive.repair_rounds = 0;
    opts.dive.sub_mip = false;
    const auto rep =
        apply_mip_start(g.li, sopts, opts, {}, {}, nullptr, served);
    REQUIRE(rep.has_value());
    CHECK_FALSE(rep->unserved_guard_ok.value_or(true));
    CHECK_FALSE(rep->guard_rerun);
    CHECK(rep->start_verified);
    CHECK(rep->injected);
    CHECK(rep->start_obj.value_or(0.0) == doctest::Approx(shed_start_obj));
  }
}

TEST_CASE(  // NOLINT
    "unserved_guard: SystemLP::resolve feeds the demand load columns")
{
  const auto mip_solver = pick_mip_solver();
  if (mip_solver.empty()) {
    MESSAGE("Skipping — no MIP solver available");
    return;
  }

  // Same two-unit fixture, built from elements: d1 = 100 MW in each of two
  // chronological 1 h blocks; g_a 60 MW (no no-load cost), g_b 100 MW with
  // a 500 $/h no-load cost → relaxation u_b = 0.4 per block.
  const Simulation simulation = {
      .block_array =
          {
              {
                  .uid = Uid {0},
                  .duration = 1.0,
              },
              {
                  .uid = Uid {1},
                  .duration = 1.0,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {0},
                  .first_block = 0,
                  .count_block = 2,
                  .chronological = true,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {0},
              },
          },
  };
  System system;
  system.name = "UnservedGuard";
  system.bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };
  system.demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .lmax = 100.0,
      },
  };
  system.generator_array = {
      {
          .uid = Uid {1},
          .name = "g_a",
          .bus = Uid {1},
          .pmin = 0.0,
          .pmax = 60.0,
          .gcost = 10.0,
          .capacity = 60.0,
      },
      {
          .uid = Uid {2},
          .name = "g_b",
          .bus = Uid {1},
          .pmin = 0.0,
          .pmax = 100.0,
          .gcost = 20.0,
          .capacity = 100.0,
      },
  };
  system.commitment_array = {
      {
          .uid = Uid {1},
          .name = "c_a",
          .generator = Uid {1},
          .initial_status = 1.0,
      },
      {
          .uid = Uid {2},
          .name = "c_b",
          .generator = Uid {2},
          .noload_cost = 500.0,
          .initial_status = 0.0,
      },
  };

  const auto solve = [&](std::optional<bool> guard)
  {
    PlanningOptions poptions;
    poptions.model_options.demand_fail_cost = 1000.0;
    poptions.model_options.use_single_bus = true;
    poptions.model_options.scale_objective = 1.0;
    poptions.lp_matrix_options.solver_name = mip_solver;
    poptions.monolithic_options.mip_start.emplace();
    poptions.monolithic_options.mip_start->enabled = true;
    poptions.monolithic_options.mip_start->unserved_guard.enabled = guard;
    PlanningOptionsLP options(std::move(poptions));
    SimulationLP simulation_lp(simulation, options);
    SystemLP system_lp(system, simulation_lp);
    const auto result = system_lp.resolve(SolverOptions {.log_level = 0});
    REQUIRE(result.has_value());
    REQUIRE(system_lp.last_mip_start_report().has_value());
    return system_lp.last_mip_start_report().value_or(MipStartReport {});
  };

  SUBCASE("guard on (default)")
  {
    const auto rep = solve(std::nullopt);
    CHECK(rep.injected);
    CHECK(rep.start_verified);
    CHECK(rep.unserved_guard_ok.value_or(false));
    REQUIRE(rep.start_obj.has_value());
    REQUIRE(rep.relax_obj.has_value());
    // Served start: within the no-load rounding of the relaxation
    // (2 × (500 − 0.4·500) = 600), far from the 2 × 40 MW × 1000 shed.
    CHECK(rep.start_obj.value_or(0.0) - rep.relax_obj.value_or(0.0) < 1000.0);
  }

  SUBCASE("guard off: the start sheds 40 MW per block")
  {
    const auto rep = solve(false);
    CHECK(rep.start_verified);
    CHECK_FALSE(rep.unserved_guard_ok.has_value());
    CHECK(rep.start_obj.value_or(0.0) - rep.relax_obj.value_or(0.0) > 50000.0);
  }
}

// ── Post-MIP unserved check (`mip_start.unserved_check`) ─────────────
//
// The guard above only controls the injected start.  A relative MIP gap still
// accepts an incumbent that sheds load whenever the shedding costs less than
// `mip_gap × |objective|`.  The fixture adds a fixed 1e7 cost (a large
// baseline, as a weekly UC has) so the 40 MW shed (cost 40 000) is 0.4 % of
// the objective: a 5 % gap accepts the shedding start the guard-off pipeline
// injects.

namespace
{

constexpr double baseline_cost = 1e7;

/// `make_guard_lp` plus a fixed column carrying `baseline_cost`.
[[nodiscard]] GuardLp make_check_lp(bool exclusive = false,
                                    double b_pmax = 100.0)
{
  auto g = make_guard_lp(exclusive, b_pmax);
  std::ignore = g.li.add_col(SparseCol {
      .lowb = 1.0,
      .uppb = 1.0,
      .cost = baseline_cost,
  });
  return g;
}

/// Inject the guard-off (shedding) start and solve the MIP at `gap`.
/// @return the MIP-start report (its `relax_served_load` is the reference).
[[nodiscard]] MipStartReport solve_with_shed_start(GuardLp& g,
                                                   std::span<const int> served,
                                                   double gap)
{
  MipStartOptions opts;
  opts.enabled = true;
  opts.unserved_guard.enabled = false;
  const SolverOptions relax_opts {.log_level = 0};
  auto rep = apply_mip_start(g.li, relax_opts, opts, {}, {}, nullptr, served);
  REQUIRE(rep.has_value());
  const SolverOptions mip_opts {
      .mip_gap = gap,
      .log_level = 0,
  };
  REQUIRE(g.li.resolve(mip_opts).has_value());
  REQUIRE(g.li.is_optimal());
  return *rep;
}

[[nodiscard]] double load_value(const GuardLp& g)
{
  return g.li.get_col_sol_raw()[static_cast<std::size_t>(g.load)];
}

}  // namespace

TEST_CASE("unserved_check options: JSON round-trip, merge, defaults")  // NOLINT
{
  SUBCASE("JSON round-trip")
  {
    MipStartOptions opts;
    opts.unserved_check.enabled = false;
    opts.unserved_check.tighten = false;
    opts.unserved_check.max_rounds = 7;
    opts.unserved_check.gap_fraction = 0.25;
    opts.unserved_check.min_gap = 1e-5;
    opts.unserved_check.min_unserved = 0.5;
    opts.unserved_check.tolerance = 1e-4;
    const auto back =
        daw::json::from_json<MipStartOptions>(daw::json::to_json(opts));
    CHECK(back.unserved_check.enabled.value_or(true) == false);
    CHECK(back.unserved_check.tighten.value_or(true) == false);
    CHECK(back.unserved_check.max_rounds.value_or(-1) == 7);
    CHECK(back.unserved_check.gap_fraction.value_or(-1.0)
          == doctest::Approx(0.25));
    CHECK(back.unserved_check.min_gap.value_or(-1.0) == doctest::Approx(1e-5));
    CHECK(back.unserved_check.min_unserved.value_or(-1.0)
          == doctest::Approx(0.5));
    CHECK(back.unserved_check.tolerance.value_or(-1.0)
          == doctest::Approx(1e-4));
  }

  SUBCASE("parsed from a monolithic_options block")
  {
    constexpr std::string_view json = R"({
      "mip_start": { "unserved_check": { "tighten": false } }
    })";
    const auto mono = daw::json::from_json<MonolithicOptions>(json);
    const auto ms = mono.mip_start.value_or(MipStartOptions {});
    CHECK(ms.unserved_check.tighten.value_or(true) == false);
    CHECK_FALSE(ms.unserved_check.enabled.has_value());
  }

  SUBCASE("merge: set fields override, unset fields keep")
  {
    MipStartOptions base;
    base.unserved_check.max_rounds = 2;
    base.unserved_check.gap_fraction = 0.1;
    MipStartOptions over;
    over.unserved_check.max_rounds = 5;
    base.merge(std::move(over));
    CHECK(base.unserved_check.max_rounds.value_or(-1) == 5);
    CHECK(base.unserved_check.gap_fraction.value_or(-1.0)
          == doctest::Approx(0.1));
  }

  SUBCASE("defaults are unset (check on at the consume site)")
  {
    const MipStartOptions opts;
    CHECK_FALSE(opts.unserved_check.enabled.has_value());
    CHECK_FALSE(opts.unserved_check.tighten.has_value());
  }
}

namespace
{
/// Some MIP solvers (HiGHS) improve past the injected shedding start
/// within the 5 % gap: then the shedding symptom cannot be reproduced and
/// only the no-shed invariant is checked.
[[nodiscard]] bool stopped_at_shed_start(const GuardLp& g)
{
  if (load_value(g) > 60.0 + 1e-6) {
    MESSAGE("MIP solver did not stop at the shedding start; skipped");
    CHECK(load_value(g) == doctest::Approx(100.0));
    return false;
  }
  return true;
}
}  // namespace

TEST_CASE(  // NOLINT
    "unserved_check: a gap that accepts a shedding incumbent is tightened")
{
  if (!have_mip_solver()) {
    MESSAGE("Skipping — no MIP solver available");
    return;
  }
  const std::vector<double> durations {1.0};
  const SolverOptions mip_opts {
      .mip_gap = 0.05,
      .log_level = 0,
  };

  SUBCASE("start sheds, the 5 % gap accepts it (the shedding symptom)")
  {
    auto g = make_check_lp();
    const std::vector<int> served {static_cast<int>(g.load)};
    const auto ms = solve_with_shed_start(g, served, 0.05);
    REQUIRE(ms.relax_served_load.size() == 1);
    // The relaxation serves the whole 100 MW.
    CHECK(ms.relax_served_load[0] == doctest::Approx(100.0));
    if (!stopped_at_shed_start(g)) {
      return;
    }
    // The solver stops at the injected start: 40 MW shed.
    CHECK(load_value(g) == doctest::Approx(60.0));

    MipUnservedCheck off;
    off.enabled = false;
    const auto rep_off = check_unserved_after_mip(
        g.li, mip_opts, off, served, durations, ms.relax_served_load);
    REQUIRE(rep_off.has_value());
    CHECK_FALSE(rep_off->ran);
    CHECK(load_value(g) == doctest::Approx(60.0));
  }

  SUBCASE("check on (default): re-solved, no unserved energy")
  {
    auto g = make_check_lp();
    const std::vector<int> served {static_cast<int>(g.load)};
    const auto ms = solve_with_shed_start(g, served, 0.05);
    if (!stopped_at_shed_start(g)) {
      return;
    }
    const auto rep = check_unserved_after_mip(g.li,
                                              mip_opts,
                                              MipUnservedCheck {},
                                              served,
                                              durations,
                                              ms.relax_served_load);
    REQUIRE(rep.has_value());
    CHECK(rep->ran);
    CHECK(rep->relaxation_reference);
    CHECK(rep->initial_unserved_mwh == doctest::Approx(40.0));
    CHECK(rep->initial_cost == doctest::Approx(40000.0));
    CHECK(rep->rounds >= 1);
    CHECK(rep->final_unserved_mwh == doctest::Approx(0.0));
    CHECK_FALSE(rep->accepted_with_unserved);
    // Gap tightened below half the shedding cost over the objective.
    CHECK(rep->final_mip_gap.value_or(1.0) <= 0.5 * 40000.0 / 9.9e6);
    // Invariant: the no-shed commitment exists and the result is it.
    CHECK(load_value(g) == doctest::Approx(100.0));
    CHECK(g.li.get_obj_value()
          == doctest::Approx(baseline_cost + served_start_obj));
    // The MIP itself is unchanged.
    CHECK(g.li.get_col_low_raw()[static_cast<std::size_t>(g.load)]
          == doctest::Approx(0.0));
    CHECK(g.li.is_integer(g.u_b));
  }

  SUBCASE("no relaxation reference: all unserved energy counts")
  {
    auto g = make_check_lp();
    const std::vector<int> served {static_cast<int>(g.load)};
    std::ignore = solve_with_shed_start(g, served, 0.05);
    const auto rep = check_unserved_after_mip(
        g.li, mip_opts, MipUnservedCheck {}, served, durations);
    REQUIRE(rep.has_value());
    CHECK_FALSE(rep->relaxation_reference);
    CHECK(rep->initial_unserved_mwh == doctest::Approx(40.0));
    CHECK(rep->final_unserved_mwh == doctest::Approx(0.0));
    CHECK(load_value(g) == doctest::Approx(100.0));
  }

  SUBCASE("block duration scales the reported energy")
  {
    auto g = make_check_lp();
    const std::vector<int> served {static_cast<int>(g.load)};
    const auto ms = solve_with_shed_start(g, served, 0.05);
    MipUnservedCheck report_only;
    report_only.tighten = false;
    const std::vector<double> two_hours {2.0};
    const auto rep = check_unserved_after_mip(
        g.li, mip_opts, report_only, served, two_hours, ms.relax_served_load);
    REQUIRE(rep.has_value());
    CHECK(rep->initial_unserved_mwh == doctest::Approx(80.0));
  }

  SUBCASE("tighten=false: reported, not re-solved (old result kept)")
  {
    auto g = make_check_lp();
    const std::vector<int> served {static_cast<int>(g.load)};
    const auto ms = solve_with_shed_start(g, served, 0.05);
    MipUnservedCheck report_only;
    report_only.tighten = false;
    const auto rep = check_unserved_after_mip(
        g.li, mip_opts, report_only, served, durations, ms.relax_served_load);
    REQUIRE(rep.has_value());
    CHECK(rep->ran);
    CHECK(rep->rounds == 0);
    CHECK(rep->accepted_with_unserved);
    CHECK(rep->final_unserved_mwh == doctest::Approx(40.0));
    CHECK(load_value(g) == doctest::Approx(60.0));
  }

  SUBCASE("max_rounds=0 behaves as report-only")
  {
    auto g = make_check_lp();
    const std::vector<int> served {static_cast<int>(g.load)};
    const auto ms = solve_with_shed_start(g, served, 0.05);
    MipUnservedCheck no_rounds;
    no_rounds.max_rounds = 0;
    const auto rep = check_unserved_after_mip(
        g.li, mip_opts, no_rounds, served, durations, ms.relax_served_load);
    REQUIRE(rep.has_value());
    CHECK(rep->rounds == 0);
    CHECK(rep->accepted_with_unserved);
  }

  SUBCASE("min_unserved above the shed: ignored")
  {
    auto g = make_check_lp();
    const std::vector<int> served {static_cast<int>(g.load)};
    const auto ms = solve_with_shed_start(g, served, 0.05);
    MipUnservedCheck coarse;
    coarse.min_unserved = 50.0;
    const auto rep = check_unserved_after_mip(
        g.li, mip_opts, coarse, served, durations, ms.relax_served_load);
    REQUIRE(rep.has_value());
    CHECK(rep->rounds == 0);
    CHECK_FALSE(rep->accepted_with_unserved);
    CHECK(load_value(g) == doctest::Approx(60.0));
  }
}

TEST_CASE(  // NOLINT
    "unserved_check: unavoidable or large shedding is never re-solved away")
{
  if (!have_mip_solver()) {
    MESSAGE("Skipping — no MIP solver available");
    return;
  }
  const std::vector<double> durations {1.0};

  SUBCASE("integrality forces shedding: kept, MIP optimum unchanged")
  {
    // `exclusive` + B pmax 60: no integer commitment serves 100 MW, the
    // relaxation does; the optimum sheds 40 MW.
    auto g = make_check_lp(/*exclusive=*/true, /*b_pmax=*/60.0);
    const std::vector<int> served {static_cast<int>(g.load)};
    const auto ms = solve_with_shed_start(g, served, 0.05);
    const SolverOptions mip_opts {
        .mip_gap = 0.05,
        .log_level = 0,
    };
    const auto rep = check_unserved_after_mip(g.li,
                                              mip_opts,
                                              MipUnservedCheck {},
                                              served,
                                              durations,
                                              ms.relax_served_load);
    REQUIRE(rep.has_value());
    // The 5 % gap lets the first MIP stop at the optimum (40 MWh shed) or
    // at the start (100 MWh): the solver decides.  Either way the check
    // ends at the unavoidable 40 MWh.
    CHECK(rep->initial_unserved_mwh >= doctest::Approx(40.0));
    CHECK(rep->final_unserved_mwh == doctest::Approx(40.0));
    // A tightened round proves the shedding is within C/2 of the
    // optimum; it is then kept (economic), not flagged.
    CHECK(rep->rounds <= 2);
    CHECK(load_value(g) == doctest::Approx(60.0));
  }

  SUBCASE("shedding costlier than the gap slack: no re-solve")
  {
    // No baseline: |objective| ≈ 59 400 and the 1 % slack (594) is far
    // below the 40 000 shedding cost, so the gap cannot be hiding it.
    auto g = make_guard_lp(/*exclusive=*/true, /*b_pmax=*/60.0);
    const std::vector<int> served {static_cast<int>(g.load)};
    const auto ms = solve_with_shed_start(g, served, 0.01);
    const SolverOptions mip_opts {
        .mip_gap = 0.01,
        .log_level = 0,
    };
    const auto rep = check_unserved_after_mip(g.li,
                                              mip_opts,
                                              MipUnservedCheck {},
                                              served,
                                              durations,
                                              ms.relax_served_load);
    REQUIRE(rep.has_value());
    CHECK(rep->ran);
    CHECK(rep->rounds == 0);
    CHECK_FALSE(rep->accepted_with_unserved);
    CHECK(rep->final_unserved_mwh == doctest::Approx(40.0));
  }

  SUBCASE("no served-load columns or pure LP: not run")
  {
    auto g = make_check_lp();
    const SolverOptions mip_opts {.log_level = 0};
    REQUIRE(g.li.resolve(mip_opts).has_value());
    const auto rep =
        check_unserved_after_mip(g.li, mip_opts, MipUnservedCheck {}, {}, {});
    REQUIRE(rep.has_value());
    CHECK_FALSE(rep->ran);
  }
}

TEST_CASE(  // NOLINT
    "unserved_check: SystemLP::resolve re-solves a shedding MIP result")
{
  const auto mip_solver = pick_mip_solver();
  if (mip_solver.empty()) {
    MESSAGE("Skipping — no MIP solver available");
    return;
  }
  // The two-unit fixture on top of a 1000 MW must-run unit at 1000 $/MWh:
  // the objective (~2 M$) dwarfs the 2 × 40 MW × 1000 $/MWh shedding of the
  // guard-off start, so a 5 % gap accepts it.
  const Simulation simulation = {
      .block_array =
          {
              {
                  .uid = Uid {0},
                  .duration = 1.0,
              },
              {
                  .uid = Uid {1},
                  .duration = 1.0,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {0},
                  .first_block = 0,
                  .count_block = 2,
                  .chronological = true,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {0},
              },
          },
  };
  System system;
  system.name = "UnservedCheck";
  system.bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };
  system.demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .lmax = 1100.0,
      },
  };
  system.generator_array = {
      {
          .uid = Uid {1},
          .name = "g_a",
          .bus = Uid {1},
          .pmin = 0.0,
          .pmax = 60.0,
          .gcost = 10.0,
          .capacity = 60.0,
      },
      {
          .uid = Uid {2},
          .name = "g_b",
          .bus = Uid {1},
          .pmin = 0.0,
          .pmax = 100.0,
          .gcost = 20.0,
          .capacity = 100.0,
      },
      {
          .uid = Uid {3},
          .name = "g_must_run",
          .bus = Uid {1},
          .pmin = 1000.0,
          .pmax = 1000.0,
          .gcost = 1000.0,
          .capacity = 1000.0,
      },
  };
  system.commitment_array = {
      {
          .uid = Uid {1},
          .name = "c_a",
          .generator = Uid {1},
          .initial_status = 1.0,
      },
      {
          .uid = Uid {2},
          .name = "c_b",
          .generator = Uid {2},
          .noload_cost = 500.0,
          .initial_status = 0.0,
      },
  };

  struct Outcome
  {
    double obj {0.0};
    std::optional<UnservedCheckReport> check {};
  };
  const auto solve = [&](std::optional<bool> check)
  {
    PlanningOptions poptions;
    poptions.model_options.demand_fail_cost = 1000.0;
    poptions.model_options.use_single_bus = true;
    poptions.model_options.scale_objective = 1.0;
    poptions.lp_matrix_options.solver_name = mip_solver;
    poptions.monolithic_options.mip_start.emplace();
    poptions.monolithic_options.mip_start->enabled = true;
    // The earlier start: it sheds 40 MW per block.
    poptions.monolithic_options.mip_start->unserved_guard.enabled = false;
    poptions.monolithic_options.mip_start->unserved_check.enabled = check;
    PlanningOptionsLP options(std::move(poptions));
    SimulationLP simulation_lp(simulation, options);
    SystemLP system_lp(system, simulation_lp);
    const auto result = system_lp.resolve(SolverOptions {
        .mip_gap = 0.05,
        .log_level = 0,
    });
    REQUIRE(result.has_value());
    return Outcome {
        .obj = system_lp.linear_interface().get_obj_value(),
        .check = system_lp.last_unserved_check_report(),
    };
  };

  const auto on = solve(std::nullopt);
  const auto off = solve(false);
  // Served: 2 × (1000·1000 + 60·10 + 40·20 + 500) = 2 003 800.
  constexpr double served_obj = 2.0 * (1.0e6 + 600.0 + 800.0 + 500.0);

  // The start sheds 40 MW in both blocks; within the 5 % gap the solver
  // may return it as is (CPLEX, CBC) or improve one block before it stops
  // (HiGHS 1.16): either way at least one block sheds.  One shedding block
  // costs 40 MW × 1000 $/MWh minus B's avoided cost (40 · 20 + 500).
  constexpr double block_shed_cost = (40.0 * 1000.0) - ((40.0 * 20.0) + 500.0);

  SUBCASE("check off (old behaviour): the gap accepts a shedding result")
  {
    CHECK_FALSE(off.check.has_value());
    CHECK(off.obj > served_obj + (0.9 * block_shed_cost));
  }

  SUBCASE("check on (default): re-solved, no unserved energy")
  {
    REQUIRE(on.check.has_value());
    const auto rep = on.check.value_or(UnservedCheckReport {});
    CHECK(rep.ran);
    CHECK(rep.relaxation_reference);
    // 40 MWh (one block) or 80 MWh (both), as above.
    CHECK(rep.initial_unserved_mwh >= 40.0 - 1e-3);
    CHECK(rep.initial_unserved_mwh <= 80.0 + 1e-3);
    CHECK(rep.rounds >= 1);
    CHECK(rep.final_unserved_mwh == doctest::Approx(0.0));
    CHECK_FALSE(rep.accepted_with_unserved);
    CHECK(on.obj == doctest::Approx(served_obj));
  }
}

}  // namespace mip_start_unserved_guard_test
