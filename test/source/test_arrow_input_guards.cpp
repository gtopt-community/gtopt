// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include <arrow/api.h>
#include <doctest/doctest.h>
#include <gtopt/arrow_input_guards.hpp>

using namespace gtopt;

namespace test_arrow_input_guards_ns
{
namespace
{

[[nodiscard]] std::shared_ptr<arrow::Table> make_table(
    const std::vector<double>& values)
{
  arrow::DoubleBuilder builder;
  REQUIRE(builder.AppendValues(values).ok());
  std::shared_ptr<arrow::Array> array;
  REQUIRE(builder.Finish(&array).ok());
  auto schema = arrow::schema({arrow::field("v", arrow::float64())});
  return arrow::Table::Make(schema, {array});
}

[[nodiscard]] std::shared_ptr<arrow::Table> make_float_table(
    const std::vector<float>& values)
{
  arrow::FloatBuilder builder;
  REQUIRE(builder.AppendValues(values).ok());
  std::shared_ptr<arrow::Array> array;
  REQUIRE(builder.Finish(&array).ok());
  auto schema = arrow::schema({arrow::field("v32", arrow::float32())});
  return arrow::Table::Make(schema, {array});
}

}  // namespace

TEST_CASE("arrow_nan_guard: accepts finite, infinity, and empty Float64")
{
  SUBCASE("all-finite passes")
  {
    auto table = make_table({1.0, -2.0, 3.14, 0.0});
    CHECK_NOTHROW(reject_nan_in_float_columns(*table, "test.parquet"));
  }

  SUBCASE("positive and negative infinity pass")
  {
    constexpr auto inf = std::numeric_limits<double>::infinity();
    auto table = make_table({inf, -inf, 1.0});
    CHECK_NOTHROW(reject_nan_in_float_columns(*table, "test.parquet"));
  }

  SUBCASE("empty column passes")
  {
    auto table = make_table({});
    CHECK_NOTHROW(reject_nan_in_float_columns(*table, "test.parquet"));
  }
}

TEST_CASE("arrow_nan_guard: throws on Float64 NaN with file/column/row context")
{
  constexpr auto nan = std::numeric_limits<double>::quiet_NaN();
  auto table = make_table({1.0, 2.0, nan, 4.0});

  std::string what;
  try {
    reject_nan_in_float_columns(*table, "my_input.parquet");
    FAIL("expected std::runtime_error");
  } catch (const std::runtime_error& e) {
    what = e.what();
  }

  CHECK(what.find("my_input.parquet") != std::string::npos);
  CHECK(what.find("'v'") != std::string::npos);
  CHECK(what.find("row 2") != std::string::npos);
  CHECK(what.find("NaN") != std::string::npos);
}

TEST_CASE("arrow_nan_guard: detects Float32 NaN too")
{
  constexpr auto nan_f = std::numeric_limits<float>::quiet_NaN();
  auto table = make_float_table({0.5F, nan_f});

  CHECK_THROWS_AS(reject_nan_in_float_columns(*table, "f32.parquet"),
                  std::runtime_error);
}

TEST_CASE("arrow_nan_guard: ignores non-floating-point columns (int64, string)")
{
  arrow::Int64Builder ib;
  REQUIRE(ib.AppendValues({1, 2, 3}).ok());
  std::shared_ptr<arrow::Array> iarr;
  REQUIRE(ib.Finish(&iarr).ok());

  arrow::StringBuilder sb;
  REQUIRE(sb.AppendValues({"a", "b", "c"}).ok());
  std::shared_ptr<arrow::Array> sarr;
  REQUIRE(sb.Finish(&sarr).ok());

  auto schema = arrow::schema({
      arrow::field("i", arrow::int64()),
      arrow::field("s", arrow::utf8()),
  });
  auto table = arrow::Table::Make(schema, {iarr, sarr});

  CHECK_NOTHROW(reject_nan_in_float_columns(*table, "noints.parquet"));
}

TEST_CASE("arrow_nan_guard: scans multi-chunk Float64 columns")
{
  constexpr auto nan = std::numeric_limits<double>::quiet_NaN();
  // Build chunk 1: [1.0, 2.0], chunk 2: [3.0, nan, 5.0]
  arrow::DoubleBuilder b1;
  REQUIRE(b1.AppendValues({1.0, 2.0}).ok());
  std::shared_ptr<arrow::Array> a1;
  REQUIRE(b1.Finish(&a1).ok());

  arrow::DoubleBuilder b2;
  REQUIRE(b2.AppendValues({3.0, nan, 5.0}).ok());
  std::shared_ptr<arrow::Array> a2;
  REQUIRE(b2.Finish(&a2).ok());

  auto chunked =
      std::make_shared<arrow::ChunkedArray>(arrow::ArrayVector {a1, a2});
  auto schema = arrow::schema({arrow::field("v", arrow::float64())});
  auto table = arrow::Table::Make(schema, {chunked});

  std::string what;
  try {
    reject_nan_in_float_columns(*table, "chunked.parquet");
    FAIL("expected std::runtime_error");
  } catch (const std::runtime_error& e) {
    what = e.what();
  }
  // chunk 1 has 2 rows; NaN is at chunk 2 row 1 → global row 3
  CHECK(what.find("row 3") != std::string::npos);
}

// ============================================================================
// reject_non_numeric_columns — CSV strict-type guard
// ============================================================================

TEST_CASE("arrow_input_guards: reject_non_numeric_columns accepts int + float")
{
  arrow::Int64Builder ib;
  REQUIRE(ib.AppendValues({1, -5, 100}).ok());
  std::shared_ptr<arrow::Array> iarr;
  REQUIRE(ib.Finish(&iarr).ok());

  arrow::DoubleBuilder db;
  REQUIRE(db.AppendValues({1.0, 1.5, -2.5}).ok());
  std::shared_ptr<arrow::Array> darr;
  REQUIRE(db.Finish(&darr).ok());

  auto schema = arrow::schema({
      arrow::field("idx", arrow::int64()),
      arrow::field("v", arrow::float64()),
  });
  auto table = arrow::Table::Make(schema, {iarr, darr});

  CHECK_NOTHROW(reject_non_numeric_columns(*table, "ok.csv"));
}

TEST_CASE(
    "arrow_input_guards: reject_non_numeric_columns fails on string column")
{
  arrow::StringBuilder sb;
  REQUIRE(sb.AppendValues({"1", "foo", "3"}).ok());
  std::shared_ptr<arrow::Array> sarr;
  REQUIRE(sb.Finish(&sarr).ok());

  auto schema = arrow::schema({arrow::field("value", arrow::utf8())});
  auto table = arrow::Table::Make(schema, {sarr});

  std::string what;
  try {
    reject_non_numeric_columns(*table, "mixed.csv");
    FAIL("expected std::runtime_error");
  } catch (const std::runtime_error& e) {
    what = e.what();
  }

  CHECK(what.find("mixed.csv") != std::string::npos);
  CHECK(what.find("'value'") != std::string::npos);
  CHECK(what.find("not") != std::string::npos);
  CHECK(what.find("numeric") != std::string::npos);
}

TEST_CASE(
    "arrow_input_guards: reject_non_numeric_columns accepts all integer widths")
{
  arrow::Int8Builder b8;
  REQUIRE(b8.AppendValues({int8_t {1}, int8_t {2}}).ok());
  std::shared_ptr<arrow::Array> a8;
  REQUIRE(b8.Finish(&a8).ok());

  arrow::UInt32Builder bu32;
  REQUIRE(bu32.AppendValues({uint32_t {10}, uint32_t {20}}).ok());
  std::shared_ptr<arrow::Array> au32;
  REQUIRE(bu32.Finish(&au32).ok());

  auto schema = arrow::schema({
      arrow::field("i8", arrow::int8()),
      arrow::field("u32", arrow::uint32()),
  });
  auto table = arrow::Table::Make(schema, {a8, au32});

  CHECK_NOTHROW(reject_non_numeric_columns(*table, "ints.csv"));
}

TEST_CASE("normalize_integer_columns_to_int32 - integer columns to int32")
{
  const auto table = [](const char* name, auto builder, const auto& values)
  {
    REQUIRE(builder.AppendValues(values).ok());
    std::shared_ptr<arrow::Array> array;
    REQUIRE(builder.Finish(&array).ok());
    return arrow::Table::Make(
        arrow::schema({arrow::field(name, array->type())}), {array});
  };

  SUBCASE("in-range int64 / uint32 / uint64 become int32")
  {
    const auto i64 = normalize_integer_columns_to_int32(
        table("uid", arrow::Int64Builder {}, std::vector<int64_t> {1, -5}),
        "t.parquet");
    REQUIRE(i64->column(0)->type()->id() == arrow::Type::INT32);
    CHECK(std::static_pointer_cast<arrow::Int32Array>(i64->column(0)->chunk(0))
              ->Value(1)
          == -5);
    const auto u32 = normalize_integer_columns_to_int32(
        table("stage", arrow::UInt32Builder {}, std::vector<uint32_t> {7}),
        "t.parquet");
    CHECK(u32->column(0)->type()->id() == arrow::Type::INT32);
    const auto u64 = normalize_integer_columns_to_int32(
        table("block", arrow::UInt64Builder {}, std::vector<uint64_t> {9}),
        "t.parquet");
    CHECK(u64->column(0)->type()->id() == arrow::Type::INT32);
  }

  SUBCASE("an index column outside int32 is rejected naming file/column")
  {
    const auto t = table(
        "uid", arrow::Int64Builder {}, std::vector<int64_t> {1, 4294967297});
    std::string what;
    try {
      std::ignore = normalize_integer_columns_to_int32(t, "t.parquet");
    } catch (const std::runtime_error& e) {
      what = e.what();
    }
    CHECK(what.find("t.parquet") != std::string::npos);
    CHECK(what.find("'uid'") != std::string::npos);
    CHECK(what.find("row 1") != std::string::npos);
    CHECK(what.find("4294967297") != std::string::npos);
    const auto u = table("stage",
                         arrow::UInt64Builder {},
                         std::vector<uint64_t> {
                             std::numeric_limits<uint64_t>::max(),
                         });
    CHECK_THROWS_AS(
        std::ignore = normalize_integer_columns_to_int32(u, "u.parquet"),
        std::runtime_error);
  }

  SUBCASE("a large integral value column is read as double")
  {
    const auto t = normalize_integer_columns_to_int32(
        table("value",
              arrow::Int64Builder {},
              std::vector<int64_t> {3000000000, 1}),
        "t.csv");
    REQUIRE(t->column(0)->type()->id() == arrow::Type::DOUBLE);
    CHECK(std::static_pointer_cast<arrow::DoubleArray>(t->column(0)->chunk(0))
              ->Value(0)
          == doctest::Approx(3e9));
    // a wide-layout value column too
    const auto w = normalize_integer_columns_to_int32(
        table("uid:3",
              arrow::Int64Builder {},
              std::vector<int64_t> {-3000000000}),
        "w.csv");
    CHECK(w->column(0)->type()->id() == arrow::Type::DOUBLE);
  }

  SUBCASE("narrow integer columns become int32 too")
  {
    const auto i16 = normalize_integer_columns_to_int32(
        table("v", arrow::Int16Builder {}, std::vector<int16_t> {1, -2}), "t");
    REQUIRE(i16->column(0)->type()->id() == arrow::Type::INT32);
    CHECK(std::static_pointer_cast<arrow::Int32Array>(i16->column(0)->chunk(0))
              ->Value(1)
          == -2);
    const auto u8 = normalize_integer_columns_to_int32(
        table("stage", arrow::UInt8Builder {}, std::vector<uint8_t> {255}),
        "t");
    REQUIRE(u8->column(0)->type()->id() == arrow::Type::INT32);
    CHECK(std::static_pointer_cast<arrow::Int32Array>(u8->column(0)->chunk(0))
              ->Value(0)
          == 255);
  }

  SUBCASE("int32 and floating columns are left alone")
  {
    const auto t =
        table("v", arrow::Int32Builder {}, std::vector<int32_t> {1, 2});
    CHECK(normalize_integer_columns_to_int32(t, "t") == t);
    const auto d =
        table("v", arrow::DoubleBuilder {}, std::vector<double> {1.5});
    CHECK(normalize_integer_columns_to_int32(d, "t") == d);
  }

  SUBCASE("schema key-value metadata survives the cast")
  {
    // Cut files carry their provenance manifest in the schema metadata.
    const auto t =
        table("type", arrow::Int8Builder {}, std::vector<int8_t> {0, 1});
    const auto meta = arrow::key_value_metadata({"manifest"}, {"m1"});
    const auto with_meta = t->ReplaceSchemaMetadata(meta);
    const auto n = normalize_integer_columns_to_int32(with_meta, "t");
    REQUIRE(n->column(0)->type()->id() == arrow::Type::INT32);
    REQUIRE(n->schema()->metadata() != nullptr);
    CHECK(n->schema()->metadata()->Get("manifest").ValueOr("") == "m1");
  }
}

}  // namespace test_arrow_input_guards_ns
