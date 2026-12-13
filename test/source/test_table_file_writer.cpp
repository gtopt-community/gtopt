// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_table_file_writer.cpp
 * @brief     Generic "Arrow table -> file" writer (table_file_writer.hpp)
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Invariants of `write_table_file` and its two lower-level halves:
 * codec by name (zstd default), level, CSV quoting, atomic staging (no
 * `.tmp` left, no partial file on failure), parent creation, footer
 * metadata -- and that the result streams of `write_output_table`, now
 * written through this layer, keep the bytes of an independent
 * re-implementation of the former writer.
 */

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <arrow/api.h>
#include <arrow/csv/api.h>
#include <arrow/io/api.h>
#include <arrow/util/compression.h>
#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/table_file_writer.hpp>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>
#include <parquet/file_reader.h>
#include <parquet/metadata.h>
#include <parquet/properties.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{
namespace fs = std::filesystem;

/// A small table: int32 `uid`, float64 `x`, utf8 `name` (one name with a
/// comma, so CSV quoting matters).
[[nodiscard]] std::shared_ptr<arrow::Table> tfw_table()
{
  arrow::Int32Builder uid;
  arrow::DoubleBuilder x;
  arrow::StringBuilder name;
  REQUIRE(uid.AppendValues({1, 2, 3}).ok());
  REQUIRE(x.AppendValues({0.5, -1.25, 3.0}).ok());
  REQUIRE(name.AppendValues({"a", "b,c", "d"}).ok());
  std::shared_ptr<arrow::Array> a_uid;
  std::shared_ptr<arrow::Array> a_x;
  std::shared_ptr<arrow::Array> a_name;
  REQUIRE(uid.Finish(&a_uid).ok());
  REQUIRE(x.Finish(&a_x).ok());
  REQUIRE(name.Finish(&a_name).ok());
  return arrow::Table::Make(arrow::schema({
                                arrow::field("uid", arrow::int32()),
                                arrow::field("x", arrow::float64()),
                                arrow::field("name", arrow::utf8()),
                            }),
                            {a_uid, a_x, a_name});
}

/// A table with numbers only (no quoting question).
[[nodiscard]] std::shared_ptr<arrow::Table> tfw_number_table()
{
  arrow::Int32Builder uid;
  arrow::DoubleBuilder x;
  REQUIRE(uid.AppendValues({7, 8}).ok());
  REQUIRE(x.AppendValues({1.5, 2.0}).ok());
  std::shared_ptr<arrow::Array> a_uid;
  std::shared_ptr<arrow::Array> a_x;
  REQUIRE(uid.Finish(&a_uid).ok());
  REQUIRE(x.Finish(&a_x).ok());
  return arrow::Table::Make(arrow::schema({
                                arrow::field("uid", arrow::int32()),
                                arrow::field("x", arrow::float64()),
                            }),
                            {a_uid, a_x});
}

[[nodiscard]] std::string tfw_bytes(const fs::path& file)
{
  std::ifstream in(file, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

[[nodiscard]] std::shared_ptr<arrow::Table> tfw_read_parquet(
    const fs::path& file)
{
  auto input = arrow::io::ReadableFile::Open(file.string());
  REQUIRE(input.ok());
  auto reader = parquet::arrow::OpenFile(*input, arrow::default_memory_pool());
  REQUIRE(reader.ok());
  std::shared_ptr<arrow::Table> table;
  REQUIRE((*reader)->ReadTable(&table).ok());
  return table;
}

[[nodiscard]] arrow::Compression::type tfw_codec(const fs::path& file)
{
  const auto reader = parquet::ParquetFileReader::OpenFile(file.string());
  return reader->metadata()->RowGroup(0)->ColumnChunk(0)->compression();
}

/// Names in @p dir that start with '.' (staging leftovers).
[[nodiscard]] std::vector<std::string> tfw_hidden(const fs::path& dir)
{
  std::vector<std::string> out;
  for (const auto& e : fs::directory_iterator(dir)) {
    const auto n = e.path().filename().string();
    if (n.starts_with('.')) {
      out.push_back(n);
    }
  }
  return out;
}

/// The bytes Arrow writes for @p table as Parquet with @p props into a
/// memory buffer: the independent reference of the staged file writer.
[[nodiscard]] std::string tfw_parquet_reference(
    const arrow::Table& table,
    const std::shared_ptr<parquet::WriterProperties>& props)
{
  auto sink = arrow::io::BufferOutputStream::Create();
  REQUIRE(sink.ok());
  REQUIRE(
      parquet::arrow::WriteTable(
          table, arrow::default_memory_pool(), *sink, 4L * 1024L * 1024L, props)
          .ok());
  auto buffer = (*sink)->Finish();
  REQUIRE(buffer.ok());
  return (*buffer)->ToString();
}

/// The bytes of `arrow::csv::WriteCSV` with the default options.
[[nodiscard]] std::string tfw_csv_reference(const arrow::Table& table)
{
  auto sink = arrow::io::BufferOutputStream::Create();
  REQUIRE(sink.ok());
  REQUIRE(arrow::csv::WriteCSV(
              table, arrow::csv::WriteOptions::Defaults(), sink->get())
              .ok());
  auto buffer = (*sink)->Finish();
  REQUIRE(buffer.ok());
  return (*buffer)->ToString();
}

}  // namespace

TEST_CASE("table_file_writer: codec names and levels")  // NOLINT
{
  CHECK(parquet_codec_from_name("zstd") == arrow::Compression::ZSTD);
  CHECK(parquet_codec_from_name("snappy") == arrow::Compression::SNAPPY);
  CHECK(parquet_codec_from_name("gzip") == arrow::Compression::GZIP);
  CHECK(parquet_codec_from_name("brotli") == arrow::Compression::BROTLI);
  CHECK(parquet_codec_from_name("lz4") == arrow::Compression::LZ4);
  CHECK(parquet_codec_from_name("lzo") == arrow::Compression::LZO);
  CHECK(parquet_codec_from_name("") == arrow::Compression::UNCOMPRESSED);
  CHECK(parquet_codec_from_name("none") == arrow::Compression::UNCOMPRESSED);
  CHECK(parquet_codec_from_name("uncompressed")
        == arrow::Compression::UNCOMPRESSED);
  CHECK_FALSE(parquet_codec_from_name("xyzzy").has_value());
  CHECK_FALSE(parquet_codec_from_name("ZSTD").has_value());

  CHECK(table_codec_level(arrow::Compression::ZSTD, 0)
        == arrow::util::kUseDefaultCompressionLevel);
  CHECK(table_codec_level(arrow::Compression::ZSTD, 3) == 3);
  // clamped to the codec's range
  CHECK(table_codec_level(arrow::Compression::ZSTD, 1000) <= 22);
  CHECK(table_codec_level(arrow::Compression::ZSTD, 1000) > 3);
  // snappy has no levels: always the default
  CHECK(table_codec_level(arrow::Compression::SNAPPY, 5)
        == arrow::util::kUseDefaultCompressionLevel);

  CHECK(table_file_extension({}) == ".parquet");
  CHECK(table_file_extension({.compression = "xyzzy"}).empty());
  CHECK(table_file_extension({.format = TableFileFormat::csv}) == ".csv.zst");
  CHECK(table_file_extension({
            .format = TableFileFormat::csv,
            .compression = "gzip",
        })
        == ".csv.gz");
  CHECK(table_file_extension({
            .format = TableFileFormat::csv,
            .compression = "none",
        })
        == ".csv");
  CHECK(table_file_extension({
                                 .format = TableFileFormat::csv,
                                 .compression = "snappy",
                             })
            .empty());

  CHECK(table_parquet_properties("xyzzy") == nullptr);
  const auto props = table_parquet_properties("zstd", 5);
  REQUIRE(props != nullptr);
  CHECK(props->compression(parquet::schema::ColumnPath::FromDotString("uid"))
        == arrow::Compression::ZSTD);
  CHECK(props->compression_level(
            parquet::schema::ColumnPath::FromDotString("uid"))
        == 5);
}

TEST_CASE("table_file_writer: Parquet, zstd by default, round trip")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("tfw_parquet");
  const auto table = tfw_table();

  SUBCASE("default options")
  {
    const auto written = write_table_file(*table, dir / "t");
    REQUIRE(written.has_value());
    CHECK(written.value_or(fs::path {}) == dir / "t.parquet");
    CHECK(tfw_codec(dir / "t.parquet") == arrow::Compression::ZSTD);
    CHECK(tfw_read_parquet(dir / "t.parquet")->Equals(*table));
  }
  SUBCASE("output_compression honoured")
  {
    for (const auto* codec : {"snappy", "gzip", "none"}) {
      const auto written = write_table_file(
          *table, dir / codec, TableWriteOptions {.compression = codec});
      REQUIRE(written.has_value());
      const auto file = dir / (std::string {codec} + ".parquet");
      CHECK(
          tfw_codec(file)
          == parquet_codec_from_name(codec).value_or(arrow::Compression::LZO));
      CHECK(tfw_read_parquet(file)->Equals(*table));
    }
  }
  SUBCASE("bytes = Arrow's WriteTable with the same properties")
  {
    const TableWriteOptions opts {.compression_level = 7};
    REQUIRE(write_table_file(*table, dir / "ref", opts).has_value());
    CHECK(
        tfw_bytes(dir / "ref.parquet")
        == tfw_parquet_reference(*table, table_parquet_properties("zstd", 7)));
  }
  SUBCASE("unknown codec: error, no file")
  {
    const auto written = write_table_file(
        *table, dir / "bad", TableWriteOptions {.compression = "xyzzy"});
    REQUIRE_FALSE(written.has_value());
    CHECK(written.error().contains("xyzzy"));
    CHECK_FALSE(fs::exists(dir / "bad.parquet"));
  }
  SUBCASE("footer metadata")
  {
    REQUIRE(write_table_file(*table,
                             dir / "meta",
                             TableWriteOptions {
                                 .footer_metadata = {{"run", "r-42"}},
                             })
                .has_value());
    const auto reader =
        parquet::ParquetFileReader::OpenFile((dir / "meta.parquet").string());
    const auto kv = reader->metadata()->key_value_metadata();
    REQUIRE(kv != nullptr);
    CHECK(kv->Get("run").ValueOr("") == "r-42");
    CHECK(tfw_read_parquet(dir / "meta.parquet")->Equals(*table));
  }
  CHECK(tfw_hidden(dir).empty());
  fs::remove_all(dir);
}

TEST_CASE("table_file_writer: CSV quoting and codecs")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("tfw_csv");
  const auto table = tfw_table();

  SUBCASE("minimal quoting = csv_table_writer's table_to_csv")
  {
    REQUIRE(write_table_file(*table,
                             dir / "m",
                             TableWriteOptions {
                                 .format = TableFileFormat::csv,
                                 .compression = "none",
                             })
                .has_value());
    const auto text = tfw_bytes(dir / "m.csv");
    CHECK(text == table_to_csv(*table).value_or("?"));
    CHECK(text.starts_with("uid,x,name\n"));
    CHECK(text.contains("\"b,c\""));
  }
  SUBCASE("arrow_default quoting = WriteCSV defaults")
  {
    REQUIRE(write_table_file(*table,
                             dir / "q",
                             TableWriteOptions {
                                 .format = TableFileFormat::csv,
                                 .compression = "",
                                 .csv_quoting = TableCsvQuoting::arrow_default,
                             })
                .has_value());
    const auto text = tfw_bytes(dir / "q.csv");
    CHECK(text == tfw_csv_reference(*table));
    CHECK(text.starts_with("\"uid\",\"x\",\"name\"\n"));
  }
  SUBCASE("zstd (default) and gzip compressed CSV read back")
  {
    for (const auto* codec : {"zstd", "gzip"}) {
      const auto stem = dir / codec;
      const auto written = write_table_file(*table,
                                            stem,
                                            TableWriteOptions {
                                                .format = TableFileFormat::csv,
                                                .compression = codec,
                                            });
      REQUIRE(written.has_value());
      const auto file = written.value_or(fs::path {});
      CHECK(file.string()
            == stem.string()
                + (std::string {codec} == "zstd" ? ".csv.zst" : ".csv.gz"));
      const auto back = read_csv_table_file(file);
      REQUIRE(back.has_value());
      CHECK((*back)->num_rows() == 3);
      CHECK((*back)->num_columns() == 3);
    }
  }
  SUBCASE("unknown CSV codec: error, no file")
  {
    const auto written = write_table_file(*table,
                                          dir / "bad",
                                          TableWriteOptions {
                                              .format = TableFileFormat::csv,
                                              .compression = "snappy",
                                          });
    REQUIRE_FALSE(written.has_value());
    CHECK(written.error().contains("snappy"));
    for (const auto& e : fs::directory_iterator(dir)) {
      CHECK_FALSE(e.path().filename().string().starts_with("bad"));
    }
  }
  CHECK(tfw_hidden(dir).empty());
  fs::remove_all(dir);
}

TEST_CASE("table_file_writer: atomic replace and parent dirs")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("tfw_atomic");
  const auto table = tfw_table();
  const auto numbers = tfw_number_table();

  SUBCASE("parents are created by default")
  {
    const auto stem = dir / "a" / "b" / "t";
    REQUIRE(write_table_file(*table, stem).has_value());
    CHECK(fs::exists(dir / "a" / "b" / "t.parquet"));
  }
  SUBCASE("create_parent = false: a missing parent is an error")
  {
    const auto written =
        write_table_file(*table,
                         dir / "missing" / "t",
                         TableWriteOptions {.create_parent = false});
    CHECK_FALSE(written.has_value());
    CHECK_FALSE(fs::exists(dir / "missing"));
  }
  SUBCASE("rewriting replaces the file whole")
  {
    REQUIRE(write_table_file(*table, dir / "r").has_value());
    REQUIRE(write_table_file(*numbers, dir / "r").has_value());
    CHECK(tfw_read_parquet(dir / "r.parquet")->Equals(*numbers));
    CHECK(tfw_hidden(dir).empty());
  }
  SUBCASE("a failed write keeps the previous file")
  {
    REQUIRE(write_table_file(*numbers,
                             dir / "keep",
                             TableWriteOptions {
                                 .format = TableFileFormat::csv,
                                 .compression = "none",
                             })
                .has_value());
    const auto before = tfw_bytes(dir / "keep.csv");
    // The final rename fails (the target is a directory): the staging
    // file must go and the other file must stay untouched.
    fs::create_directories(dir / "isdir.csv");
    const auto failed = write_table_file(*numbers,
                                         dir / "isdir",
                                         TableWriteOptions {
                                             .format = TableFileFormat::csv,
                                             .compression = "none",
                                         });
    CHECK_FALSE(failed.has_value());
    CHECK(fs::is_directory(dir / "isdir.csv"));
    CHECK(tfw_bytes(dir / "keep.csv") == before);
    CHECK(tfw_hidden(dir).empty());
  }
  fs::remove_all(dir);
}

TEST_CASE("table_file_writer: result streams keep the former bytes")  // NOLINT
{
  // `write_output_table` (the scene / phase result streams) now writes
  // through `write_parquet_table_file` / `write_csv_table_file`.  Its
  // bytes must equal an independent re-implementation of the former
  // writer: WriteTable with the result-stream properties (codec,
  // no statistics, no page index; a table without a `value` column) and
  // WriteCSV with Arrow's default options.
  const auto dir = gtopt::test::unique_test_dir("tfw_bytes");
  const auto table = tfw_number_table();

  SUBCASE("parquet zstd")
  {
    const auto stem = dir / "Generator" / "x_sol";
    fs::create_directories(stem.parent_path());
    REQUIRE(write_output_table("parquet", stem, table, "zstd").ok());
    parquet::WriterProperties::Builder b;
    b.compression(arrow::Compression::ZSTD);
    b.disable_statistics();
    b.disable_write_page_index();
    CHECK(tfw_bytes(stem.string() + ".parquet")
          == tfw_parquet_reference(*table, b.build()));
  }
  SUBCASE("parquet uncompressed")
  {
    const auto stem = dir / "y_sol";
    REQUIRE(write_output_table("parquet", stem, table, "").ok());
    parquet::WriterProperties::Builder b;
    b.compression(arrow::Compression::UNCOMPRESSED);
    b.disable_statistics();
    b.disable_write_page_index();
    CHECK(tfw_bytes(stem.string() + ".parquet")
          == tfw_parquet_reference(*table, b.build()));
  }
  SUBCASE("csv plain")
  {
    const auto stem = dir / "z_sol";
    REQUIRE(write_output_table("csv", stem, table, "").ok());
    CHECK(tfw_bytes(stem.string() + ".csv") == tfw_csv_reference(*table));
  }
  SUBCASE("csv zstd: the decompressed text is WriteCSV's")
  {
    const auto stem = dir / "w_sol";
    REQUIRE(write_output_table("csv", stem, table, "zstd").ok());
    CHECK(fs::exists(stem.string() + ".csv.zst"));
    const auto text = read_csv_file_text(stem.string() + ".csv.zst");
    REQUIRE(text.has_value());
    CHECK(text.value_or("") == tfw_csv_reference(*table));
  }
  CHECK(tfw_hidden(dir).empty());
  fs::remove_all(dir);
}
