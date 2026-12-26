// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_long_index_e2e.cpp
 * @brief     End to end: a multi-scenario hydro case whose inflow is a long
 *            schedule written stage-outer, under both `long_index_build`s
 * @date      2026-12-05
 *
 * The 2-scene x 3-phase hydro fixture of sddp_helpers.hpp with its
 * `Flow.discharge` read from `Flow/discharge.{parquet,csv}` in the row
 * order ose2gtopt writes (uid, stage, scenario, block).  Under
 * `input_options.long_index_build = sorted` and `= incremental`:
 *  - every (scene, phase) cell builds the same flat LP (fingerprint level
 *    3: exact hash of the matrix, bounds and costs the solver receives);
 *  - the file is read once for the whole build;
 *  - the monolithic and SDDP solves give bit-identical objectives.
 * Helpers are prefixed `lie_` for unity builds.
 */

#include <bit>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/lp_fingerprint.hpp>
#include <parquet/arrow/writer.h>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr int lie_scenarios = 2;
constexpr int lie_stages = 3;
constexpr int lie_blocks_per_stage = 4;

[[nodiscard]] auto lie_i32(const std::vector<int32_t>& v) -> ArrowArray
{
  arrow::Int32Builder b;
  REQUIRE(b.AppendValues(v).ok());
  std::shared_ptr<arrow::Array> a;
  REQUIRE(b.Finish(&a).ok());
  return a;
}

[[nodiscard]] auto lie_f64(const std::vector<double>& v) -> ArrowArray
{
  arrow::DoubleBuilder b;
  REQUIRE(b.AppendValues(v).ok());
  std::shared_ptr<arrow::Array> a;
  REQUIRE(b.Finish(&a).ok());
  return a;
}

/// Inflow of the fixture's flow (uid 1) per (scenario, stage, block):
/// wet scenario 1, dry scenario 2, a daily shape over the blocks.
[[nodiscard]] constexpr auto lie_inflow(int s, int t, int b) -> double
{
  return (s == 1 ? 9.0 : 4.5) + (0.75 * t) + (0.125 * (b % 4)) + (1.0 / 7.0);
}

/// `Flow/discharge` in the ose2gtopt row order: uid, stage, scenario,
/// block — not ascending in (scenario, stage, block).
void lie_write_discharge(const std::filesystem::path& dir, DataFormat format)
{
  std::vector<int32_t> sc;
  std::vector<int32_t> st;
  std::vector<int32_t> bl;
  std::vector<int32_t> uid;
  std::vector<double> val;
  for (int t = 1; t <= lie_stages; ++t) {
    for (int s = 1; s <= lie_scenarios; ++s) {
      for (int k = 0; k < lie_blocks_per_stage; ++k) {
        const int b = ((t - 1) * lie_blocks_per_stage) + k + 1;
        sc.push_back(s);
        st.push_back(t);
        bl.push_back(b);
        uid.push_back(1);
        val.push_back(lie_inflow(s, t, b));
      }
    }
  }
  const auto table = arrow::Table::Make(
      arrow::schema({
          arrow::field("scenario", arrow::int32()),
          arrow::field("stage", arrow::int32()),
          arrow::field("block", arrow::int32()),
          arrow::field("uid", arrow::int32()),
          arrow::field("value", arrow::float64()),
      }),
      {lie_i32(sc), lie_i32(st), lie_i32(bl), lie_i32(uid), lie_f64(val)});

  const auto cdir = dir / "Flow";
  std::filesystem::create_directories(cdir);
  if (format == DataFormat::csv) {
    const auto text = table_to_csv(*table, /*quote_text=*/false);
    REQUIRE(text.has_value());
    std::ofstream out((cdir / "discharge.csv").string(), std::ios::binary);
    out << text.value_or(std::string {});
    REQUIRE(out.good());
    return;
  }
  auto ostream =
      arrow::io::FileOutputStream::Open((cdir / "discharge.parquet").string());
  REQUIRE(ostream.ok());
  REQUIRE(parquet::arrow::WriteTable(
              *table, arrow::default_memory_pool(), ostream.ValueOrDie(), 5)
              .ok());
  REQUIRE(ostream.ValueOrDie()->Close().ok());
}

[[nodiscard]] auto lie_planning(const std::filesystem::path& dir,
                                DataFormat format,
                                LongIndexBuild build) -> Planning
{
  auto planning = make_2scene_3phase_hydro_planning();
  REQUIRE(planning.system.flow_array.size() == 1);
  planning.system.flow_array.front().discharge =
      OptSTBRealFieldSched {FileSched {"discharge"}};
  planning.options.input_directory = dir.string();
  planning.options.input_format = format;
  planning.options.input_options.long_index_build = build;
  return planning;
}

[[nodiscard]] auto lie_fingerprint_opts() -> LpMatrixOptions
{
  LpMatrixOptions opts;
  opts.compute_fingerprint = true;
  opts.fingerprint_level = 3;
  return opts;
}

struct LieRun
{
  std::vector<std::string> flat_hashes;
  std::vector<std::uint64_t> objectives;
  std::uint64_t loads {0};
};

[[nodiscard]] auto lie_monolithic(const std::filesystem::path& dir,
                                  DataFormat format,
                                  LongIndexBuild build) -> LieRun
{
  LieRun run;
  const auto loads0 = ArrayIndexBase::long_table_loads();
  PlanningLP planning_lp(lie_planning(dir, format, build),
                         lie_fingerprint_opts());
  run.loads = ArrayIndexBase::long_table_loads() - loads0;
  for (const auto& phase_systems : planning_lp.systems()) {
    for (const auto& system : phase_systems) {
      run.flat_hashes.push_back(system.fingerprint().flat_hash);
    }
  }
  const auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  for (const auto& phase_systems : planning_lp.systems()) {
    for (const auto& system : phase_systems) {
      run.objectives.push_back(std::bit_cast<std::uint64_t>(
          system.linear_interface().get_obj_value()));
    }
  }
  return run;
}

}  // namespace

TEST_CASE(  // NOLINT
    "long input e2e - multi-scenario inflow, same LP under both index builds")
{
  for (const auto format : {DataFormat::parquet, DataFormat::csv}) {
    CAPTURE(static_cast<int>(format));
    const auto dir = gtopt::test::unique_test_dir("lie_mono");
    lie_write_discharge(dir, format);

    const auto sorted = lie_monolithic(dir, format, LongIndexBuild::sorted);
    const auto legacy =
        lie_monolithic(dir, format, LongIndexBuild::incremental);

    // 2 scenes x 3 phases, one read of Flow/discharge for all six cells.
    REQUIRE(sorted.flat_hashes.size()
            == static_cast<std::size_t>(lie_scenarios * lie_stages));
    CHECK(sorted.loads == 1);
    CHECK(legacy.loads == 1);
    for (const auto& h : sorted.flat_hashes) {
      CHECK_FALSE(h.empty());
    }
    CHECK(sorted.flat_hashes == legacy.flat_hashes);
    CHECK(sorted.objectives == legacy.objectives);
    // The inflow differs per scenario, so the scenes' LPs differ: the
    // schedule really reached the LP.
    CHECK(sorted.flat_hashes.front()
          != sorted.flat_hashes[static_cast<std::size_t>(lie_stages)]);
    std::filesystem::remove_all(dir);
  }
}

TEST_CASE(  // NOLINT
    "long input e2e - SDDP bounds are bit-identical under both index builds")
{
  const auto dir = gtopt::test::unique_test_dir("lie_sddp");
  lie_write_discharge(dir, DataFormat::parquet);

  const auto run = [&](LongIndexBuild build)
  {
    PlanningLP planning_lp(lie_planning(dir, DataFormat::parquet, build));
    SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
    sddp_opts.max_iterations = 4;
    sddp_opts.convergence_tol = 1e-6;
    sddp_opts.enable_api = false;
    SDDPMethod sddp(planning_lp, sddp_opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    return std::pair {
        std::bit_cast<std::uint64_t>(results->back().lower_bound),
        std::bit_cast<std::uint64_t>(results->back().upper_bound),
    };
  };
  const auto sorted = run(LongIndexBuild::sorted);
  const auto legacy = run(LongIndexBuild::incremental);
  CHECK(sorted.first == legacy.first);
  CHECK(sorted.second == legacy.second);
  std::filesystem::remove_all(dir);
}
