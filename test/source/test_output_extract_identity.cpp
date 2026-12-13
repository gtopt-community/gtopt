// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_output_extract_identity.cpp
 * @brief     The written long tables equal a reference built from the
 *            collected field streams, in both output partitions
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Pins the solution output path (collect -> long table -> Parquet) after
 * the copy / allocation trim of the writer (zero-copy Arrow buffers,
 * exact-size columns, cached schemas, uid resolved at collection instead
 * of a per-field `uid:<n>` label parsed back):
 *
 *  - for every `(class, field, kind)` stream of a solved cell, the file
 *    holds exactly the rows of an independent reference writer (the
 *    pre-change algorithm: zero rows dropped except duals / dense integer
 *    streams -- exact zeros and values stored as 0 after rounding
 *    (`output_drop_rounded_zeros`, default true) --, rows in (uid,
 *    scenario, stage, block) insertion order,
 *    values rounded on the decimal grid, float32 for 1..7 decimals);
 *  - schema identical: names, int32 keys, float32 / float64 value, plus
 *    the trailing int32 `phase` column under `per_scene` only;
 *  - `per_phase` and `per_scene` files hold the same rows;
 *  - the uid column: the element uid under `use_uid_fname` (default),
 *    -1 otherwise, except for an element literally named `uid` (whose
 *    label `uid:<n>` the former parse accepted).
 */

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/output_context.hpp>
#include <gtopt/output_scene_sink.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <parquet/arrow/reader.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

/// One row of a long table.
using OeiRow = std::tuple<int32_t, int32_t, int32_t, int32_t, double>;

struct OeiStream
{
  std::string cname;
  std::string stem;  ///< `<field>_<kind>`
  std::vector<OeiRow> rows;
};

auto oei_system(bool with_uid_named) -> System
{
  // g_big (uid 101333, > 16 bits) is the expensive unit: it stays at 0
  // in some blocks, so zero-dropping and dense duals are both exercised.
  return System {
      .name = "OutputExtractIdentity",
      .bus_array = {{.uid = Uid {1}, .name = "b1"}},
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .capacity = 250.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {7},
                  .name = with_uid_named ? "uid" : "g_cheap",
                  .bus = Uid {1},
                  .gcost = 12.345678901,
                  .capacity = 200.0,
              },
              {
                  .uid = Uid {101333},
                  .name = "g_big",
                  .bus = Uid {1},
                  .gcost = 87.6543210987,
                  .capacity = 300.0,
              },
          },
  };
}

auto oei_simulation() -> Simulation
{
  return Simulation {
      .block_array =
          {
              {.uid = Uid {1}, .duration = 1.0},
              {.uid = Uid {2}, .duration = 2.5},
              {.uid = Uid {3}, .duration = 3.0},
              {.uid = Uid {4}, .duration = 1.5},
          },
      .stage_array =
          {
              {.uid = Uid {1}, .first_block = 0, .count_block = 2},
              {.uid = Uid {2}, .first_block = 2, .count_block = 2},
          },
      .scenario_array =
          {
              {.uid = Uid {3}, .probability_factor = 0.25},
              {.uid = Uid {5}, .probability_factor = 0.75},
          },
  };
}

/// The pre-change rounding of the writer (`round_to_digits`).
auto oei_round(double v, int digits) -> double
{
  if (digits <= 0) {
    return v;
  }
  const double scale = std::pow(10.0, digits < 15 ? digits : 15);
  return std::round(v * scale) / scale;
}

/// Reference writer: the long rows of every stream of @p oc.
auto oei_reference(const OutputContext& oc, int round_digits)
    -> std::vector<OeiStream>
{
  const bool f32 = round_digits >= 1 && round_digits <= 7;
  std::vector<OeiStream> out;
  for (const auto& [key, fields] : oc.fields()) {
    OeiStream s {
        .cname = std::string {key[0]},
        .stem = std::string {key[1]} + "_" + std::string {key[2]},
        .rows = {},
    };
    const bool keep_zeros = key[2] == "dual";
    for (const auto& f : fields) {
      if (f.entries.empty() || f.prelude == nullptr) {
        continue;
      }
      const auto& p = *f.prelude;
      for (const auto& [slot, sample] : f.entries) {
        if (slot >= p.stage_uids.size()) {
          continue;
        }
        const double r = oei_round(sample, round_digits);
        const double stored =
            f32 ? static_cast<double>(static_cast<float>(r)) : r;
        // Sparse streams drop exact zeros and (`output_drop_rounded_zeros`,
        // default true) values STORED as 0.
        if ((sample == 0.0 || stored == 0.0) && !keep_zeros && !f.dense) {
          continue;
        }
        s.rows.emplace_back(p.scenario_uids.empty() ? 0 : p.scenario_uids[slot],
                            p.stage_uids[slot],
                            p.block_uids.empty() ? 0 : p.block_uids[slot],
                            f.uid,
                            stored);
      }
    }
    out.push_back(std::move(s));
  }
  return out;
}

auto oei_read(const fs::path& file) -> std::shared_ptr<arrow::Table>
{
  auto in = arrow::io::ReadableFile::Open(file.string());
  REQUIRE(in.ok());
  auto reader = parquet::arrow::OpenFile(*in, arrow::default_memory_pool());
  REQUIRE(reader.ok());
  auto table = (*reader)->ReadTable();
  REQUIRE(table.ok());
  auto combined = (*table)->CombineChunks();
  REQUIRE(combined.ok());
  return *combined;
}

auto oei_int(const arrow::Table& t, int c, int64_t i) -> int32_t
{
  return std::static_pointer_cast<arrow::Int32Array>(t.column(c)->chunk(0))
      ->Value(i);
}

auto oei_value(const arrow::Table& t, int64_t i) -> double
{
  const auto& chunk = t.column(4)->chunk(0);
  if (chunk->type_id() == arrow::Type::FLOAT) {
    return static_cast<double>(
        std::static_pointer_cast<arrow::FloatArray>(chunk)->Value(i));
  }
  return std::static_pointer_cast<arrow::DoubleArray>(chunk)->Value(i);
}

/// Check @p table against @p ref: schema, then every row.
void oei_check_table(const arrow::Table& table,
                     const OeiStream& ref,
                     int round_digits,
                     std::optional<int32_t> phase)
{
  const bool f32 = round_digits >= 1 && round_digits <= 7;
  const auto& schema = *table.schema();
  REQUIRE(schema.num_fields() == (phase ? 6 : 5));
  const std::vector<std::string> names {
      "scenario", "stage", "block", "uid", "value"};
  for (int c = 0; c < 5; ++c) {
    CHECK(schema.field(c)->name() == names[static_cast<std::size_t>(c)]);
  }
  for (int c = 0; c < 4; ++c) {
    CHECK(schema.field(c)->type()->id() == arrow::Type::INT32);
  }
  CHECK(schema.field(4)->type()->id()
        == (f32 ? arrow::Type::FLOAT : arrow::Type::DOUBLE));
  if (phase) {
    CHECK(schema.field(5)->name() == "phase");
    CHECK(schema.field(5)->type()->id() == arrow::Type::INT32);
  }

  REQUIRE(table.num_rows() == static_cast<int64_t>(ref.rows.size()));
  for (int64_t i = 0; i < table.num_rows(); ++i) {
    const auto& [sc, st, bl, uid, v] = ref.rows[static_cast<std::size_t>(i)];
    CAPTURE(i);
    CHECK(oei_int(table, 0, i) == sc);
    CHECK(oei_int(table, 1, i) == st);
    CHECK(oei_int(table, 2, i) == bl);
    CHECK(oei_int(table, 3, i) == uid);
    CHECK(oei_value(table, i) == doctest::Approx(v).epsilon(1e-12));
    if (phase) {
      CHECK(oei_int(table, 5, i) == *phase);
    }
  }
}

/// Solve the cell, collect every element's output, write it in
/// @p partition and compare each file with the reference rows.
/// Returns (stream rel path -> rows) for cross-layout comparison.
auto oei_run(OutputPartition partition,
             int round_digits,
             bool use_uid_fname = true,
             bool with_uid_named = false) -> std::map<std::string, std::size_t>
{
  const auto dir = gtopt::test::unique_test_dir("out_extract_identity");
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 1000.0;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.use_single_bus = true;
  popts.output_directory = dir.string();
  popts.output_format = DataFormat::parquet;
  popts.output_round_decimals = round_digits;
  popts.output_partition = partition;
  popts.use_uid_fname = use_uid_fname;
  const PlanningOptionsLP options(popts);
  const auto simulation = oei_simulation();
  SimulationLP simulation_lp(simulation, options);
  const auto system = oei_system(with_uid_named);
  SystemLP system_lp(system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());

  OutputContext oc(system_lp.system_context(),
                   system_lp.linear_interface(),
                   system_lp.scene().uid(),
                   system_lp.phase().uid(),
                   system_lp.phase().is_continuous());
  visit_elements(system_lp.collections(),
                 [&oc](const auto& e)
                 {
                   using T = std::decay_t<decltype(e)>;
                   if constexpr (HasAddToOutput<T>) {
                     return e.add_to_output(oc);
                   } else {
                     return true;
                   }
                 });
  const auto ref = oei_reference(oc, round_digits);
  REQUIRE_FALSE(ref.empty());

  const auto scene = Uid {system_lp.scene().uid()};
  const auto phase = Uid {system_lp.phase().uid()};
  const bool per_scene = partition == OutputPartition::per_scene;
  if (per_scene) {
    OutputSceneSink sink("parquet", "zstd", {phase});
    sink.begin_cell(scene, phase);
    oc.write(&sink);
    sink.cell_done(scene, phase);
    sink.finish();
  } else {
    oc.write();
  }

  std::map<std::string, std::size_t> counts;
  for (const auto& s : ref) {
    CAPTURE(s.cname);
    CAPTURE(s.stem);
    auto leaf =
        dir / s.cname / (s.stem + ".parquet") / std::format("scene={}", scene);
    if (!per_scene) {
      leaf /= std::format("phase={}", phase);
    }
    leaf /= "part.parquet";
    REQUIRE(fs::exists(leaf));
    const auto table = oei_read(leaf);
    oei_check_table(*table,
                    s,
                    round_digits,
                    per_scene ? std::optional<int32_t> {phase} : std::nullopt);
    counts[s.cname + "/" + s.stem] = s.rows.size();
  }

  // The uid column of the dispatch stream.
  const auto gen = std::ranges::find_if(
      ref,
      [](const OeiStream& s)
      { return s.cname == "Generator" && s.stem == "generation_sol"; });
  REQUIRE(gen != ref.end());
  std::set<int32_t> uids;
  for (const auto& r : gen->rows) {
    uids.insert(std::get<3>(r));
  }
  if (use_uid_fname) {
    CHECK(uids == std::set<int32_t> {7, 101333});
  } else if (with_uid_named) {
    CHECK(uids == std::set<int32_t> {-1, 7});
  } else {
    CHECK(uids == std::set<int32_t> {-1});
  }

  fs::remove_all(dir);
  return counts;
}

}  // namespace

TEST_CASE("output extract: per_phase files equal the reference rows")  // NOLINT
{
  for (const int d : {0, 3, 7, 9}) {
    CAPTURE(d);
    (void)oei_run(OutputPartition::per_phase, d);
  }
}

TEST_CASE("output extract: per_scene files equal the reference rows")  // NOLINT
{
  for (const int d : {0, 3, 7, 9}) {
    CAPTURE(d);
    (void)oei_run(OutputPartition::per_scene, d);
  }
}

TEST_CASE(
    "output extract: per_scene and per_phase hold the same rows")  // NOLINT
{
  for (const int d : {0, 5}) {
    CAPTURE(d);
    const auto phase_rows = oei_run(OutputPartition::per_phase, d);
    const auto scene_rows = oei_run(OutputPartition::per_scene, d);
    CHECK(phase_rows == scene_rows);
    // Zero dropping happened (g_big idles) and duals kept their zeros.
    CHECK(phase_rows.contains("Generator/generation_sol"));
    CHECK(phase_rows.contains("Bus/balance_dual"));
  }
}

TEST_CASE("output extract: uid column without use_uid_fname")  // NOLINT
{
  // Labels `<name>:<uid>` carry no `uid:<n>` suffix: uid -1 ...
  (void)oei_run(OutputPartition::per_phase, 0, /*use_uid_fname=*/false);
  // ... except an element literally named `uid` (label `uid:7`).
  (void)oei_run(OutputPartition::per_phase,
                0,
                /*use_uid_fname=*/false,
                /*with_uid_named=*/true);
}

namespace
{

/// Solve the cell and `write_out()` it per_phase; @p drop: drop the
/// disposable collections after the build, so `write_out` rebuilds them
/// with the throw-away flatten (no duplicate-label check).
auto oei_write_cell(bool drop) -> fs::path
{
  const auto dir = gtopt::test::unique_test_dir("out_extract_rebuild");
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 1000.0;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.use_single_bus = true;
  popts.output_directory = dir.string();
  popts.output_format = DataFormat::parquet;
  popts.output_partition = OutputPartition::per_phase;
  const PlanningOptionsLP options(popts);
  const auto simulation = oei_simulation();
  SimulationLP simulation_lp(simulation, options);
  LpMatrixOptions flat_opts;
  flat_opts.drop_disposable_collections = drop;
  // Named: `SystemLP` keeps a reference to the `System`, and the
  // write-out rebuild re-reads it (a temporary would dangle there).
  const auto system = oei_system(/*with_uid_named=*/false);
  SystemLP system_lp(system, simulation_lp, flat_opts);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  system_lp.write_out();
  return dir;
}

}  // namespace

TEST_CASE(
    "output extract: rebuilt collections write the same tables")  // NOLINT
{
  const auto kept = oei_write_cell(/*drop=*/false);
  const auto rebuilt = oei_write_cell(/*drop=*/true);
  std::size_t files = 0;
  for (const auto& e : fs::recursive_directory_iterator(kept)) {
    if (!e.is_regular_file() || e.path().extension() != ".parquet") {
      continue;
    }
    const auto rel = fs::relative(e.path(), kept);
    CAPTURE(rel.string());
    REQUIRE(fs::exists(rebuilt / rel));
    CHECK(oei_read(e.path())->Equals(*oei_read(rebuilt / rel)));
    ++files;
  }
  CHECK(files > 3);
  fs::remove_all(kept);
  fs::remove_all(rebuilt);
}
