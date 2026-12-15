// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_planning_options_solver_merge.cpp
 * @brief     Multi-file merge of the top-level `solver_options` block
 * @date      2026-12-10
 *
 * `PlanningOptions::merge` used `SolverOptions::merge`, which carries only
 * the optional fields, so `threads`, `algorithm`, `presolve`, `log_level`,
 * `crossover`, ... of a planning file were silently dropped — of EVERY
 * file, since `parse_planning_files` merges even the first one into a
 * default Planning.  The fix layers the block with `merge_pass` (overlay
 * semantics: a field a later file sets explicitly wins, an omitted one
 * keeps the earlier value) and parses the planning block with the
 * sentinel-preserving per-pass constructor so "omitted" is visible.
 *
 * Ported from 279c1477c5 (mip/relax-and-fix), which fixed only the
 * per-method path.
 */

#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/solver_options.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr auto som_case_json = R"(
  {
    "options": {
      "output_compression": "uncompressed"
    },
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1}]
    },
    "system": {
      "name": "solver_merge",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": "b1", "gcost": 10, "capacity": 100}
      ],
      "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "capacity": 50}]
    }
  })";

/// `{"options": {"solver_options": <block>}}`
[[nodiscard]] std::string som_options_file(std::string_view block)
{
  return std::string {R"({"options": {"solver_options": )"}
  + std::string {block} + "}}";
}

void som_write(const std::filesystem::path& path, std::string_view text)
{
  std::ofstream out {path, std::ios::binary};
  out << text;
}

/// Parse the case file plus @p overlays (in order) through the gtopt_main
/// path, with @p rule.
[[nodiscard]] Planning som_parse(const std::vector<std::string>& overlays,
                                 PlanningMergeRule rule)
{
  const auto dir = test::unique_test_dir("solver_merge");
  std::vector<std::string> files;
  som_write(dir / "case.json", som_case_json);
  files.push_back((dir / "case.json").string());
  for (std::size_t i = 0; i < overlays.size(); ++i) {
    const auto path = dir / ("overlay_" + std::to_string(i) + ".json");
    som_write(path, overlays[i]);
    files.push_back(path.string());
  }
  auto parsed = parse_planning_files(files, {}, {}, rule);
  REQUIRE_MESSAGE(parsed.has_value(), parsed.error_or(""));
  auto planning = std::move(parsed).value_or(Planning {});
  test::remove_test_path(dir);
  return planning;
}

constexpr auto som_rules = std::to_array<PlanningMergeRule>({
    PlanningMergeRule::legacy,
    PlanningMergeRule::by_uid,
});

}  // namespace

TEST_CASE(  // NOLINT
    "PlanningOptions::merge - later file's explicit solver fields win")
{
  PlanningOptions base;
  base.solver_options = SolverOptions {
      .algorithm = LPAlgo::primal,
      .threads = 8,
      .presolve = true,
      .log_level = 1,
      .crossover = CrossoverMode::primal,
      .max_fallbacks = 1,
  };
  base.solver_options.mip_gap = 0.01;

  PlanningOptions later;
  later.solver_options = SolverOptions {
      .algorithm = LPAlgo::dual,
      .threads = 3,
      .presolve = false,
      .log_level = 4,
      .crossover = CrossoverMode::none,
      .advanced_basis = true,
      .force_barrier_crossover = true,
      .max_fallbacks = 0,
  };
  later.solver_options.mip_gap = 0.05;
  later.solver_options.time_limit = 120.0;
  later.solver_options.scaling = SolverScaling::aggressive;

  base.merge(std::move(later));
  const auto& so = base.solver_options;
  CHECK(so.algorithm == LPAlgo::dual);
  CHECK(so.threads == 3);
  CHECK_FALSE(so.presolve);
  CHECK(so.log_level == 4);
  CHECK(so.crossover == CrossoverMode::none);
  CHECK(so.advanced_basis);
  CHECK(so.force_barrier_crossover);
  CHECK(so.max_fallbacks == 0);
  CHECK(so.mip_gap.value_or(0.0) == doctest::Approx(0.05));
  CHECK(so.time_limit.value_or(0.0) == doctest::Approx(120.0));
  CHECK(so.scaling.value_or(SolverScaling::none) == SolverScaling::aggressive);
}

TEST_CASE(  // NOLINT
    "PlanningOptions::merge - unset solver fields do not clobber")
{
  PlanningOptions base;
  base.solver_options = SolverOptions {
      .algorithm = LPAlgo::barrier,
      .threads = 8,
      .presolve = false,
      .log_level = 2,
      .crossover = CrossoverMode::dual,
      .advanced_basis = true,
      .force_barrier_crossover = true,
      .max_fallbacks = 1,
  };
  base.solver_options.mip_gap = 0.01;
  base.solver_options.scaling = SolverScaling::aggressive;

  // A later file whose solver block is all sentinels (only an optional
  // field set) — and one without a solver block at all.
  PlanningOptions later;
  later.solver_options.time_limit = 60.0;
  base.merge(std::move(later));
  base.merge(PlanningOptions {});

  const auto& so = base.solver_options;
  CHECK(so.algorithm == LPAlgo::barrier);
  CHECK(so.threads == 8);
  CHECK_FALSE(so.presolve);
  CHECK(so.log_level == 2);
  CHECK(so.crossover == CrossoverMode::dual);
  CHECK(so.advanced_basis);
  CHECK(so.force_barrier_crossover);
  CHECK(so.max_fallbacks == 1);
  CHECK(so.mip_gap.value_or(0.0) == doctest::Approx(0.01));
  CHECK(so.scaling.value_or(SolverScaling::none) == SolverScaling::aggressive);
  CHECK(so.time_limit.value_or(0.0) == doctest::Approx(60.0));
}

TEST_CASE(  // NOLINT
    "Planning JSON solver_options - omitted fields stay at the sentinels")
{
  const auto planning =
      parse_planning_json(som_options_file(R"({"mip_gap": 0.02})"));
  const auto& so = planning.options.solver_options;
  CHECK(so.algorithm == LPAlgo::default_algo);
  CHECK(so.threads == 0);
  CHECK(so.presolve);
  CHECK(so.log_level == 0);
  CHECK(so.crossover == CrossoverMode::automatic);
  CHECK(so.max_fallbacks == 2);
  CHECK_FALSE(so.scaling.has_value());
  CHECK(so.mip_gap.value_or(0.0) == doctest::Approx(0.02));
}

TEST_CASE(  // NOLINT
    "parse_planning_files - a single file's solver fields are not dropped")
{
  for (const auto rule : som_rules) {
    CAPTURE(static_cast<int>(rule));
    const auto planning = som_parse(
        {
            som_options_file(R"({"algorithm": "dual", "threads": 6,
                                 "presolve": false, "log_level": 2,
                                 "crossover": "none", "max_fallbacks": 0,
                                 "advanced_basis": true})"),
        },
        rule);
    const auto& so = planning.options.solver_options;
    CHECK(so.algorithm == LPAlgo::dual);
    CHECK(so.threads == 6);
    CHECK_FALSE(so.presolve);
    CHECK(so.log_level == 2);
    CHECK(so.crossover == CrossoverMode::none);
    CHECK(so.max_fallbacks == 0);
    CHECK(so.advanced_basis);
  }
}

TEST_CASE(  // NOLINT
    "parse_planning_files - two-file solver_options merge, each field")
{
  struct FieldCase
  {
    std::string_view name;
    std::string_view first;
    std::string_view second;
  };
  const auto cases = std::to_array<FieldCase>({
      {
          .name = "algorithm",
          .first = R"({"algorithm": "primal"})",
          .second = R"({"algorithm": "dual"})",
      },
      {
          .name = "threads",
          .first = R"({"threads": 8})",
          .second = R"({"threads": 3})",
      },
      {
          .name = "presolve",
          .first = R"({"presolve": true})",
          .second = R"({"presolve": false})",
      },
      {
          .name = "log_level",
          .first = R"({"log_level": 1})",
          .second = R"({"log_level": 3})",
      },
      {
          .name = "crossover",
          .first = R"({"crossover": "primal"})",
          .second = R"({"crossover": "none"})",
      },
      {
          .name = "max_fallbacks",
          .first = R"({"max_fallbacks": 1})",
          .second = R"({"max_fallbacks": 0})",
      },
      {
          .name = "advanced_basis",
          .first = R"({"advanced_basis": false})",
          .second = R"({"advanced_basis": true})",
      },
      {
          .name = "mip_gap",
          .first = R"({"mip_gap": 0.01})",
          .second = R"({"mip_gap": 0.05})",
      },
      {
          .name = "scaling",
          .first = R"({"scaling": "automatic"})",
          .second = R"({"scaling": "aggressive"})",
      },
  });

  for (const auto rule : som_rules) {
    for (const auto& fc : cases) {
      CAPTURE(static_cast<int>(rule));
      CAPTURE(fc.name);
      const auto planning = som_parse(
          {
              som_options_file(fc.first),
              som_options_file(fc.second),
          },
          rule);
      const auto& so = planning.options.solver_options;
      if (fc.name == "algorithm") {
        CHECK(so.algorithm == LPAlgo::dual);
      } else if (fc.name == "threads") {
        CHECK(so.threads == 3);
      } else if (fc.name == "presolve") {
        CHECK_FALSE(so.presolve);
      } else if (fc.name == "log_level") {
        CHECK(so.log_level == 3);
      } else if (fc.name == "crossover") {
        CHECK(so.crossover == CrossoverMode::none);
      } else if (fc.name == "max_fallbacks") {
        CHECK(so.max_fallbacks == 0);
      } else if (fc.name == "advanced_basis") {
        CHECK(so.advanced_basis);
      } else if (fc.name == "mip_gap") {
        CHECK(so.mip_gap.value_or(0.0) == doctest::Approx(0.05));
      } else if (fc.name == "scaling") {
        CHECK(so.scaling.value_or(SolverScaling::none)
              == SolverScaling::aggressive);
      } else {
        FAIL("unhandled field " << fc.name);
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "parse_planning_files - a later file's omitted fields keep the earlier")
{
  for (const auto rule : som_rules) {
    CAPTURE(static_cast<int>(rule));
    const auto planning = som_parse(
        {
            som_options_file(R"({"algorithm": "dual", "threads": 8,
                                 "presolve": false, "log_level": 2,
                                 "crossover": "primal", "max_fallbacks": 1,
                                 "advanced_basis": true, "mip_gap": 0.01,
                                 "scaling": "aggressive"})"),
            // only an optional field: nothing else may change
            som_options_file(R"({"time_limit": 90})"),
            // no solver block at all
            R"({"options": {"output_compression": "uncompressed"}})",
        },
        rule);
    const auto& so = planning.options.solver_options;
    CHECK(so.algorithm == LPAlgo::dual);
    CHECK(so.threads == 8);
    CHECK_FALSE(so.presolve);
    CHECK(so.log_level == 2);
    CHECK(so.crossover == CrossoverMode::primal);
    CHECK(so.max_fallbacks == 1);
    CHECK(so.advanced_basis);
    CHECK(so.mip_gap.value_or(0.0) == doctest::Approx(0.01));
    CHECK(so.scaling.value_or(SolverScaling::none)
          == SolverScaling::aggressive);
    CHECK(so.time_limit.value_or(0.0) == doctest::Approx(90.0));
  }
}

TEST_CASE(  // NOLINT
    "parse_planning_files - sentinel-valued explicit field (legacy rule)")
{
  // Known limitation of the struct-level overlay (shared with the per-pass
  // blocks): an explicit value equal to its sentinel cannot undo an
  // earlier non-sentinel value.  The by-uid rule merges the JSON field by
  // field before parsing, so there the later file wins.
  const std::vector<std::string> overlays {
      som_options_file(R"({"presolve": false, "threads": 8})"),
      som_options_file(R"({"presolve": true, "threads": 0})"),
  };
  const auto legacy = som_parse(overlays, PlanningMergeRule::legacy);
  CHECK_FALSE(legacy.options.solver_options.presolve);
  CHECK(legacy.options.solver_options.threads == 8);

  const auto by_uid = som_parse(overlays, PlanningMergeRule::by_uid);
  CHECK(by_uid.options.solver_options.presolve);
  CHECK(by_uid.options.solver_options.threads == 0);
}

TEST_CASE(  // NOLINT
    "parse_planning_files + --set - solver fields end to end")
{
  auto planning = som_parse(
      {
          som_options_file(R"({"algorithm": "primal", "threads": 8})"),
          som_options_file(R"({"crossover": "none", "mip_gap": 0.02})"),
      },
      PlanningMergeRule::legacy);
  REQUIRE(apply_set_options(planning,
                            {
                                "solver_options.algorithm=dual",
                                "solver_options.log_level=3",
                            }));

  const auto& so = planning.options.solver_options;
  CHECK(so.algorithm == LPAlgo::dual);  // --set wins over the files
  CHECK(so.log_level == 3);
  CHECK(so.threads == 8);  // first file, untouched by the later ones
  CHECK(so.crossover == CrossoverMode::none);  // second file
  CHECK(so.mip_gap.value_or(0.0) == doctest::Approx(0.02));

  // The merged values reach the per-method accessors: the explicit
  // threads = 8 is not replaced by the SDDP pass default (1).
  const PlanningOptionsLP plp(planning.options);
  const auto fwd = plp.sddp_forward_solver_options();
  CHECK(fwd.threads == 8);
  CHECK(fwd.algorithm == LPAlgo::dual);
  CHECK(fwd.crossover == CrossoverMode::none);
  const auto mono = plp.monolithic_solver_options();
  CHECK(mono.threads == 8);
  CHECK(mono.algorithm == LPAlgo::dual);
}
