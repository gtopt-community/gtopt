// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_file_boundary_cuts.cpp
 * @brief     `--lp-file` writes the monolithic LP as solved: with the
 *            boundary-cut future-cost function (α column + cut rows)
 * @date      2026-12-18
 *
 * Regression: the runner wrote the `--lp-file` model before
 * `MonolithicMethod::solve` installed the FutureCost boundary cuts, so
 * the file had no `sddp_alpha` column and no `boundary_cut` row — no
 * end-of-horizon water value, a different model from the one gtopt
 * solved (found on the CEN PCP week 2025-10-05: the dumped MPS solved
 * to another optimum).  The cuts are now installed before the dump
 * (`install_monolithic_boundary_cuts`, idempotent), under `--lp-only`
 * too.
 */

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include <arrow/api.h>
#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/future_cost.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/mps_reader.hpp>
#include <gtopt/solver_registry.hpp>

#include "sddp_helpers.hpp"
#include "test_csv_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{
namespace fs = std::filesystem;

/// One-phase version of the 3-phase hydro case (all 72 blocks in one
/// monolithic LP) with a FutureCost whose single cut values the final
/// reservoir volume: the file then fully describes the solved model.
void write_case(const fs::path& dir)
{
  {
    std::ofstream ofs(dir / "cuts.csv");
    ofs << "iteration,scene,rhs,rsv1\n";
    ofs << "1,1,1000.0,2.0\n";
  }
  auto planning = make_3phase_hydro_planning();
  planning.simulation.phase_array = {
      Phase {
          .uid = Uid {1},
          .first_stage = 0,
          .count_stage = 3,
      },
  };
  planning.options.method = MethodType::monolithic;
  planning.system.future_cost_array.push_back(FutureCost {
      .uid = Uid {1},
      .name = "fcf",
  });
  auto& fc = planning.system.future_cost_array.front();
  fc.cuts_file = (dir / "cuts.csv").string();
  fc.mode = BoundaryCutsMode::combined;
  std::ofstream ofs(dir / "case.json");
  ofs << daw::json::to_json(planning);
}

/// Text of every model file `<dir>/model*` (plain, uncompressed).
std::string model_text(const fs::path& dir)
{
  std::string text;
  for (const auto& e : fs::directory_iterator(dir)) {
    const auto name = e.path().filename().string();
    if (!name.starts_with("model")
        || !(name.ends_with(".lp") || name.ends_with(".mps")))
    {
      continue;
    }
    std::ifstream ifs(e.path());
    text.append(std::istreambuf_iterator<char> {ifs},
                std::istreambuf_iterator<char> {});
  }
  return text;
}

/// First `obj_value` of `<out>/solution.csv`.
std::optional<double> solution_obj(const fs::path& out_dir)
{
  auto table = read_csv_table_file(out_dir / "solution.csv");
  if (!table.has_value() || *table == nullptr) {
    return std::nullopt;
  }
  const auto obj = (*table)->GetColumnByName("obj_value");
  if (obj == nullptr || obj->num_chunks() == 0 || obj->chunk(0)->length() == 0)
  {
    return std::nullopt;
  }
  return test_helpers::chunk_value_at(obj->chunk(0), 0);
}

int run(const fs::path& dir, std::optional<std::string> lp_format, bool lp_only)
{
  MainOptions opts {
      .planning_files = {(dir / "case.json").string()},
      .output_directory = (dir / "out").string(),
  };
  opts.log_directory = (dir / "log").string();
  opts.lp_file = (dir / "model").string();
  opts.lp_format = std::move(lp_format);
  opts.lp_compression = "none";
  if (lp_only) {
    opts.lp_only = true;
  }
  const auto result = gtopt_main(opts);
  REQUIRE(result.has_value());
  return result.value_or(-1);
}

}  // namespace

TEST_CASE("--lp-file writes the monolithic boundary-cut FCF")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("lpfile_fcf");
  write_case(dir);

  SUBCASE("--lp-only: the LP file has the alpha column and the cut row")
  {
    REQUIRE(run(dir, std::string {"lp"}, /*lp_only=*/true) == 0);
    const auto text = model_text(dir);
    REQUIRE_FALSE(text.empty());
    CHECK(text.contains("sddp_alpha"));
    CHECK(text.contains("boundary_cut"));
  }

  SUBCASE("solve: the MPS file solves to gtopt's objective")
  {
    REQUIRE(run(dir, std::string {"mps"}, /*lp_only=*/false) == 0);
    const auto gtopt_obj = solution_obj(dir / "out");
    REQUIRE(gtopt_obj.has_value());
    const auto text = model_text(dir);
    REQUIRE_FALSE(text.empty());
    CHECK(text.contains("sddp_alpha"));
    CHECK(text.contains("boundary_cut"));

    auto& reg = SolverRegistry::instance();
    if (reg.available_solvers().empty()) {
      MESSAGE("no solver plugin: skipping the MPS re-solve");
    } else {
      const auto model = parse_mps(text);
      REQUIRE_MESSAGE(model.has_value(), model.error_or(""));
      const auto solved =
          solve_mps(*model, reg.default_solver(), SolverOptions {});
      REQUIRE_MESSAGE(solved.has_value(), solved.error_or(""));
      CHECK(solved->status == "optimal");
      // scale_objective = 1 in this case: MPS units are the solution's.
      CHECK(solved->objective.value_or(0.0)
            == doctest::Approx(gtopt_obj.value_or(-1.0)).epsilon(1e-6));
    }
  }

  gtopt::test::remove_test_path(dir);
}
