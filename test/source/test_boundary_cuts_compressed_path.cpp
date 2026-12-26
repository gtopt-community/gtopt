// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_boundary_cuts_compressed_path.cpp
 * @brief     A FutureCost.cuts_file named `x.csv` with only `x.csv.zst` on
 *            disk loads in every method, and keeps its manifest
 * @date      2026-12-16
 *
 * The cases repo stores CSVs >= 4 KiB compressed, so a case naming
 * `boundary_cuts.csv` often ships only `boundary_cuts.csv.zst`.  The
 * reader resolves the compressed variant (`resolve_csv_file`), but the
 * existence gates in front of it used a literal `exists()` and, under the
 * default `missing_cuts_file = error`, refused the run ("cuts_file not
 * found").  Every gate now goes through `resolve_boundary_cuts_path`.
 *
 * The manifest sidecar is written for the uncompressed name
 * (`x.csv.manifest.json`); a reader handed `x.csv.zst` finds it through
 * `find_manifest_path_for`.
 */

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include <arrow/io/compressed.h>
#include <arrow/io/file.h>
#include <arrow/util/compression.h>
#include <doctest/doctest.h>
#include <gtopt/cut_audit.hpp>
#include <gtopt/future_cost.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

void bcz_write_zst(const std::filesystem::path& path, std::string_view content)
{
  auto file = arrow::io::FileOutputStream::Open(path.string());
  REQUIRE(file.ok());
  auto codec = arrow::util::Codec::Create(arrow::Compression::ZSTD);
  REQUIRE(codec.ok());
  auto out = arrow::io::CompressedOutputStream::Make(codec->get(), *file);
  REQUIRE(out.ok());
  REQUIRE(
      (*out)->Write(content.data(), static_cast<int64_t>(content.size())).ok());
  REQUIRE((*out)->Close().ok());
}

void bcz_write_plain(const std::filesystem::path& path,
                     std::string_view content)
{
  std::ofstream out {path, std::ios::binary};
  out << content;
}

/// One state-independent cut `α ≥ 12345` for scene uid 1.
constexpr std::string_view kOneCut =
    "iteration,scene,rhs,rsv1\n"
    "1,1,12345.0,0.0\n";

/// Three plane hydrologies (phi_expectation: NVarPhi = 3).
constexpr std::string_view kPlaneCuts =
    "iteration,scene,rhs,rsv1\n"
    "1,5,600.0,0.0\n"
    "1,7,900.0,0.0\n"
    "1,9,2400.0,0.0\n";

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP: cuts_file x.csv with only x.csv.zst loads under "
    "missing_cuts_file=error")
{
  const auto dir = test::unique_test_dir("bc_zst_sddp");
  bcz_write_zst(dir / "boundary_cuts.csv.zst", kOneCut);
  REQUIRE_FALSE(std::filesystem::exists(dir / "boundary_cuts.csv"));

  SUBCASE("combined, configured on the FutureCost element")
  {
    auto planning = make_3phase_hydro_planning();
    planning.options.method = MethodType::sddp;
    planning.options.input_options.missing_cuts_file =
        MissingCutsFilePolicy::error;
    planning.system.future_cost_array = {
        FutureCost {
            .uid = Uid {1},
            .name = "fcf",
            .cuts_file = (dir / "boundary_cuts.csv").string(),
            .mode = BoundaryCutsMode::combined,
        },
    };
    PlanningLP planning_lp(std::move(planning));
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 1;
    opts.enable_api = false;
    SDDPMethod sddp(planning_lp, opts);
    const auto init = sddp.ensure_initialized();
    REQUIRE(init.has_value());
    CHECK(sddp.boundary_cuts_loaded());
  }

  SUBCASE("phi_expectation: the plane pre-scan reads the .zst too")
  {
    bcz_write_zst(dir / "planes.csv.zst", kPlaneCuts);
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.options.method = MethodType::sddp;
    planning.options.input_options.missing_cuts_file =
        MissingCutsFilePolicy::error;
    PlanningLP planning_lp(std::move(planning));
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 2;
    opts.enable_api = false;
    opts.boundary_cuts_file = (dir / "planes.csv").string();
    opts.boundary_cuts_mode = BoundaryCutsMode::phi_expectation;
    SDDPMethod sddp(planning_lp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    CHECK(sddp.boundary_cuts_loaded());
    REQUIRE_FALSE(results->empty());
    // E_j[φ_j] = (600 + 900 + 2400) / 3 = 1300 is priced into the bound.
    CHECK(results->back().upper_bound > 1000.0);
  }

  std::filesystem::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "Monolithic: cuts_file x.csv with only x.csv.zst loads under "
    "missing_cuts_file=error")
{
  const auto dir = test::unique_test_dir("bc_zst_mono");
  bcz_write_zst(dir / "boundary_cuts.csv.zst", kOneCut);

  auto planning = make_3phase_hydro_planning();
  planning.options.method = MethodType::monolithic;
  planning.options.input_options.missing_cuts_file =
      MissingCutsFilePolicy::error;
  planning.system.future_cost_array = {
      FutureCost {
          .uid = Uid {1},
          .name = "fcf",
          .cuts_file = (dir / "boundary_cuts.csv").string(),
          .mean_shift = false,
          .mode = BoundaryCutsMode::combined,
      },
  };
  PlanningLP planning_lp(std::move(planning));
  MonolithicMethod mm;
  mm.enable_api = false;
  const auto result = mm.solve(planning_lp, SolverOptions {});
  REQUIRE(result.has_value());
  const auto last_phase = planning_lp.simulation().last_phase_index();
  CHECK(planning_lp.system(first_scene_index(), last_phase)
            .linear_interface()
            .active_cuts_size()
        >= 1);
  std::filesystem::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "cut manifest: a compressed cut file finds the sidecar of x.csv")
{
  const auto dir = test::unique_test_dir("bc_zst_manifest");
  bcz_write_zst(dir / "cuts.csv.zst", kOneCut);
  bcz_write_plain(dir / "cuts.csv.manifest.json", "{\"m\": 1}");
  bcz_write_plain(dir / "cuts.csv.manifest.json.minisig", "sig");

  SUBCASE("the uncompressed name's sidecar is found")
  {
    CHECK(cuts::find_manifest_path_for(dir / "cuts.csv.zst")
          == dir / "cuts.csv.manifest.json");
    CHECK(cuts::find_signature_path_for(dir / "cuts.csv.zst").string()
          == cuts::signature_path_for(dir / "cuts.csv").string());
    const auto contents = cuts::read_cut_file(dir / "cuts.csv.zst");
    REQUIRE(contents.has_value());
    CHECK(contents->manifest_text.value_or("") == "{\"m\": 1}");
  }

  SUBCASE("a sidecar of the compressed name itself wins")
  {
    bcz_write_plain(dir / "cuts.csv.zst.manifest.json", "{\"own\": 1}");
    CHECK(cuts::find_manifest_path_for(dir / "cuts.csv.zst")
          == cuts::manifest_path_for(dir / "cuts.csv.zst"));
    const auto contents = cuts::read_cut_file(dir / "cuts.csv.zst");
    REQUIRE(contents.has_value());
    CHECK(contents->manifest_text.value_or("") == "{\"own\": 1}");
  }

  SUBCASE("no sidecar anywhere: the own name is reported")
  {
    CHECK(cuts::find_manifest_path_for(dir / "other.csv.zst")
          == cuts::manifest_path_for(dir / "other.csv.zst"));
  }

  std::filesystem::remove_all(dir);
}
