// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_line_losses_override.cpp
 * @brief     `model_options.line_losses_override`: the global loss switch
 *            beats every per-line `use_line_losses` / `line_losses_mode`
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Default (`false`): per-line values win over the global ones, so a case
 * with `use_line_losses: true` on its lines (ose2gtopt output) keeps its
 * losses under `model_options.use_line_losses = false`, and the build
 * warns with the count of such lines.  `true` (or `--no-line-losses`):
 * the global switch is forced on every line.
 */

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_model_options.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_model_options.hpp>
#include <gtopt/line.hpp>
#include <gtopt/line_losses.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/model_options.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{

[[nodiscard]] PlanningOptionsLP make_options(const ModelOptions& mo)
{
  PlanningOptions opts;
  opts.model_options = mo;
  return PlanningOptionsLP {opts};
}

[[nodiscard]] Line lossy_line(OptBool use_line_losses = {},
                              OptName line_losses_mode = {})
{
  return Line {
      .uid = Uid {1},
      .name = "l1",
      .bus_a = Uid {1},
      .bus_b = Uid {2},
      .voltage = 100.0,
      .resistance = 0.01,
      .use_line_losses = use_line_losses,
      .line_losses_mode = std::move(line_losses_mode),
      .loss_segments = 3,
      .tmax_ba = 200.0,
      .tmax_ab = 200.0,
      .capacity = 200.0,
  };
}

struct SolveResult
{
  double obj {0.0};
  double flow {0.0};
  bool has_loss_cols {false};
};

/// Two-bus case (g1 at b1, 10 $/MWh; 100 MW demand at b2) over one
/// lossy line, solved with HiGHS.
[[nodiscard]] SolveResult solve_two_bus(const Line& line,
                                        const ModelOptions& mo)
{
  Planning planning = {
      .simulation =
          {
              .block_array =
                  {
                      {
                          .uid = Uid {1},
                          .duration = 1,
                      },
                  },
              .stage_array =
                  {
                      {
                          .uid = Uid {1},
                          .first_block = 0,
                          .count_block = 1,
                      },
                  },
              .scenario_array =
                  {
                      {
                          .uid = Uid {0},
                      },
                  },
          },
      .system =
          {
              .name = "LineLossesOverride",
              .bus_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "b1",
                      },
                      {
                          .uid = Uid {2},
                          .name = "b2",
                      },
                  },
              .demand_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "d1",
                          .bus = Uid {2},
                          .capacity = 100.0,
                      },
                  },
              .generator_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "g1",
                          .bus = Uid {1},
                          .gcost = 10.0,
                          .capacity = 500.0,
                      },
                  },
              .line_array = {line},
          },
  };
  planning.options.model_options = mo;
  planning.options.model_options.use_kirchhoff = false;
  planning.options.model_options.scale_objective = 1000.0;
  planning.options.model_options.demand_fail_cost = 1000.0;
  planning.options.lp_matrix_options.solver_name = "highs";

  PlanningLP planning_lp(std::move(planning));
  const auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value_or(0) == 1);

  const auto& system_lp = planning_lp.systems().front().front();
  const auto& lp = system_lp.linear_interface();
  const auto& scenario = system_lp.scene().scenarios().front();
  const auto& stage = system_lp.phase().stages().front();
  const auto buid = stage.blocks().front().uid();
  const auto sol = lp.get_col_sol();
  const auto& line_lp = system_lp.elements<LineLP>().front();

  SolveResult out {
      .obj = lp.get_obj_value_raw(),
  };
  const auto& fp = line_lp.flowp_cols_at(scenario, stage);
  if (const auto it = fp.find(buid); it != fp.end()) {
    out.flow += sol[it->second];
  }
  const auto& fn = line_lp.flown_cols_at(scenario, stage);
  if (const auto it = fn.find(buid); it != fn.end()) {
    out.flow -= sol[it->second];
  }
  out.has_loss_cols = !line_lp.lossp_cols_at(scenario, stage).empty()
      || !line_lp.lossn_cols_at(scenario, stage).empty();
  return out;
}

}  // namespace

TEST_CASE("line_losses_override - resolve_mode precedence")  // NOLINT
{
  SUBCASE("per-line true + global false: override off keeps losses")
  {
    const auto line = lossy_line(true);
    const auto off = make_options({
        .use_line_losses = false,
    });
    CHECK(line_losses::resolve_mode(line, off, false)
          == LineLossesMode::piecewise);
    const auto forced = make_options({
        .use_line_losses = false,
        .line_losses_override = true,
    });
    CHECK(line_losses::resolve_mode(line, forced, false)
          == LineLossesMode::none);
  }

  SUBCASE("global mode none + override beats a per-line mode")
  {
    const auto line = lossy_line({}, OptName {"linear"});
    CHECK(line_losses::resolve_mode(line,
                                    make_options({
                                        .line_losses_mode = OptName {"none"},
                                    }),
                                    false)
          == LineLossesMode::linear);
    CHECK(line_losses::resolve_mode(line,
                                    make_options({
                                        .line_losses_mode = OptName {"none"},
                                        .line_losses_override = true,
                                    }),
                                    false)
          == LineLossesMode::none);
  }

  SUBCASE("global mode forced on every line")
  {
    const auto opts = make_options({
        .line_losses_mode = OptName {"linear"},
        .line_losses_override = true,
    });
    CHECK(line_losses::resolve_mode(lossy_line(), opts, false)
          == LineLossesMode::linear);
    CHECK(line_losses::resolve_mode(
              lossy_line({}, OptName {"bidirectional"}), opts, false)
          == LineLossesMode::linear);
    CHECK(line_losses::resolve_mode(lossy_line(true), opts, false)
          == LineLossesMode::linear);
    CHECK(line_losses::resolve_mode(lossy_line(false), opts, false)
          == LineLossesMode::linear);
    // without the override the per-line mode wins
    CHECK(line_losses::resolve_mode(lossy_line({}, OptName {"bidirectional"}),
                                    make_options({
                                        .line_losses_mode = OptName {"linear"},
                                    }),
                                    false)
          == LineLossesMode::bidirectional);
  }

  SUBCASE("per-line false + global true with override: losses on")
  {
    const auto line = lossy_line(false);
    CHECK(line_losses::resolve_mode(line,
                                    make_options({
                                        .use_line_losses = true,
                                    }),
                                    false)
          == LineLossesMode::none);
    CHECK(line_losses::resolve_mode(line,
                                    make_options({
                                        .use_line_losses = true,
                                        .line_losses_override = true,
                                    }),
                                    false)
          == LineLossesMode::piecewise);
    // the adaptive / expansion mapping still applies to the forced mode
    CHECK(line_losses::resolve_mode(line,
                                    make_options({
                                        .use_line_losses = true,
                                        .line_losses_override = true,
                                    }),
                                    true)
          == LineLossesMode::bidirectional);
  }

  SUBCASE("override without a global switch: per-line values apply")
  {
    const auto opts = make_options({
        .line_losses_override = true,
    });
    CHECK(line_losses::resolve_mode(
              lossy_line({}, OptName {"linear"}), opts, false)
          == LineLossesMode::linear);
    CHECK(line_losses::resolve_mode(lossy_line(false), opts, false)
          == LineLossesMode::none);
  }

  SUBCASE("default is false")
  {
    CHECK_FALSE(make_options({}).line_losses_override());
    CHECK(make_options({
                           .line_losses_override = true,
                       })
              .line_losses_override());
  }
}

TEST_CASE("line_losses_override - check_precedence counts")  // NOLINT
{
  const Array<Line> lines = {
      lossy_line(true),
      lossy_line({}, OptName {"linear"}),
      lossy_line(false),
      lossy_line(),
  };

  SUBCASE("override off, global off: shadowed lines counted (warning)")
  {
    const auto r = line_losses::check_precedence(lines,
                                                 {
                                                     .use_line_losses = false,
                                                 });
    CHECK(r.shadowed == 2);
    CHECK(r.overridden == 0);
    const auto r_none =
        line_losses::check_precedence(lines,
                                      {
                                          .line_losses_mode = OptName {"none"},
                                      });
    CHECK(r_none.shadowed == 2);
  }

  SUBCASE("override off, global on or unset: nothing to warn")
  {
    CHECK(line_losses::check_precedence(lines, {}).shadowed == 0);
    CHECK(line_losses::check_precedence(lines,
                                        {
                                            .use_line_losses = true,
                                        })
              .shadowed
          == 0);
  }

  SUBCASE("override on, global off: the lossy per-line values are overridden")
  {
    const auto r =
        line_losses::check_precedence(lines,
                                      {
                                          .use_line_losses = false,
                                          .line_losses_override = true,
                                      });
    CHECK(r.overridden == 2);
    CHECK(r.shadowed == 0);
  }

  SUBCASE("override on, global linear: every line with another own mode")
  {
    const auto r = line_losses::check_precedence(
        lines,
        {
            .line_losses_mode = OptName {"linear"},
            .line_losses_override = true,
        });
    // l(true) → linear (global) is not changed; l(linear) unchanged;
    // l(false) → none is overridden
    CHECK(r.overridden == 1);
  }

  SUBCASE("override on without a global switch: nothing overridden")
  {
    const auto r =
        line_losses::check_precedence(lines,
                                      {
                                          .line_losses_override = true,
                                      });
    CHECK(r.overridden == 0);
    CHECK(r.shadowed == 0);
  }
}

TEST_CASE("line_losses_override - JSON round trip and --set")  // NOLINT
{
  SUBCASE("ModelOptions JSON round trip")
  {
    const auto mo = daw::json::from_json<ModelOptions>(
        R"({"use_line_losses": false, "line_losses_override": true})");
    CHECK(mo.line_losses_override.value_or(false));
    const auto js = daw::json::to_json(mo);
    CHECK(js.find("\"line_losses_override\":true") != std::string::npos);
    const auto back = daw::json::from_json<ModelOptions>(js);
    CHECK(back.line_losses_override == mo.line_losses_override);
    CHECK(back.use_line_losses == mo.use_line_losses);
    // unset stays unset
    CHECK_FALSE(daw::json::from_json<ModelOptions>("{}")
                    .line_losses_override.has_value());
  }

  SUBCASE("planning JSON")
  {
    const auto planning = parse_planning_json(R"({
      "options": {"model_options": {"use_line_losses": false,
                                    "line_losses_override": true}},
      "system": {"name": "s"}
    })");
    CHECK(planning.options.model_options.line_losses_override.value_or(false));
  }

  SUBCASE("--set model_options.line_losses_override")
  {
    Planning planning;
    REQUIRE(apply_set_options(planning,
                              {
                                  "model_options.use_line_losses=false",
                                  "model_options.line_losses_override=true",
                              }));
    CHECK(planning.options.model_options.line_losses_override.value_or(false));
    CHECK_FALSE(planning.options.model_options.use_line_losses.value_or(true));
  }

  SUBCASE("merge: a set value overrides, unset inherits")
  {
    ModelOptions base {
        .line_losses_override = true,
    };
    base.merge(ModelOptions {});
    CHECK(base.line_losses_override.value_or(false));
    base.merge(ModelOptions {
        .line_losses_override = false,
    });
    CHECK_FALSE(base.line_losses_override.value_or(true));
    CHECK(ModelOptions {
        .line_losses_override = false,
    }
              .has_any());
  }

  SUBCASE("--no-line-losses CLI shortcut")
  {
    Planning planning;
    apply_cli_options(planning,
                      MainOptions {
                          .no_line_losses = true,
                      });
    CHECK_FALSE(planning.options.model_options.use_line_losses.value_or(true));
    CHECK(planning.options.model_options.line_losses_override.value_or(false));

    Planning untouched;
    apply_cli_options(untouched,
                      MainOptions {
                          .no_line_losses = false,
                      });
    CHECK_FALSE(
        untouched.options.model_options.line_losses_override.has_value());
  }
}

TEST_CASE("line_losses_override - cascade level inheritance")  // NOLINT
{
  const ModelOptions base {
      .line_losses_mode = OptName {"piecewise"},
  };
  // level 0: losses off on every line
  auto previous = base;
  previous.merge(ModelOptions {
      .use_line_losses = false,
      .line_losses_override = true,
  });
  // level 1 only switches Kirchhoff on
  const ModelOptions level1 {
      .use_kirchhoff = true,
  };

  const auto cumulative = resolve_level_model_options(
      base, previous, level1, ModelOptionsInherit::cumulative);
  CHECK(cumulative.line_losses_override.value_or(false));
  CHECK_FALSE(cumulative.use_line_losses.value_or(true));

  const auto from_base = resolve_level_model_options(
      base, previous, level1, ModelOptionsInherit::base);
  CHECK_FALSE(from_base.line_losses_override.has_value());

  const auto inherited = inherited_model_options(base, previous, level1);
  const auto has_key = [&](std::string_view key)
  {
    return std::ranges::any_of(inherited,
                               [&](const auto& o) { return o.key == key; });
  };
  CHECK(has_key("line_losses_override"));
  CHECK(has_key("use_line_losses"));

  // the loss-off guard names the forced off
  const auto err =
      cascade_inherited_loss_off("full_network", level1, cumulative, "l0");
  REQUIRE(err.has_value());
  CHECK(err.value_or("").find("on every line") != std::string::npos);

  auto unforced = cumulative;
  unforced.line_losses_override = false;
  const auto err2 =
      cascade_inherited_loss_off("full_network", level1, unforced, "l0");
  REQUIRE(err2.has_value());
  CHECK(err2.value_or("").find("keep theirs") != std::string::npos);

  // a level that restates the override wins over the inherited one
  const auto restated =
      resolve_level_model_options(base,
                                  previous,
                                  ModelOptions {
                                      .line_losses_override = false,
                                  },
                                  ModelOptionsInherit::cumulative);
  CHECK_FALSE(restated.line_losses_override.value_or(true));
}

TEST_CASE("line_losses_override - LP solve vs no per-line flags")  // NOLINT
{
  // per-line use_line_losses = true, global off, override on
  const auto forced = solve_two_bus(lossy_line(true),
                                    {
                                        .use_line_losses = false,
                                        .line_losses_override = true,
                                    });
  // no per-line flags, global off
  const auto plain = solve_two_bus(lossy_line(),
                                   {
                                       .use_line_losses = false,
                                   });
  // per-line use_line_losses = true, global off, override off (today)
  const auto shadowed = solve_two_bus(lossy_line(true),
                                      {
                                          .use_line_losses = false,
                                      });

  // lossless: 100 MW · 10 $/MWh / 1000 = 1.0
  CHECK(forced.obj == doctest::Approx(1.0).epsilon(1e-9));
  CHECK(forced.obj == doctest::Approx(plain.obj).epsilon(1e-9));
  CHECK(forced.flow == doctest::Approx(100.0).epsilon(1e-9));
  CHECK(forced.flow == doctest::Approx(plain.flow).epsilon(1e-9));
  CHECK_FALSE(forced.has_loss_cols);
  CHECK_FALSE(plain.has_loss_cols);

  // override off: the per-line true keeps the losses
  CHECK(shadowed.has_loss_cols);
  CHECK(shadowed.obj > 1.0);
  CHECK(shadowed.obj < 1.01);
}
