// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_seal_csv.cpp
 * @brief     Sealed cascade cut hand-off, with and without Arrow
 * @date      2026-12-24
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The `file` seal is a MAC over the file's bytes, so it holds for the
 * Parquet cuts and for the CSV cuts of a `GTOPT_USE_ARROW=OFF` build.
 * That build used to refuse every cascade that passes cuts on, because the
 * seal is on by default.  No Arrow header here: the file runs in both.
 */

#include <expected>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/cut_seal.hpp>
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
namespace fs = std::filesystem;

#if GTOPT_USE_ARROW
constexpr auto csv_seal_ext = ".parquet";
#else
constexpr auto csv_seal_ext = ".csv";
#endif

[[nodiscard]] std::string csv_seal_slurp(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void csv_seal_spit(const fs::path& p, const std::string& text)
{
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

/// Two SDDP levels, the second inherits the cuts of the first.
[[nodiscard]] std::expected<int, Error> csv_seal_cascade(
    const fs::path& dir, const std::string& digest)
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  planning.options.output_directory = (dir / "out").string();
  if (!digest.empty()) {
    planning.options.integrity_options.cascade_cut_seal_digest = digest;
  }
  PlanningLP planning_lp(std::move(planning));
  SDDPOptions base = gtopt::test::engine_sddp_options();
  base.max_iterations = 10;
  base.convergence_tol = 1e-4;
  base.apertures = std::vector<Uid> {};
  const auto level = [](const char* name)
  {
    return CascadeLevel {
        .name = OptName {name},
        .model_options = ModelOptions {.use_single_bus = OptBool {true}},
        .sddp_options =
            CascadeLevelMethod {
                .max_iterations = OptInt {6},
                .apertures = Array<Uid> {},
            },
    };
  };
  CascadeOptions cascade;
  cascade.level_array = {level("level0"), level("level1")};
  cascade.level_array.back().transition =
      CascadeTransition {.inherit_optimality_cuts = OptInt {-1}};
  CascadePlanningMethod solver(std::move(base), std::move(cascade));
  return solver.solve(planning_lp, SolverOptions {});
}

}  // namespace

TEST_CASE("cut seal csv: the default cascade hand-off is sealed")  // NOLINT
{
  const auto dir = test::unique_test_dir("cut_seal_csv_cascade");
  const test::LogCapture logs {100'000};
  const auto result = csv_seal_cascade(dir, "");
  REQUIRE_MESSAGE(
      result.has_value(),
      (result ? std::string {} : std::string {result.error().message}));
  CHECK(logs.contains("serialized"));
  CHECK(logs.contains("transferred"));
  test::remove_test_path(dir);
}

#if !GTOPT_USE_ARROW
TEST_CASE("cut seal csv: the rows digest needs Arrow")  // NOLINT
{
  const auto dir = test::unique_test_dir("cut_seal_csv_rows");
  const auto result = csv_seal_cascade(dir, "rows");
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().message.contains("cascade_cut_seal_digest"));
  test::remove_test_path(dir);
}
#endif

TEST_CASE("cut seal csv: a sealed cut file loads, an edited one not")  // NOLINT
{
  const auto dir = test::unique_test_dir("cut_seal_csv_edit");
  auto planning = make_nphase_simple_hydro_planning(3);
  planning.options.output_directory = (dir / "out").string();
  planning.options.method = MethodType::sddp;
  PlanningLP planning_lp {Planning {planning}};
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 6;
  opts.convergence_tol = 1e-9;
  opts.enable_api = false;
  SDDPMethod sddp(planning_lp, opts);
  REQUIRE(sddp.solve().has_value());
  const auto stored = sddp.stored_cuts();
  const std::vector<StoredCut> cuts(stored.begin(), stored.end());
  REQUIRE_FALSE(cuts.empty());

  const auto key = CutSealKey::generate(CutSealDigest::file);
  const auto file = dir / (std::string {"sealed"} + csv_seal_ext);
  const auto written = sealed_private_write(
      file,
      key,
      [&](const fs::path& tmp) -> std::expected<void, std::string>
      {
        const CutParquetWriteOptions extras {
            .manifest_json = {},
            .seal = nullptr,
            .file_class = fio::FileClass::bulk,
            .in_place = true,
        };
        auto r = save_cuts_parquet(
            cuts, planning_lp, tmp.string(), /*append_mode=*/false, extras);
        if (!r) {
          return std::unexpected(r.error().message);
        }
        return {};
      });
  REQUIRE_MESSAGE(written.has_value(), written.error_or(""));

  const auto load = [&]
  {
    PlanningLP target {Planning {planning}};
    SDDPMethod fresh(target, opts);
    return fresh.load_cuts(file.string(), CutLoadOptions {}, "seal test", &key);
  };
  const auto good = load();
  REQUIRE_MESSAGE(good.has_value(),
                  (good ? std::string {} : std::string {good.error().message}));
  CHECK(good->count > 0);

  auto bytes = csv_seal_slurp(file);
  REQUIRE_FALSE(bytes.empty());
  auto& last = bytes.at(bytes.size() / 2);
  last = last == '1' ? '2' : '1';
  csv_seal_spit(file, bytes);
  const auto edited = load();
  REQUIRE_FALSE(edited.has_value());
  CHECK(edited.error().message.contains("cut seal: "));

  fs::remove(seal_sidecar_path(file));
  const auto unsealed = load();
  REQUIRE_FALSE(unsealed.has_value());
  CHECK(unsealed.error().message.contains("unsealed"));
  test::remove_test_path(dir);
}
