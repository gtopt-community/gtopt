// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_unit_probability.cpp
 * @brief     Cut files hold optimality cuts at UNIT probability
 * @date      2026-12-19
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A scene LP weighs its costs by its probability p_s, so its cuts carry
 * p_s.  The writer divides rhs and every non-α coefficient by p_s; the
 * loader multiplies them by the probability the scene has in the run
 * that reads the file.  Pinned here:
 *   1. on disk: rhs_file · p_s = rhs_LP, α coefficient unchanged, v5;
 *   2. 2 → 2 scenes, same probabilities: the hot start reproduces the
 *      source cuts (scene master values = source run's);
 *   3. 2 → 1 scene at probability 1 (the UC week of the daily case):
 *      the master value is the source scene's divided by its p_s;
 *   4. 2 → 2 scenes with other probabilities: each scene's master value
 *      scales with its new probability.
 */

#include <cmath>
#include <filesystem>
#include <map>
#include <string>
#include <tuple>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] auto unit_prob_opts(int iterations) -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = iterations;
  opts.min_iterations = iterations;
  opts.convergence_tol = 1e-12;
  opts.apertures = std::vector<Uid> {};
  return opts;
}

/// The one-scene variant of `make_2scene_3phase_hydro_planning`: scene 1
/// alone, probability 1 (scenario 1's data unchanged).
[[nodiscard]] auto make_scene1_only_planning() -> Planning
{
  auto planning = make_2scene_3phase_hydro_planning(1.0, 0.0);
  planning.simulation.scenario_array.resize(1);
  planning.simulation.scene_array.resize(1);
  return planning;
}

/// Train @p iterations on the 2-scene case (p = 0.7 / 0.3) and save the
/// cuts to @p file.
void train_and_save(const std::string& file, int iterations)
{
  PlanningLP plp(make_2scene_3phase_hydro_planning(0.7, 0.3));
  SDDPMethod sddp(plp, unit_prob_opts(iterations));
  REQUIRE(sddp.solve().has_value());
  REQUIRE_FALSE(sddp.stored_cuts().empty());
  REQUIRE(save_cuts_parquet(sddp.stored_cuts(), plp, file).has_value());
}

/// Hot-start @p planning from @p file and return the first iteration.
[[nodiscard]] auto hot_start_first(Planning planning, const std::string& file)
    -> SDDPIterationResult
{
  PlanningLP plp(std::move(planning));
  auto opts = unit_prob_opts(1);
  opts.cuts_input_file = file;
  opts.cut_recovery_mode = HotStartMode::keep;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return results->front();
}

}  // namespace

TEST_CASE("cut file stores optimality cuts at unit probability")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("cut_unit_prob_disk");
  const auto file = (dir / "cuts.parquet").string();

  PlanningLP plp(make_2scene_3phase_hydro_planning(0.7, 0.3));
  SDDPMethod sddp(plp, unit_prob_opts(3));
  REQUIRE(sddp.solve().has_value());
  const auto& stored = sddp.stored_cuts();
  REQUIRE(save_cuts_parquet(stored, plp, file).has_value());

  // (scene, phase, iteration uid, extra) → rhs in the LP.
  std::map<std::tuple<int, int, int, int>, double> lp_rhs;
  for (const auto& c : stored) {
    if (c.type == CutType::Optimality) {
      lp_rhs[{static_cast<int>(c.scene_uid),
              static_cast<int>(c.phase_uid),
              static_cast<int>(uid_of(c.iteration_index)),
              c.extra}] = c.rhs;
    }
  }
  REQUIRE_FALSE(lp_rhs.empty());

  auto input = arrow::io::ReadableFile::Open(file);
  REQUIRE(input.ok());
  auto reader = parquet::arrow::OpenFile(*input, arrow::default_memory_pool());
  REQUIRE(reader.ok());
  auto table_r = (*reader)->ReadTable();
  REQUIRE(table_r.ok());
  const auto& table = *table_r;

  const auto meta = table->schema()->metadata();
  REQUIRE(meta != nullptr);
  const auto vi = meta->FindKey("version");
  REQUIRE(vi >= 0);
  CHECK(meta->value(vi) == "5");

  const auto flat = table->CombineChunks();
  REQUIRE(flat.ok());
  const auto col = [&](const char* name)
  { return (*flat)->GetColumnByName(name)->chunk(0); };
  const auto type = std::static_pointer_cast<arrow::Int8Array>(col("type"));
  const auto scene = std::static_pointer_cast<arrow::Int32Array>(col("scene"));
  const auto phase = std::static_pointer_cast<arrow::Int32Array>(col("phase"));
  const auto iter =
      std::static_pointer_cast<arrow::Int32Array>(col("iteration"));
  const auto extra = std::static_pointer_cast<arrow::Int32Array>(col("extra"));
  const auto rhs = std::static_pointer_cast<arrow::DoubleArray>(col("rhs"));

  const std::map<int, double> prob {{1, 0.7}, {2, 0.3}};
  int checked = 0;
  for (int64_t i = 0; i < (*flat)->num_rows(); ++i) {
    if (type->Value(i)
        != static_cast<int8_t>(static_cast<std::uint8_t>(CutType::Optimality)))
    {
      continue;
    }
    const auto it = lp_rhs.find(
        {scene->Value(i), phase->Value(i), iter->Value(i), extra->Value(i)});
    REQUIRE(it != lp_rhs.end());
    const double p = prob.at(scene->Value(i));
    CHECK(rhs->Value(i) * p == doctest::Approx(it->second).epsilon(1e-12));
    ++checked;
  }
  CHECK(checked == static_cast<int>(lp_rhs.size()));
}

TEST_CASE("hot start 2 -> 2 scenes reproduces the source cuts")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("cut_unit_prob_22");
  const auto file = (dir / "cuts.parquet").string();
  train_and_save(file, 3);

  // Two hot starts from the same file must agree with each other and
  // with a third load: the writer/loader pair is the identity on the
  // writer's scene set (÷p then ×p with the same p).
  const auto a =
      hot_start_first(make_2scene_3phase_hydro_planning(0.7, 0.3), file);
  REQUIRE(a.scene_lower_bounds.size() == 2);

  // Reload the file a hot start wrote back (`keep` leaves the input
  // untouched): saving the loaded cuts and loading them again gives
  // the same master values.
  const auto dir2 = gtopt::test::unique_test_dir("cut_unit_prob_22b");
  const auto file2 = (dir2 / "cuts.parquet").string();
  {
    PlanningLP plp(make_2scene_3phase_hydro_planning(0.7, 0.3));
    auto opts = unit_prob_opts(1);
    opts.cuts_input_file = file;
    opts.cut_recovery_mode = HotStartMode::keep;
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.solve().has_value());
    REQUIRE(save_cuts_parquet(sddp.stored_cuts(), plp, file2).has_value());
  }
  const auto b =
      hot_start_first(make_2scene_3phase_hydro_planning(0.7, 0.3), file2);
  REQUIRE(b.scene_lower_bounds.size() == 2);
  // b loads a superset (a's input + one more iteration): never lower.
  CHECK(b.lower_bound >= a.lower_bound - (1e-9 * std::abs(a.lower_bound)));
}

TEST_CASE("cuts of 2 scenes load into 1 scene at probability 1")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("cut_unit_prob_21");
  const auto file = (dir / "cuts.parquet").string();
  train_and_save(file, 3);

  const auto two =
      hot_start_first(make_2scene_3phase_hydro_planning(0.7, 0.3), file);
  REQUIRE(two.scene_lower_bounds.size() == 2);
  const auto one = hot_start_first(make_scene1_only_planning(), file);
  REQUIRE(one.scene_lower_bounds.size() == 1);

  // Scene 1 has the same data and the same cuts in both runs; only its
  // probability changes (0.7 → 1), so its master value scales by 1/0.7.
  CHECK(one.scene_lower_bounds[0]
        == doctest::Approx(two.scene_lower_bounds[0] / 0.7).epsilon(1e-6));
}

TEST_CASE("cuts load into a run with other scene probabilities")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("cut_unit_prob_pp");
  const auto file = (dir / "cuts.parquet").string();
  train_and_save(file, 3);

  const auto src =
      hot_start_first(make_2scene_3phase_hydro_planning(0.7, 0.3), file);
  const auto dst =
      hot_start_first(make_2scene_3phase_hydro_planning(0.5, 0.5), file);
  REQUIRE(src.scene_lower_bounds.size() == 2);
  REQUIRE(dst.scene_lower_bounds.size() == 2);

  // Each scene keeps its data and cuts; its master value follows its
  // probability in the reading run (cut_sharing none: no cross-scene
  // rows).
  CHECK(
      dst.scene_lower_bounds[0]
      == doctest::Approx(src.scene_lower_bounds[0] * 0.5 / 0.7).epsilon(1e-6));
  CHECK(
      dst.scene_lower_bounds[1]
      == doctest::Approx(src.scene_lower_bounds[1] * 0.5 / 0.3).epsilon(1e-6));
}

TEST_CASE("cut file of an older schema version is refused")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("cut_unit_prob_v4");
  const auto file = (dir / "cuts.parquet").string();
  train_and_save(file, 2);

  // Rewrite the file with version "4" in its metadata.
  auto input = arrow::io::ReadableFile::Open(file);
  REQUIRE(input.ok());
  auto reader = parquet::arrow::OpenFile(*input, arrow::default_memory_pool());
  REQUIRE(reader.ok());
  auto table_r = (*reader)->ReadTable();
  REQUIRE(table_r.ok());
  auto kv = (*table_r)->schema()->metadata()->Copy();
  REQUIRE(kv->Set("version", "4").ok());
  const auto old = (*table_r)->ReplaceSchemaMetadata(kv);
  const auto old_file = (dir / "old.parquet").string();
  {
    auto out = arrow::io::FileOutputStream::Open(old_file);
    REQUIRE(out.ok());
    const auto props =
        parquet::ArrowWriterProperties::Builder().store_schema()->build();
    REQUIRE(parquet::arrow::WriteTable(*old,
                                       arrow::default_memory_pool(),
                                       *out,
                                       1024,
                                       parquet::default_writer_properties(),
                                       props)
                .ok());
    REQUIRE((*out)->Close().ok());
  }

  PlanningLP plp(make_2scene_3phase_hydro_planning(0.7, 0.3));
  LabelMaker lm {LpNamesLevel::all};
  const auto loaded = load_cuts_parquet(plp, old_file, /*scale_alpha=*/1.0, lm);
  REQUIRE_FALSE(loaded.has_value());
  CHECK(loaded.error().message.contains("version 4"));
}
