/**
 * @file      test_output_long_form.cpp
 * @brief     Unit tests for the long-form parquet output (2026-05-19 work)
 * @date      2026-05-19
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Pins the contracts of:
 *   * float32-vs-double value-column type selection based on
 *     `output_round_decimals` (`1..7` → float32, ≥ 8 → double, ≤ 0 →
 *     double-no-round)
 *   * round-then-cast correctness on float32 (BSS compression depends
 *     on it; a direct cast without explicit rounding produces noisy
 *     low-mantissa bytes that defeat the codec)
 *   * exact-zero row dropping in the long form (`make_field_arrays_long`)
 *   * `LpReplayBuffer::clear()` wipes every container
 *   * `SystemLP::total_write_ms` / `total_write_cells` accumulate
 *     across calls
 *   * `output_layout = long` schema shape (`scenario, stage, block,
 *     uid, value` with `int32` (`Uid`) keys)
 */

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>

#include <arrow/api.h>
#include <doctest/doctest.h>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_replay_buffer.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <parquet/file_reader.h>
#include <parquet/metadata.h>

#include "output_stream_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace  // NOLINT
{
auto make_tiny_system()
{
  const Array<Bus> bus_array = {
      {.uid = Uid {1}, .name = "b1"},
  };
  const Array<Generator> generator_array = {
      {
          .uid = Uid {1},
          .name = "g1",
          .bus = Uid {1},
          .gcost = 50.0,
          .capacity = 300.0,
      },
      {
          .uid = Uid {2},
          .name = "g2",
          .bus = Uid {1},
          .gcost = 100.0,
          .capacity = 200.0,
      },
  };
  const Array<Demand> demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 100.0,
      },
  };

  const Simulation simulation = {
      .block_array =
          {
              {.uid = Uid {1}, .duration = 1.0},
              {.uid = Uid {2}, .duration = 1.0},
          },
      .stage_array =
          {
              {.uid = Uid {1}, .first_block = 0, .count_block = 2},
          },
      .scenario_array =
          {
              {.uid = Uid {0}},
          },
  };

  const System system = {
      .name = "LongFormTest",
      .bus_array = bus_array,
      .demand_array = demand_array,
      .generator_array = generator_array,
  };

  return std::pair {system, simulation};
}

// Read the scene 0 / phase 0 rows of a hive-partitioned long-form dataset
// via the project's `parquet_read_table` helper, in either
// `output_partition` layout: a per_scene leaf is sliced to phase 0 and
// its trailing `phase` column dropped, so the table is always the
// `(scenario, stage, block, uid, value)` rows of the cell.  Returns an
// empty pointer when the file is missing.
auto read_long_leaf(const std::filesystem::path& dataset_dir)
    -> std::shared_ptr<arrow::Table>
{
  auto result =
      parquet_read_table(gtopt::test::osp_parquet_leaf_stem(dataset_dir));
  if (!result.has_value()) {
    return {};
  }
  return gtopt::test::osp_drop_phase_column(
      gtopt::test::osp_phase_rows(*result, 0));
}

// The raw scene 0 leaf schema of @p dataset_dir: five key / value columns,
// plus, in the per_scene layout only, an int32 `phase` column last.
void check_long_leaf_phase_column(const std::filesystem::path& dataset_dir)
{
  const auto leaf = gtopt::test::osp_parquet_leaf_stem(dataset_dir);
  const auto raw = parquet_read_table(leaf);
  REQUIRE(raw.has_value());
  const auto& schema = *(*raw)->schema();
  const bool per_scene = leaf.parent_path().filename() == "scene=0";
  CHECK(schema.num_fields() == (per_scene ? 6 : 5));
  if (per_scene) {
    CHECK(schema.field(5)->name() == "phase");
    CHECK(schema.field(5)->type()->id() == arrow::Type::INT32);
  }
}
}  // namespace

TEST_CASE(
    "output long-form: schema is (scenario, stage, block, uid, value) "
    "with int32 keys")  // NOLINT
{
  auto [system, simulation] = make_tiny_system();
  const auto tmpdir = gtopt::test::unique_test_path("gtopt_lf_schema");
  gtopt::test::remove_test_path(tmpdir);
  std::filesystem::create_directories(tmpdir);

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 10000.0;
  opts.output_directory = tmpdir.string();
  opts.output_format = DataFormat::parquet;
  opts.output_round_decimals = 7;  // float32 path

  const PlanningOptionsLP options(opts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  system_lp.write_out();

  const auto table =
      read_long_leaf(tmpdir / "Generator" / "generation_sol.parquet");
  REQUIRE(table != nullptr);
  check_long_leaf_phase_column(tmpdir / "Generator" / "generation_sol.parquet");
  REQUIRE(table->num_columns() == 5);
  CHECK(table->schema()->field(0)->name() == "scenario");
  CHECK(table->schema()->field(1)->name() == "stage");
  CHECK(table->schema()->field(2)->name() == "block");
  CHECK(table->schema()->field(3)->name() == "uid");
  CHECK(table->schema()->field(4)->name() == "value");
  CHECK(table->schema()->field(0)->type()->id() == arrow::Type::INT32);
  CHECK(table->schema()->field(1)->type()->id() == arrow::Type::INT32);
  CHECK(table->schema()->field(2)->type()->id() == arrow::Type::INT32);
  CHECK(table->schema()->field(3)->type()->id() == arrow::Type::INT32);

  gtopt::test::remove_test_path(tmpdir);
}

TEST_CASE(
    "output long-form: uids and block uids above 65535 round-trip")  // NOLINT
{
  // Regression: the key columns were uint16, so element uid 101333 came
  // back as 35797 (mod 65536) and block uids of long hourly horizons
  // (8760 blocks/year) wrapped too.  Uids beyond 16 bits must survive.
  constexpr Uid big_gen_uid {101333};
  constexpr Uid big_block_uid {70000};
  constexpr Uid big_stage_uid {66000};
  constexpr Uid big_scenario_uid {65537};

  const Array<Bus> bus_array = {
      {.uid = Uid {1}, .name = "b1"},
  };
  const Array<Generator> generator_array = {
      {
          .uid = big_gen_uid,
          .name = "g_big",
          .bus = Uid {1},
          .gcost = 50.0,
          .capacity = 300.0,
      },
  };
  const Array<Demand> demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 100.0,
      },
  };
  const Simulation simulation = {
      .block_array =
          {
              {.uid = big_block_uid, .duration = 1.0},
          },
      .stage_array =
          {
              {.uid = big_stage_uid, .first_block = 0, .count_block = 1},
          },
      .scenario_array =
          {
              {.uid = big_scenario_uid},
          },
  };
  const System system = {
      .name = "LongFormBigUid",
      .bus_array = bus_array,
      .demand_array = demand_array,
      .generator_array = generator_array,
  };

  const auto tmpdir = gtopt::test::unique_test_path("gtopt_lf_big_uid");
  gtopt::test::remove_test_path(tmpdir);
  std::filesystem::create_directories(tmpdir);

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 10000.0;
  opts.output_directory = tmpdir.string();
  opts.output_format = DataFormat::parquet;
  opts.output_round_decimals = 5;

  const PlanningOptionsLP options(opts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  system_lp.write_out();

  const auto table =
      read_long_leaf(tmpdir / "Generator" / "generation_sol.parquet");
  REQUIRE(table != nullptr);
  REQUIRE(table->num_rows() == 1);
  REQUIRE(table->num_columns() == 5);
  for (int c = 0; c < 4; ++c) {
    REQUIRE(table->schema()->field(c)->type()->id() == arrow::Type::INT32);
  }
  const auto combined = table->CombineChunks().ValueOr(table);
  const auto col = [&](int c)
  {
    return std::static_pointer_cast<arrow::Int32Array>(
        combined->column(c)->chunk(0));
  };
  CHECK(col(0)->Value(0) == big_scenario_uid);
  CHECK(col(1)->Value(0) == big_stage_uid);
  CHECK(col(2)->Value(0) == big_block_uid);
  CHECK(col(3)->Value(0) == big_gen_uid);
  const auto val_col = std::static_pointer_cast<arrow::FloatArray>(
      combined->column(4)->chunk(0));
  CHECK(static_cast<double>(val_col->Value(0)) == doctest::Approx(100.0));

  gtopt::test::remove_test_path(tmpdir);
  // The CSV writer shares the int32 key table: no 16-bit wrap either.
  const auto csvdir = gtopt::test::unique_test_path("gtopt_lf_big_uid_csv");
  gtopt::test::remove_test_path(csvdir);
  std::filesystem::create_directories(csvdir);
  PlanningOptions csv_opts = opts;
  csv_opts.output_directory = csvdir.string();
  csv_opts.output_format = DataFormat::csv;
  csv_opts.output_compression = CompressionCodec::uncompressed;

  const PlanningOptionsLP csv_options(csv_opts);
  SimulationLP csv_simulation_lp(simulation, csv_options);
  SystemLP csv_system_lp(system, csv_simulation_lp);
  REQUIRE(csv_system_lp.linear_interface().resolve().has_value());
  csv_system_lp.write_out();

  const auto csv_file =
      gtopt::test::osp_csv_shard_file(csvdir / "Generator" / "generation_sol");
  REQUIRE(std::filesystem::exists(csv_file));
  std::ifstream in(csv_file);
  std::string header;
  std::string row;
  REQUIRE(std::getline(in, header));
  REQUIRE(std::getline(in, row));
  CHECK(header.find("uid") != std::string::npos);
  CHECK(row.starts_with("65537,66000,70000,101333,"));

  gtopt::test::remove_test_path(csvdir);
}

TEST_CASE("output long-form: value column is float32 when 1 <= d <= 7")
// NOLINT
{
  auto [system, simulation] = make_tiny_system();
  const auto tmpdir = gtopt::test::unique_test_path("gtopt_lf_f32");
  gtopt::test::remove_test_path(tmpdir);
  std::filesystem::create_directories(tmpdir);

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 10000.0;
  opts.output_directory = tmpdir.string();
  opts.output_format = DataFormat::parquet;
  opts.output_round_decimals = 5;  // float32 path

  const PlanningOptionsLP options(opts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  system_lp.write_out();

  const auto table =
      read_long_leaf(tmpdir / "Generator" / "generation_sol.parquet");
  REQUIRE(table != nullptr);
  CHECK(table->schema()->field(4)->name() == "value");
  CHECK(table->schema()->field(4)->type()->id() == arrow::Type::FLOAT);

  gtopt::test::remove_test_path(tmpdir);
}

TEST_CASE("output long-form: value column is float64 when d >= 8")  // NOLINT
{
  auto [system, simulation] = make_tiny_system();
  const auto tmpdir = gtopt::test::unique_test_path("gtopt_lf_f64");
  gtopt::test::remove_test_path(tmpdir);
  std::filesystem::create_directories(tmpdir);

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 10000.0;
  opts.output_directory = tmpdir.string();
  opts.output_format = DataFormat::parquet;
  opts.output_round_decimals = 8;  // double path

  const PlanningOptionsLP options(opts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  system_lp.write_out();

  const auto table =
      read_long_leaf(tmpdir / "Generator" / "generation_sol.parquet");
  REQUIRE(table != nullptr);
  CHECK(table->schema()->field(4)->name() == "value");
  CHECK(table->schema()->field(4)->type()->id() == arrow::Type::DOUBLE);

  gtopt::test::remove_test_path(tmpdir);
}

TEST_CASE(
    "output long-form: round-then-cast matches "
    "(float)round_to_digits(v, d) bitwise")  // NOLINT
{
  // The optimal dispatch on `make_tiny_system` is g1 covering the full
  // 100 MW demand at $50/MW (g2 is more expensive, stays at 0).  Round
  // the expected 100.0 to 5 decimals → 100.00000 → cast to float =
  // 100.0f.  Any non-zero g2 in the output means the LP solved
  // differently; we still assert the bits match the round-then-cast
  // prediction for whatever value is stored.
  auto [system, simulation] = make_tiny_system();
  const auto tmpdir = gtopt::test::unique_test_path("gtopt_lf_rtc");
  gtopt::test::remove_test_path(tmpdir);
  std::filesystem::create_directories(tmpdir);

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 10000.0;
  opts.output_directory = tmpdir.string();
  opts.output_format = DataFormat::parquet;
  opts.output_round_decimals = 5;

  const PlanningOptionsLP options(opts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  system_lp.write_out();

  const auto table =
      read_long_leaf(tmpdir / "Generator" / "generation_sol.parquet");
  REQUIRE(table != nullptr);
  REQUIRE(table->num_rows() > 0);

  // First row should be the g1 dispatch for block 1.  Read uid + value
  // and verify the round-then-cast invariant.
  const auto uid_col =
      std::static_pointer_cast<arrow::Int32Array>(table->column(3)->chunk(0));
  const auto val_col =
      std::static_pointer_cast<arrow::FloatArray>(table->column(4)->chunk(0));
  REQUIRE(uid_col != nullptr);
  REQUIRE(val_col != nullptr);
  for (int64_t i = 0; i < uid_col->length(); ++i) {
    const auto v_stored = val_col->Value(i);
    // The stored value must equal (float)round_to_digits(physical, 5)
    // for some `physical` — we cannot reconstruct `physical` here but
    // we can verify the value is exactly representable in float32 at
    // the 5-decimal grid: i.e. the bit pattern survives the round-
    // then-cast → round-then-cast cycle.
    const auto reapplied = static_cast<float>(
        std::round(static_cast<double>(v_stored) * 1e5) / 1e5);
    CHECK(reapplied == v_stored);
  }

  gtopt::test::remove_test_path(tmpdir);
}

TEST_CASE(  // NOLINT
    "output long-form: exact-zero rows follow output_dense_continuous")
{
  // g1 (cheap, capacity=300) carries the full 100 MW demand for both
  // blocks; g2 (expensive) stays at exactly 0: 0 rows by default, absent
  // with `output_dense_continuous = false`.
  auto [system, simulation] = make_tiny_system();
  OptBool dense;
  SUBCASE("default: dense") {}
  SUBCASE("false: sparse")
  {
    dense = false;
  }
  const auto tmpdir = gtopt::test::unique_test_path("gtopt_lf_drop");
  gtopt::test::remove_test_path(tmpdir);
  std::filesystem::create_directories(tmpdir);

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 10000.0;
  opts.output_directory = tmpdir.string();
  opts.output_format = DataFormat::parquet;
  opts.output_round_decimals = 5;
  opts.output_dense_continuous = dense;

  const PlanningOptionsLP options(opts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  system_lp.write_out();

  const auto table =
      read_long_leaf(tmpdir / "Generator" / "generation_sol.parquet");
  REQUIRE(table != nullptr);

  // Walk every row, collect the distinct uids present.
  std::set<int32_t> uids_present;
  const auto uid_col =
      std::static_pointer_cast<arrow::Int32Array>(table->column(3)->chunk(0));
  REQUIRE(uid_col != nullptr);
  for (int64_t i = 0; i < uid_col->length(); ++i) {
    uids_present.insert(uid_col->Value(i));
  }
  CHECK(uids_present.contains(int32_t {1}));
  CHECK(uids_present.contains(int32_t {2}) == dense.value_or(true));

  gtopt::test::remove_test_path(tmpdir);
}

TEST_CASE("LpReplayBuffer::clear() empties every container")  // NOLINT
{
  LpReplayBuffer buf;

  // Populate every container so we can verify clear() drops them all.
  buf.record_dynamic_col_if_tracked(SparseCol {.lowb = 0.0, .uppb = 1.0});
  buf.record_dynamic_row_if_tracked(SparseRow {.lowb = 0.0, .uppb = 1.0});
  buf.record_cut_row_if_tracked(SparseRow {.lowb = 0.0, .uppb = 1.0});
  buf.set_pending_col_lower(ColIndex {0}, 0.0, 1.0);
  buf.set_pending_col_upper(ColIndex {0}, 0.0, 1.0);
  buf.set_pending_coeff(RowIndex {0}, ColIndex {0}, 1.0);
  buf.set_pending_rhs(RowIndex {0}, 1.0);

  REQUIRE(buf.dynamic_cols_size() == 1);
  REQUIRE(buf.dynamic_rows_size() == 1);
  REQUIRE(buf.active_cuts_size() == 1);
  REQUIRE(buf.pending_col_bounds_size() == 1);
  REQUIRE(buf.pending_coeffs_size() == 1);
  REQUIRE(buf.pending_rhs_size() == 1);

  buf.clear();

  CHECK(buf.dynamic_cols_size() == 0);
  CHECK(buf.dynamic_rows_size() == 0);
  CHECK(buf.active_cuts_size() == 0);
  CHECK(buf.pending_col_bounds_size() == 0);
  CHECK(buf.pending_coeffs_size() == 0);
  CHECK(buf.pending_rhs_size() == 0);

  // Idempotent.
  buf.clear();
  CHECK(buf.dynamic_cols_size() == 0);
}

TEST_CASE("SystemLP::total_write_ms / total_write_cells accumulate")  // NOLINT
{
  // The counters are process-wide atomics; we can't reset them between
  // tests.  Snapshot before/after the write_out call and verify the
  // delta is positive.
  const auto cells_before = SystemLP::total_write_cells();
  const auto ms_before = SystemLP::total_write_ms();

  auto [system, simulation] = make_tiny_system();
  const auto tmpdir = gtopt::test::unique_test_path("gtopt_lf_cum");
  gtopt::test::remove_test_path(tmpdir);
  std::filesystem::create_directories(tmpdir);

  PlanningOptions opts;
  opts.output_directory = tmpdir.string();
  opts.output_format = DataFormat::parquet;

  const PlanningOptionsLP options(opts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  system_lp.write_out();

  CHECK(SystemLP::total_write_cells() > cells_before);
  CHECK(SystemLP::total_write_ms() >= ms_before);

  gtopt::test::remove_test_path(tmpdir);
}

TEST_CASE("output long-form: dual files keep zero cells")  // NOLINT
{
  // Bus b2 is an island served by a free generator with spare capacity,
  // so its balance dual is exactly 0 in both blocks.  Primal files stay
  // sparse, but `balance_dual` must carry all 2 buses × 2 blocks cells.
  auto [system, simulation] = make_tiny_system();
  system.bus_array.push_back({
      .uid = Uid {2},
      .name = "b2",
  });
  system.generator_array.push_back({
      .uid = Uid {3},
      .name = "g_free",
      .bus = Uid {2},
      .gcost = 0.0,
      .capacity = 100.0,
  });
  system.demand_array.push_back({
      .uid = Uid {2},
      .name = "d2",
      .bus = Uid {2},
      .capacity = 50.0,
  });
  const auto tmpdir = gtopt::test::unique_test_path("gtopt_lf_dual");
  gtopt::test::remove_test_path(tmpdir);
  std::filesystem::create_directories(tmpdir);

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 10000.0;
  opts.model_options.use_kirchhoff = false;
  opts.output_directory = tmpdir.string();
  opts.output_format = DataFormat::parquet;
  opts.output_round_decimals = 10;  // float64 value column
  opts.output_dense_continuous = false;

  const PlanningOptionsLP options(opts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  system_lp.write_out();

  const auto duals = read_long_leaf(tmpdir / "Bus" / "balance_dual.parquet");
  REQUIRE(duals != nullptr);
  CHECK(duals->num_rows() == 4);
  const auto uid_col =
      std::static_pointer_cast<arrow::Int32Array>(duals->column(3)->chunk(0));
  const auto val_col =
      std::static_pointer_cast<arrow::DoubleArray>(duals->column(4)->chunk(0));
  REQUIRE(uid_col != nullptr);
  REQUIRE(val_col != nullptr);
  int zero_rows = 0;
  for (int64_t i = 0; i < uid_col->length(); ++i) {
    if (uid_col->Value(i) == 2) {
      CHECK(val_col->Value(i) == doctest::Approx(0.0));
      ++zero_rows;
    } else {
      CHECK(val_col->Value(i) > 0.0);
    }
  }
  CHECK(zero_rows == 2);

  // Dense dual files go through the same writer as `_sol` / `_cost`:
  // every column chunk carries the `output_compression` codec (unset →
  // `PlanningOptionsLP::default_output_compression`, zstd).
  const auto dual_leaf =
      gtopt::test::osp_parquet_leaf(tmpdir / "Bus" / "balance_dual.parquet");
  REQUIRE(std::filesystem::exists(dual_leaf));
  const auto reader = parquet::ParquetFileReader::OpenFile(dual_leaf.string());
  const auto meta = reader->metadata();
  REQUIRE(meta->num_row_groups() > 0);
  const auto rg = meta->RowGroup(0);
  for (int c = 0; c < rg->num_columns(); ++c) {
    CHECK(rg->ColumnChunk(c)->compression() == parquet::Compression::ZSTD);
  }

  // Duals are dense whatever `output_dense_continuous` says; the `_sol`
  // files are sparse here: g2 (uid 2, never dispatched) is absent.
  const auto gen =
      read_long_leaf(tmpdir / "Generator" / "generation_sol.parquet");
  REQUIRE(gen != nullptr);
  const auto gen_uid =
      std::static_pointer_cast<arrow::Int32Array>(gen->column(3)->chunk(0));
  REQUIRE(gen_uid != nullptr);
  for (int64_t i = 0; i < gen_uid->length(); ++i) {
    CHECK(gen_uid->Value(i) != 2);
  }

  gtopt::test::remove_test_path(tmpdir);
}
