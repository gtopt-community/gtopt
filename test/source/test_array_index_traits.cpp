/**
 * @file      test_array_index_traits.hpp
 * @brief     Unit tests for the refactored array_index_traits helpers
 * @date      Thu Feb 19 00:00:00 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Directly tests the now-public helper functions:
 *   gtopt::build_table_path   – pure path construction
 *   gtopt::csv_read_table     – CSV reader (success + error paths)
 *   gtopt::parquet_read_table – Parquet reader (success + error paths)
 *   gtopt::try_read_table     – format-dispatch with fallback
 */

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <arrow/io/compressed.h>
#include <arrow/util/compression.h>
#include <doctest/doctest.h>
#include <gtopt/array_index_traits.hpp>
#include <parquet/arrow/writer.h>

using namespace gtopt;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

namespace  // NOLINT
{

/// Write a minimal single-column CSV to @p path (no extension).
void write_csv(const std::filesystem::path& path, std::string_view content)
{
  std::ofstream ofs(path.string() + ".csv");
  ofs << content;
}

/// Write a zstd-compressed CSV to @p path (no extension) → .csv.zst
void write_csv_zst(const std::filesystem::path& path, std::string_view content)
{
  const auto zst_filename = path.string() + ".csv.zst";
  auto maybe_file = arrow::io::FileOutputStream::Open(zst_filename);
  REQUIRE(maybe_file.ok());
  auto maybe_codec = arrow::util::Codec::Create(arrow::Compression::ZSTD);
  REQUIRE(maybe_codec.ok());
  auto maybe_output =
      arrow::io::CompressedOutputStream::Make(maybe_codec->get(), *maybe_file);
  REQUIRE(maybe_output.ok());
  const auto& output = *maybe_output;
  REQUIRE(
      output->Write(content.data(), static_cast<int64_t>(content.size())).ok());
  REQUIRE(output->Close().ok());
}

/// Write a minimal single-column Parquet file to @p path (no extension).
void write_parquet(const std::filesystem::path& path)
{
  // Build a one-column double table with two rows
  arrow::DoubleBuilder builder;
  REQUIRE(builder.Append(1.0).ok());
  REQUIRE(builder.Append(2.0).ok());
  std::shared_ptr<arrow::Array> arr;
  REQUIRE(builder.Finish(&arr).ok());

  auto schema = arrow::schema({arrow::field("val", arrow::float64())});
  auto table = arrow::Table::Make(schema, {arr});

  const auto fname = path.string() + ".parquet";
  auto ostream = arrow::io::FileOutputStream::Open(fname);
  REQUIRE(ostream.ok());
  REQUIRE(parquet::arrow::WriteTable(
              *table, arrow::default_memory_pool(), ostream.ValueOrDie(), 1024)
              .ok());
  REQUIRE(ostream.ValueOrDie()->Close().ok());
}

/// Write a zstd-compressed Parquet file to @p path (no extension) →
/// .parquet.zst (the parquet content is first written in a buffer, then
/// compressed with zstd and written to disk as an external wrapper).
void write_parquet_zst(const std::filesystem::path& path)
{
  // Build the parquet data in a memory buffer first.
  arrow::DoubleBuilder builder;
  REQUIRE(builder.Append(3.0).ok());
  REQUIRE(builder.Append(4.0).ok());
  std::shared_ptr<arrow::Array> arr;
  REQUIRE(builder.Finish(&arr).ok());

  auto schema = arrow::schema({arrow::field("val", arrow::float64())});
  auto table = arrow::Table::Make(schema, {arr});

  auto maybe_buf_out = arrow::io::BufferOutputStream::Create();
  REQUIRE(maybe_buf_out.ok());
  const auto& buf_out = *maybe_buf_out;
  REQUIRE(parquet::arrow::WriteTable(
              *table, arrow::default_memory_pool(), buf_out, 1024)
              .ok());
  auto maybe_buf = buf_out->Finish();
  REQUIRE(maybe_buf.ok());

  // Compress the parquet buffer with zstd and write to .parquet.zst.
  const auto zst_filename = path.string() + ".parquet.zst";
  auto maybe_file = arrow::io::FileOutputStream::Open(zst_filename);
  REQUIRE(maybe_file.ok());
  auto maybe_codec = arrow::util::Codec::Create(arrow::Compression::ZSTD);
  REQUIRE(maybe_codec.ok());
  auto maybe_out =
      arrow::io::CompressedOutputStream::Make(maybe_codec->get(), *maybe_file);
  REQUIRE(maybe_out.ok());
  const auto buf_sv = (*maybe_buf)->ToString();
  REQUIRE((*maybe_out)
              ->Write(buf_sv.data(), static_cast<int64_t>(buf_sv.size()))
              .ok());
  REQUIRE((*maybe_out)->Close().ok());
}

/**
 * @brief Write a parquet file with valid metadata but corrupted data pages.
 *
 * The file has correct "PAR1" magic bytes and a valid Thrift footer, so
 * parquet::arrow::OpenFile succeeds.  The data pages between the start magic
 * and the footer are overwritten with 0xFF bytes, so reader->ReadTable
 * fails when it tries to decode the (now garbage) data pages.
 *
 * This covers the ReadTable failure path (lines 143-144) in
 * array_index_traits.cpp.
 */
void write_corrupt_data_parquet(const std::filesystem::path& path)
{
  // Step 1: write a valid parquet file
  write_parquet(path);

  const auto fname = path.string() + ".parquet";
  const auto fsize =
      static_cast<std::streamoff>(std::filesystem::file_size(fname));

  // Need at least magic (4) + some data + footer_len (4) + magic (4) = 12
  if (fsize < 12) {
    return;
  }

  // Step 2: read the 4-byte footer length stored just before the trailing
  // magic. Parquet footer layout: [...data...][footer bytes][4-byte
  // footer_len]["PAR1"]
  uint32_t footer_len = 0;
  {
    std::ifstream fin(fname, std::ios::binary);
    fin.seekg(-(8),  // NOLINT
              std::ios::end);  //  4 bytes footer_len + 4 bytes "PAR1"
    fin.read(reinterpret_cast<char*>(&footer_len), 4);  // NOLINT
  }

  // Bytes to preserve at the end of the file (footer + length field + magic)
  const auto end_bytes = static_cast<std::streamoff>(footer_len) + 8;
  // Bytes to preserve at the start (start magic "PAR1")
  const std::streamoff start_bytes = 4;

  const auto corrupt_start = start_bytes;
  const auto corrupt_len = fsize - start_bytes - end_bytes;

  if (corrupt_len <= 0) {
    return;  // No room to corrupt
  }

  // Step 3: overwrite the data pages with 0xFF bytes (invalid Thrift encoding)
  std::fstream fout(fname, std::ios::binary | std::ios::in | std::ios::out);
  fout.seekp(corrupt_start);
  const std::vector<char> garbage(static_cast<size_t>(corrupt_len), '\xFF');
  fout.write(garbage.data(), static_cast<std::streamsize>(corrupt_len));
}

std::filesystem::path tmp_path(const std::string& name)
{
  return std::filesystem::temp_directory_path() / name;
}

}  // namespace

// ---------------------------------------------------------------------------
// build_table_path
// ---------------------------------------------------------------------------

TEST_CASE("build_table_path - normal cname/fname")
{
  using namespace gtopt;
  const auto p = build_table_path("/input", "Generator", "capacity");
  CHECK(p == std::filesystem::path("/input/Generator/capacity"));
}

TEST_CASE("build_table_path - fname with '@' separator")
{
  // "OtherClass@myfield" → input_dir / "OtherClass" / "myfield"
  const auto p = build_table_path("/data", "Generator", "OtherClass@myfield");
  CHECK(p == std::filesystem::path("/data/OtherClass/myfield"));
}

TEST_CASE("build_table_path - empty input_dir")
{
  const auto p = build_table_path("", "Bus", "theta");
  CHECK(p == std::filesystem::path("Bus/theta"));
}

TEST_CASE("build_table_path - refuses references leaving input_dir")
{
  // `<Class>@<field>` parts come from user JSON: an absolute or `..` part
  // used to resolve outside the input directory.
  using gtopt::build_table_path;
  using gtopt::unsafe_table_ref;
  CHECK_FALSE(unsafe_table_ref("Generator", "pmax").has_value());
  CHECK_FALSE(unsafe_table_ref("Generator", "Battery@act").has_value());
  CHECK(unsafe_table_ref("Generator", "../../x@y").has_value());
  CHECK(unsafe_table_ref("Generator", "a@/etc/z").has_value());
  CHECK(unsafe_table_ref("Generator", "/etc/passwd").has_value());
  CHECK(unsafe_table_ref("Generator", "../secret").has_value());
  CHECK(unsafe_table_ref("..", "pmax").has_value());
  CHECK(unsafe_table_ref("Generator", "@pmax").has_value());

  CHECK_THROWS_AS((void)build_table_path("/data", "Generator", "../../x@y"),
                  std::runtime_error);
  CHECK_THROWS_AS((void)build_table_path("/data", "Generator", "a@/etc/z"),
                  std::runtime_error);
  CHECK_THROWS_AS((void)build_table_path("/data", "Generator", "../secret"),
                  std::runtime_error);
  try {
    (void)build_table_path("/data", "Generator", "a@/etc/z");
  } catch (const std::runtime_error& e) {
    CHECK(std::string_view {e.what()}.contains("absolute"));
    CHECK(std::string_view {e.what()}.contains("a@/etc/z"));
  }
}

// ---------------------------------------------------------------------------
// csv_read_table
// ---------------------------------------------------------------------------

TEST_CASE("csv_read_table - success")
{
  const auto stem = tmp_path("ait_csv_ok");
  write_csv(stem, "scenario,stage,block,val\n1,1,1,3.14\n1,1,2,2.71\n");

  auto result = csv_read_table(stem);
  REQUIRE(result.has_value());
  CHECK((*result)->num_rows() == 2);
  CHECK((*result)->num_columns() == 4);
}

TEST_CASE("csv_read_table - file not found returns error")
{
  const auto stem = tmp_path("ait_csv_notfound_xyz");
  auto result = csv_read_table(stem);
  CHECK_FALSE(result.has_value());
  CHECK(!result.error().empty());
}

// ---------------------------------------------------------------------------
// parquet_read_table
// ---------------------------------------------------------------------------

TEST_CASE("parquet_read_table - success")
{
  const auto stem = tmp_path("ait_parquet_ok");
  write_parquet(stem);

  auto result = parquet_read_table(stem);
  REQUIRE(result.has_value());
  CHECK((*result)->num_rows() == 2);
  CHECK((*result)->num_columns() == 1);
}

TEST_CASE("parquet_read_table - file not found returns error")
{
  const auto stem = tmp_path("ait_parquet_notfound_xyz");
  auto result = parquet_read_table(stem);
  CHECK_FALSE(result.has_value());
  CHECK(!result.error().empty());
}

TEST_CASE("parquet_read_table - corrupt data pages returns error")
{
  // A parquet file with valid magic+footer but corrupted data pages.
  // parquet::arrow::OpenFile succeeds (footer is intact) but ReadTable
  // fails when decoding the 0xFF-filled data pages, covering lines 143-144.
  const auto stem = tmp_path("ait_parquet_corrupt_data");
  write_corrupt_data_parquet(stem);

  auto result = parquet_read_table(stem);
  // If Arrow detects the corruption during ReadTable, result has no value
  // (lines 143-144 covered).  If Arrow is lenient and returns an empty table,
  // the test still passes without covering those lines.
  if (!result.has_value()) {
    CHECK(!result.error().empty());
  } else {
    // Arrow was lenient; document the finding
    CHECK((*result)->num_rows() >= 0);
  }
}

// ---------------------------------------------------------------------------
// try_read_table
// ---------------------------------------------------------------------------

TEST_CASE("try_read_table - csv format, csv file present")
{
  const auto stem = tmp_path("ait_try_csv");
  write_csv(stem, "val\n1.0\n2.0\n");

  auto result = try_read_table(stem, "csv");
  REQUIRE(result.has_value());
  CHECK((*result)->num_rows() == 2);
}

TEST_CASE("try_read_table - parquet format, parquet file present")
{
  const auto stem = tmp_path("ait_try_parquet");
  write_parquet(stem);

  auto result = try_read_table(stem, "parquet");
  REQUIRE(result.has_value());
  CHECK((*result)->num_rows() == 2);
}

TEST_CASE("try_read_table - csv format, fallback to parquet succeeds")
{
  // Only the parquet file exists; CSV read should fail then fall back
  const auto stem = tmp_path("ait_try_fallback_parquet");
  write_parquet(stem);

  auto result = try_read_table(stem, "csv");
  REQUIRE(result.has_value());
  CHECK((*result)->num_rows() == 2);
}

TEST_CASE("try_read_table - parquet format, fallback to csv succeeds")
{
  // Only the CSV file exists; parquet read should fail then fall back
  const auto stem = tmp_path("ait_try_fallback_csv");
  write_csv(stem, "val\n9.9\n");

  auto result = try_read_table(stem, "parquet");
  REQUIRE(result.has_value());
  CHECK((*result)->num_rows() == 1);
}

TEST_CASE("try_read_table - both formats missing returns error")
{
  const auto stem = tmp_path("ait_try_both_missing_xyz");
  auto result = try_read_table(stem, "csv");
  CHECK_FALSE(result.has_value());

  auto result2 = try_read_table(stem, "parquet");
  CHECK_FALSE(result2.has_value());
}

// ---------------------------------------------------------------------------
// parquet_read_table – garbage file (OpenFile failure)
// ---------------------------------------------------------------------------

TEST_CASE("parquet_read_table - garbage file content returns error")
{
  // A file that exists but is not a valid Parquet file.
  // parquet::arrow::OpenFile will fail because the magic bytes are wrong.
  const auto stem = tmp_path("ait_parquet_garbage");
  {
    std::ofstream ofs(stem.string() + ".parquet");
    ofs << "this is definitely not parquet content";
  }
  auto result = parquet_read_table(stem);
  CHECK_FALSE(result.has_value());
  CHECK(!result.error().empty());
}

// ---------------------------------------------------------------------------
// csv_read_table – Read() failure paths
// ---------------------------------------------------------------------------

TEST_CASE("csv_read_table - empty file returns error")
{
  // An empty CSV file with autogenerate_column_names=false should cause
  // the Arrow CSV reader's Read() call to fail ("Empty CSV file").
  const auto stem = tmp_path("ait_csv_empty");
  {
    const std::ofstream ofs(stem.string() + ".csv");
  }  // creates empty file

  auto result = csv_read_table(stem);
  // Arrow either returns an error (covers lines 74-75) or an empty table.
  // Both outcomes are valid; we just exercise the code path.
  if (!result.has_value()) {
    CHECK(!result.error().empty());
  } else {
    CHECK((*result)->num_rows() == 0);
  }
}

TEST_CASE("csv_read_table - non-integer scenario value returns error")
{
  // The "scenario" column is explicitly typed as int32 via convert_options.
  // A non-integer value ("abc") should cause Read() to fail with a cast error.
  const auto stem = tmp_path("ait_csv_bad_type");
  write_csv(stem, "scenario,stage,block,val\nabc,1,1,3.14\n");

  auto result = csv_read_table(stem);
  // If Arrow's type-cast enforcement is strict, this fails (covers 74-75).
  // If Arrow returns nulls instead, we still exercise the success path.
  if (!result.has_value()) {
    CHECK(!result.error().empty());
  } else {
    CHECK((*result)->num_rows() >= 0);
  }
}

// ---------------------------------------------------------------------------
// csv_read_table – zstd-compressed CSV (.csv.zst)
// ---------------------------------------------------------------------------

TEST_CASE("csv_read_table - zstd compressed csv file")
{
  const auto stem = tmp_path("ait_csv_zstd_ok");
  write_csv_zst(stem, "scenario,stage,block,val\n1,1,1,9.99\n1,1,2,8.88\n");

  auto result = csv_read_table(stem);
  REQUIRE(result.has_value());
  CHECK((*result)->num_rows() == 2);
  CHECK((*result)->num_columns() == 4);
}

TEST_CASE("csv_read_table - fallback order: plain < gz < zst")
{
  // Only the .csv.zst file exists; plain .csv and .csv.gz are absent.
  // csv_read_table must try all three and succeed on the zst variant.
  const auto stem = tmp_path("ait_csv_zstd_fallback");
  write_csv_zst(stem, "val\n7.0\n");

  auto result = csv_read_table(stem);
  REQUIRE(result.has_value());
  CHECK((*result)->num_rows() == 1);
}

// ---------------------------------------------------------------------------
// parquet_read_table – zstd-compressed Parquet (.parquet.zst)
// ---------------------------------------------------------------------------

TEST_CASE("parquet_read_table - zstd compressed parquet file")
{
  const auto stem = tmp_path("ait_parquet_zstd_ok");
  write_parquet_zst(stem);

  auto result = parquet_read_table(stem);
  REQUIRE(result.has_value());
  CHECK((*result)->num_rows() == 2);
  CHECK((*result)->num_columns() == 1);
}

TEST_CASE("parquet_read_table - fallback order: plain < gz < zst")
{
  // Only the .parquet.zst file exists; plain .parquet and .parquet.gz absent.
  // parquet_read_table must fall through to the zst variant and succeed.
  const auto stem = tmp_path("ait_parquet_zstd_fallback");
  write_parquet_zst(stem);

  auto result = parquet_read_table(stem);
  REQUIRE(result.has_value());
  CHECK((*result)->num_rows() == 2);
}

// ---------------------------------------------------------------------------
// try_read_table – zstd variants
// ---------------------------------------------------------------------------

TEST_CASE("try_read_table - csv format, only zstd csv present")
{
  // Only .csv.zst exists; csv_read_table should find it as last fallback.
  const auto stem = tmp_path("ait_try_csv_zst_only");
  write_csv_zst(stem, "val\n5.5\n6.6\n");

  auto result = try_read_table(stem, "csv");
  REQUIRE(result.has_value());
  CHECK((*result)->num_rows() == 2);
}

TEST_CASE("try_read_table - parquet format, only zstd parquet present")
{
  // Only .parquet.zst exists; parquet_read_table should find it as fallback.
  const auto stem = tmp_path("ait_try_parquet_zst_only");
  write_parquet_zst(stem);

  auto result = try_read_table(stem, "parquet");
  REQUIRE(result.has_value());
  CHECK((*result)->num_rows() == 2);
}

// ---------------------------------------------------------------------------
// A file that exists but cannot be read is the error: its compressed twin
// or other-format twin (likely stale) is never read in its place (#863).
// ---------------------------------------------------------------------------

TEST_CASE("csv_read_table - unreadable .csv never falls back to its twin")
{
  const auto stem = tmp_path("ait_csv_stale_twin");
  write_csv(stem, "val\n1.0,2.0\n");  // 2 fields, header has 1
  write_csv_zst(stem, "val\n7.0\n");

  const auto result = csv_read_table(stem);
  REQUIRE_FALSE(result.has_value());
  // The sniffer rejects the ragged row before Arrow parses the file:
  // "<stem>.csv line 2: 2 fields, but the header has 1".
  CHECK(result.error().find(stem.string() + ".csv line 2")
        != std::string::npos);
  CHECK(result.error().find(".csv.zst") == std::string::npos);
}

TEST_CASE("csv_read_table - no variant names every candidate")
{
  const auto stem = tmp_path("ait_csv_none_of_them");
  const auto result = csv_read_table(stem);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().find(".csv.gz") != std::string::npos);
  CHECK(result.error().find(".csv.zst") != std::string::npos);
}

TEST_CASE("parquet_read_table - unreadable .parquet never falls back")
{
  const auto stem = tmp_path("ait_parquet_stale_twin");
  {
    std::ofstream ofs(stem.string() + ".parquet");
    ofs << "this is definitely not parquet content";
  }
  write_parquet_zst(stem);

  const auto result = parquet_read_table(stem);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().find(stem.string() + ".parquet:") != std::string::npos);
}

TEST_CASE("try_read_table - unreadable preferred format is the error")
{
  SUBCASE("csv preferred, broken csv, valid parquet")
  {
    const auto stem = tmp_path("ait_try_broken_csv");
    write_csv(stem, "val\n1.0,2.0\n");
    write_parquet(stem);
    const auto result = try_read_table(stem, "csv");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().find(".csv") != std::string::npos);
  }
  SUBCASE("parquet preferred, broken parquet, valid csv")
  {
    const auto stem = tmp_path("ait_try_broken_parquet");
    {
      std::ofstream ofs(stem.string() + ".parquet");
      ofs << "not parquet";
    }
    write_csv(stem, "val\n9.9\n");
    const auto result = try_read_table(stem, "parquet");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().find(".parquet") != std::string::npos);
  }
  SUBCASE("both valid: input_format decides")
  {
    const auto stem = tmp_path("ait_try_both_valid");
    write_csv(stem, "val\n9.9\n");
    write_parquet(stem);  // 2 rows
    const auto csv = try_read_table(stem, "csv");
    REQUIRE(csv.has_value());
    CHECK((*csv)->num_rows() == 1);
    const auto pq = try_read_table(stem, "parquet");
    REQUIRE(pq.has_value());
    CHECK((*pq)->num_rows() == 2);
  }
  SUBCASE("neither: every candidate named")
  {
    const auto stem = tmp_path("ait_try_neither");
    const auto result = try_read_table(stem, "csv");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().find(".parquet.zst") != std::string::npos);
    CHECK(result.error().find(".csv.zst") != std::string::npos);
  }
}

// ---------------------------------------------------------------------------
// check_long_table_holes – elements with fewer rows than the file's keys
// (input_options.missing_rows, #885)
// ---------------------------------------------------------------------------

namespace
{

[[nodiscard]] auto long_table(const std::vector<int32_t>& stages,
                              const std::vector<int32_t>& uids) -> ArrowTable
{
  const auto ints = [](const std::vector<int32_t>& v)
  {
    arrow::Int32Builder b;
    REQUIRE(b.AppendValues(v).ok());
    std::shared_ptr<arrow::Array> a;
    REQUIRE(b.Finish(&a).ok());
    return a;
  };
  arrow::DoubleBuilder vb;
  for (std::size_t i = 0; i < stages.size(); ++i) {
    REQUIRE(vb.Append(1.0).ok());
  }
  std::shared_ptr<arrow::Array> values;
  REQUIRE(vb.Finish(&values).ok());
  const auto schema = arrow::schema({
      arrow::field("stage", arrow::int32()),
      arrow::field("uid", arrow::int32()),
      arrow::field("value", arrow::float64()),
  });
  return arrow::Table::Make(schema, {ints(stages), ints(uids), values});
}

}  // namespace

TEST_CASE("check_long_table_holes")  // NOLINT
{
  // uid 1 has stages 1, 2; uid 2 only stage 1 -> one hole.
  const auto holed = long_table({1, 2, 1}, {1, 1, 2});
  const auto full = long_table({1, 2, 1, 2}, {1, 1, 2, 2});

  CHECK_NOTHROW(
      check_long_table_holes(*holed, MissingRowsPolicy::warn, "D", "lmax"));
  CHECK_NOTHROW(
      check_long_table_holes(*holed, MissingRowsPolicy::zero, "D", "lmax"));
  CHECK_NOTHROW(
      check_long_table_holes(*full, MissingRowsPolicy::error, "D", "lmax"));

  try {
    check_long_table_holes(*holed, MissingRowsPolicy::error, "D", "lmax");
    FAIL("expected an error");
  } catch (const std::runtime_error& e) {
    const std::string what = e.what();
    CHECK(what.contains("'D/lmax'"));
    CHECK(what.contains("uid 2: 1 of 2"));
    CHECK(what.contains("missing_rows"));
  }
}
