/**
 * @file      test_cascade_method.hpp
 * @brief     Unit tests for the multi-level CascadePlanningMethod
 * @date      2026-03-22
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_options_lp.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

// ─── Data structure tests ───────────────────────────────────────────────────
//
// Note: Default-construction and merge tests for ModelOptions,
// CascadeTransition, CascadeLevelMethod, CascadeLevel, and CascadeOptions
// are covered authoritatively in test_model_options.cpp and
// test_cascade_options.cpp.  Only tests specific to this file's subject
// (CascadePlanningMethod, JSON/factory/integration) live here.

TEST_CASE("MethodType::cascade enum")  // NOLINT
{
  using namespace gtopt;

  SUBCASE("cascade value is 2")
  {
    CHECK(static_cast<int>(MethodType::cascade) == 2);
  }

  SUBCASE("enum_from_name recognizes cascade")
  {
    CHECK(enum_from_name<MethodType>("cascade") == MethodType::cascade);
  }
}

// ─── PlanningOptionsLP accessor tests
// ───────────────────────────────────────────────

TEST_CASE("PlanningOptionsLP cascade_levels empty by default")  // NOLINT
{
  using namespace gtopt;

  const PlanningOptionsLP options_lp;
  CHECK(!options_lp.has_cascade_levels());
  CHECK(options_lp.cascade_levels().empty());
}

// ─── JSON parsing tests ────────────────────────────────────────────────────

TEST_CASE("JSON parsing of cascade method")  // NOLINT
{
  using namespace gtopt;

  constexpr std::string_view json_str = R"json(
  {
    "options": {
      "method": "cascade"
    }
  }
  )json";

  const auto planning = parse_planning_json(json_str);
  const PlanningOptionsLP options_lp(planning.options);
  CHECK(options_lp.method_type_enum() == MethodType::cascade);
}

TEST_CASE("JSON parsing of cascade levels")  // NOLINT
{
  using namespace gtopt;

  constexpr std::string_view json_str = R"json(
  {
    "options": {
      "method": "cascade",
      "cascade_options": {
        "sddp_options": {
          "max_iterations": 50,
          "convergence_tol": 0.005
        },
        "level_array": [
          {
            "name": "fast_benders",
            "model_options": {
              "use_single_bus": true,
              "use_kirchhoff": false
            },
            "sddp_options": {
              "max_iterations": 10,
              "apertures": [],
              "convergence_tol": 0.01
            }
          },
          {
            "name": "full_sddp",
            "model_options": {
              "use_kirchhoff": true,
              "use_line_losses": true
            },
            "sddp_options": {
              "max_iterations": 30,
              "apertures": [1, 2, 3, 4, 5]
            },
            "transition": {
              "inherit_optimality_cuts": -1
            }
          }
        ]
      }
    }
  }
  )json";

  const auto planning = parse_planning_json(json_str);
  const PlanningOptionsLP options_lp(planning.options);

  REQUIRE(options_lp.has_cascade_levels());
  const auto& levels = options_lp.cascade_levels();
  REQUIRE(levels.size() == 2);

  SUBCASE("cascade global options parsed")
  {
    const auto& csddp = options_lp.cascade_sddp_options();
    CHECK(csddp.max_iterations.value_or(0) == 50);
    CHECK(csddp.convergence_tol.value_or(0.0) == doctest::Approx(0.005));
  }

  SUBCASE("level 0 parsed correctly")
  {
    CHECK(levels[0].name.value_or("") == "fast_benders");
    CHECK(levels[0].model_options.has_value());
    const auto m0 = levels[0].model_options.value_or(ModelOptions {});
    CHECK(m0.use_single_bus.value_or(false) == true);
    CHECK(m0.use_kirchhoff.value_or(true) == false);
    CHECK(levels[0].sddp_options.has_value());
    const auto s0 = levels[0].sddp_options.value_or(CascadeLevelMethod {});
    CHECK(s0.max_iterations.value_or(0) == 10);
    CHECK((s0.apertures && s0.apertures->empty()));
  }

  SUBCASE("level 1 transition parsed correctly")
  {
    CHECK(levels[1].transition.has_value());
    const auto trans = levels[1].transition.value_or(CascadeTransition {});
    CHECK(trans.inherit_optimality_cuts.value_or(0) == -1);
  }
}

TEST_CASE("JSON parsing of cascade level active field")  // NOLINT
{
  using namespace gtopt;

  // Exercises the CascadeLevel `active` OptBool wired through
  // json_cascade_options.hpp and consumed by cascade_method.cpp:
  //   `if (!level.active.value_or(true)) continue;`
  //
  // Verifies three modes: active=false (skip), active=true (explicit
  // run), and omitted (defaults to run).  This test guards the JSON
  // binding from silently dropping the field.
  constexpr std::string_view json_str = R"json(
  {
    "options": {
      "method": "cascade",
      "cascade_options": {
        "level_array": [
          {"name": "disabled", "active": false},
          {"name": "enabled", "active": true},
          {"name": "default"}
        ]
      }
    }
  }
  )json";

  const auto planning = parse_planning_json(json_str);
  const PlanningOptionsLP options_lp(planning.options);

  REQUIRE(options_lp.has_cascade_levels());
  const auto& levels = options_lp.cascade_levels();
  REQUIRE(levels.size() == 3);

  SUBCASE("active=false parsed")
  {
    CHECK(levels[0].name.value_or("") == "disabled");
    REQUIRE(levels[0].active.has_value());
    CHECK(levels[0].active.value_or(true) == false);
  }

  SUBCASE("active=true parsed")
  {
    CHECK(levels[1].name.value_or("") == "enabled");
    REQUIRE(levels[1].active.has_value());
    CHECK(levels[1].active.value_or(true) == true);
  }

  SUBCASE("active omitted defaults to active")
  {
    CHECK(levels[2].name.value_or("") == "default");
    CHECK_FALSE(levels[2].active.has_value());
    // cascade_method.cpp uses `value_or(true)` so absent → active.
    CHECK(levels[2].active.value_or(true) == true);
  }
}

TEST_CASE("JSON cascade options with empty levels uses defaults")  // NOLINT
{
  using namespace gtopt;

  constexpr std::string_view json_str = R"json(
  {
    "options": {
      "method": "cascade"
    }
  }
  )json";

  const auto planning = parse_planning_json(json_str);
  const PlanningOptionsLP options_lp(planning.options);
  CHECK(!options_lp.has_cascade_levels());
}

// ─── Factory tests ──────────────────────────────────────────────────────────

TEST_CASE("make_planning_method factory - cascade")  // NOLINT
{
  using namespace gtopt;

  PlanningOptions opts;
  opts.method = MethodType::cascade;
  opts.sddp_options.max_iterations = OptInt {20};

  const PlanningOptionsLP options_lp(std::move(opts));
  auto solver = make_planning_method(options_lp);
  REQUIRE(solver != nullptr);
}

TEST_CASE("make_planning_method factory - cascade single phase falls back")
// NOLINT
{
  using namespace gtopt;

  PlanningOptions opts;
  opts.method = MethodType::cascade;
  const PlanningOptionsLP options_lp(std::move(opts));

  auto solver = make_planning_method(options_lp, 1);
  REQUIRE(solver != nullptr);
}

// ─── Solver integration tests ───────────────────────────────────────────────

TEST_CASE("CascadePlanningMethod basic 3-phase hydro")  // NOLINT
{
  using namespace gtopt;

  auto planning = make_3phase_hydro_planning();
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 20;
  sddp_opts.convergence_tol = 0.01;
  sddp_opts.apertures = std::vector<Uid> {};  // no apertures

  // Use a simple 2-level cascade for the test
  CascadeOptions cascade_opts;
  cascade_opts.level_array = {
      CascadeLevel {
          .name = OptName {"benders"},
          .model_options =
              ModelOptions {
                  .use_single_bus = OptBool {true},
              },
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {5},
                  .apertures = Array<Uid> {},  // no apertures
                  .convergence_tol = OptReal {0.01},
              },
      },
      CascadeLevel {
          .name = OptName {"sddp"},
          .model_options =
              ModelOptions {
                  .use_single_bus = OptBool {true},
              },
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {10},
                  .apertures = Array<Uid> {},  // no apertures
                  .convergence_tol = OptReal {0.01},
              },
          .transition =
              CascadeTransition {
                  .inherit_optimality_cuts = OptInt {-1},
              },
      },
  };

  CascadePlanningMethod solver(std::move(sddp_opts), std::move(cascade_opts));

  const SolverOptions lp_opts;
  auto result = solver.solve(planning_lp, lp_opts);

  SUBCASE("solve succeeds")
  {
    REQUIRE(result.has_value());
  }

  SUBCASE("has iteration results")
  {
    CHECK(!solver.all_results().empty());
  }

  SUBCASE("iteration count within budget")
  {
    // 2 levels: (5 iters + 1 final fwd) + (10 iters + 1 final fwd) = 17
    CHECK(solver.all_results().size() <= 17);
  }

  SUBCASE("iteration indices are strictly monotonic across levels")
  {
    // Regression test for the cascade iteration_offset_hint wiring:
    // each level's SDDPMethod must receive a global iteration offset so
    // its training indices start past the previous level's range.
    // Without the wiring, every level's first iteration_index is 0 and
    // save_cuts_for_iteration stacks cuts from different levels under
    // the same index in m_cut_store_.
    REQUIRE(result.has_value());
    const auto& all = solver.all_results();
    REQUIRE(!all.empty());
    for (std::size_t i = 1; i < all.size(); ++i) {
      const auto prev = static_cast<Index>(all[i - 1].iteration_index);
      const auto curr = static_cast<Index>(all[i].iteration_index);
      CHECK(curr > prev);
    }
  }
}

TEST_CASE("CascadePlanningMethod with empty options = single level")  // NOLINT
{
  using namespace gtopt;

  // Empty CascadeOptions should be equivalent to one level with
  // the base SDDP solver and default model options.
  auto planning1 = make_3phase_hydro_planning();
  PlanningLP planning_lp1(std::move(planning1));

  SDDPOptions sddp_opts1 = gtopt::test::engine_sddp_options();
  sddp_opts1.max_iterations = 10;
  sddp_opts1.convergence_tol = 0.01;
  sddp_opts1.apertures = std::vector<Uid> {};

  // Direct SDDP
  SDDPMethod direct_solver(planning_lp1, sddp_opts1);
  const SolverOptions lp_opts;
  auto direct_result = direct_solver.solve(lp_opts);

  // Empty cascade
  auto planning2 = make_3phase_hydro_planning();
  PlanningLP planning_lp2(std::move(planning2));

  SDDPOptions sddp_opts2 = gtopt::test::engine_sddp_options();
  sddp_opts2.max_iterations = 10;
  sddp_opts2.convergence_tol = 0.01;
  sddp_opts2.apertures = std::vector<Uid> {};

  CascadePlanningMethod cascade_solver(std::move(sddp_opts2),
                                       CascadeOptions {});
  auto cascade_result = cascade_solver.solve(planning_lp2, lp_opts);

  REQUIRE(direct_result.has_value());
  REQUIRE(cascade_result.has_value());
  CHECK(direct_result->size() == cascade_solver.all_results().size());
}

TEST_CASE("CascadePlanningMethod 5-phase reservoir")  // NOLINT
{
  using namespace gtopt;

  auto planning = make_5phase_reservoir_planning();
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 25;
  sddp_opts.convergence_tol = 0.01;
  sddp_opts.apertures = std::vector<Uid> {};  // no apertures

  // Simple 2-level for the test
  CascadeOptions cascade_opts;
  cascade_opts.level_array = {
      CascadeLevel {
          .name = OptName {"benders"},
          .model_options =
              ModelOptions {
                  .use_single_bus = OptBool {true},
              },
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {8},
                  .apertures = Array<Uid> {},  // no apertures
              },
      },
      CascadeLevel {
          .name = OptName {"sddp"},
          .model_options =
              ModelOptions {
                  .use_single_bus = OptBool {true},
              },
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {15},
                  .apertures = Array<Uid> {},  // no apertures
              },
          .transition =
              CascadeTransition {
                  .inherit_optimality_cuts = OptInt {-1},
              },
      },
  };

  CascadePlanningMethod solver(std::move(sddp_opts), std::move(cascade_opts));

  const SolverOptions lp_opts;
  auto result = solver.solve(planning_lp, lp_opts);

  SUBCASE("solve succeeds")
  {
    REQUIRE(result.has_value());
  }

  SUBCASE("has results")
  {
    CHECK(solver.all_results().size() > 1);
  }
}

// Note: merge-semantics tests for CascadeLevelMethod, CascadeTransition,
// CascadeOptions, and ModelOptions are covered in test_cascade_options.cpp
// and test_model_options.cpp.

// ─── SDDP option resolution: base → cascade global → per-level ────────────

TEST_CASE("CascadePlanningMethod SDDP option priority chain")  // NOLINT
{
  using namespace gtopt;

  // This test verifies the 3-layer priority:
  // base SDDPOptions → cascade global → per-level CascadeLevelMethod.
  // Since build_level_sddp_opts is private, we test through solve()
  // and verify the solver's effective options via all_results().

  auto planning = make_3phase_hydro_planning();
  PlanningLP planning_lp(std::move(planning));

  SUBCASE("cascade global overrides base max_iterations")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.max_iterations = 100;
    base.convergence_tol = 0.01;
    base.apertures = std::vector<Uid> {};

    CascadeOptions cascade;
    cascade.sddp_options.max_iterations = OptInt {3};  // global budget
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"only_level"},
            .model_options =
                ModelOptions {
                    .use_single_bus = OptBool {true},
                },
            .sddp_options =
                CascadeLevelMethod {
                    .apertures = Array<Uid> {},
                },
        },
    };

    CascadePlanningMethod solver(std::move(base), std::move(cascade));
    const SolverOptions lp_opts;
    auto result = solver.solve(planning_lp, lp_opts);
    REQUIRE(result.has_value());
    // Cascade global max_iterations=3 + 1 final forward pass per level
    CHECK(solver.all_results().size() <= 4);
  }

  SUBCASE("per-level overrides cascade global max_iterations")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.max_iterations = 100;
    base.convergence_tol = 0.01;
    base.apertures = std::vector<Uid> {};

    CascadeOptions cascade;
    cascade.sddp_options.max_iterations = OptInt {50};  // global budget
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"limited_level"},
            .model_options =
                ModelOptions {
                    .use_single_bus = OptBool {true},
                },
            .sddp_options =
                CascadeLevelMethod {
                    .max_iterations = OptInt {2},  // per-level override
                    .apertures = Array<Uid> {},
                },
        },
    };

    CascadePlanningMethod solver(std::move(base), std::move(cascade));
    const SolverOptions lp_opts;
    auto result = solver.solve(planning_lp, lp_opts);
    REQUIRE(result.has_value());
    // Per-level max_iterations=2 + 1 final forward pass per level
    CHECK(solver.all_results().size() <= 3);
  }

  SUBCASE("base convergence_tol used when no overrides")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.max_iterations = 20;
    base.convergence_tol = 0.5;  // very loose → should converge quickly
    base.apertures = std::vector<Uid> {};

    CascadeOptions cascade;
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"loose_tol"},
            .model_options =
                ModelOptions {
                    .use_single_bus = OptBool {true},
                },
            .sddp_options =
                CascadeLevelMethod {
                    .apertures = Array<Uid> {},
                },
        },
    };

    CascadePlanningMethod solver(std::move(base), std::move(cascade));
    const SolverOptions lp_opts;
    auto result = solver.solve(planning_lp, lp_opts);
    REQUIRE(result.has_value());
    // Loose tolerance should converge in fewer iterations than max
    CHECK(solver.all_results().size() < 20);
  }
}

// ─── Empty cascade_opts uses default 4 levels ──────────────────────────────

TEST_CASE("CascadePlanningMethod empty CascadeOptions = single level")
// NOLINT
{
  using namespace gtopt;
  // NOLINTBEGIN(modernize-use-designated-initializers)

  // Empty cascade options should behave as a single level with
  // the base SDDP solver and default model options.
  auto planning1 = make_3phase_hydro_planning();
  PlanningLP planning_lp1(std::move(planning1));

  SDDPOptions sddp_opts1 = gtopt::test::engine_sddp_options();
  sddp_opts1.max_iterations = 5;
  sddp_opts1.convergence_tol = 0.01;
  sddp_opts1.apertures = std::vector<Uid> {};

  SDDPMethod direct_solver(planning_lp1, sddp_opts1);
  const SolverOptions lp_opts;
  auto direct_result = direct_solver.solve(lp_opts);

  auto planning2 = make_3phase_hydro_planning();
  PlanningLP planning_lp2(std::move(planning2));

  SDDPOptions sddp_opts2 = gtopt::test::engine_sddp_options();
  sddp_opts2.max_iterations = 5;
  sddp_opts2.convergence_tol = 0.01;
  sddp_opts2.apertures = std::vector<Uid> {};

  CascadePlanningMethod cascade_solver(std::move(sddp_opts2),
                                       CascadeOptions {});
  auto cascade_result = cascade_solver.solve(planning_lp2, lp_opts);

  REQUIRE(direct_result.has_value());
  REQUIRE(cascade_result.has_value());
  CHECK(direct_result->size() == cascade_solver.all_results().size());
}

// ─── build_level_sddp_opts priority chain: stationary_window, elastic_mode,
//     elastic_penalty ────────────────────────────────────────────────────────
//
// ``build_level_sddp_opts`` is private on ``CascadePlanningMethod``.  We
// expose it through a thin testable subclass declared in this anonymous
// namespace so we can pin the 3-layer priority chain:
//   base SDDPOptions → cascade-global CascadeLevelMethod defaults →
//   per-level CascadeLevelMethod overrides.

class TestableCascade : public CascadePlanningMethod
{
public:
  using CascadePlanningMethod::CascadePlanningMethod;

  /// Expose the private helper for white-box unit testing.
  [[nodiscard]] auto test_build_level_sddp_opts(
      const std::optional<CascadeLevelMethod>& level_solver,
      int remaining_budget = -1,
      std::size_t level_index = 0) const -> SDDPOptions
  {
    return build_level_sddp_opts(level_solver, remaining_budget, level_index);
  }
};

TEST_CASE(  // NOLINT
    "CascadePlanningMethod build_level_sddp_opts new fields")
{
  SUBCASE("per-level overrides all 5 new fields")
  {
    // Base: all defaults (stationary_tol=0.005, stationary_window=4,
    // elastic_filter_mode=single_cut, elastic_penalty=1000).
    SDDPOptions base = gtopt::test::engine_sddp_options();
    CascadeOptions cascade;

    TestableCascade solver(std::move(base), std::move(cascade));

    CascadeLevelMethod level;
    level.stationary_tol = OptReal {0.08};
    level.stationary_lb_tol = OptReal {0.50};
    level.stationary_window = OptInt {2};
    level.elastic_mode = OptName {"multi_cut"};
    level.elastic_penalty = OptReal {750.0};

    const auto opts = solver.test_build_level_sddp_opts(level);

    CHECK(opts.stationary_tol == doctest::Approx(0.08));
    CHECK(opts.stationary_lb_tol == doctest::Approx(0.50));
    CHECK(opts.stationary_window == 2);
    // ``opts`` is the internal solver ``SDDPOptions`` (sddp_types.hpp),
    // where the field is ``elastic_filter_mode`` (non-optional enum),
    // NOT the JSON-binding ``elastic_mode`` (OptName) used at the
    // ``CascadeLevelMethod`` overlay surface.  ``build_level_sddp_opts``
    // is the boundary that parses the string into the enum.
    CHECK(opts.elastic_filter_mode == ElasticFilterMode::multi_cut);
    CHECK(opts.elastic_penalty == doctest::Approx(750.0));
  }

  SUBCASE("stationary_stop_with_fcuts: level > cascade-global > base")
  {
    const auto level_rule =
        [](std::optional<bool> base, OptBool global, OptBool level_value)
    {
      SDDPOptions b = gtopt::test::engine_sddp_options();
      if (base.has_value()) {
        b.stationary_stop_with_fcuts = *base;
      }
      CascadeOptions cascade;
      cascade.sddp_options.stationary_stop_with_fcuts = global;
      const TestableCascade solver(std::move(b), std::move(cascade));
      CascadeLevelMethod level;
      level.stationary_stop_with_fcuts = level_value;
      return solver.test_build_level_sddp_opts(level)
          .stationary_stop_with_fcuts;
    };
    CHECK(level_rule({}, {}, {}));
    CHECK_FALSE(level_rule(false, {}, {}));
    CHECK_FALSE(level_rule({}, false, {}));
    CHECK(level_rule(false, true, {}));
    CHECK(level_rule({}, false, true));
    CHECK_FALSE(level_rule({}, true, false));
  }

  SUBCASE("cascade-global wins when per-level stationary_tol is absent")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.stationary_tol = 0.005;  // base default

    CascadeOptions cascade;
    cascade.sddp_options.stationary_tol = OptReal {0.04};  // cascade global

    TestableCascade solver(std::move(base), std::move(cascade));

    // Per-level leaves stationary_tol unset → cascade global should win.
    CascadeLevelMethod level;
    level.convergence_tol = OptReal {0.01};  // set something else

    const auto opts = solver.test_build_level_sddp_opts(level);

    CHECK(opts.stationary_tol == doctest::Approx(0.04));
  }

  SUBCASE("base wins when per-level and cascade-global stationary_tol absent")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.stationary_tol = 0.005;  // base is the only source

    CascadeOptions cascade;
    // cascade.sddp_options.stationary_tol is absent

    TestableCascade solver(std::move(base), std::move(cascade));

    // Per-level also absent → base should be preserved.
    const auto opts = solver.test_build_level_sddp_opts(std::nullopt);

    CHECK(opts.stationary_tol == doctest::Approx(0.005));
  }

  SUBCASE("remaining_budget caps max_iterations")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.max_iterations = 100;

    CascadeOptions cascade;
    TestableCascade solver(std::move(base), std::move(cascade));

    CascadeLevelMethod level;
    level.max_iterations = OptInt {50};

    // remaining_budget = 10 must clamp the 50 per-level value.
    const auto opts = solver.test_build_level_sddp_opts(level, 10);
    CHECK(opts.max_iterations == 10);
  }

  SUBCASE("remaining_budget = -1 does not clamp")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.max_iterations = 100;

    CascadeOptions cascade;
    TestableCascade solver(std::move(base), std::move(cascade));

    CascadeLevelMethod level;
    level.max_iterations = OptInt {30};

    const auto opts = solver.test_build_level_sddp_opts(level, -1);
    CHECK(opts.max_iterations == 30);
  }
}

TEST_CASE(  // NOLINT
    "CascadePlanningMethod build_level_sddp_opts level-0 iteration default")
{
  // cascade level 0 builds the global lower bound from
  // scratch; with no per-level cap and no global budget it gets a
  // larger default iteration budget than later levels.  The value
  // comes from the [sddp] max-iterations-level0 built-in default.

  SUBCASE("level 0 without any cap gets the level-0 default")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.max_iterations = 100;

    CascadeOptions cascade;
    TestableCascade solver(std::move(base), std::move(cascade));

    const auto opts =
        solver.test_build_level_sddp_opts(CascadeLevelMethod {}, -1, 0);
    CHECK(opts.max_iterations == 500);
  }

  SUBCASE("level 1 keeps the base default")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.max_iterations = 100;

    CascadeOptions cascade;
    TestableCascade solver(std::move(base), std::move(cascade));

    const auto opts =
        solver.test_build_level_sddp_opts(CascadeLevelMethod {}, -1, 1);
    CHECK(opts.max_iterations == 100);
  }

  SUBCASE("explicit per-level cap wins at level 0")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.max_iterations = 100;

    CascadeOptions cascade;
    TestableCascade solver(std::move(base), std::move(cascade));

    CascadeLevelMethod level;
    level.max_iterations = OptInt {30};

    const auto opts = solver.test_build_level_sddp_opts(level, -1, 0);
    CHECK(opts.max_iterations == 30);
  }

  SUBCASE("a set global budget keeps the base default at level 0")
  {
    // The global max_iterations is a budget, not a per-level default:
    // when it is set, level 0 inherits the plain base default like
    // every other level and the budget caps the total.
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.max_iterations = 100;

    CascadeOptions cascade;
    cascade.sddp_options.max_iterations = OptInt {200};
    TestableCascade solver(std::move(base), std::move(cascade));

    const auto opts =
        solver.test_build_level_sddp_opts(CascadeLevelMethod {}, -1, 0);
    CHECK(opts.max_iterations == 100);
  }

  SUBCASE("no level_solver keeps the base default")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.max_iterations = 100;

    CascadeOptions cascade;
    TestableCascade solver(std::move(base), std::move(cascade));

    const auto opts = solver.test_build_level_sddp_opts(std::nullopt, -1, 0);
    CHECK(opts.max_iterations == 100);
  }

  SUBCASE("remaining budget still caps the level-0 default")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.max_iterations = 100;

    CascadeOptions cascade;
    TestableCascade solver(std::move(base), std::move(cascade));

    const auto opts =
        solver.test_build_level_sddp_opts(CascadeLevelMethod {}, 10, 0);
    CHECK(opts.max_iterations == 10);
  }
}

TEST_CASE(  // NOLINT
    "CascadePlanningMethod build_level_sddp_opts per-level solver options")
{
  SDDPOptions base = gtopt::test::engine_sddp_options();
  base.forward_solver_options = SolverOptions {
      .algorithm = LPAlgo::dual,
      .barrier_eps = 1e-8,
      .barrier_solver = BarrierSolver::ipx,
  };
  TestableCascade solver(std::move(base), CascadeOptions {});

  SUBCASE("no per-level options: the base is kept")
  {
    const auto opts = solver.test_build_level_sddp_opts(CascadeLevelMethod {});
    REQUIRE(opts.forward_solver_options.has_value());
    CHECK(opts.forward_solver_options.value_or(SolverOptions {}).barrier_solver
          == BarrierSolver::ipx);
    CHECK_FALSE(opts.backward_solver_options.has_value());
  }

  SUBCASE("the level's optional fields win; the rest is inherited")
  {
    CascadeLevelMethod level;
    level.forward_solver_options = SolverOptions {
        .barrier_solver = BarrierSolver::hipo,
        .mip_lp_algorithm = LPAlgo::barrier,
    };
    level.backward_solver_options = SolverOptions {
        .mip_heuristic_effort = 0.4,
    };
    const auto opts = solver.test_build_level_sddp_opts(level);
    REQUIRE(opts.forward_solver_options.has_value());
    const auto fwd = opts.forward_solver_options.value_or(SolverOptions {});
    CHECK(fwd.barrier_solver == BarrierSolver::hipo);
    CHECK(fwd.mip_lp_algorithm == LPAlgo::barrier);
    CHECK(fwd.algorithm == LPAlgo::dual);  // base, not per-level
    CHECK(fwd.barrier_eps.value_or(0.0) == doctest::Approx(1e-8));
    REQUIRE(opts.backward_solver_options.has_value());
    CHECK(opts.backward_solver_options.value_or(SolverOptions {})
              .mip_heuristic_effort.value_or(-1.0)
          == doctest::Approx(0.4));
  }
}

TEST_CASE(  // NOLINT
    "CascadePlanningMethod build_level_sddp_opts aperture_chunk_mode by name")
{
  SUBCASE("per-level chunked + K replaces the inherited per_scene")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.aperture_chunk_mode = ApertureChunkMode::per_scene;
    TestableCascade solver(std::move(base), CascadeOptions {});

    CascadeLevelMethod level;
    level.aperture_chunk_mode = OptName {"chunked"};
    level.aperture_chunk_size = OptInt {4};

    const auto opts = solver.test_build_level_sddp_opts(level);
    CHECK(opts.aperture_chunk_mode.value_or(ApertureChunkMode::per_scene)
          == ApertureChunkMode::chunked);
    CHECK(opts.aperture_chunk_size == 4);
  }

  SUBCASE("per-level per_aperture drops an inherited K")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.aperture_chunk_mode = ApertureChunkMode::chunked;
    base.aperture_chunk_size = 8;
    TestableCascade solver(std::move(base), CascadeOptions {});

    CascadeLevelMethod level;
    level.aperture_chunk_mode = OptName {"per_aperture"};

    const auto opts = solver.test_build_level_sddp_opts(level);
    CHECK(opts.aperture_chunk_mode.value_or(ApertureChunkMode::chunked)
          == ApertureChunkMode::per_aperture);
    CHECK(opts.aperture_chunk_size == 0);
  }

  SUBCASE("an unknown mode name is rejected")
  {
    const TestableCascade solver(gtopt::test::engine_sddp_options(),
                                 CascadeOptions {});
    CascadeLevelMethod level;
    level.aperture_chunk_mode = OptName {"per_planet"};
    CHECK_THROWS_AS((void)solver.test_build_level_sddp_opts(level),
                    std::invalid_argument);
  }
}

}  // anonymous namespace

// NOLINTEND(modernize-use-designated-initializers)

TEST_CASE("Cascade: a level that inherits use_line_losses = false")  // NOLINT
{
  // transport level: use_line_losses = false; full_network does not set
  // it, the global options name a loss mode → loud error
  ModelOptions global;
  global.line_losses_mode = OptName {"tangent_signed_flow"};
  ModelOptions transport;
  transport.use_line_losses = false;
  ModelOptions full;
  full.use_kirchhoff = true;
  auto eff = global;
  eff.merge(transport);
  eff.merge(full);
  const auto err =
      cascade_inherited_loss_off("full_network", full, eff, "transport");
  REQUIRE(err.has_value());
  CHECK(err.value_or("").find("'transport'") != std::string::npos);
  CHECK(err.value_or("").find("tangent_signed_flow") != std::string::npos);
  CHECK(err.value_or("").find("'full_network'") != std::string::npos);
  // the level that sets the flag itself (the transport level, or a
  // full_network with use_line_losses = true) is fine
  CHECK_FALSE(
      cascade_inherited_loss_off("transport", transport, eff, "transport"));
  full.use_line_losses = true;
  auto eff2 = global;
  eff2.merge(transport);
  eff2.merge(full);
  CHECK_FALSE(cascade_inherited_loss_off("full_network", full, eff2, "x"));
  // no loss mode, mode none, or a global false: no error
  auto none = eff;
  none.line_losses_mode = OptName {"none"};
  CHECK_FALSE(cascade_inherited_loss_off("l", ModelOptions {}, none, "t"));
  auto unset = eff;
  unset.line_losses_mode = {};
  CHECK_FALSE(cascade_inherited_loss_off("l", ModelOptions {}, unset, "t"));
  CHECK_FALSE(cascade_inherited_loss_off("l", ModelOptions {}, eff, ""));
}

TEST_CASE("cascade_levels.csv: tricky level names round-trip")  // NOLINT
{
  const std::string tricky = "L0, \"reduced\"\nnet";
  std::vector<CascadeLevelStats> stats(2);
  stats[0].name = "L0_plain";
  stats[0].iterations = 3;
  stats[0].lower_bound = 1.0 / 3.0;
  stats[0].elapsed_s = 1.25;
  stats[1].name = tricky;
  stats[1].converged = true;
  stats[1].inherited.lb_check_failed = true;

  SUBCASE("plain names keep the historical bytes")
  {
    const auto csv = cascade_levels_csv_table({stats[0]}).to_csv().value_or("");
    CHECK(csv.starts_with("level,name,iterations,lower_bound,"));
    CHECK(csv.contains("\n0,L0_plain,3,0.33333333333333331,0,0,0,0,1.250,"));
  }

  SUBCASE("a name with comma, quote and newline is quoted by Arrow")
  {
    const auto csv = cascade_levels_csv_table(stats).to_csv();
    REQUIRE(csv.has_value());
    const auto back = read_csv_strings(*csv);
    REQUIRE(back.has_value());
    REQUIRE(back->rows.size() == 2);
    CHECK(back->at(0, "name") == "L0_plain");
    CHECK(back->at(1, "name") == tricky);
    CHECK(back->at(1, "level") == "1");
    CHECK(back->at(1, "converged") == "1");
    CHECK(back->at(1, "inherited_lb_check_failed") == "1");
    CHECK(std::stod(back->at(0, "lower_bound")) == doctest::Approx(1.0 / 3.0));
  }
}

// ─── aperture_selection_mode: head for SDDP, stride for cascade levels ─────
//
// gtopt 1.5.0 (owner 2026-12-17): plain SDDP and every cascade level
// select `strata` (subsets never drier than the whole hydrology)
// unless a rule is set by hand.  `make_planning_method` installs the
// cascade default as the cascade-wide rule
// (`PlanningOptionsLP::cascade_default_aperture_selection_mode`) and
// `build_level_sddp_opts` hands it to every level.

TEST_CASE(  // NOLINT
    "aperture_selection_mode - strata for plain SDDP and cascade levels")
{
  SUBCASE("nothing set: SDDP and cascade default strata")
  {
    PlanningOptions opts;
    opts.method = MethodType::cascade;
    const PlanningOptionsLP lp(std::move(opts));
    CHECK(lp.sddp_aperture_selection_mode() == ApertureSelectionMode::strata);
    CHECK(lp.cascade_default_aperture_selection_mode()
          == std::optional {ApertureSelectionMode::strata});
    CHECK(SDDPOptions {}.aperture_selection_mode
          == ApertureSelectionMode::strata);
  }

  SUBCASE("a rule set by hand anywhere wins: no cascade default")
  {
    PlanningOptions global_mode;
    global_mode.sddp_options.aperture_selection_mode = OptName {"head"};
    CHECK_FALSE(PlanningOptionsLP {global_mode}
                    .cascade_default_aperture_selection_mode()
                    .has_value());

    PlanningOptions global_quantile;
    global_quantile.sddp_options.aperture_quantile = OptReal {0.1};
    CHECK_FALSE(PlanningOptionsLP {global_quantile}
                    .cascade_default_aperture_selection_mode()
                    .has_value());

    PlanningOptions cascade_mode;
    cascade_mode.cascade_options.sddp_options.aperture_selection_mode =
        OptName {"tail"};
    CHECK_FALSE(PlanningOptionsLP {cascade_mode}
                    .cascade_default_aperture_selection_mode()
                    .has_value());
  }

  SUBCASE("the cascade-wide rule reaches a level without its own")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();  // strata
    base.num_apertures = 2;
    CascadeOptions cascade;
    // A cascade-wide rule (make_planning_method installs `strata` there
    // when nothing is set; `stride` here so the inheritance shows).
    cascade.sddp_options.aperture_selection_mode = OptName {"stride"};
    const TestableCascade solver(std::move(base), std::move(cascade));

    const auto inherited = solver.test_build_level_sddp_opts(std::nullopt);
    CHECK(inherited.aperture_selection_mode == ApertureSelectionMode::stride);
    CHECK(inherited.num_apertures == std::optional {2});

    CascadeLevelMethod level;
    level.num_apertures = OptInt {4};
    const auto no_rule = solver.test_build_level_sddp_opts(level);
    CHECK(no_rule.aperture_selection_mode == ApertureSelectionMode::stride);

    level.aperture_selection_mode = OptName {"head"};
    const auto own = solver.test_build_level_sddp_opts(level);
    CHECK(own.aperture_selection_mode == ApertureSelectionMode::head);
  }

  SUBCASE("no cascade-wide rule: the base (global) rule stays")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.aperture_selection_mode = ApertureSelectionMode::tail;
    const TestableCascade solver(std::move(base), CascadeOptions {});
    CHECK(
        solver.test_build_level_sddp_opts(std::nullopt).aperture_selection_mode
        == ApertureSelectionMode::tail);
  }
}
