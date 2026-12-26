// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cascade_inherit_keys.cpp
 * @brief     Cascade model_options inheritance modes, unresolved inherited
 *            cut keys, and the strengthened-cut MIP time limit option
 * @date      2026-11-29
 *
 * Three cascade / SDDP switches, each with the historical behaviour as
 * its default:
 *  1. `model_options_inherit = cumulative | base` (per level and
 *     cascade-wide) and the warning that names every option a
 *     cumulative level inherits from an earlier level's override.
 *  2. `transition.inherit_cuts_missing_key = drop | skip_cut | error`:
 *     what a level does with an inherited cut whose state key does not
 *     resolve in its LP.  `drop` (historical) evaluates the cut at a
 *     zero state and over-tightens a capacity cut; `skip_cut` keeps the
 *     inherited set a valid relaxation.
 *  3. `sddp_options.strengthened_mip_time_limit`: the administrative
 *     limit on the auxiliary Lagrangian MIP of a strengthened cut.
 */

#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_model_options.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/json/json_cascade_options.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_method.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

auto losses_none() -> ModelOptions
{
  return ModelOptions {
      .line_losses_mode = OptName {"none"},
  };
}

auto kirchhoff_on() -> ModelOptions
{
  return ModelOptions {
      .use_kirchhoff = OptBool {true},
  };
}

/// Write a Planning carrying only @p sys to a private temp JSON file.
auto inherit_keys_write_system_file(const System& sys, std::string_view tag)
    -> std::filesystem::path
{
  const auto path =
      gtopt::test::unique_test_dir(std::format("cascade_inherit_keys_{}", tag))
      / "system.json";
  const Planning holder {
      .system = sys,
  };
  std::ofstream ofs(path);
  ofs << daw::json::to_json(holder);
  return path;
}

/// The 5-phase expansion case with 100 MW already installed on the
/// expandable generator: the installed capacity then has a value
/// (each MW lost shifts load to the 200 $/MWh backup), so the cuts carry
/// a non-zero capainst coefficient.
auto expansion_with_existing() -> Planning
{
  auto planning = make_5phase_expansion_planning();
  planning.system.generator_array[0].capacity = 100.0;
  return planning;
}

/// The same system with the expandable generator renumbered (uid 1 → 7)
/// AND renamed: neither its uid nor its name resolves, so every
/// inherited capainst / capacost key of that generator is unresolved.
auto renumbered_expansion_system() -> System
{
  auto sys = make_5phase_expansion_planning().system;
  sys.generator_array[0].uid = Uid {7};
  sys.generator_array[0].name = "gen_renamed";
  return sys;
}

auto inherit_keys_level_method(int max_iters) -> CascadeLevelMethod
{
  return CascadeLevelMethod {
      .max_iterations = OptInt {max_iters},
      .apertures = Array<Uid> {},
      .convergence_tol = OptReal {1e-6},
  };
}

auto inherit_keys_base_sddp_opts() -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 60;
  opts.convergence_tol = 1e-6;
  opts.apertures = std::vector<Uid> {};
  return opts;
}

/// Two-level expansion cascade: L0 on the original system, L1 on the
/// renumbered one, inheriting L0's cuts forever under @p mode.
auto renumbered_cascade(std::string_view mode,
                        const std::filesystem::path& sys_path,
                        int l1_iters) -> CascadeOptions
{
  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"L0"},
          .sddp_options = inherit_keys_level_method(30),
      },
      CascadeLevel {
          .name = OptName {"L1_renumbered"},
          .model_options =
              ModelOptions {
                  .use_single_bus = OptBool {true},
              },
          .system_file = OptName {sys_path.string()},
          .sddp_options = inherit_keys_level_method(l1_iters),
          .transition =
              CascadeTransition {
                  .inherit_optimality_cuts = OptInt {-1},
                  // empty → unset (the default, skip_cut)
                  .inherit_cuts_missing_key =
                      mode.empty() ? OptName {} : OptName {std::string {mode}},
              },
      },
  };
  return cascade;
}

}  // namespace

// ─── 1. model_options inheritance ──────────────────────────────────────────

TEST_CASE("cascade model_option_values lists only the set options")  // NOLINT
{
  const auto empty = model_option_values(ModelOptions {});
  CHECK(empty.empty());

  const auto values = model_option_values(ModelOptions {
      .use_kirchhoff = OptBool {true},
      .line_losses_mode = OptName {"none"},
      .demand_fail_cost = OptReal {1000.0},
  });
  REQUIRE(values.size() == 3);
  CHECK(values.at("use_kirchhoff") == "true");
  CHECK(values.at("line_losses_mode") == "\"none\"");
  CHECK(values.contains("demand_fail_cost"));
}

TEST_CASE("cascade resolve_model_options_inherit precedence")  // NOLINT
{
  CascadeOptions cascade;
  CascadeLevel level;

  SUBCASE("default is cumulative")
  {
    CHECK(resolve_model_options_inherit(level, cascade)
          == ModelOptionsInherit::cumulative);
  }
  SUBCASE("cascade-wide base")
  {
    cascade.model_options_inherit = OptName {"base"};
    CHECK(resolve_model_options_inherit(level, cascade)
          == ModelOptionsInherit::base);
  }
  SUBCASE("level overrides cascade-wide")
  {
    cascade.model_options_inherit = OptName {"base"};
    level.model_options_inherit = OptName {"cumulative"};
    CHECK(resolve_model_options_inherit(level, cascade)
          == ModelOptionsInherit::cumulative);
  }
  SUBCASE("unknown name throws")
  {
    level.model_options_inherit = OptName {"sticky"};
    CHECK_THROWS_AS(std::ignore = resolve_model_options_inherit(level, cascade),
                    std::invalid_argument);
  }
}

TEST_CASE("cascade resolve_level_model_options cumulative vs base")  // NOLINT
{
  const ModelOptions base {
      .demand_fail_cost = OptReal {1000.0},
  };
  // Previous level (lossless) on top of the base.
  auto previous = base;
  previous.merge(losses_none());
  const std::optional<ModelOptions> level = kirchhoff_on();

  const auto cumulative = resolve_level_model_options(
      base, previous, level, ModelOptionsInherit::cumulative);
  CHECK(cumulative.line_losses_mode.value_or("") == "none");
  CHECK(cumulative.use_kirchhoff.value_or(false));
  CHECK(cumulative.demand_fail_cost.value_or(0.0) == doctest::Approx(1000.0));

  const auto from_base = resolve_level_model_options(
      base, previous, level, ModelOptionsInherit::base);
  CHECK_FALSE(from_base.line_losses_mode.has_value());
  CHECK(from_base.use_kirchhoff.value_or(false));
  CHECK(from_base.demand_fail_cost.value_or(0.0) == doctest::Approx(1000.0));

  SUBCASE("absent level overrides keep previous / base")
  {
    const auto keep = resolve_level_model_options(
        base, previous, std::nullopt, ModelOptionsInherit::cumulative);
    CHECK(keep.line_losses_mode.value_or("") == "none");
    const auto reset = resolve_level_model_options(
        base, previous, std::nullopt, ModelOptionsInherit::base);
    CHECK_FALSE(reset.line_losses_mode.has_value());
  }
}

TEST_CASE("cascade inherited_model_options names earlier overrides")  // NOLINT
{
  const ModelOptions base {
      .demand_fail_cost = OptReal {1000.0},
  };
  auto previous = base;
  previous.merge(losses_none());

  SUBCASE("unrestated override is reported")
  {
    const auto inherited =
        inherited_model_options(base, previous, kirchhoff_on());
    REQUIRE(inherited.size() == 1);
    CHECK(inherited[0].key == "line_losses_mode");
    CHECK(inherited[0].value == "\"none\"");
    CHECK(inherited[0].base_value == "unset");
  }
  SUBCASE("restated override is not reported")
  {
    auto restated = kirchhoff_on();
    restated.line_losses_mode = OptName {"adaptive"};
    CHECK(inherited_model_options(base, previous, restated).empty());
  }
  SUBCASE("override equal to the base value is not reported")
  {
    auto same = base;
    same.demand_fail_cost = OptReal {1000.0};
    CHECK(inherited_model_options(base, same, std::nullopt).empty());
  }
  SUBCASE("override of a base value reports the base value")
  {
    auto changed = base;
    changed.demand_fail_cost = OptReal {50.0};
    const auto inherited = inherited_model_options(base, changed, std::nullopt);
    REQUIRE(inherited.size() == 1);
    CHECK(inherited[0].key == "demand_fail_cost");
    CHECK(inherited[0].base_value != "unset");
    CHECK(inherited[0].value != inherited[0].base_value);
  }
  SUBCASE("first level inherits nothing")
  {
    CHECK(inherited_model_options(base, base, kirchhoff_on()).empty());
  }
}

TEST_CASE(  // NOLINT
    "Cascade warns on options inherited from an earlier level override")
{
  const auto run = [](OptName mode)
  {
    PlanningLP planning_lp(make_3phase_hydro_planning());
    CascadeOptions cascade;
    cascade.model_options_inherit = std::move(mode);
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"L0_lossless"},
            .model_options =
                ModelOptions {
                    .demand_fail_cost = OptReal {2000.0},
                },
            .sddp_options = inherit_keys_level_method(5),
        },
        CascadeLevel {
            .name = OptName {"L1_final"},
            .model_options =
                ModelOptions {
                    .use_single_bus = OptBool {true},
                },
            .sddp_options = inherit_keys_level_method(5),
            .transition =
                CascadeTransition {
                    .inherit_optimality_cuts = OptInt {-1},
                },
        },
    };
    // A full cascade logs far more than the default 256 trace messages.
    gtopt::test::LogCapture logs(1U << 16U);
    CascadePlanningMethod solver(inherit_keys_base_sddp_opts(),
                                 std::move(cascade));
    const SolverOptions lp_opts;
    REQUIRE(solver.solve(planning_lp, lp_opts).has_value());
    return std::pair {
        logs.contains("model_options inherited from earlier levels"),
        logs.contains("demand_fail_cost=")
            && logs.contains("(from L0_lossless, base unset)"),
    };
  };

  SUBCASE("cumulative (default) warns and names the option and its level")
  {
    const auto [warned, named] = run(std::nullopt);
    CHECK(warned);
    CHECK(named);
  }
  SUBCASE("base does not inherit, so it does not warn")
  {
    const auto [warned, named] = run(OptName {"base"});
    CHECK_FALSE(warned);
    CHECK_FALSE(named);
  }
}

TEST_CASE(
    "Cascade rejects an unknown model_options_inherit up front")  // NOLINT
{
  PlanningLP planning_lp(make_3phase_hydro_planning());
  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"L0"},
          .sddp_options = inherit_keys_level_method(3),
      },
      CascadeLevel {
          .name = OptName {"L1"},
          .model_options_inherit = OptName {"sticky"},
          .sddp_options = inherit_keys_level_method(3),
      },
  };
  CascadePlanningMethod solver(inherit_keys_base_sddp_opts(),
                               std::move(cascade));
  const SolverOptions lp_opts;
  bool failed = false;
  try {
    failed = !solver.solve(planning_lp, lp_opts).has_value();
  } catch (const std::invalid_argument&) {
    failed = true;
  }
  CHECK(failed);
}

// ─── JSON round trip of the new fields ─────────────────────────────────────

TEST_CASE("Cascade / SDDP JSON: new option fields round-trip")  // NOLINT
{
  const CascadeOptions original {
      .sddp_options =
          SddpOptions {
              .strengthened_mip_time_limit = OptReal {0.0},
          },
      .level_array =
          {
              CascadeLevel {
                  .name = OptName {"L0"},
              },
              CascadeLevel {
                  .name = OptName {"L1"},
                  .model_options_inherit = OptName {"base"},
                  .transition =
                      CascadeTransition {
                          .inherit_optimality_cuts = OptInt {-1},
                          .inherit_cuts_missing_key = OptName {"skip_cut"},
                          .inherit_cuts_key_match = OptName {"uid"},
                          .inherit_cuts_key_mismatch = OptName {"warn"},
                          .inherit_cuts_state_map_file =
                              OptName {"state_map.csv"},
                          .inherit_cuts_max_loss = OptReal {0.25},
                          .inherit_cuts_lb_tol = OptReal {-1.0},
                      },
              },
          },
      .model_options_inherit = OptName {"cumulative"},
  };
  const auto json = daw::json::to_json(original);
  CHECK(json.contains("\"model_options_inherit\""));
  CHECK(json.contains("\"inherit_cuts_missing_key\""));
  CHECK(json.contains("\"strengthened_mip_time_limit\""));

  const auto rt = daw::json::from_json<CascadeOptions>(json);
  CHECK(rt.model_options_inherit.value_or("") == "cumulative");
  REQUIRE(rt.level_array.size() == 2);
  CHECK_FALSE(rt.level_array[0].model_options_inherit.has_value());
  CHECK(rt.level_array[1].model_options_inherit.value_or("") == "base");
  REQUIRE(rt.level_array[1].transition.has_value());
  CHECK(rt.level_array[1]
            .transition.value_or(CascadeTransition {})
            .inherit_cuts_missing_key.value_or("")
        == "skip_cut");
  CHECK(rt.sddp_options.strengthened_mip_time_limit.value_or(-1.0)
        == doctest::Approx(0.0));
  {
    const auto tr = rt.level_array[1].transition.value_or(CascadeTransition {});
    CHECK(tr.inherit_cuts_key_match.value_or("") == "uid");
    CHECK(tr.inherit_cuts_key_mismatch.value_or("") == "warn");
    CHECK(tr.inherit_cuts_state_map_file.value_or("") == "state_map.csv");
    CHECK(tr.inherit_cuts_max_loss.value_or(-1.0) == doctest::Approx(0.25));
    CHECK(tr.inherit_cuts_lb_tol.value_or(0.0) == doctest::Approx(-1.0));
  }

  SUBCASE("absent fields stay unset")
  {
    const auto bare = daw::json::from_json<CascadeOptions>(
        R"({"level_array":[{"name":"L0","transition":{}}]})");
    CHECK_FALSE(bare.model_options_inherit.has_value());
    REQUIRE(bare.level_array.size() == 1);
    CHECK_FALSE(bare.level_array[0].model_options_inherit.has_value());
    CHECK_FALSE(bare.level_array[0]
                    .transition.value_or(CascadeTransition {})
                    .inherit_cuts_missing_key.has_value());
    CHECK_FALSE(bare.sddp_options.strengthened_mip_time_limit.has_value());
  }
  SUBCASE("merge keeps the overlay value")
  {
    CascadeOptions base_opts;
    CascadeOptions overlay;
    overlay.model_options_inherit = OptName {"base"};
    base_opts.merge(std::move(overlay));
    CHECK(base_opts.model_options_inherit.value_or("") == "base");

    CascadeTransition tr;
    tr.merge(CascadeTransition {
        .inherit_cuts_missing_key = OptName {"error"},
    });
    CHECK(tr.inherit_cuts_missing_key.value_or("") == "error");
    tr.merge(CascadeTransition {
        .inherit_cuts_key_mismatch = OptName {"warn"},
        .inherit_cuts_max_loss = OptReal {0.5},
    });
    CHECK(tr.inherit_cuts_missing_key.value_or("") == "error");
    CHECK(tr.inherit_cuts_key_mismatch.value_or("") == "warn");
    CHECK(tr.inherit_cuts_max_loss.value_or(0.0) == doctest::Approx(0.5));
  }
}

TEST_CASE("CutMissingKeyMode and ModelOptionsInherit names")  // NOLINT
{
  CHECK(require_enum<CutMissingKeyMode>("m", "drop")
        == CutMissingKeyMode::drop);
  CHECK(require_enum<CutMissingKeyMode>("m", "skip_cut")
        == CutMissingKeyMode::skip_cut);
  CHECK(require_enum<CutMissingKeyMode>("m", "error")
        == CutMissingKeyMode::error);
  CHECK_THROWS_AS(std::ignore = require_enum<CutMissingKeyMode>("m", "skip"),
                  std::invalid_argument);
  CHECK(require_enum<ModelOptionsInherit>("m", "cumulative")
        == ModelOptionsInherit::cumulative);
  CHECK(require_enum<ModelOptionsInherit>("m", "base")
        == ModelOptionsInherit::base);
}

// ─── 2. unresolved inherited cut keys ──────────────────────────────────────

TEST_CASE("load_cuts missing-key modes: drop, skip_cut, error")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("cut_missing_key");
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();

  int saved = 0;
  {
    PlanningLP planning_lp(make_5phase_expansion_planning());
    auto opts = inherit_keys_base_sddp_opts();
    opts.max_iterations = 4;
    opts.cuts_output_file = cuts_file;
    SDDPMethod sddp(planning_lp, opts);
    REQUIRE(sddp.solve().has_value());
    saved = static_cast<int>(sddp.stored_cuts().size());
  }
  REQUIRE(saved > 0);
  REQUIRE(std::filesystem::exists(cuts_file));

  const auto load = [&](bool renumbered,
                        CutMissingKeyMode mode,
                        gtopt::test::LogCapture& logs)
  {
    auto planning = make_5phase_expansion_planning();
    if (renumbered) {
      planning.system = renumbered_expansion_system();
    }
    PlanningLP planning_lp(std::move(planning));
    SDDPMethod sddp(planning_lp, inherit_keys_base_sddp_opts());
    REQUIRE(sddp.ensure_initialized().has_value());
    logs.clear();
    return sddp.load_cuts(cuts_file,
                          CutLoadOptions {
                              .missing_key_mode = mode,
                          },
                          "test-load");
  };

  gtopt::test::LogCapture logs;

  SUBCASE("every key resolves: all modes load everything, no warning")
  {
    for (const auto mode : {CutMissingKeyMode::drop,
                            CutMissingKeyMode::skip_cut,
                            CutMissingKeyMode::error})
    {
      const auto res = load(false, mode, logs);
      REQUIRE(res.has_value());
      CHECK(res->count == saved);
      CHECK(res->cuts_with_missing_keys == 0);
      CHECK(res->coeffs_dropped == 0);
      CHECK(res->cuts_skipped == 0);
      CHECK(res->missing_keys.empty());
      CHECK(format_missing_key_summary(*res).empty());
      CHECK_FALSE(logs.contains("unresolved state keys"));
    }
  }

  SUBCASE("drop keeps the cuts without the coefficients and warns")
  {
    const auto res = load(true, CutMissingKeyMode::drop, logs);
    REQUIRE(res.has_value());
    CHECK(res->count == saved);
    CHECK(res->cuts_with_missing_keys > 0);
    CHECK(res->coeffs_dropped >= res->cuts_with_missing_keys);
    CHECK(res->cuts_skipped == 0);
    REQUIRE_FALSE(res->missing_keys.empty());
    CHECK(res->missing_keys.size() <= CutLoadResult::max_reported_missing_keys);
    CHECK(res->missing_keys.front().starts_with("Generator:"));
    CHECK(res->missing_keys.front().ends_with(":1"));
    CHECK(logs.contains("test-load"));
    CHECK(logs.contains("unresolved state keys"));
  }

  SUBCASE("skip_cut leaves out every cut with an unresolved key")
  {
    const auto res = load(true, CutMissingKeyMode::skip_cut, logs);
    REQUIRE(res.has_value());
    CHECK(res->cuts_with_missing_keys > 0);
    CHECK(res->cuts_skipped == res->cuts_with_missing_keys);
    CHECK(res->coeffs_dropped == 0);
    CHECK(res->count + res->cuts_skipped == saved);
    CHECK(logs.contains("cut(s) skipped"));
  }

  SUBCASE("error fails the load and names the keys")
  {
    const auto res = load(true, CutMissingKeyMode::error, logs);
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().message.contains("Generator:"));
    CHECK(res.error().message.contains("skip_cut"));
  }

  std::filesystem::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "Cascade inherit_cuts_missing_key: drop keeps, skip_cut leaves out, "
    "error stops")
{
  // Reference: single-level SDDP optimum of the expansion case.
  double ref_obj = 0.0;
  {
    PlanningLP ref_lp(make_5phase_expansion_planning());
    CascadeOptions cascade;
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"only"},
            .sddp_options = inherit_keys_level_method(40),
        },
    };
    CascadePlanningMethod ref(inherit_keys_base_sddp_opts(),
                              std::move(cascade));
    const SolverOptions lp_opts;
    REQUIRE(ref.solve(ref_lp, lp_opts).has_value());
    REQUIRE(ref.level_stats().size() == 1);
    REQUIRE(ref.level_stats()[0].converged);
    ref_obj = ref.level_stats()[0].upper_bound;
  }
  REQUIRE(ref_obj > 0.0);

  const auto sys_path = inherit_keys_write_system_file(
      renumbered_expansion_system(), "renumbered");

  const auto run = [&](std::string_view mode)
  {
    PlanningLP planning_lp(make_5phase_expansion_planning());
    CascadePlanningMethod solver(inherit_keys_base_sddp_opts(),
                                 renumbered_cascade(mode, sys_path, 1));
    const SolverOptions lp_opts;
    auto res = solver.solve(planning_lp, lp_opts);
    return std::pair {res.has_value(), solver.level_stats()};
  };

  SUBCASE("drop: keeps the cuts without the unresolved coefficients")
  {
    // `drop` (historical) installs every inherited cut minus the
    // coefficients whose key does not resolve.  Whether that
    // over-tightens depends on the trial states; on this fixture the
    // dropped key is the cost accumulator and the bound stays at the
    // optimum, so only the bookkeeping and the one-line warning are
    // asserted here.
    gtopt::test::LogCapture logs(1U << 16U);
    const auto [ok, stats] = run("drop");
    REQUIRE(ok);
    REQUIRE(stats.size() == 2);
    MESSAGE("drop: L1 lb=", stats[1].lower_bound, " ref=", ref_obj);
    CHECK(logs.contains("Cascade [L1_renumbered]: inherited cuts"));
    CHECK(logs.contains("coefficient(s) dropped, 0 cut(s) skipped"));
    CHECK(logs.contains("transferred"));
    // The over-tightening is caught by the inherited-bound check when
    // it shows in the first iteration (LB above UB).
    const auto& inh = stats[1].inherited;
    CHECK(inh.lb_check_failed
          == inherited_bound_excess(
                 inh.first_lower_bound, inh.first_upper_bound, 1e-4)
                 .has_value());
  }
  SUBCASE("skip_cut: the bound stays below the optimum")
  {
    gtopt::test::LogCapture logs(1U << 16U);
    const auto [ok, stats] = run("skip_cut");
    REQUIRE(ok);
    REQUIRE(stats.size() == 2);
    MESSAGE("skip_cut: L1 lb=", stats[1].lower_bound, " ref=", ref_obj);
    CHECK(stats[1].lower_bound <= (ref_obj * (1.0 + 1e-6)) + 1e-6);
    CHECK(logs.contains("cut(s) skipped"));
  }
  SUBCASE("unset: the default is skip_cut")
  {
    gtopt::test::LogCapture logs(8192);
    const auto [ok, stats] = run("");
    REQUIRE(ok);
    REQUIRE(stats.size() == 2);
    CHECK(stats[1].lower_bound <= (ref_obj * (1.0 + 1e-6)) + 1e-6);
    CHECK(logs.contains("cut(s) skipped"));
    CHECK(logs.contains("0 coefficient(s) dropped"));
  }
  SUBCASE("error: the cascade stops at the level")
  {
    const auto [ok, stats] = run("error");
    CHECK_FALSE(ok);
  }

  std::filesystem::remove_all(sys_path.parent_path());
}

// ─── 3. strengthened-cut MIP time limit ────────────────────────────────────

TEST_CASE("strengthened_mip_time_limit resolution")  // NOLINT
{
  SUBCASE("unset keeps the historical rule")
  {
    CHECK(strengthened_mip_time_limit(std::nullopt, std::nullopt).value_or(-1)
          == doctest::Approx(30.0));
    CHECK(strengthened_mip_time_limit(std::nullopt, 12.0).value_or(-1)
          == doctest::Approx(12.0));
  }
  SUBCASE("a positive value wins over the backward limit")
  {
    CHECK(strengthened_mip_time_limit(5.0, 12.0).value_or(-1)
          == doctest::Approx(5.0));
    CHECK(strengthened_mip_time_limit(120.0, std::nullopt).value_or(-1)
          == doctest::Approx(120.0));
  }
  SUBCASE("zero or negative means no limit")
  {
    CHECK_FALSE(strengthened_mip_time_limit(0.0, 12.0).has_value());
    CHECK_FALSE(strengthened_mip_time_limit(-1.0, std::nullopt).has_value());
  }
}

TEST_CASE("strengthened_mip_time_limit reaches SDDPOptions")  // NOLINT
{
  SUBCASE("unset")
  {
    const PlanningOptionsLP opts {PlanningOptions {}};
    CHECK_FALSE(opts.sddp_strengthened_mip_time_limit().has_value());
  }
  SUBCASE("set")
  {
    PlanningOptions po;
    po.sddp_options.strengthened_mip_time_limit = OptReal {0.0};
    const PlanningOptionsLP opts {po};
    CHECK(opts.sddp_strengthened_mip_time_limit().value_or(-1.0)
          == doctest::Approx(0.0));
  }
  SUBCASE("JSON")
  {
    const auto so = daw::json::from_json<SddpOptions>(
        R"({"integer_cuts_mode":"strengthened",)"
        R"("strengthened_mip_time_limit":90})");
    CHECK(so.strengthened_mip_time_limit.value_or(-1.0)
          == doctest::Approx(90.0));
    const auto back = daw::json::to_json(so);
    CHECK(back.contains("\"strengthened_mip_time_limit\":90"));
  }
}

TEST_CASE(  // NOLINT
    "Cascade: a renumbered element keeps every inherited cut by name")
{
  // Reference optimum and a skip_cut run on a renumbered-and-renamed
  // system (nothing transfers) bracket the by-name transfer.
  double ref_obj = 0.0;
  {
    PlanningLP ref_lp(expansion_with_existing());
    CascadeOptions cascade;
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"only"},
            .sddp_options = inherit_keys_level_method(40),
        },
    };
    CascadePlanningMethod ref(inherit_keys_base_sddp_opts(),
                              std::move(cascade));
    const SolverOptions lp_opts;
    REQUIRE(ref.solve(ref_lp, lp_opts).has_value());
    ref_obj = ref.level_stats()[0].upper_bound;
  }
  auto same_name = expansion_with_existing().system;
  same_name.generator_array[0].uid = Uid {7};  // renumbered, same name
  const auto by_name_path =
      inherit_keys_write_system_file(same_name, "same_name");
  const auto lost_path =
      inherit_keys_write_system_file(renumbered_expansion_system(), "renamed");

  const auto run = [&](const std::filesystem::path& sys_path)
  {
    PlanningLP planning_lp(expansion_with_existing());
    CascadePlanningMethod solver(inherit_keys_base_sddp_opts(),
                                 renumbered_cascade("", sys_path, 1));
    const SolverOptions lp_opts;
    REQUIRE(solver.solve(planning_lp, lp_opts).has_value());
    REQUIRE(solver.level_stats().size() == 2);
    return solver.level_stats()[1].inherited;
  };
  const auto by_name = run(by_name_path);
  const auto lost = run(lost_path);
  MESSAGE("ref=",
          ref_obj,
          " L1 first lb by name=",
          by_name.first_lower_bound,
          " skip_cut=",
          lost.first_lower_bound);

  CHECK(by_name.loaded);
  CHECK(by_name.lost == 0);
  CHECK(by_name.coeffs_unmapped == 0);
  CHECK(by_name.coeffs_by_name > 0);
  CHECK(by_name.installed == by_name.rows_read);
  CHECK(by_name.first_lower_bound <= (ref_obj * (1.0 + 1e-6)) + 1e-6);
  CHECK(by_name.first_lower_bound >= lost.first_lower_bound - 1e-6);
  CHECK(lost.lost > 0);
  CHECK_FALSE(by_name.lb_check_failed);

  std::filesystem::remove_all(by_name_path.parent_path());
  std::filesystem::remove_all(lost_path.parent_path());
}
