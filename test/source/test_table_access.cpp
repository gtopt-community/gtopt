// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_table_access.cpp
 * @brief     The backend-neutral table builder, reader and stream writer
 * @date      2026-12-23
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Built with and without Arrow (GTOPT_USE_ARROW): the expected CSV texts
 * are literals, so both backends are held to the same bytes.
 */

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/table_access.hpp>
#include <gtopt/table_file_writer.hpp>

#include "tmp_dir_helpers.hpp"

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#endif

using namespace gtopt;

namespace
{

constexpr double ta_nan = std::numeric_limits<double>::quiet_NaN();
constexpr double ta_inf = std::numeric_limits<double>::infinity();

/// A table with a text, a real (one empty cell) and an integer column.
[[nodiscard]] ArrowTable ta_mixed(std::string_view second_name = "b")
{
  CsvRows rows {{{"name", CsvRows::Kind::text},
                 {"x", CsvRows::Kind::real},
                 {"n", CsvRows::Kind::integer}}};
  rows.text("a").real(0.1).integer(7);
  rows.text(second_name).real(std::optional<double> {}).integer(-3);
  auto t = rows.table();
  REQUIRE(t.has_value());
  return *t;
}

[[nodiscard]] TableWriteOptions ta_plain_csv()
{
  return {.format = TableFileFormat::csv, .compression = "none"};
}

[[nodiscard]] std::string ta_text(const std::filesystem::path& file)
{
  const auto text = read_csv_file_text(file);
  REQUIRE(text.has_value());
  return text.value_or("");
}

}  // namespace

TEST_CASE("RealTableBuilder: rows in, tables out")  // NOLINT
{
  const std::vector<std::string> names {"t", "a", "b"};
  RealTableBuilder b {names, 3};
  CHECK(b.rows() == 0);
  CHECK(b.push(std::vector {0.0}, std::vector {1.0, 2.0}).has_value());
  CHECK(b.push(std::vector {0.5, ta_nan, -ta_inf}).has_value());
  CHECK_FALSE(b.push(std::vector {1.0}).has_value());  // a short row
  CHECK(b.rows() == 2);
  CHECK_FALSE(b.full());
  CHECK(b.push(std::vector {1.0, 1e5, 1.5e-7}).has_value());
  CHECK(b.full());
  CHECK_FALSE(b.push(std::vector {1.0, 2.0, 3.0}).has_value());

  const auto first = b.take();
  REQUIRE(first.has_value());
  CHECK(b.rows() == 0);
  // the next rows leave a table that is still held alone
  CHECK(b.push(std::vector {9.0, 9.0, 9.0}).has_value());
  const auto second = b.take();
  REQUIRE(second.has_value());
  CHECK(table_to_csv(**first).value_or("")
        == "t,a,b\n0,1,2\n0.5,nan,-inf\n1,100000,1.5e-7\n");
  CHECK(table_to_csv(**second).value_or("") == "t,a,b\n9,9,9\n");

  const auto none = b.take();
  REQUIRE(none.has_value());
  CHECK((*none)->num_rows() == 0);
  CHECK(table_to_csv(**none).value_or("") == "t,a,b\n");
}

TEST_CASE("RealTableBuilder: more columns and rows than a tile")  // NOLINT
{
  constexpr std::size_t columns = 37;
  constexpr std::size_t rows = 150;
  std::vector<std::string> names(columns);
  for (std::size_t k = 0; k < columns; ++k) {
    names[k] = std::format("c{}", k);
  }
  RealTableBuilder b {names, rows + 10};
  for (std::size_t r = 0; r < rows; ++r) {
    std::vector<double> row(columns);
    for (std::size_t k = 0; k < columns; ++k) {
      row[k] = static_cast<double>((1000 * r) + k);
    }
    REQUIRE(b.push(row).has_value());
  }
  const auto table = b.take();
  REQUIRE(table.has_value());
  const TableView view {*table};
  REQUIRE(view.num_rows() == static_cast<std::int64_t>(rows));
  for (const std::size_t k : {0UZ, 15UZ, 16UZ, 36UZ}) {
    CAPTURE(k);
    const auto got = view.numbers(names[k]);
    REQUIRE((got.has_value() && got->has_value()));
    const auto values = got->value_or(std::vector<double> {});
    REQUIRE(values.size() == rows);
    for (const std::size_t r : {0UZ, 63UZ, 64UZ, 127UZ, 128UZ, 149UZ}) {
      CHECK(values[r] == static_cast<double>((1000 * r) + k));
    }
  }
}

TEST_CASE("TableView: cells and columns by name")  // NOLINT
{
  const TableView view {ta_mixed()};
  CHECK(view.num_rows() == 2);
  CHECK(view.column_names() == std::vector<std::string> {"name", "x", "n"});
  CHECK(view.has("x"));
  CHECK_FALSE(view.has("y"));

  CHECK(view.number(0, "x").value_or(0.0) == 0.1);
  CHECK_FALSE(view.number(1, "x").has_value());  // empty
  CHECK(view.number(1, "n").value_or(0.0) == -3.0);
  CHECK_FALSE(view.number(0, "name").has_value());  // text
  CHECK_FALSE(view.number(0, "y").has_value());
  CHECK_FALSE(view.number(2, "n").has_value());
  CHECK_FALSE(view.number(-1, "n").has_value());

  CHECK(view.text(1, "name").value_or("") == "b");
  CHECK(view.text(0, "n").value_or("") == "7");
  CHECK_FALSE(view.text(1, "x").has_value());
  CHECK_FALSE(view.text(0, "y").has_value());

  const auto n = view.numbers("n");
  REQUIRE((n.has_value() && n->has_value()));
  CHECK(n->value_or(std::vector<double> {}) == std::vector {7.0, -3.0});
  const auto absent = view.numbers("y");
  REQUIRE(absent.has_value());
  CHECK_FALSE(absent->has_value());
  const auto empty = view.numbers("x");
  REQUIRE_FALSE(empty.has_value());
  CHECK(empty.error() == "column 'x' has empty cells");
  const auto text = view.numbers("name");
  REQUIRE_FALSE(text.has_value());
  CHECK(text.error().starts_with("column 'name' is not numeric ("));
}

TEST_CASE("TableView: a CSV with integers and booleans")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("table_view_csv");
  const auto file = dir / "t.csv";
  CsvTable csv {{
      {.name = "k", .kind = CsvKind::number},
      {.name = "on", .kind = CsvKind::text},
  }};
  csv.add_row({"1", "true"});
  csv.add_row({"2", "false"});
  REQUIRE(csv.write(file).has_value());
  const auto table = read_csv_table_file(file);
  REQUIRE(table.has_value());
  const TableView view {*table};
  CHECK(view.number(1, "k").value_or(0.0) == 2.0);
  CHECK(view.number(0, "on").value_or(-1.0) == 1.0);
  CHECK(view.number(1, "on").value_or(-1.0) == 0.0);
  const auto k = view.numbers("k");
  REQUIRE((k.has_value() && k->has_value()));
  CHECK(k->value_or(std::vector<double> {}) == std::vector {1.0, 2.0});
  std::filesystem::remove_all(dir);
}

TEST_CASE("table CSV text: the quotes of each backend")  // NOLINT
{
  // nothing needs quotes: none; one cell does: with Arrow every text cell
  // has them, without Arrow (rapidcsv) that cell alone
  CHECK(table_to_csv(*ta_mixed()).value_or("") == "name,x,n\na,0.1,7\nb,,-3\n");
#if GTOPT_USE_ARROW
  constexpr std::string_view a_cell = "\"a\"";
  constexpr std::string_view stream_text =
      "\"name\",\"x\",\"n\"\n\"a\",0.1,7\n\"b\",,-3\n";
#else
  constexpr std::string_view a_cell = "a";
  constexpr std::string_view stream_text = "name,x,n\na,0.1,7\nb,,-3\n";
#endif
  CHECK(table_to_csv(*ta_mixed("b,c")).value_or("")
        == std::format("name,x,n\n{},0.1,7\n\"b,c\",,-3\n", a_cell));
  CHECK(table_to_csv(*ta_mixed("q\"r")).value_or("")
        == std::format("name,x,n\n{},0.1,7\n\"q\"\"r\",,-3\n", a_cell));
  CHECK_FALSE(table_to_csv(*ta_mixed("b,c"), /*quote_text=*/false).has_value());

  // the result-stream layout: with Arrow header and text always quoted
  const auto dir = gtopt::test::unique_test_dir("table_csv_quotes");
  auto options = ta_plain_csv();
  options.csv_quoting = TableCsvQuoting::arrow_default;
  const auto file = write_table_file(*ta_mixed(), dir / "q", options);
  REQUIRE(file.has_value());
  CHECK(ta_text(dir / "q.csv") == stream_text);
  std::filesystem::remove_all(dir);
}

TEST_CASE("TableStreamWriter: a CSV batch by batch")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("table_stream_csv");
  const std::vector<std::string> names {"t", "x"};
  RealTableBuilder b {names, 2};
  const auto write_all = [&](TableStreamWriter& w)
  {
    for (int k = 0; k < 5; ++k) {
      REQUIRE(b.push(std::vector {0.01 * k, 1e5 / (k + 1)}).has_value());
      if (b.full() || k == 4) {
        const auto batch = b.take();
        REQUIRE(batch.has_value());
        REQUIRE(w.write(**batch).has_value());
      }
    }
  };
  constexpr std::string_view text =
      "t,x\n0,100000\n0.01,50000\n0.02,33333.333333333336\n0.03,25000\n"
      "0.04,20000\n";
  SUBCASE("plain and compressed")
  {
    for (const auto* const codec : {"none", "zstd", "gzip"}) {
      CAPTURE(codec);
      const TableWriteOptions options {
          .format = TableFileFormat::csv,
          .compression = codec,
      };
      const auto file = dir / ("s" + table_file_extension(options));
      auto w = TableStreamWriter::open(file, b.schema(), options);
      REQUIRE(w.has_value());
      write_all(*w);
      CHECK_FALSE(std::filesystem::exists(file));
      REQUIRE(w->commit().has_value());
      CHECK_FALSE(w->commit().has_value());  // once
      CHECK(ta_text(file) == text);
    }
  }
  SUBCASE("text columns")
  {
    const auto good = ta_mixed();
    auto w =
        TableStreamWriter::open(dir / "m.csv", good->schema(), ta_plain_csv());
    REQUIRE(w.has_value());
    REQUIRE(w->write(*good).has_value());
    REQUIRE(w->write(*good).has_value());
    REQUIRE(w->commit().has_value());
    CHECK(ta_text(dir / "m.csv")
          == "name,x,n\na,0.1,7\nb,,-3\na,0.1,7\nb,,-3\n");
    auto late =
        TableStreamWriter::open(dir / "n.csv", good->schema(), ta_plain_csv());
    REQUIRE(late.has_value());
    const auto written = late->write(*ta_mixed("b,c"));
#if GTOPT_USE_ARROW
    // the header is out: a cell in need of quotes comes too late
    CHECK_FALSE(written.has_value());
    CHECK_FALSE(late->commit().has_value());
    CHECK_FALSE(std::filesystem::exists(dir / "n.csv"));
#else
    // each cell has its own quotes
    REQUIRE(written.has_value());
    REQUIRE(late->commit().has_value());
    CHECK(ta_text(dir / "n.csv") == "name,x,n\na,0.1,7\n\"b,c\",,-3\n");
#endif
  }
  SUBCASE("a header name in need of quotes; no rows")
  {
    const std::vector<std::string> odd {"a,b", "c"};
    const RealTableBuilder q {odd, 1};
    auto w = TableStreamWriter::open(dir / "q.csv", q.schema(), ta_plain_csv());
    REQUIRE(w.has_value());
    REQUIRE(w->commit().has_value());
#if GTOPT_USE_ARROW
    CHECK(ta_text(dir / "q.csv") == "\"a,b\",\"c\"\n");
#else
    CHECK(ta_text(dir / "q.csv") == "\"a,b\",c\n");
#endif
  }
  SUBCASE("dropped, of another schema, with an unknown codec: no file")
  {
    {
      auto w =
          TableStreamWriter::open(dir / "d.csv", b.schema(), ta_plain_csv());
      REQUIRE(w.has_value());
      write_all(*w);
    }
    auto w = TableStreamWriter::open(dir / "o.csv", b.schema(), ta_plain_csv());
    REQUIRE(w.has_value());
    CHECK_FALSE(w->write(*ta_mixed()).has_value());
    CHECK_FALSE(TableStreamWriter::open(
                    dir / "u.csv",
                    b.schema(),
                    {.format = TableFileFormat::csv, .compression = "zip9"})
                    .has_value());
    CHECK(std::filesystem::is_empty(dir));
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("TableStreamWriter: Parquet needs Arrow")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("table_stream_parquet");
  const std::vector<std::string> names {"t"};
  const RealTableBuilder b {names, 1};
  auto w = TableStreamWriter::open(dir / "p.parquet", b.schema());
#if GTOPT_USE_ARROW
  REQUIRE(w.has_value());
  CHECK(w->commit().has_value());
  CHECK(std::filesystem::exists(dir / "p.parquet"));
#else
  REQUIRE_FALSE(w.has_value());
  CHECK(w.error().contains("Parquet output requires Arrow"));
  CHECK(std::filesystem::is_empty(dir));
#endif
  std::filesystem::remove_all(dir);
}
