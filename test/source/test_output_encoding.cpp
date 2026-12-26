// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_output_encoding.cpp
 * @brief     Round-trip tests of the result-stream encoding options
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `output_row_group_rows`, `output_key_encoding`, `output_value_encoding`,
 * `output_compression_level`, `output_drop_rounded_zeros`,
 * `output_precision` / `output_mantissa_bits` and `output_write_empty`:
 * schema, rows and values of the written files, the Parquet metadata the
 * readers prune on, and the option defaults / JSON round trip.
 */

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/output_encoding.hpp>
#include <gtopt/output_scene_sink.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <parquet/arrow/reader.h>
#include <parquet/file_reader.h>
#include <parquet/metadata.h>
#include <parquet/statistics.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

/// A per_scene cell table: @p rows rows of phase @p phase, uid cycling
/// over 1..3, value = 10 * phase + row.
auto oenc_cell_table(Uid phase, int rows) -> ArrowTable
{
  arrow::Int32Builder scen;
  arrow::Int32Builder stage;
  arrow::Int32Builder block;
  arrow::Int32Builder uid;
  arrow::FloatBuilder value;
  arrow::Int32Builder ph;
  for (int r = 0; r < rows; ++r) {
    REQUIRE(scen.Append(1).ok());
    REQUIRE(stage.Append(phase).ok());
    REQUIRE(block.Append(r).ok());
    REQUIRE(uid.Append(1 + (r % 3)).ok());
    REQUIRE(value.Append(static_cast<float>((phase * 10) + r)).ok());
    REQUIRE(ph.Append(phase).ok());
  }
  auto schema = arrow::schema({
      arrow::field("scenario", arrow::int32()),
      arrow::field("stage", arrow::int32()),
      arrow::field("block", arrow::int32()),
      arrow::field("uid", arrow::int32()),
      arrow::field("value", arrow::float32()),
      arrow::field("phase", arrow::int32()),
  });
  return arrow::Table::Make(schema,
                            {
                                *scen.Finish(),
                                *stage.Finish(),
                                *block.Finish(),
                                *uid.Finish(),
                                *value.Finish(),
                                *ph.Finish(),
                            });
}

auto oenc_stem(const fs::path& root, std::string_view stream) -> fs::path
{
  return root / "Generator" / std::format("{}.parquet", stream) / "scene=1"
      / "part";
}

auto oenc_open(const fs::path& file)
    -> std::unique_ptr<parquet::ParquetFileReader>
{
  return parquet::ParquetFileReader::OpenFile(file.string());
}

auto oenc_read(const fs::path& file) -> std::shared_ptr<arrow::Table>
{
  auto input = arrow::io::ReadableFile::Open(file.string());
  REQUIRE(input.ok());
  auto reader = parquet::arrow::OpenFile(*input, arrow::default_memory_pool());
  REQUIRE(reader.ok());
  std::shared_ptr<arrow::Table> table;
  REQUIRE((*reader)->ReadTable(&table).ok());
  return table;
}

/// Feed @p rows_per_phase rows for every phase of @p phases (scene 1,
/// stream `generation_sol`) into @p sink, in order, each cell done.
void oenc_feed(OutputSceneSink& sink,
               const fs::path& root,
               const std::vector<Uid>& phases,
               const std::vector<int>& rows_per_phase)
{
  for (std::size_t i = 0; i < phases.size(); ++i) {
    std::vector<OutputShard> shards;
    shards.push_back({
        .stem = oenc_stem(root, "generation_sol"),
        .table = oenc_cell_table(phases[i], rows_per_phase[i]),
    });
    sink.add(1, phases[i], std::move(shards));
    sink.cell_done(1, phases[i]);
  }
}

/// Min / max of int32 column @p col in row group @p rg (statistics).
auto oenc_int_stats(parquet::ParquetFileReader& reader, int rg, int col)
    -> std::pair<std::int32_t, std::int32_t>
{
  const auto md = reader.metadata()->RowGroup(rg)->ColumnChunk(col);
  REQUIRE(md->is_stats_set());
  const auto stats =
      std::static_pointer_cast<parquet::Int32Statistics>(md->statistics());
  REQUIRE(stats->HasMinMax());
  return {stats->min(), stats->max()};
}

/// A per_phase-shaped table (no `phase` column) of @p rows rows with a
/// slowly varying float32 value: compressible, so codec levels differ.
auto oenc_big_table(int rows) -> ArrowTable
{
  arrow::Int32Builder scen;
  arrow::Int32Builder stage;
  arrow::Int32Builder block;
  arrow::Int32Builder uid;
  arrow::FloatBuilder value;
  for (int r = 0; r < rows; ++r) {
    REQUIRE(scen.Append(1).ok());
    REQUIRE(stage.Append(1 + (r / 1000)).ok());
    REQUIRE(block.Append(r % 50).ok());
    REQUIRE(uid.Append(1 + (r / 50)).ok());
    REQUIRE(value.Append(static_cast<float>((r % 97) * 1.25)).ok());
  }
  auto schema = arrow::schema({
      arrow::field("scenario", arrow::int32()),
      arrow::field("stage", arrow::int32()),
      arrow::field("block", arrow::int32()),
      arrow::field("uid", arrow::int32()),
      arrow::field("value", arrow::float32()),
  });
  return arrow::Table::Make(schema,
                            {
                                *scen.Finish(),
                                *stage.Finish(),
                                *block.Finish(),
                                *uid.Finish(),
                                *value.Finish(),
                            });
}

/// True when column @p col of row group @p rg uses encoding @p enc.
auto oenc_has_encoding(parquet::ParquetFileReader& reader,
                       int rg,
                       int col,
                       parquet::Encoding::type enc) -> bool
{
  const auto encs =
      reader.metadata()->RowGroup(rg)->ColumnChunk(col)->encodings();
  return std::ranges::find(encs, enc) != encs.end();
}

auto oenc_has_dictionary(parquet::ParquetFileReader& reader, int rg, int col)
    -> bool
{
  return reader.metadata()
      ->RowGroup(rg)
      ->ColumnChunk(col)
      ->has_dictionary_page();
}

constexpr int oenc_uid_col = 3;
constexpr int oenc_value_col = 4;
constexpr int oenc_phase_col = 5;
constexpr int oenc_stage_col = 1;

}  // namespace

TEST_CASE("output_row_group_rows: row groups hold whole phases")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("oenc_rowgroups");
  const std::vector<Uid> phases {1, 2, 3, 4};
  OutputSceneSinkStats st;
  {
    OutputSceneSink sink("parquet",
                         "zstd",
                         phases,
                         {},
                         /*hold=*/false,
                         OutputEncoding {.row_group_rows = 10});
    oenc_feed(sink, root, phases, {6, 6, 6, 6});
    sink.finish();
    st = sink.stats();
  }
  CHECK(st.files == 1);
  CHECK(st.row_groups == 4);  // phase tables
  CHECK(st.file_row_groups == 2);
  // A full row group stays buffered until the next phase closes it.
  CHECK(st.max_row_group_buffer_rows == 12);
  CHECK(st.max_row_group_buffer_bytes > 0);

  const fs::path file {oenc_stem(root, "generation_sol").string() + ".parquet"};
  REQUIRE(fs::exists(file));
  auto reader = oenc_open(file);
  REQUIRE(reader->metadata()->num_row_groups() == 2);
  CHECK(reader->metadata()->RowGroup(0)->num_rows() == 12);
  CHECK(reader->metadata()->RowGroup(1)->num_rows() == 12);
  // phase / stage statistics still bound each row group (row-group
  // pruning of a `phase == 3` filter skips the first one).
  CHECK(oenc_int_stats(*reader, 0, oenc_phase_col)
        == std::pair<std::int32_t, std::int32_t> {1, 2});
  CHECK(oenc_int_stats(*reader, 1, oenc_phase_col)
        == std::pair<std::int32_t, std::int32_t> {3, 4});
  CHECK(oenc_int_stats(*reader, 1, oenc_stage_col)
        == std::pair<std::int32_t, std::int32_t> {3, 4});

  // Same rows and values as written, in phase order.
  const auto table = oenc_read(file);
  CHECK(table->num_rows() == 24);
  const auto value = std::static_pointer_cast<arrow::FloatArray>(
      table->GetColumnByName("value")->chunk(0));
  const auto phase = std::static_pointer_cast<arrow::Int32Array>(
      table->GetColumnByName("phase")->chunk(0));
  for (std::int64_t i = 0; i < table->num_rows(); ++i) {
    const std::int64_t ph = phase->Value(i);
    CHECK(ph == 1 + (i / 6));
    CHECK(value->Value(i)
          == doctest::Approx(static_cast<double>((ph * 10) + (i % 6))));
  }
  fs::remove_all(root);
}

TEST_CASE("output_row_group_rows: 0 keeps one row group per phase")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("oenc_rowgroups_legacy");
  const std::vector<Uid> phases {1, 2, 3};
  OutputSceneSinkStats st;
  {
    OutputSceneSink sink("parquet",
                         "zstd",
                         phases,
                         {},
                         /*hold=*/false,
                         OutputEncoding {.row_group_rows = 0});
    oenc_feed(sink, root, phases, {5, 0, 4});
    sink.finish();
    st = sink.stats();
  }
  CHECK(st.row_groups == 2);
  CHECK(st.file_row_groups == 2);
  CHECK(st.max_row_group_buffer_rows == 0);
  auto reader = oenc_open(
      fs::path {oenc_stem(root, "generation_sol").string() + ".parquet"});
  REQUIRE(reader->metadata()->num_row_groups() == 2);
  CHECK(oenc_int_stats(*reader, 0, oenc_phase_col)
        == std::pair<std::int32_t, std::int32_t> {1, 1});
  CHECK(oenc_int_stats(*reader, 1, oenc_phase_col)
        == std::pair<std::int32_t, std::int32_t> {3, 3});
  fs::remove_all(root);
}

TEST_CASE("output_row_group_rows: a phase is never split")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("oenc_rowgroups_big");
  const std::vector<Uid> phases {1, 2};
  {
    OutputSceneSink sink("parquet",
                         "zstd",
                         phases,
                         {},
                         /*hold=*/false,
                         OutputEncoding {.row_group_rows = 3});
    oenc_feed(sink, root, phases, {7, 2});
  }
  auto reader = oenc_open(
      fs::path {oenc_stem(root, "generation_sol").string() + ".parquet"});
  REQUIRE(reader->metadata()->num_row_groups() == 2);
  CHECK(reader->metadata()->RowGroup(0)->num_rows() == 7);
  CHECK(reader->metadata()->RowGroup(1)->num_rows() == 2);
  fs::remove_all(root);
}

TEST_CASE("output_row_group_rows option: default, opt-out, JSON")  // NOLINT
{
  SUBCASE("default 65536")
  {
    const PlanningOptionsLP lp {};
    CHECK(lp.output_row_group_rows()
          == PlanningOptionsLP::default_output_row_group_rows);
    CHECK(lp.output_encoding().row_group_rows == 65'536);
  }
  SUBCASE("0 and negative = one row group per phase")
  {
    PlanningOptions opts;
    opts.output_row_group_rows = 0;
    CHECK(PlanningOptionsLP {opts}.output_row_group_rows() == 0);
    opts.output_row_group_rows = -5;
    CHECK(PlanningOptionsLP {opts}.output_encoding().row_group_rows == 0);
  }
  SUBCASE("JSON round trip")
  {
    const auto opts = daw::json::from_json<PlanningOptions>(
        R"({"output_row_group_rows": 1000})");
    CHECK(opts.output_row_group_rows.value_or(-1) == 1000);
    const auto back =
        daw::json::from_json<PlanningOptions>(daw::json::to_json(opts));
    CHECK(back.output_row_group_rows.value_or(-1) == 1000);
  }
}

TEST_CASE("output_key_encoding: delta keys, same rows")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("oenc_keys");
  const std::vector<Uid> phases {1, 2};
  for (const auto key :
       {OutputKeyEncoding::delta, OutputKeyEncoding::dictionary})
  {
    CAPTURE(static_cast<int>(key));
    fs::remove_all(root);
    {
      OutputSceneSink sink("parquet",
                           "zstd",
                           phases,
                           {},
                           /*hold=*/false,
                           OutputEncoding {
                               .row_group_rows = 1000,
                               .key_encoding = key,
                           });
      oenc_feed(sink, root, phases, {9, 4});
    }
    const fs::path file {oenc_stem(root, "generation_sol").string()
                         + ".parquet"};
    auto reader = oenc_open(file);
    REQUIRE(reader->metadata()->num_row_groups() == 1);
    for (const int col : {0, 1, 2, oenc_uid_col, oenc_phase_col}) {
      CAPTURE(col);
      const bool delta = key == OutputKeyEncoding::delta;
      CHECK(oenc_has_encoding(
                *reader, 0, col, parquet::Encoding::DELTA_BINARY_PACKED)
            == delta);
      CHECK(oenc_has_dictionary(*reader, 0, col) == !delta);
    }
    // statistics survive the encoding (row-group pruning)
    CHECK(oenc_int_stats(*reader, 0, oenc_phase_col)
          == std::pair<std::int32_t, std::int32_t> {1, 2});
    const auto table = oenc_read(file);
    REQUIRE(table->num_rows() == 13);
    const auto uid = std::static_pointer_cast<arrow::Int32Array>(
        table->GetColumnByName("uid")->chunk(0));
    const auto block = std::static_pointer_cast<arrow::Int32Array>(
        table->GetColumnByName("block")->chunk(0));
    for (std::int64_t i = 0; i < table->num_rows(); ++i) {
      const auto r = i < 9 ? i : i - 9;
      CHECK(block->Value(i) == r);
      CHECK(uid->Value(i) == 1 + (r % 3));
    }
  }
  fs::remove_all(root);
}

TEST_CASE("output_key_encoding: per_phase files too")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("oenc_keys_per_phase");
  const auto stem = root / "Generator" / "generation_sol.parquet" / "scene=1"
      / "phase=1" / "part";
  // A per_phase table has no `phase` column.
  const auto full = oenc_cell_table(1, 5);
  const auto table = *full->RemoveColumn(oenc_phase_col);
  REQUIRE(write_output_table("parquet",
                             stem,
                             table,
                             "zstd",
                             /*confidential=*/false,
                             OutputEncoding {
                                 .key_encoding = OutputKeyEncoding::delta,
                             })
              .ok());
  const fs::path file {stem.string() + ".parquet"};
  auto reader = oenc_open(file);
  CHECK(oenc_has_encoding(
      *reader, 0, oenc_uid_col, parquet::Encoding::DELTA_BINARY_PACKED));
  CHECK_FALSE(oenc_has_dictionary(*reader, 0, oenc_uid_col));
  CHECK(oenc_read(file)->num_rows() == 5);
  fs::remove_all(root);
}

TEST_CASE("output_key_encoding option: default delta, JSON")  // NOLINT
{
  CHECK(PlanningOptionsLP {}.output_key_encoding() == OutputKeyEncoding::delta);
  CHECK(PlanningOptionsLP {}.output_encoding().key_encoding
        == OutputKeyEncoding::delta);
  const auto opts = daw::json::from_json<PlanningOptions>(
      R"({"output_key_encoding": "dictionary"})");
  CHECK(opts.output_key_encoding == OutputKeyEncoding::dictionary);
  const auto back =
      daw::json::from_json<PlanningOptions>(daw::json::to_json(opts));
  CHECK(back.output_key_encoding == OutputKeyEncoding::dictionary);
  CHECK_THROWS(std::ignore = daw::json::from_json<PlanningOptions>(
                   R"({"output_key_encoding": "rle"})"));
}

TEST_CASE("output_value_encoding: auto = plain for float32")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("oenc_values");
  const std::vector<Uid> phases {1};
  struct Case
  {
    OutputValueEncoding value;
    parquet::Encoding::type expected;
  };
  for (const auto& c :
       {
           Case {
               .value = OutputValueEncoding::auto_select,
               .expected = parquet::Encoding::PLAIN,
           },
           Case {
               .value = OutputValueEncoding::plain,
               .expected = parquet::Encoding::PLAIN,
           },
           Case {
               .value = OutputValueEncoding::byte_stream_split,
               .expected = parquet::Encoding::BYTE_STREAM_SPLIT,
           },
       })
  {
    CAPTURE(static_cast<int>(c.value));
    fs::remove_all(root);
    {
      OutputSceneSink sink("parquet",
                           "zstd",
                           phases,
                           {},
                           /*hold=*/false,
                           OutputEncoding {.value_encoding = c.value});
      oenc_feed(sink, root, phases, {8});
    }
    const fs::path file {oenc_stem(root, "generation_sol").string()
                         + ".parquet"};
    auto reader = oenc_open(file);
    CHECK(oenc_has_encoding(*reader, 0, oenc_value_col, c.expected));
    CHECK_FALSE(oenc_has_dictionary(*reader, 0, oenc_value_col));
    const auto table = oenc_read(file);
    const auto value = std::static_pointer_cast<arrow::FloatArray>(
        table->GetColumnByName("value")->chunk(0));
    for (std::int64_t i = 0; i < table->num_rows(); ++i) {
      CHECK(value->Value(i) == doctest::Approx(10.0 + static_cast<double>(i)));
    }
  }
  fs::remove_all(root);
}

TEST_CASE(
    "output_value_encoding: float64 auto = plain, split when trimmed")  // NOLINT
{
  // Measured on CEN 2y (new layout): full float64 plain 16 % smaller than
  // split, 24-bit trimmed 3 %; 20-bit trimmed: split 1 % smaller.
  const auto root = gtopt::test::unique_test_dir("oenc_values_f64");
  arrow::DoubleBuilder vb;
  arrow::Int32Builder ub;
  for (int i = 0; i < 6; ++i) {
    REQUIRE(vb.Append((i * 0.25) + 1e-3).ok());
    REQUIRE(ub.Append(i).ok());
  }
  const auto table =
      arrow::Table::Make(arrow::schema({
                             arrow::field("uid", arrow::int32()),
                             arrow::field("value", arrow::float64()),
                         }),
                         {*ub.Finish(), *vb.Finish()});
  struct Case
  {
    int bits;
    parquet::Encoding::type expected;
  };
  for (const auto& [bits, expected] :
       {
           Case {.bits = 53, .expected = parquet::Encoding::PLAIN},
           Case {.bits = 24, .expected = parquet::Encoding::PLAIN},
           Case {.bits = 20, .expected = parquet::Encoding::BYTE_STREAM_SPLIT},
           Case {.bits = 12, .expected = parquet::Encoding::BYTE_STREAM_SPLIT},
       })
  {
    CAPTURE(bits);
    const auto stem = root / std::format("b{}", bits) / "part";
    REQUIRE(write_output_table(
                "parquet",
                stem,
                table,
                "zstd",
                /*confidential=*/false,
                OutputEncoding {
                    .value_encoding = OutputValueEncoding::auto_select,
                    .float64_bits = bits,
                })
                .ok());
    const fs::path file {stem.string() + ".parquet"};
    auto reader = oenc_open(file);
    CHECK(oenc_has_encoding(*reader, 0, 1, expected));
    const auto back = oenc_read(file);
    const auto value = std::static_pointer_cast<arrow::DoubleArray>(
        back->GetColumnByName("value")->chunk(0));
    for (int i = 0; i < 6; ++i) {
      // bit-exact round trip (the writer stores what it is given)
      CHECK(std::bit_cast<std::uint64_t>(value->Value(i))
            == std::bit_cast<std::uint64_t>((i * 0.25) + 1e-3));
    }
  }
  fs::remove_all(root);
}

TEST_CASE("output_value_encoding: auto split follows output_precision")
// NOLINT
{
  CHECK(PlanningOptionsLP {}.output_encoding().float64_bits == 53);
  PlanningOptions opts;
  opts.output_precision = OutputPrecision::bits;
  opts.output_mantissa_bits = 20;
  CHECK(PlanningOptionsLP {opts}.output_encoding().float64_bits == 20);
  opts.output_mantissa_bits = std::nullopt;  // default 24
  CHECK(PlanningOptionsLP {opts}.output_encoding().float64_bits == 24);
  opts.output_precision = OutputPrecision::full;
  CHECK(PlanningOptionsLP {opts}.output_encoding().float64_bits == 53);
}

TEST_CASE("output_value_encoding option: default auto, JSON")  // NOLINT
{
  CHECK(PlanningOptionsLP {}.output_encoding().value_encoding
        == OutputValueEncoding::auto_select);
  const auto opts = daw::json::from_json<PlanningOptions>(
      R"({"output_value_encoding": "byte_stream_split"})");
  CHECK(opts.output_value_encoding == OutputValueEncoding::byte_stream_split);
  const auto back =
      daw::json::from_json<PlanningOptions>(daw::json::to_json(opts));
  CHECK(back.output_value_encoding == OutputValueEncoding::byte_stream_split);
  CHECK(daw::json::from_json<PlanningOptions>(
            R"({"output_value_encoding": "auto"})")
            .output_value_encoding
        == OutputValueEncoding::auto_select);
}

TEST_CASE("output_compression_level: Parquet and CSV, same content")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("oenc_level");
  const auto table = oenc_big_table(20'000);
  const auto write =
      [&](std::string_view format, int level, std::string_view tag)
  {
    const auto stem = root / tag / "part";
    REQUIRE(write_output_table(format,
                               stem,
                               table,
                               "zstd",
                               /*confidential=*/false,
                               OutputEncoding {.compression_level = level})
                .ok());
    return stem;
  };
  const auto fast = write("parquet", 1, "l1");
  const auto best = write("parquet", 19, "l19");
  const auto clamped = write("parquet", 1000, "l1000");  // clamped to max
  const auto size = [](const fs::path& stem)
  { return fs::file_size(stem.string() + ".parquet"); };
  CHECK(size(best) <= size(fast));
  for (const auto& stem : {fast, best, clamped}) {
    const auto back = oenc_read(fs::path {stem.string() + ".parquet"});
    CHECK(back->Equals(*table));
  }

  // CSV: the zstd frame of the compressed CSV takes the level too.
  const auto csv1 = write("csv", 1, "c1");
  const auto csv19 = write("csv", 19, "c19");
  const auto csv_size = [](const fs::path& stem)
  { return fs::file_size(stem.string() + ".csv.zst"); };
  CHECK(fs::exists(csv1.string() + ".csv.zst"));
  CHECK(csv_size(csv19) <= csv_size(csv1));
  fs::remove_all(root);
}

TEST_CASE("output_compression_level option: 3 for zstd, JSON")  // NOLINT
{
  CHECK(PlanningOptionsLP {}.output_compression_level() == 3);
  CHECK(PlanningOptionsLP {}.output_encoding().compression_level == 3);
  PlanningOptions opts;
  opts.output_compression = CompressionCodec::gzip;
  CHECK(PlanningOptionsLP {opts}.output_compression_level() == 0);
  opts.output_compression_level = 6;
  CHECK(PlanningOptionsLP {opts}.output_compression_level() == 6);
  opts = {};
  opts.output_compression_level = 0;  // the codec default (former writer)
  CHECK(PlanningOptionsLP {opts}.output_encoding().compression_level == 0);
  const auto parsed = daw::json::from_json<PlanningOptions>(
      R"({"output_compression_level": 9})");
  CHECK(parsed.output_compression_level.value_or(-1) == 9);
  const auto back =
      daw::json::from_json<PlanningOptions>(daw::json::to_json(parsed));
  CHECK(back.output_compression_level.value_or(-1) == 9);
}

TEST_CASE("output_drop_rounded_zeros: the sparse-row rule")  // NOLINT
{
  const OutputValueRule drop {.round_digits = 7, .drop_rounded_zeros = true};
  const OutputValueRule keep {.round_digits = 7, .drop_rounded_zeros = false};
  SUBCASE("exact zeros are always dropped")
  {
    CHECK_FALSE(output_keeps_sparse_row(0.0, drop));
    CHECK_FALSE(output_keeps_sparse_row(0.0, keep));
  }
  SUBCASE("solver noise below the grid: dropped only with the option")
  {
    for (const double noise : {1.7e-13, -3e-9, 4.9e-8, 5.51e-59}) {
      CAPTURE(noise);
      CHECK(output_stored_value(noise, drop) == 0.0);
      CHECK_FALSE(output_keeps_sparse_row(noise, drop));
      CHECK(output_keeps_sparse_row(noise, keep));  // former writer: a 0 row
    }
  }
  SUBCASE("values on the grid are kept")
  {
    for (const double v : {1e-7, -2e-7, 0.5, 125.25, 7.7e7}) {
      CAPTURE(v);
      CHECK(output_keeps_sparse_row(v, drop));
      CHECK(output_stored_value(v, drop) != 0.0);
    }
  }
  SUBCASE("full precision: only exact zeros go")
  {
    const OutputValueRule full {.round_digits = 0, .drop_rounded_zeros = true};
    CHECK_FALSE(output_value_float32(full));
    CHECK(output_keeps_sparse_row(5.51e-59, full));
    CHECK(output_stored_value(5.51e-59, full) == 5.51e-59);
  }
  SUBCASE("float32 storage at d <= 7")
  {
    CHECK(output_value_float32(drop));
    CHECK(output_stored_value(1.0, drop) == doctest::Approx(1.0));
  }
}

TEST_CASE("output_drop_rounded_zeros option: default true, JSON")  // NOLINT
{
  CHECK(PlanningOptionsLP {}.output_drop_rounded_zeros());
  CHECK(PlanningOptionsLP {}.output_value_rule().drop_rounded_zeros);
  CHECK(PlanningOptionsLP {}.output_value_rule().round_digits == 7);
  const auto opts = daw::json::from_json<PlanningOptions>(
      R"({"output_drop_rounded_zeros": false})");
  CHECK_FALSE(PlanningOptionsLP {opts}.output_drop_rounded_zeros());
  const auto back =
      daw::json::from_json<PlanningOptions>(daw::json::to_json(opts));
  CHECK(back.output_drop_rounded_zeros == std::optional<bool> {false});
}

TEST_CASE("trim_mantissa: round to nearest even, error bound")  // NOLINT
{
  SUBCASE("53 bits / non-finite pass unchanged")
  {
    CHECK(trim_mantissa(0.1, 53) == 0.1);
    CHECK(
        std::isinf(trim_mantissa(std::numeric_limits<double>::infinity(), 20)));
    CHECK(std::isnan(trim_mantissa(std::nan(""), 20)));
    CHECK(trim_mantissa(0.0, 20) == 0.0);
  }
  SUBCASE("24 bits equals the float32 rounding in the float32 range")
  {
    for (const double v : {0.1, 1.0 / 3.0, 123.456789, -98765.4321, 7.7e7}) {
      CAPTURE(v);
      CHECK(trim_mantissa(v, 24) == static_cast<double>(static_cast<float>(v)));
    }
  }
  SUBCASE("relative error <= 2^-bits, low bits zero")
  {
    for (const int bits : {12, 20, 24, 30}) {
      for (const double v : {0.1, 2.0 / 3.0, 1e-30, -4.2e12, 1.0e300}) {
        CAPTURE(bits);
        CAPTURE(v);
        const double t = trim_mantissa(v, bits);
        CHECK(std::abs(t - v) <= std::abs(v) * std::ldexp(1.0, -bits));
        const auto raw = std::bit_cast<std::uint64_t>(t);
        const auto low =
            (std::uint64_t {1} << static_cast<unsigned>(53 - bits)) - 1;
        CHECK((raw & low) == 0);
      }
    }
  }
  SUBCASE("ties go to even, carry into the exponent")
  {
    // At 20 significant bits the unit above 1 is 2^-19: 1 + 2^-20 is
    // exactly half a unit and goes to the even neighbour 1.
    CHECK(trim_mantissa(1.0 + std::ldexp(1.0, -20), 20) == 1.0);
    // 1 + 3*2^-20 -> 1 + 2^-18 (tie, round up to even)
    CHECK(trim_mantissa(1.0 + (3.0 * std::ldexp(1.0, -20)), 20)
          == 1.0 + std::ldexp(1.0, -18));
    // all-ones mantissa rounds up into the next binade
    CHECK(trim_mantissa(std::nextafter(2.0, 0.0), 20) == 2.0);
    // the largest double does not overflow to inf
    CHECK(std::isfinite(trim_mantissa(std::numeric_limits<double>::max(), 20)));
  }
}

TEST_CASE("output_precision: stored values per mode")  // NOLINT
{
  const OutputValueRule f32 {
      .round_digits = 7,
      .drop_rounded_zeros = true,
      .precision = OutputPrecision::float32,
  };
  const OutputValueRule bits24 {
      .round_digits = 7,
      .drop_rounded_zeros = true,
      .precision = OutputPrecision::bits,
      .mantissa_bits = 24,
  };
  const OutputValueRule bits20 {
      .round_digits = 7,
      .drop_rounded_zeros = true,
      .precision = OutputPrecision::bits,
      .mantissa_bits = 20,
  };
  const OutputValueRule full {
      .round_digits = 7,
      .drop_rounded_zeros = true,
      .precision = OutputPrecision::full,
  };
  CHECK(output_value_float32(f32));
  CHECK_FALSE(output_value_float32(bits24));
  CHECK_FALSE(output_value_float32(full));
  // the legacy rule when unset
  CHECK(output_value_float32(OutputValueRule {.round_digits = 7}));
  CHECK_FALSE(output_value_float32(OutputValueRule {.round_digits = 8}));

  const double v = 1234.56789012345;
  CHECK(output_stored_value(v, full) == v);
  CHECK(std::abs(output_stored_value(v, bits24) - v) <= v * 0x1p-24);
  CHECK(std::abs(output_stored_value(v, bits20) - v) <= v * 0x1p-20);
  CHECK(output_stored_value(v, f32)
        == static_cast<double>(static_cast<float>(std::round(v * 1e7) / 1e7)));
  // bits: no float32 underflow, small but real values keep their size
  CHECK(output_stored_value(3e-5, bits24) == doctest::Approx(3e-5));
  // bits: the decimal floor zeroes noise below 0.5e-7
  CHECK(output_stored_value(4e-8, bits24) == 0.0);
  CHECK_FALSE(output_keeps_sparse_row(4e-8, bits24));
  CHECK(output_keeps_sparse_row(4e-8, full));
  // bits: values beyond the float32 range survive
  CHECK(output_stored_value(1e40, bits24) == doctest::Approx(1e40));
}

TEST_CASE("output_precision options: unset legacy, bits default 24, JSON")
// NOLINT
{
  const PlanningOptionsLP def {};
  CHECK_FALSE(def.output_value_rule().precision.has_value());
  CHECK(output_value_float32(def.output_value_rule()));  // today's float32
  CHECK(def.output_mantissa_bits() == 24);
  PlanningOptions opts;
  opts.output_mantissa_bits = 99;
  CHECK(PlanningOptionsLP {opts}.output_mantissa_bits() == 53);
  opts.output_mantissa_bits = 0;
  CHECK(PlanningOptionsLP {opts}.output_mantissa_bits() == 1);
  const auto parsed = daw::json::from_json<PlanningOptions>(
      R"({"output_precision": "bits", "output_mantissa_bits": 20})");
  CHECK(parsed.output_precision == std::optional {OutputPrecision::bits});
  const PlanningOptionsLP lp {parsed};
  CHECK(lp.output_value_rule().mantissa_bits == 20);
  CHECK_FALSE(output_value_float32(lp.output_value_rule()));
  CHECK(lp.output_encoding().value_encoding
        == OutputValueEncoding::auto_select);
  const auto back =
      daw::json::from_json<PlanningOptions>(daw::json::to_json(parsed));
  CHECK(back.output_precision == std::optional {OutputPrecision::bits});
  CHECK(back.output_mantissa_bits.value_or(-1) == 20);
  CHECK_THROWS(std::ignore = daw::json::from_json<PlanningOptions>(
                   R"({"output_precision": "half"})"));
}

TEST_CASE("output_write_empty: per_scene sink, no footer-only files")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("oenc_empty_sink");
  const std::vector<Uid> phases {1, 2};
  const auto empty_stem = oenc_stem(root, "fail_sol");
  const auto mixed_stem = oenc_stem(root, "generation_sol");
  // An earlier run's file of the empty stream must not survive.
  fs::create_directories(empty_stem.parent_path());
  {
    std::ofstream stale(empty_stem.string() + ".parquet");
    stale << "stale";
  }
  {
    OutputSceneSink sink("parquet",
                         "zstd",
                         phases,
                         {},
                         /*hold=*/false,
                         OutputEncoding {.write_empty = false});
    for (const auto p : phases) {
      sink.add(
          1,
          p,
          {
              {.stem = empty_stem, .table = oenc_cell_table(p, 0)},
              {.stem = mixed_stem, .table = oenc_cell_table(p, p == 1 ? 0 : 3)},
          });
      sink.cell_done(1, p);
    }
    sink.finish();
  }
  CHECK_FALSE(fs::exists(empty_stem.string() + ".parquet"));
  // phase 1 was empty, phase 2 has rows: the file holds phase 2 only.
  const auto back = oenc_read(mixed_stem.string() + ".parquet");
  CHECK(back->num_rows() == 3);
  fs::remove_all(root);
}

TEST_CASE("output_write_empty option: default true, JSON")  // NOLINT
{
  CHECK(PlanningOptionsLP {}.output_write_empty());
  CHECK(PlanningOptionsLP {}.output_encoding().write_empty);
  CHECK(OutputEncoding {}.write_empty);
  const auto off =
      daw::json::from_json<PlanningOptions>(R"({"output_write_empty": false})");
  CHECK_FALSE(PlanningOptionsLP {off}.output_write_empty());
  CHECK_FALSE(PlanningOptionsLP {off}.output_encoding().write_empty);
  const auto opts =
      daw::json::from_json<PlanningOptions>(R"({"output_write_empty": true})");
  CHECK(PlanningOptionsLP {opts}.output_write_empty());
  const auto back =
      daw::json::from_json<PlanningOptions>(daw::json::to_json(opts));
  CHECK(back.output_write_empty == std::optional<bool> {true});
}

TEST_CASE("output_write_empty: per_phase cell write, stale leaf removed")
// NOLINT
{
  // g1 covers the load: Demand/fail_sol is empty (no unserved load).
  const System system = {
      .name = "OencEmpty",
      .bus_array = {{.uid = Uid {1}, .name = "b1"}},
      .demand_array = {{
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 50.0,
      }},
      .generator_array = {{
          .uid = Uid {1},
          .name = "g1",
          .bus = Uid {1},
          .gcost = 10.0,
          .capacity = 100.0,
      }},
  };
  const Simulation simulation = {
      .block_array = {{.uid = Uid {1}, .duration = 1.0}},
      .stage_array = {{.uid = Uid {1}, .first_block = 0, .count_block = 1}},
      .scenario_array = {{.uid = Uid {0}}},
  };
  const auto run = [&](std::optional<bool> write_empty, std::string_view tag)
  {
    const auto dir = gtopt::test::unique_test_dir(tag);
    const auto leaf =
        dir / "Demand" / "fail_sol.parquet" / "scene=0" / "phase=0";
    fs::create_directories(leaf);
    {
      std::ofstream stale(leaf / "part.parquet");
      stale << "stale";
    }
    PlanningOptions opts;
    opts.model_options.demand_fail_cost = 1000.0;
    opts.output_directory = dir.string();
    opts.output_format = DataFormat::parquet;
    opts.output_write_empty = write_empty;
    // Sparse stream: the all-zero fail_sol has no rows (dense, the
    // default, it would have one 0 row and always a file).
    opts.output_dense_continuous = false;
    const PlanningOptionsLP options(opts);
    SimulationLP simulation_lp(simulation, options);
    SystemLP system_lp(system, simulation_lp);
    REQUIRE(system_lp.linear_interface().resolve().has_value());
    system_lp.write_out();
    const bool fail_file = fs::exists(leaf / "part.parquet");
    const bool fail_dir = fs::exists(leaf);
    const auto gen = dir / "Generator" / "generation_sol.parquet" / "scene=0"
        / "phase=0" / "part.parquet";
    CHECK(fs::exists(gen));
    std::int64_t fail_rows = -1;
    if (fail_file && write_empty.value_or(true)) {
      fail_rows = oenc_read(leaf / "part.parquet")->num_rows();
    }
    fs::remove_all(dir);
    return std::tuple {fail_file, fail_dir, fail_rows};
  };
  SUBCASE("output_write_empty = false: no file, stale leaf and dir gone")
  {
    const auto [file, dir, rows] = run(false, "oenc_empty_off");
    CHECK_FALSE(file);
    CHECK_FALSE(dir);
    CHECK(rows == -1);
  }
  SUBCASE("default (true): the footer-only file, rewritten")
  {
    const auto [file, dir, rows] = run(std::nullopt, "oenc_empty_def");
    CHECK(file);
    CHECK(dir);
    CHECK(rows == 0);
  }
}
