// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_arrow_input_hardening.cpp
 * @brief     Regression tests from the input-parser audit (2026-11-29)
 *
 * External Parquet / CSV files must never be trusted for their column
 * types, their chunking (row groups) or their decompressed size:
 *
 *  - ApertureDataCache wide layout read every `uid:N` column through an
 *    unchecked `static_pointer_cast<DoubleArray>` and only `chunk(0)`:
 *    an int32 value column (also produced by pivoting a long file whose
 *    `value` is integer) was read as 8-byte doubles over a 4-byte buffer
 *    (heap over-read); chunk(0) was assumed to hold every row;
 *  - a `.parquet.zst` / `.csv.gz` variant expanded without bound, so a
 *    few-KB file bypassed `resource_limits.max_input_file_size`;
 *  - a malformed long table in `aperture_directory` threw in a loader
 *    thread or in the noexcept SDDPMethod constructor (SIGABRT); it is an
 *    input error that names the file (gtopt 1.5.0).
 *
 * Arrow 24 -> 26.0.1 (audit 2026-12-01) pins two upstream reader fixes
 * on gtopt's own read path (parquet_read_table):
 *
 *  - GH-53518 (26.0.1): a column chunk whose codec id is unknown was
 *    read as UNCOMPRESSED (bytes reinterpreted); it must be refused;
 *  - GH-51238 (26.0.0): schema nesting deeper than
 *    `parquet::kDefaultSchemaDepthLimit` (100) is refused with a Status
 *    instead of recursing without bound (stack overflow on crafted
 *    footers).
 */

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <arrow/io/compressed.h>
#include <arrow/util/compression.h>
#include <doctest/doctest.h>
#include <gtopt/aperture_data_cache.hpp>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/error.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <parquet/arrow/writer.h>
#include <parquet/properties.h>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

void write_table(const arrow::Table& table,
                 const std::filesystem::path& path,
                 int64_t row_group_rows = int64_t {1'048'576})
{
  std::filesystem::create_directories(path.parent_path());
  auto out = arrow::io::FileOutputStream::Open(path.string());
  REQUIRE(out.ok());
  REQUIRE(parquet::arrow::WriteTable(
              table, arrow::default_memory_pool(), *out, row_group_rows)
              .ok());
  REQUIRE((*out)->Close().ok());
}

template<typename Builder, typename T>
auto make_array(const std::vector<T>& values) -> std::shared_ptr<arrow::Array>
{
  Builder builder;
  REQUIRE(builder.AppendValues(values).ok());
  std::shared_ptr<arrow::Array> out;
  REQUIRE(builder.Finish(&out).ok());
  return out;
}

auto lookup(const ApertureDataCache& cache, int scen, int stage, int block)
    -> double
{
  return cache
      .lookup("Flow",
              "RIVER",
              make_uid<Scenario>(scen),
              make_uid<Stage>(stage),
              make_uid<Block>(block))
      .value_or(-1.0);
}

}  // namespace

TEST_CASE("ApertureDataCache wide int32 value column is widened")  // NOLINT
{
  // Large enough that reading the int32 buffer as doubles leaves Arrow's
  // 64-byte padding (ASan heap-buffer-overflow before the fix).
  constexpr int32_t n = 4096;
  std::vector<int32_t> stages(n);
  std::vector<int32_t> blocks(n, 1);
  std::vector<int32_t> values(n);
  for (int32_t i = 0; i < n; ++i) {
    stages[static_cast<std::size_t>(i)] = i + 1;
    values[static_cast<std::size_t>(i)] = 10 * (i + 1);
  }
  const auto dir = gtopt::test::unique_test_dir("aperture_wide_int");
  const auto table =
      arrow::Table::Make(arrow::schema({
                             arrow::field("stage", arrow::int32()),
                             arrow::field("block", arrow::int32()),
                             arrow::field("uid:1", arrow::int32()),
                         }),
                         {
                             make_array<arrow::Int32Builder, int32_t>(stages),
                             make_array<arrow::Int32Builder, int32_t>(blocks),
                             make_array<arrow::Int32Builder, int32_t>(values),
                         });
  write_table(*table, dir / "Flow" / "RIVER.parquet");

  const ApertureDataCache cache(dir);
  CHECK(lookup(cache, 1, 1, 1) == doctest::Approx(10.0));
  CHECK(lookup(cache, 1, 2, 1) == doctest::Approx(20.0));
  CHECK(lookup(cache, 1, n, 1) == doctest::Approx(10.0 * n));
  std::filesystem::remove_all(dir);
}

TEST_CASE("ApertureDataCache long file with integer value")  // NOLINT
{
  // Not the long-direct shape (value is int32), so it goes through
  // pivot_long_to_wide, which emits int32 `uid:N` columns.
  const auto dir = gtopt::test::unique_test_dir("aperture_long_int");
  const auto table = arrow::Table::Make(
      arrow::schema({
          arrow::field("stage", arrow::int32()),
          arrow::field("block", arrow::int32()),
          arrow::field("uid", arrow::int32()),
          arrow::field("value", arrow::int32()),
      }),
      {
          make_array<arrow::Int32Builder, int32_t>({1, 1, 1, 1}),
          make_array<arrow::Int32Builder, int32_t>({1, 2, 1, 2}),
          make_array<arrow::Int32Builder, int32_t>({1, 1, 2, 2}),
          make_array<arrow::Int32Builder, int32_t>({11, 12, 21, 22}),
      });
  write_table(*table, dir / "Flow" / "RIVER.parquet");

  const ApertureDataCache cache(dir);
  CHECK(lookup(cache, 1, 1, 1) == doctest::Approx(11.0));
  CHECK(lookup(cache, 1, 1, 2) == doctest::Approx(12.0));
  CHECK(lookup(cache, 2, 1, 1) == doctest::Approx(21.0));
  CHECK(lookup(cache, 2, 1, 2) == doctest::Approx(22.0));
  std::filesystem::remove_all(dir);
}

TEST_CASE("ApertureDataCache multi-row-group wide file")  // NOLINT
{
  // Row groups of 2 rows -> 3 chunks per column; every row must load.
  const auto dir = gtopt::test::unique_test_dir("aperture_rowgroups");
  const auto table = arrow::Table::Make(
      arrow::schema({
          arrow::field("stage", arrow::int32()),
          arrow::field("block", arrow::int32()),
          arrow::field("uid:1", arrow::float64()),
      }),
      {
          make_array<arrow::Int32Builder, int32_t>({1, 1, 2, 2, 3, 3}),
          make_array<arrow::Int32Builder, int32_t>({1, 2, 1, 2, 1, 2}),
          make_array<arrow::DoubleBuilder, double>({1., 2., 3., 4., 5., 6.}),
      });
  write_table(*table, dir / "Flow" / "RIVER.parquet", /*row_group_rows=*/2);

  const ApertureDataCache cache(dir);
  CHECK(lookup(cache, 1, 1, 1) == doctest::Approx(1.0));
  CHECK(lookup(cache, 1, 2, 2) == doctest::Approx(4.0));
  CHECK(lookup(cache, 1, 3, 2) == doctest::Approx(6.0));
  std::filesystem::remove_all(dir);
}

TEST_CASE("ApertureDataCache rejects a string value column")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("aperture_wide_str");
  const auto table = arrow::Table::Make(
      arrow::schema({
          arrow::field("stage", arrow::int32()),
          arrow::field("block", arrow::int32()),
          arrow::field("uid:1", arrow::utf8()),
      }),
      {
          make_array<arrow::Int32Builder, int32_t>({1}),
          make_array<arrow::Int32Builder, int32_t>({1}),
          make_array<arrow::StringBuilder, std::string>({"12345678"}),
      });
  write_table(*table, dir / "Flow" / "RIVER.parquet");

  const ApertureDataCache cache(dir);
  CHECK(lookup(cache, 1, 1, 1) == doctest::Approx(-1.0));  // not loaded
  std::filesystem::remove_all(dir);
}

TEST_CASE("ApertureDataCache rejects a string stage column")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("aperture_stage_str");
  const auto table = arrow::Table::Make(
      arrow::schema({
          arrow::field("stage", arrow::utf8()),
          arrow::field("block", arrow::int32()),
          arrow::field("uid:1", arrow::float64()),
      }),
      {
          make_array<arrow::StringBuilder, std::string>({"x"}),
          make_array<arrow::Int32Builder, int32_t>({1}),
          make_array<arrow::DoubleBuilder, double>({1.0}),
      });
  write_table(*table, dir / "Flow" / "RIVER.parquet");

  const ApertureDataCache cache(dir);
  CHECK(lookup(cache, 1, 1, 1) == doctest::Approx(-1.0));
  std::filesystem::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "a malformed long table in aperture_directory is an input error")
{
  // A long table whose `value` is a string or whose `uid` is a float made
  // the loader throw: in a worker thread (2 files) or inside the noexcept
  // SDDPMethod constructor (1 file), std::terminate either way (SIGABRT,
  // no output).
  const auto long_table = [](const std::shared_ptr<arrow::Array>& uid,
                             const std::shared_ptr<arrow::Array>& value)
  {
    return arrow::Table::Make(arrow::schema({
                                  arrow::field("stage", arrow::int32()),
                                  arrow::field("block", arrow::int32()),
                                  arrow::field("uid", uid->type()),
                                  arrow::field("value", value->type()),
                              }),
                              {
                                  make_array<arrow::Int32Builder, int32_t>({1}),
                                  make_array<arrow::Int32Builder, int32_t>({1}),
                                  uid,
                                  value,
                              });
  };
  const auto good = long_table(make_array<arrow::Int32Builder, int32_t>({1}),
                               make_array<arrow::DoubleBuilder, double>({7.0}));
  const auto string_value =
      long_table(make_array<arrow::Int32Builder, int32_t>({1}),
                 make_array<arrow::StringBuilder, std::string>({"abc"}));
  const auto float_uid =
      long_table(make_array<arrow::DoubleBuilder, double>({1.5}),
                 make_array<arrow::DoubleBuilder, double>({7.0}));

  for (const auto& bad : {string_value, float_uid}) {
    for (const bool two_files : {false, true}) {
      CAPTURE(bad->schema()->ToString());
      CAPTURE(two_files);
      const auto dir = gtopt::test::unique_test_dir("aperture_malformed");
      write_table(*bad, dir / "Flow" / "BADRIVER.parquet");
      if (two_files) {
        write_table(*good, dir / "Flow" / "RIVER.parquet");
      }

      const ApertureDataCache cache(dir);
      CHECK(cache.load_error().value_or("").contains("BADRIVER.parquet"));
      CHECK(cache.empty());

      auto planning = make_2phase_2scenario_planning();
      planning.options.sddp_options.aperture_directory = dir.string();
      PlanningLP plp(std::move(planning));
      SDDPOptions opts = gtopt::test::engine_sddp_options();
      opts.max_iterations = 1;
      opts.enable_api = false;
      SDDPMethod sddp(plp, opts);
      const auto results = sddp.solve();
      REQUIRE_FALSE(results.has_value());
      CHECK(results.error().code == ErrorCode::InvalidInput);
      CHECK(results.error().message.contains("BADRIVER.parquet"));
      std::filesystem::remove_all(dir);
    }
  }

  // Two malformed files: the first one in path order is named.
  const auto dir = gtopt::test::unique_test_dir("aperture_malformed2");
  write_table(*string_value, dir / "Flow" / "B.parquet");
  write_table(*float_uid, dir / "Flow" / "A.parquet");
  const ApertureDataCache cache(dir);
  const auto why = cache.load_error().value_or("");
  CHECK(why.contains("A.parquet"));
  CHECK(why.contains("1 more file(s) failed"));
  std::filesystem::remove_all(dir);
}

namespace
{

/// Write @p payload to @p path compressed with @p codec_type.
void write_compressed_file(const std::filesystem::path& path,
                           const std::string& payload,
                           arrow::Compression::type codec_type)
{
  std::filesystem::create_directories(path.parent_path());
  auto codec = arrow::util::Codec::Create(codec_type);
  REQUIRE(codec.ok());
  auto raw = arrow::io::FileOutputStream::Open(path.string());
  REQUIRE(raw.ok());
  auto stream = arrow::io::CompressedOutputStream::Make(codec->get(), *raw);
  REQUIRE(stream.ok());
  REQUIRE((*stream)->Write(payload.data(), std::ssize(payload)).ok());
  REQUIRE((*stream)->Close().ok());
}

}  // namespace

TEST_CASE("Compressed input respects max_decompressed_bytes")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("decompress_cap");

  // 4 MiB of CSV rows compress to a few KiB.
  std::string csv = "block,uid:1\n";
  while (csv.size() < (std::size_t {4} << 20U)) {
    csv += "1,0.0\n";
  }
  constexpr std::uint64_t cap = std::uint64_t {1} << 20U;

  SUBCASE("csv.gz")
  {
    write_compressed_file(dir / "t.csv.gz", csv, arrow::Compression::GZIP);
    CHECK(std::filesystem::file_size(dir / "t.csv.gz") < cap);
    CHECK(csv_read_table(dir / "t").has_value());  // no cap: reads
    const auto capped = csv_read_table(dir / "t", {}, cap);
    REQUIRE_FALSE(capped.has_value());
    CHECK(capped.error().find("max_input_file_size") != std::string::npos);
    CHECK(csv_read_table(dir / "t", {}, cap << 6U).has_value());
  }

  SUBCASE("csv.zst")
  {
    write_compressed_file(dir / "t.csv.zst", csv, arrow::Compression::ZSTD);
    CHECK_FALSE(csv_read_table(dir / "t", {}, cap).has_value());
    CHECK(csv_read_table(dir / "t", {}, cap << 6U).has_value());
  }

  SUBCASE("plain parquet, constant column")
  {
    // 2^20 equal doubles: a few KB on disk (dictionary + run lengths),
    // 8 MiB in memory.  The cap applies to the decoded size.
    const std::vector<double> values(std::size_t {1} << 20U, 5.0);
    const auto table = arrow::Table::Make(
        arrow::schema({arrow::field("uid:1", arrow::float64())}),
        {make_array<arrow::DoubleBuilder, double>(values)});
    write_table(*table, dir / "c.parquet");
    REQUIRE(std::filesystem::file_size(dir / "c.parquet") < cap);
    CHECK(parquet_read_table(dir / "c").has_value());  // no cap: reads
    const auto capped = parquet_read_table(dir / "c", {}, cap);
    REQUIRE_FALSE(capped.has_value());
    CHECK(capped.error().find("max_input_file_size") != std::string::npos);
    CHECK(capped.error().find("c.parquet") != std::string::npos);
    CHECK(parquet_read_table(dir / "c", {}, cap << 6U).has_value());
  }

  SUBCASE("parquet.zst")
  {
    // A valid parquet payload that is larger than the cap once expanded.
    std::vector<double> values(std::size_t {1} << 19U, 0.0);
    const auto table = arrow::Table::Make(
        arrow::schema({arrow::field("uid:1", arrow::float64())}),
        {make_array<arrow::DoubleBuilder, double>(values)});
    const auto plain = dir / "p.parquet";
    std::filesystem::create_directories(dir);
    auto out = arrow::io::FileOutputStream::Open(plain.string());
    REQUIRE(out.ok());
    auto props = parquet::WriterProperties::Builder()
                     .compression(parquet::Compression::UNCOMPRESSED)
                     ->disable_dictionary()
                     ->build();
    REQUIRE(parquet::arrow::WriteTable(
                *table, arrow::default_memory_pool(), *out, 1'048'576, props)
                .ok());
    REQUIRE((*out)->Close().ok());
    std::string bytes;
    {
      // Closed before the remove: Windows cannot delete an open file.
      std::ifstream in(plain, std::ios::binary);
      bytes.assign(std::istreambuf_iterator<char>(in),
                   std::istreambuf_iterator<char>());
    }
    std::filesystem::remove(plain);
    REQUIRE(bytes.size() > cap);
    write_compressed_file(
        dir / "p.parquet.zst", bytes, arrow::Compression::ZSTD);

    CHECK(parquet_read_table(dir / "p").has_value());
    const auto capped = parquet_read_table(dir / "p", {}, cap);
    REQUIRE_FALSE(capped.has_value());
    CHECK(capped.error().find("max_input_file_size") != std::string::npos);
    CHECK(parquet_read_table(dir / "p", {}, cap << 6U).has_value());
  }

  std::filesystem::remove_all(dir);
}

namespace
{

auto read_bytes(const std::filesystem::path& path) -> std::string
{
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_bytes(const std::filesystem::path& path, const std::string& bytes)
{
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(bytes.data(), std::ssize(bytes));
  REQUIRE(out.good());
}

/// Write one uncompressed, PLAIN-encoded float64 column @p name.
void write_plain_double_column(const std::filesystem::path& path,
                               const std::string& name,
                               const std::vector<double>& values)
{
  std::filesystem::create_directories(path.parent_path());
  const auto table =
      arrow::Table::Make(arrow::schema({arrow::field(name, arrow::float64())}),
                         {make_array<arrow::DoubleBuilder, double>(values)});
  auto out = arrow::io::FileOutputStream::Open(path.string());
  REQUIRE(out.ok());
  auto props = parquet::WriterProperties::Builder()
                   .compression(parquet::Compression::UNCOMPRESSED)
                   ->disable_dictionary()
                   ->disable_statistics()
                   ->build();
  REQUIRE(parquet::arrow::WriteTable(
              *table, arrow::default_memory_pool(), *out, 1'048'576, props)
              .ok());
  REQUIRE((*out)->Close().ok());
}

/// Rewrite the codec of column @p name in the Thrift-compact footer of
/// an uncompressed Parquet file to @p codec_id (< 64, one zigzag byte).
///
/// ColumnMetaData serialises field 3 (path_in_schema: list<binary>) and
/// then field 4 (codec: i32), so a one-element path is
/// `0x18 <len> <name>` followed by `0x15 0x00` (field delta 1, i32,
/// zigzag(UNCOMPRESSED = 0)).  Returns false when the pattern is absent.
auto patch_footer_codec(const std::filesystem::path& path,
                        const std::string& name,
                        int codec_id) -> bool
{
  auto bytes = read_bytes(path);
  if (bytes.size() < 12 || bytes.substr(bytes.size() - 4) != "PAR1") {
    return false;
  }
  // Little-endian u32 footer length just before the trailing "PAR1".
  const auto tail = std::as_bytes(std::span {bytes}).last(8);
  const std::size_t footer_len = std::to_integer<std::size_t>(tail[0])
      | (std::to_integer<std::size_t>(tail[1]) << 8U)
      | (std::to_integer<std::size_t>(tail[2]) << 16U)
      | (std::to_integer<std::size_t>(tail[3]) << 24U);
  const std::size_t footer_start = bytes.size() - 8 - footer_len;

  std::string pattern;
  pattern += '\x18';
  pattern += static_cast<char>(name.size());
  pattern += name;
  pattern += '\x15';
  pattern += '\x00';
  const auto pos = bytes.find(pattern, footer_start);
  if (pos == std::string::npos || pos >= bytes.size() - 8) {
    return false;
  }
  bytes[pos + pattern.size() - 1] =
      static_cast<char>(static_cast<unsigned>(codec_id) << 1U);  // zigzag
  write_bytes(path, bytes);
  return true;
}

/// Arrow type `struct<f: struct<f: ... float64>>` with @p depth structs.
auto nested_struct_array(int depth) -> std::shared_ptr<arrow::Array>
{
  std::shared_ptr<arrow::Array> arr =
      make_array<arrow::DoubleBuilder, double>({1.0, 2.0});
  for (int i = 0; i < depth; ++i) {
    auto made =
        arrow::StructArray::Make({arr}, {arrow::field("f", arr->type())});
    REQUIRE(made.ok());
    arr = *made;
  }
  return arr;
}

}  // namespace

TEST_CASE("parquet_read_table refuses an unknown compression codec")  // NOLINT
{
  // GH-53518 (Arrow 26.0.1): before it, an unknown codec id was treated
  // as UNCOMPRESSED, so the page bytes were decoded as if plain.
  const auto dir = gtopt::test::unique_test_dir("unknown_codec");
  const auto stem = dir / "t";
  const auto file = dir / "t.parquet";
  const std::vector<double> values {1.5, 2.5, 3.5, 4.5};
  write_plain_double_column(file, "uid:1", values);

  // Control: the untouched file reads back.
  {
    const auto good = parquet_read_table(stem);
    REQUIRE(good.has_value());
    CHECK((*good)->num_rows() == 4);
  }

  SUBCASE("codec id 42 (not a Parquet codec)")
  {
    REQUIRE(patch_footer_codec(file, "uid:1", 42));
  }
  SUBCASE("codec id 63 (largest one-byte zigzag)")
  {
    REQUIRE(patch_footer_codec(file, "uid:1", 63));
  }

  const auto bad = parquet_read_table(stem);
  REQUIRE_FALSE(bad.has_value());
  // The Arrow reason reaches the caller (not only "can't open").
  CHECK(bad.error().find("t.parquet:") != std::string::npos);
  CHECK(bad.error().find("compression codec") != std::string::npos);
  std::filesystem::remove_all(dir);
}

TEST_CASE("parquet_read_table refuses an over-deep nested schema")  // NOLINT
{
  // GH-51238 (Arrow 26.0.0): schema nesting deeper than the reader's
  // depth limit is a clean Status, not unbounded recursion.  The C++
  // writer does not store the ARROW:schema blob by default, so the
  // refusal comes from the Parquet schema itself (Arrow 24 read it).
  const auto dir = gtopt::test::unique_test_dir("deep_schema");
  const auto write_nested = [&](const std::filesystem::path& path, int depth)
  {
    const auto arr = nested_struct_array(depth);
    const auto table = arrow::Table::Make(
        arrow::schema({arrow::field("uid:1", arr->type())}), {arr});
    auto out = arrow::io::FileOutputStream::Open(path.string());
    REQUIRE(out.ok());
    REQUIRE(parquet::arrow::WriteTable(
                *table, arrow::default_memory_pool(), *out, 1'048'576)
                .ok());
    REQUIRE((*out)->Close().ok());
  };
  std::filesystem::create_directories(dir);

  SUBCASE("shallow nesting is still read")
  {
    write_nested(dir / "shallow.parquet", 4);
    const auto ok = parquet_read_table(dir / "shallow");
    REQUIRE(ok.has_value());
    CHECK((*ok)->num_rows() == 2);
  }

  SUBCASE("nesting beyond the default limit is refused")
  {
    const int depth = parquet::kDefaultSchemaDepthLimit + 50;
    write_nested(dir / "deep.parquet", depth);
    const auto bad = parquet_read_table(dir / "deep");
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().find("deep.parquet:") != std::string::npos);
    CHECK(bad.error().find("too deeply nested") != std::string::npos);
  }

  std::filesystem::remove_all(dir);
}

TEST_CASE("ApertureDataCache warns on a missing aperture_directory")  // NOLINT
{
  // #893: an explicit aperture_directory that names nothing used to fall
  // back to input_directory silently.
  const auto dir = gtopt::test::unique_test_dir("no_aperture_dir") / "nope";
  const gtopt::test::LogCapture logs;
  const ApertureDataCache cache {dir};
  CHECK(cache.empty());
  CHECK(logs.contains("does not exist"));
  CHECK(logs.contains(dir.string()));
}

TEST_CASE("Input table warnings name the file")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("input_warnings");
  const auto stem = dir / "t";

  SUBCASE("both formats present: the ignored one is named")
  {
    {
      std::ofstream ofs(stem.string() + ".csv");
      ofs << "val\n1.0\n";
    }
    write_plain_double_column(dir / "t.parquet", "val", {1.0, 2.0});
    const gtopt::test::LogCapture logs;
    const auto table = try_read_table(stem, "csv");
    REQUIRE(table.has_value());
    CHECK((*table)->num_rows() == 1);
    CHECK(logs.contains("both Parquet and CSV"));
  }
  SUBCASE("missing rows warn once naming the file")
  {
    arrow::Int32Builder sb;
    arrow::Int32Builder ub;
    arrow::DoubleBuilder vb;
    REQUIRE(sb.AppendValues(std::vector<int32_t> {1, 2, 1}).ok());
    REQUIRE(ub.AppendValues(std::vector<int32_t> {1, 1, 2}).ok());
    REQUIRE(vb.AppendValues(std::vector<double> {1.0, 2.0, 3.0}).ok());
    std::shared_ptr<arrow::Array> s;
    std::shared_ptr<arrow::Array> u;
    std::shared_ptr<arrow::Array> v;
    REQUIRE(sb.Finish(&s).ok());
    REQUIRE(ub.Finish(&u).ok());
    REQUIRE(vb.Finish(&v).ok());
    const auto table = arrow::Table::Make(
        arrow::schema({arrow::field("stage", arrow::int32()),
                       arrow::field("uid", arrow::int32()),
                       arrow::field("value", arrow::float64())}),
        {s, u, v});
    const gtopt::test::LogCapture logs;
    check_long_table_holes(*table, MissingRowsPolicy::warn, "Demand", "lmax");
    CHECK(logs.contains("'Demand/lmax'"));
    CHECK(logs.contains("uid 2"));
  }

  std::filesystem::remove_all(dir);
}

namespace
{

/// True when this process holds an open descriptor on @p path.  Linux
/// reads /proc/self/fd; elsewhere it returns false (the delete check of
/// the test below is the portable part).
[[nodiscard]] bool arrow_close_file_is_open(const std::filesystem::path& path)
{
#ifdef __linux__
  std::error_code ec;
  const auto want = std::filesystem::canonical(path, ec);
  if (ec) {
    return false;
  }
  for (const auto& entry :
       std::filesystem::directory_iterator("/proc/self/fd", ec))
  {
    std::error_code lec;
    const auto target = std::filesystem::read_symlink(entry.path(), lec);
    if (!lec && target == want) {
      return true;
    }
  }
#else
  static_cast<void>(path);
#endif
  return false;
}

}  // namespace

TEST_CASE("Arrow readers close their input once the read is done")  // NOLINT
{
  // Windows refuses to delete a file that still has an open handle, so
  // every read must release its input before returning, even while the
  // returned table is alive.  Linux: no descriptor on the file is left.
  const auto dir = gtopt::test::unique_test_dir("arrow_close_input");
  const auto table = arrow::Table::Make(
      arrow::schema({
          arrow::field("block", arrow::int32()),
          arrow::field("uid:1", arrow::float64()),
      }),
      {
          make_array<arrow::Int32Builder, int32_t>({1, 2}),
          make_array<arrow::DoubleBuilder, double>({1.5, 2.5}),
      });

  SUBCASE("plain parquet")
  {
    write_table(*table, dir / "p.parquet");
    const auto t = parquet_read_table(dir / "p");
    REQUIRE(t.has_value());
    CHECK_FALSE(arrow_close_file_is_open(dir / "p.parquet"));
    CHECK(std::filesystem::remove(dir / "p.parquet"));
    CHECK((*t)->num_rows() == 2);
  }

  SUBCASE("unreadable parquet (error path)")
  {
    {
      std::ofstream out(dir / "bad.parquet", std::ios::binary);
      out << "not a parquet file at all";
    }
    const auto t = parquet_read_table(dir / "bad");
    CHECK_FALSE(t.has_value());
    CHECK_FALSE(arrow_close_file_is_open(dir / "bad.parquet"));
    CHECK(std::filesystem::remove(dir / "bad.parquet"));
  }

  SUBCASE("plain csv")
  {
    {
      std::ofstream out(dir / "c.csv");
      out << "block,uid:1\n1,1.5\n2,2.5\n";
    }
    const auto t = csv_read_table(dir / "c");
    REQUIRE(t.has_value());
    CHECK_FALSE(arrow_close_file_is_open(dir / "c.csv"));
    CHECK(std::filesystem::remove(dir / "c.csv"));
    CHECK((*t)->num_rows() == 2);
  }

  SUBCASE("zstd csv, streamed and capped")
  {
    write_compressed_file(
        dir / "z.csv.zst", "block,uid:1\n1,1.5\n", arrow::Compression::ZSTD);
    const auto streamed = csv_read_table(dir / "z");
    REQUIRE(streamed.has_value());
    const auto capped = csv_read_table(dir / "z", {}, std::uint64_t {1} << 20U);
    REQUIRE(capped.has_value());
    CHECK_FALSE(arrow_close_file_is_open(dir / "z.csv.zst"));
    CHECK(std::filesystem::remove(dir / "z.csv.zst"));
  }

  std::filesystem::remove_all(dir);
}
