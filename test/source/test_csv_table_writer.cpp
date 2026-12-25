// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_csv_table_writer.cpp
 * @brief     CsvTable: small CSV tables written / read by Arrow
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <arrow/api.h>
#include <arrow/csv/api.h>
#include <arrow/io/compressed.h>
#include <arrow/io/file.h>
#include <arrow/io/memory.h>
#include <arrow/util/compression.h>
#include <doctest/doctest.h>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/csv_table_writer.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] CsvTable sample_table()
{
  return CsvTable {{
      {.name = "uid", .kind = CsvKind::number},
      {.name = "name", .kind = CsvKind::text},
      {.name = "value", .kind = CsvKind::number},
  }};
}

[[nodiscard]] std::string file_text(const std::filesystem::path& p)
{
  std::ifstream in {p, std::ios::binary};
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

/// Write @p content to @p path compressed with @p codec (Arrow streams).
void write_compressed(const std::filesystem::path& path,
                      std::string_view content,
                      arrow::Compression::type codec)
{
  auto file = arrow::io::FileOutputStream::Open(path.string());
  REQUIRE(file.ok());
  auto maybe_codec = arrow::util::Codec::Create(codec);
  REQUIRE(maybe_codec.ok());
  auto out = arrow::io::CompressedOutputStream::Make(maybe_codec->get(), *file);
  REQUIRE(out.ok());
  REQUIRE(
      (*out)->Write(content.data(), static_cast<int64_t>(content.size())).ok());
  REQUIRE((*out)->Close().ok());
}

/// True when the strict numeric INPUT reader refuses @p stem (it reports a
/// text column by throwing).
[[nodiscard]] bool strict_reader_rejects(const std::filesystem::path& stem)
{
  try {
    return !csv_read_table(stem).has_value();
  } catch (const std::exception&) {
    return true;
  }
}

constexpr std::string_view kOutputCsv =
    "uid,zone,value\n1,north,1.5\n2,,2\n3,\"a,b\",3\n";

}  // namespace

TEST_CASE("CsvTable plain identifiers keep the historical bytes")  // NOLINT
{
  auto table = sample_table();
  table.add_row({"1", "g1", std::format("{}", 1e-05)});
  table.add_row({"2", "bus_a", std::format("{:.6f}", 2.5)});
  table.add_row({"3", "", "-1"});
  const auto csv = table.to_csv();
  REQUIRE(csv.has_value());
  CHECK(*csv == "uid,name,value\n1,g1,1e-05\n2,bus_a,2.500000\n3,,-1\n");
  CHECK(table.num_rows() == 3);
  CHECK(table.num_columns() == 3);
}

TEST_CASE("CsvTable empty table writes the header only")  // NOLINT
{
  const auto table = sample_table();
  const auto csv = table.to_csv();
  REQUIRE(csv.has_value());
  CHECK(*csv == "uid,name,value\n");
}

TEST_CASE("CsvTable tricky text round-trips through arrow::csv")  // NOLINT
{
  const std::string tricky = "a, \"quoted\"\nsecond line";
  auto table = sample_table();
  table.add_row({"1", tricky, "0.1"});
  table.add_row({"2", "plain", std::format("{}", 1e-05)});
  table.add_row({"3", "x", ""});
  const auto csv = table.to_csv();
  REQUIRE(csv.has_value());
  // Arrow quoted the text column (quotes doubled); numbers stay bare.
  CHECK(csv->starts_with("uid,name,value\n"));
  CHECK(csv->contains(R"(1,"a, ""quoted"")"));
  CHECK(csv->contains("2,\"plain\","));

  const auto back = read_csv_strings(*csv);
  REQUIRE(back.has_value());
  REQUIRE(back->header == std::vector<std::string> {"uid", "name", "value"});
  REQUIRE(back->rows.size() == 3);
  CHECK(back->rows[0][1] == tricky);
  CHECK(back->rows[1][1] == "plain");
  // Same value (Arrow's own float rendering in the quoted fallback).
  CHECK(std::stod(back->rows[0][2]) == doctest::Approx(0.1));
  CHECK(std::stod(back->rows[1][2]) == doctest::Approx(1e-05));
  CHECK(back->rows[2][2].empty());
}

TEST_CASE("CsvTable header with a comma is quoted by Arrow")  // NOLINT
{
  CsvTable table {{
      {.name = "a,b", .kind = CsvKind::number},
      {.name = "c", .kind = CsvKind::text},
  }};
  table.add_row({"7", "x"});
  const auto csv = table.to_csv();
  REQUIRE(csv.has_value());
  CHECK(csv->starts_with(R"("a,b","c")"));
  const auto back = read_csv_strings(*csv);
  REQUIRE(back.has_value());
  CHECK(back->header.front() == "a,b");
  CHECK(back->column("c").value_or(9) == 1);
  CHECK_FALSE(back->column("missing").has_value());
  CHECK(back->at(0, "missing").empty());
  REQUIRE(back->rows.size() == 1);
  CHECK(back->rows[0][0] == "7");
}

TEST_CASE("CsvTable integer-only number column stays integral")  // NOLINT
{
  auto table = sample_table();
  table.add_row({"10", "q\"x", "3"});
  table.add_row({"-4", "y", "12"});
  const auto csv = table.to_csv();
  REQUIRE(csv.has_value());
  CHECK(*csv == "uid,name,value\n10,\"q\"\"x\",3\n-4,\"y\",12\n");
}

TEST_CASE("CsvTable number columns: int32, real, beyond int32")  // NOLINT
{
  // A text cell that needs quotes makes Arrow type the number columns.
  CsvTable table {{
      {.name = "n", .kind = CsvKind::number},
      {.name = "name", .kind = CsvKind::text},
      {.name = "obj", .kind = CsvKind::real},
      {.name = "big", .kind = CsvKind::number},
  }};

  SUBCASE("int32 cells stay integral; beyond int32 is a real")
  {
    table.add_row({"10", "q\"x", "3", "12345678901"});
    table.add_row({"-4", "y", "1.5", "-2147483649"});
    const auto csv = table.to_csv();
    REQUIRE(csv.has_value());
    CHECK(csv->starts_with("n,name,obj,big\n10,\"q\"\"x\",3,"));
    const auto back = read_csv_strings(*csv);
    REQUIRE(back.has_value());
    CHECK(back->at(1, "n") == "-4");
    CHECK(back->at(1, "obj") == "1.5");
    CHECK(std::stod(back->at(0, "big")) == doctest::Approx(12345678901.0));
    CHECK(std::stod(back->at(1, "big")) == doctest::Approx(-2147483649.0));
  }

  SUBCASE("a real column with only integral cells stays real")
  {
    table.add_row({"1", "a,b", "7", "1"});
    table.add_row({"2", "c", "8", "2"});
    const auto csv = table.to_csv();
    REQUIRE(csv.has_value());
    CHECK(*csv == "n,name,obj,big\n1,\"a,b\",7,1\n2,\"c\",8,2\n");
  }
}

TEST_CASE("CsvTable ragged rows are an error")  // NOLINT
{
  auto table = sample_table();
  table.add_row({"1", "x"});
  CHECK_FALSE(table.to_csv().has_value());
}

TEST_CASE("CsvTable write + read_csv_strings_file")  // NOLINT
{
  const auto dir = test::unique_test_dir("csv_table_writer");
  const auto path = dir / "t.csv";
  auto table = sample_table();
  table.add_row({"1", "with,comma", "1.5"});
  table.add_row({"2", "with \"quote\"", "2"});
  table.add_row({"3", "with\nnewline", "3"});
  REQUIRE(table.write(path).has_value());

  const auto text = file_text(path);
  CHECK(text.starts_with("uid,name,value\n"));
  const auto back = read_csv_strings_file(path);
  REQUIRE(back.has_value());
  REQUIRE(back->rows.size() == 3);
  CHECK(back->rows[0][1] == "with,comma");
  CHECK(back->rows[1][1] == "with \"quote\"");
  CHECK(back->rows[2][1] == "with\nnewline");
  CHECK(back->rows[0][0] == "1");

  CHECK_FALSE(read_csv_strings_file(dir / "missing.csv").has_value());
  std::filesystem::remove_all(dir);
}

TEST_CASE("CsvRows typed rows: header unquoted, quotes when needed")  // NOLINT
{
  const std::vector<CsvRows::Column> cols {
      {"name", CsvRows::Kind::text},
      {"mw", CsvRows::Kind::real},
      {"n", CsvRows::Kind::integer},
  };

  SUBCASE("plain cells: today's bytes, header line exact")
  {
    CsvRows rows {cols};
    rows.text("g1").real(1.5).integer(3);
    rows.text("g2").real(std::optional<double> {}).integer(-4);
    CHECK(rows.rows() == 2);
    const auto csv = rows.csv();
    REQUIRE(csv.has_value());
    CHECK(csv->substr(0, csv->find('\n')) == "name,mw,n");
    CHECK(*csv == "name,mw,n\ng1,1.5,3\ng2,,-4\n");
  }

  SUBCASE("a tricky text cell is quoted by Arrow and reads back")
  {
    const std::string tricky = "a,\"b\"\nc";
    CsvRows rows {cols};
    rows.text(tricky).real(0.25).integer(1);
    const auto csv = rows.csv();
    REQUIRE(csv.has_value());
    CHECK(csv->starts_with("name,mw,n\n"));
    const auto back = read_csv_strings(*csv);
    REQUIRE(back.has_value());
    CHECK(back->at(0, "name") == tricky);
    CHECK(back->at(0, "mw") == "0.25");
    CHECK(back->at(0, "n") == "1");
  }

  SUBCASE("quote_text = false refuses a cell that needs quotes")
  {
    CsvRows rows {cols, /*quote_text=*/false};
    rows.text("x,y").real(1.0).integer(1);
    CHECK_FALSE(rows.csv().has_value());
  }

  SUBCASE("incomplete row / wrong kind")
  {
    CsvRows rows {cols};
    rows.text("only");
    CHECK_FALSE(rows.table().has_value());
    CHECK_THROWS(rows.integer(1));
  }

  SUBCASE("integer columns are int32; out-of-range values are an error")
  {
    CsvRows rows {cols};
    rows.text("a").real(1.0).integer(std::int64_t {2147483647});
    rows.text("b").real(1.0).integer(std::size_t {3});
    rows.text("c").real(1.0).integer(std::int8_t {-5});
    const auto table = rows.table();
    REQUIRE(table.has_value());
    CHECK((*table)->schema()->GetFieldByName("n")->type()->id()
          == arrow::Type::INT32);

    CsvRows bad {cols};
    bad.text("x").real(1.0);
    CHECK_THROWS_AS(bad.integer(std::int64_t {2147483648}), std::out_of_range);
    CHECK_THROWS_AS(bad.integer(std::uint32_t {2147483648U}),
                    std::out_of_range);
    CHECK_THROWS_AS(bad.integer(std::int64_t {-2147483649}), std::out_of_range);
  }

  SUBCASE("write to a file")
  {
    const auto dir = test::unique_test_dir("csv_rows");
    CsvRows rows {cols};
    rows.text("q\"x").real(2.0).integer(7);
    REQUIRE(rows.write(dir / "r.csv").has_value());
    const auto back = read_csv_strings_file(dir / "r.csv");
    REQUIRE(back.has_value());
    CHECK(back->at(0, "name") == "q\"x");
    CHECK(back->at(0, "n") == "7");
    std::filesystem::remove_all(dir);
  }
}

TEST_CASE("read_csv_table keeps text columns, infers numbers")  // NOLINT
{
  const auto table = read_csv_table(kOutputCsv);
  REQUIRE(table.has_value());
  const auto t = table.value_or(nullptr);
  REQUIRE(t != nullptr);
  CHECK(t->num_rows() == 3);
  REQUIRE(t->num_columns() == 3);
  CHECK(t->schema()->field(0)->type()->id() == arrow::Type::INT64);
  CHECK(t->schema()->field(1)->type()->id() == arrow::Type::STRING);
  CHECK(t->schema()->field(2)->type()->id() == arrow::Type::DOUBLE);

  const auto zone = std::static_pointer_cast<arrow::StringArray>(
      t->GetColumnByName("zone")->chunk(0));
  CHECK(zone->GetString(0) == "north");
  CHECK_FALSE(zone->IsNull(1));  // empty text cell stays "", not null
  CHECK(zone->GetString(1).empty());
  CHECK(zone->GetString(2) == "a,b");

  SUBCASE("a column typed by the schema is converted, not inferred")
  {
    // The schema-driven typed read: force uid to double via the shared
    // SchemaOverrides (the old arrow::schema argument predates the
    // dual-backend reader of issue #1053).
    const SchemaOverrides types {
        {.name = "uid", .type = ColumnType::float64},
    };
    const auto typed = read_csv_table(kOutputCsv, types);
    REQUIRE(typed.has_value());
    const auto tt = typed.value_or(nullptr);
    REQUIRE(tt != nullptr);
    CHECK(tt->schema()->GetFieldByName("uid")->type()->id()
          == arrow::Type::DOUBLE);
    CHECK(tt->schema()->GetFieldByName("zone")->type()->id()
          == arrow::Type::STRING);
  }

  SUBCASE("header only reads as an empty table")
  {
    const auto empty = read_csv_table("uid,zone\n");
    REQUIRE(empty.has_value());
    const auto et = empty.value_or(nullptr);
    REQUIRE(et != nullptr);
    CHECK(et->num_rows() == 0);
    CHECK(et->num_columns() == 2);
  }

  SUBCASE("ragged rows are an error")
  {
    CHECK_FALSE(read_csv_table("a,b\n1\n").has_value());
  }
}

TEST_CASE("read_csv_output_table: plain, .gz, .zst, missing")  // NOLINT
{
  const auto dir = test::unique_test_dir("csv_output_table");

  SUBCASE("plain .csv; the strict input reader still rejects it")
  {
    {
      std::ofstream out {dir / "plain.csv", std::ios::binary};
      out << kOutputCsv;
    }
    const auto t = read_csv_output_table(dir / "plain");
    REQUIRE(t.has_value());
    CHECK(t.value_or(nullptr)->num_rows() == 3);
    CHECK(strict_reader_rejects(dir / "plain"));
  }

  SUBCASE(".csv.gz and .csv.zst are decompressed")
  {
    write_compressed(dir / "g.csv.gz", kOutputCsv, arrow::Compression::GZIP);
    write_compressed(dir / "z.csv.zst", kOutputCsv, arrow::Compression::ZSTD);
    for (const auto* stem : {"g", "z"}) {
      const auto t = read_csv_output_table(dir / stem);
      REQUIRE(t.has_value());
      const auto table = t.value_or(nullptr);
      REQUIRE(table != nullptr);
      CHECK(table->num_rows() == 3);
      CHECK(table->GetColumnByName("zone")->type()->id()
            == arrow::Type::STRING);
    }
    const auto direct = read_csv_table_file(dir / "z.csv.zst");
    REQUIRE(direct.has_value());
    CHECK(direct.value_or(nullptr)->num_rows() == 3);
    const auto strings = read_csv_strings_file(dir / "g.csv.gz");
    REQUIRE(strings.has_value());
    CHECK(strings->at(2, "zone") == "a,b");
  }

  SUBCASE("plain .csv wins over a compressed variant")
  {
    {
      std::ofstream out {dir / "both.csv", std::ios::binary};
      out << "uid\n7\n";
    }
    write_compressed(
        dir / "both.csv.zst", kOutputCsv, arrow::Compression::ZSTD);
    const auto t = read_csv_output_table(dir / "both");
    REQUIRE(t.has_value());
    const auto table = t.value_or(nullptr);
    REQUIRE(table != nullptr);
    CHECK(table->num_rows() == 1);
    CHECK(table->num_columns() == 1);
  }

  SUBCASE("no file is an error naming the stem")
  {
    const auto t = read_csv_output_table(dir / "missing");
    REQUIRE_FALSE(t.has_value());
    CHECK(t.error().find("missing") != std::string::npos);
    CHECK_FALSE(read_csv_table_file(dir / "missing.csv").has_value());
  }

  SUBCASE("a corrupt .csv.zst is an error, not a crash")
  {
    {
      std::ofstream out {dir / "bad.csv.zst", std::ios::binary};
      out << "not zstd at all";
    }
    CHECK_FALSE(read_csv_output_table(dir / "bad").has_value());
  }

  std::filesystem::remove_all(dir);
}

namespace
{

/// The column types of gtopt's tables, with the values that
/// matter: nulls, NaN, inf, -0, denormals and text in need of quotes.
[[nodiscard]] std::shared_ptr<arrow::Table> cst_table(bool tricky_text)
{
  using D = std::numeric_limits<double>;
  constexpr int rows = 5000;  // several of Arrow's batches
  // NOLINTNEXTLINE(bugprone-random-generator-seed)
  std::mt19937_64 rng(7);
  arrow::Int32Builder i32;
  arrow::Int64Builder i64;
  arrow::DoubleBuilder f64;
  arrow::FloatBuilder f32;
  arrow::StringBuilder text;
  const std::vector<double> special {
      0.0,
      -0.0,
      1e5,
      1.5e-5,
      1e10,
      1e-7,
      D::infinity(),
      -D::infinity(),
      D::quiet_NaN(),
      D::denorm_min(),
      D::max(),
  };
  for (int k = 0; k < rows; ++k) {
    if (k % 17 == 3) {
      REQUIRE(i32.AppendNull().ok());
      REQUIRE(i64.AppendNull().ok());
      REQUIRE(f64.AppendNull().ok());
      REQUIRE(f32.AppendNull().ok());
      REQUIRE(text.AppendNull().ok());
      continue;
    }
    const auto u = static_cast<std::size_t>(k);
    const double x = u < special.size()
        ? special[u]
        : std::bit_cast<double>(static_cast<std::uint64_t>(rng()));
    REQUIRE(i32.Append(static_cast<std::int32_t>(rng())).ok());
    REQUIRE(i64.Append(static_cast<std::int64_t>(rng())).ok());
    REQUIRE(f64.Append(x).ok());
    REQUIRE(f32.Append(std::bit_cast<float>(static_cast<std::uint32_t>(rng())))
                .ok());
    REQUIRE(text.Append(!tricky_text     ? std::format("n{}", k)
                            : k % 3 == 0 ? std::format("a \"q\" {}", k)
                            : k % 3 == 1 ? std::format("a,{}\nb", k)
                                         : std::string {})
                .ok());
  }
  return arrow::Table::Make(arrow::schema({
                                arrow::field("uid", arrow::int32()),
                                arrow::field("big", arrow::int64()),
                                arrow::field("x", arrow::float64()),
                                arrow::field("f", arrow::float32()),
                                arrow::field("name", arrow::utf8()),
                            }),
                            {
                                i32.Finish().ValueOrDie(),
                                i64.Finish().ValueOrDie(),
                                f64.Finish().ValueOrDie(),
                                f32.Finish().ValueOrDie(),
                                text.Finish().ValueOrDie(),
                            });
}

[[nodiscard]] std::string cst_stream(const arrow::Table& t,
                                     CsvStreamQuoting q,
                                     bool header)
{
  auto out = arrow::io::BufferOutputStream::Create().ValueOrDie();
  const auto st = write_csv_stream(t, q, header, *out);
  REQUIRE_MESSAGE(st.ok(), st.ToString());
  return out->Finish().ValueOrDie()->ToString();
}

[[nodiscard]] std::string cst_arrow(const arrow::Table& t,
                                    CsvStreamQuoting q,
                                    bool header)
{
  auto opts = arrow::csv::WriteOptions::Defaults();
  opts.include_header = header;
  opts.quoting_style = q == CsvStreamQuoting::none
      ? arrow::csv::QuotingStyle::None
      : arrow::csv::QuotingStyle::Needed;
  if (q == CsvStreamQuoting::none) {
    opts.quoting_header = arrow::csv::QuotingStyle::None;
  }
  auto out = arrow::io::BufferOutputStream::Create().ValueOrDie();
  const auto st = arrow::csv::WriteCSV(t, opts, out.get());
  REQUIRE_MESSAGE(st.ok(), st.ToString());
  return out->Finish().ValueOrDie()->ToString();
}

}  // namespace

TEST_CASE("write_csv_stream writes the bytes of arrow::csv")  // NOLINT
{
  for (const bool header : {true, false}) {
    CAPTURE(header);
    const auto plain = cst_table(/*tricky_text=*/false);
    CHECK(cst_stream(*plain, CsvStreamQuoting::none, header)
          == cst_arrow(*plain, CsvStreamQuoting::none, header));
    for (const bool tricky : {false, true}) {
      CAPTURE(tricky);
      const auto t = cst_table(tricky);
      CHECK(cst_stream(*t, CsvStreamQuoting::text, header)
            == cst_arrow(*t, CsvStreamQuoting::text, header));
    }
  }
  SUBCASE("a chunked table and a table without rows")
  {
    const auto t = cst_table(/*tricky_text=*/true);
    const auto chunked =
        arrow::ConcatenateTables({t->Slice(0, 7), t->Slice(7, 0), t->Slice(7)})
            .ValueOrDie();
    CHECK(cst_stream(*chunked, CsvStreamQuoting::text, true)
          == cst_arrow(*t, CsvStreamQuoting::text, true));
    CHECK(cst_stream(*t->Slice(0, 0), CsvStreamQuoting::text, true)
          == cst_arrow(*t->Slice(0, 0), CsvStreamQuoting::text, true));
  }
  SUBCASE("a boolean column")
  {
    arrow::BooleanBuilder b;
    REQUIRE(b.AppendValues(std::vector<bool> {true, false}).ok());
    const auto t =
        arrow::Table::Make(arrow::schema({arrow::field("b", arrow::boolean())}),
                           {b.Finish().ValueOrDie()});
    CHECK(cst_stream(*t, CsvStreamQuoting::none, true)
          == cst_arrow(*t, CsvStreamQuoting::none, true));
  }
  SUBCASE("the text itself")
  {
    arrow::DoubleBuilder x;
    REQUIRE(x.AppendValues({0.1, 1e5, 1.5e-5, 1e10, 1e-7, -0.0}).ok());
    REQUIRE(x.AppendNull().ok());
    arrow::StringBuilder name;
    REQUIRE(
        name.AppendValues({"a", "b,c", "q\"r", "", "l\nm", "d e", "f"}).ok());
    const auto t = arrow::Table::Make(
        arrow::schema({
            arrow::field("x", arrow::float64()),
            arrow::field("name", arrow::utf8()),
        }),
        {x.Finish().ValueOrDie(), name.Finish().ValueOrDie()});
    CHECK(cst_stream(*t, CsvStreamQuoting::text, true)
          == "\"x\",\"name\"\n0.1,\"a\"\n100000,\"b,c\"\n"
             "0.000015,\"q\"\"r\"\n1e+10,\"\"\n1e-7,\"l\nm\"\n"
             "-0,\"d e\"\n,\"f\"\n");
  }
  SUBCASE("without quotes a cell that needs them is an error")
  {
    const auto t = cst_table(/*tricky_text=*/true);
    auto out = arrow::io::BufferOutputStream::Create().ValueOrDie();
    CHECK_FALSE(write_csv_stream(*t, CsvStreamQuoting::none, true, *out).ok());
  }
}
