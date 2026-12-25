// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_csv_dialect_sniff.cpp
 * @brief Spreadsheet-style CSV: sniffing and reading 
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#endif
#include <doctest/doctest.h>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/csv_dialect_sniff.hpp>
#include <zstd.h>

#include "log_capture.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] auto sniff(std::string_view text,
                         CsvDelimiter dialect = CsvDelimiter::auto_detect,
                         CsvDecimal decimal = CsvDecimal::auto_detect)
{
  return sniff_csv_format(text, /*complete=*/true, "f.csv", dialect, decimal);
}

[[nodiscard]] auto contains(const std::string& text, std::string_view part)
    -> bool
{
  return text.contains(part);
}

void write_file(const std::filesystem::path& path, std::string_view body)
{
  std::ofstream ofs(path, std::ios::binary);
  ofs << body;
}

void write_zst(const std::filesystem::path& path, std::string_view body)
{
  const auto bound = ZSTD_compressBound(static_cast<std::size_t>(body.size()));
  std::string compressed(bound, '\0');
  const auto n = ZSTD_compress(
      compressed.data(), compressed.size(), body.data(), body.size(), 1);
  REQUIRE(!ZSTD_isError(n));
  compressed.resize(n);
  write_file(path, compressed);
}

/// The `value` column of a successfully read table, as doubles.
[[nodiscard]] auto values_of(const ArrowTable& table) -> std::vector<double>
{
  std::vector<double> out;
  const auto col = table->GetColumnByName("value");
  REQUIRE(col != nullptr);
  for (const auto& chunk : col->chunks()) {
#if GTOPT_USE_ARROW
    const auto dbl = std::static_pointer_cast<arrow::DoubleArray>(chunk);
    for (std::int64_t i = 0; i < dbl->length(); ++i) {
      out.push_back(dbl->Value(i));
    }
#else
    const auto& dbl = column_as<DoubleArray>(*chunk);
    for (std::int64_t i = 0; i < dbl.length(); ++i) {
      out.push_back(dbl.Value(i));
    }
#endif
  }
  return out;
}

/// Type assertions dual-backend (native ColumnType vs arrow::Type::id()).
[[nodiscard]] auto column_is_int32(const ArrowTable& table,
                                   std::string_view name) -> bool
{
  const auto col = table->GetColumnByName(std::string {name});
  if (!col) {
    return false;
  }
#if GTOPT_USE_ARROW
  return col->type()->id() == arrow::Type::INT32;
#else
  return col->type() == ColumnType::int32;
#endif
}

[[nodiscard]] auto column_is_double(const ArrowTable& table,
                                    std::string_view name) -> bool
{
  const auto col = table->GetColumnByName(std::string {name});
  if (!col) {
    return false;
  }
#if GTOPT_USE_ARROW
  return col->type()->id() == arrow::Type::DOUBLE;
#else
  return col->type() == ColumnType::float64;
#endif
}

[[nodiscard]] auto column_is_integer(const ArrowTable& table,
                                     std::string_view name) -> bool
{
  const auto col = table->GetColumnByName(std::string {name});
  if (!col) {
    return false;
  }
#if GTOPT_USE_ARROW
  return arrow::is_integer(col->type()->id());
#else
  const auto t = col->type();
  return t == ColumnType::int8 || t == ColumnType::int16
      || t == ColumnType::int32 || t == ColumnType::int64
      || t == ColumnType::uint8 || t == ColumnType::uint16
      || t == ColumnType::uint32 || t == ColumnType::uint64;
#endif
}

}  // namespace

TEST_CASE("classify_csv_number")  // NOLINT
{
  CHECK(classify_csv_number("12") == CsvNumberShape::integer);
  CHECK(classify_csv_number(" -3 ") == CsvNumberShape::integer);
  CHECK(classify_csv_number("1.5") == CsvNumberShape::point_decimal);
  CHECK(classify_csv_number("-1.5e-3") == CsvNumberShape::point_decimal);
  CHECK(classify_csv_number(".5") == CsvNumberShape::point_decimal);
  CHECK(classify_csv_number("1,5") == CsvNumberShape::comma_decimal);
  CHECK(classify_csv_number("-0,25") == CsvNumberShape::comma_decimal);
  CHECK(classify_csv_number("1.234,5") == CsvNumberShape::grouped);
  CHECK(classify_csv_number("1,234.5") == CsvNumberShape::grouped);
  CHECK(classify_csv_number("1.234.567") == CsvNumberShape::grouped);
  CHECK(classify_csv_number("") == CsvNumberShape::not_number);
  CHECK(classify_csv_number("inf") == CsvNumberShape::not_number);
  CHECK(classify_csv_number("NaN") == CsvNumberShape::not_number);
  CHECK(classify_csv_number("uid:1") == CsvNumberShape::not_number);
  CHECK(classify_csv_number("1e") == CsvNumberShape::not_number);
  CHECK(classify_csv_number("1.") == CsvNumberShape::not_number);
}

TEST_CASE("sniff_csv_format: plain gtopt CSV")  // NOLINT
{
  const auto f = sniff("stage,block,uid,value\n1,1,1,50.5\n1,2,1,40\n");
  REQUIRE(f.has_value());
  CHECK(f->delimiter == ',');
  CHECK(f->decimal_point == '.');

  SUBCASE("quoted header, CRLF, BOM, single column")
  {
    CHECK(sniff("\"stage\",\"value\"\r\n1,2.5\r\n").has_value());
    CHECK(sniff("\xEF\xBB\xBFstage,value\n1,2\n").has_value());
    CHECK(sniff("val\n9.9\n").has_value());
    CHECK(sniff("").has_value());
  }
}

TEST_CASE("sniff_csv_format: semicolon separator")  // NOLINT
{
  constexpr std::string_view semi = "stage;block;uid;value\n1;1;1;50\n";

  SUBCASE("default auto reads it")
  {
    const auto f = sniff(semi);
    REQUIRE(f.has_value());
    CHECK(f->delimiter == ';');
    const auto c = sniff("a,b\n1,2\n");
    REQUIRE(c.has_value());
    CHECK(c->delimiter == ',');
  }
  SUBCASE("forced comma on a ';' file: error naming file, line, fix")
  {
    const auto f = sniff(semi, CsvDelimiter::comma);
    REQUIRE_FALSE(f.has_value());
    CHECK(contains(f.error(), "f.csv line 1"));
    CHECK(contains(f.error(), "csv_delimiter = \"comma\""));
  }
  SUBCASE("forced semicolon reads it; on a ',' file it is an error")
  {
    const auto f = sniff(semi, CsvDelimiter::semicolon);
    REQUIRE(f.has_value());
    CHECK(f->delimiter == ';');
    CHECK_FALSE(sniff("a,b\n1,2\n", CsvDelimiter::semicolon).has_value());
  }
  SUBCASE("auto: both separators in the header is an error")
  {
    const auto f = sniff("a,b;c\n1,2;3\n");
    REQUIRE_FALSE(f.has_value());
    CHECK(contains(f.error(), "cannot tell the separator"));
    CHECK(contains(f.error(), "f.csv line 1"));
    // Forcing one resolves it.
    CHECK(sniff("a,b;c\n1,2;3\n", CsvDelimiter::comma).has_value());
  }
  SUBCASE("auto: one-column header with ';' rows is an error")
  {
    const auto f = sniff("value\n1;2\n");
    REQUIRE_FALSE(f.has_value());
    CHECK(contains(f.error(), "cannot tell the separator"));
    CHECK(sniff("value\n1.5\n2\n").has_value());
  }
  SUBCASE("quoted separators do not count")
  {
    const auto f = sniff("\"a;b\",c\n1,2\n");
    REQUIRE(f.has_value());
    CHECK(f->delimiter == ',');
  }
  SUBCASE("tab-separated is an error")
  {
    const auto f = sniff("a\tb\n1\t2\n");
    REQUIRE_FALSE(f.has_value());
    CHECK(contains(f.error(), "tab-separated"));
  }
}

TEST_CASE("sniff_csv_format: decimal comma")  // NOLINT
{
  constexpr std::string_view semi = "stage;uid;value\n1;1;50,5\n2;1;40\n";

  SUBCASE("auto: ';' file is the semicolon/decimal-comma dialect")
  {
    const auto f = sniff(semi);
    REQUIRE(f.has_value());
    CHECK(f->delimiter == ';');
    CHECK(f->decimal_point == ',');
  }
  SUBCASE("auto: ';' file with decimal points is read with '.'")
  {
    const auto f = sniff("stage;uid;value\n1;1;50.5\n");
    REQUIRE(f.has_value());
    CHECK(f->delimiter == ';');
    CHECK(f->decimal_point == '.');
  }
  SUBCASE("forced semicolon implies decimal comma")
  {
    const auto f = sniff(semi, CsvDelimiter::semicolon);
    REQUIRE(f.has_value());
    CHECK(f->decimal_point == ',');
  }
  SUBCASE("forced point: error at the line")
  {
    const auto f = sniff(semi, CsvDelimiter::auto_detect, CsvDecimal::point);
    REQUIRE_FALSE(f.has_value());
    CHECK(contains(f.error(), "line 2"));
    CHECK(contains(f.error(), "'50,5'"));
    CHECK(contains(f.error(), "csv_decimal = \"point\""));
  }
  SUBCASE("unquoted in a ',' file: field count + hint")
  {
    const auto f = sniff("stage,uid,value\n1,1,50,5\n");
    REQUIRE_FALSE(f.has_value());
    CHECK(contains(f.error(), "line 2"));
    CHECK(contains(f.error(), "decimal comma"));
  }
  SUBCASE("quoted in a ',' file: error unless csv_decimal = comma")
  {
    const auto f = sniff("stage,value\n1,\"50,5\"\n");
    REQUIRE_FALSE(f.has_value());
    CHECK(contains(f.error(), "'50,5'"));
    CHECK(contains(f.error(), "csv_decimal = \"comma\""));
    const auto ok = sniff(
        "stage,value\n1,\"50,5\"\n", CsvDelimiter::comma, CsvDecimal::comma);
    REQUIRE(ok.has_value());
    CHECK(ok->decimal_point == ',');
  }
  SUBCASE("comma decimal with a '.' value is an error")
  {
    const auto f =
        sniff("s;v\n1;1.234\n", CsvDelimiter::semicolon, CsvDecimal::comma);
    REQUIRE_FALSE(f.has_value());
    CHECK(contains(f.error(), "'1.234'"));
  }
  SUBCASE("mixed conventions in one file are an error")
  {
    const auto f = sniff("s;v\n1;1,5\n2;2.5\n");
    REQUIRE_FALSE(f.has_value());
    CHECK(contains(f.error(), "mixes decimal commas"));
  }
}

TEST_CASE("sniff_csv_format: line endings")  // NOLINT
{
  // LF, CRLF, lone CR (old macOS); with and without a final line break.
  for (const std::string_view eol : {"\n", "\r\n", "\r"}) {
    CAPTURE(eol.size());
    for (const bool final_break : {true, false}) {
      CAPTURE(final_break);
      const auto join = [&](std::initializer_list<std::string_view> lines)
      {
        std::string out;
        for (const auto line : lines) {
          if (!out.empty()) {
            out += eol;
          }
          out += line;
        }
        if (final_break) {
          out += eol;
        }
        return out;
      };
      const auto semi = sniff(join({"s;v", "1;1,5", "2;2,5"}));
      REQUIRE(semi.has_value());
      CHECK(semi->delimiter == ';');
      CHECK(semi->decimal_point == ',');

      // Every row is seen: the bad field count on row 3 is found.
      const auto ragged = sniff(join({"s,v", "1,1.5", "2,2,5"}));
      REQUIRE_FALSE(ragged.has_value());
      CHECK(contains(ragged.error(), "line 3"));
    }
  }
  SUBCASE("non-UTF-8 byte: line number counts lone CRs")
  {
    const auto f = sniff("s,v\r1,2\r\xF1,3\r");
    REQUIRE_FALSE(f.has_value());
    CHECK(contains(f.error(), "line 3"));
  }
  SUBCASE("a head cut between CR and LF")
  {
    CHECK(sniff_csv_format("s;v\r\n1;1,5\r",
                           /*complete=*/false,
                           "f.csv",
                           CsvDelimiter::auto_detect,
                           CsvDecimal::auto_detect)
              .has_value());
  }
}

TEST_CASE("sniff_csv_format: thousands separators and encoding")  // NOLINT
{
  SUBCASE("thousands separator is always an error")
  {
    const auto f = sniff("s;v\n1;1.234,5\n");
    REQUIRE_FALSE(f.has_value());
    CHECK(contains(f.error(), "thousands separator"));
    CHECK(contains(f.error(), "line 2"));
    CHECK_FALSE(sniff("s,v\n1,\"1,234.5\"\n").has_value());
  }
  SUBCASE("Latin-1 byte is an error naming the line")
  {
    const auto f = sniff("stage,value\n1,2\na\xF1o,3\n");
    REQUIRE_FALSE(f.has_value());
    CHECK(contains(f.error(), "line 3"));
    CHECK(contains(f.error(), "0xF1"));
    CHECK(contains(f.error(), "UTF-8"));
  }
  SUBCASE("valid UTF-8 text is fine; a cut sequence in a head is fine")
  {
    CHECK(sniff("a\xC3\xB1o,v\n1,2\n").has_value());
    CHECK(sniff_csv_format("a,v\n1,2\n\xC3",
                           /*complete=*/false,
                           "f.csv",
                           CsvDelimiter::auto_detect,
                           CsvDecimal::auto_detect)
              .has_value());
  }
}

TEST_CASE("csv_read_table reads the semicolon/decimal-comma dialect")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("csv_delimiter");
  const auto stem = dir / "lmax";
  InputOptions forced_comma;
  forced_comma.csv_delimiter = CsvDelimiter::comma;
  InputOptions forced_semicolon;
  forced_semicolon.csv_delimiter = CsvDelimiter::semicolon;

  SUBCASE("';' + decimal comma: auto reads it with ONE warning")
  {
    write_file(stem.string() + ".csv",
               "stage;block;uid;value\r\n1;1;1;50,5\r\n1;2;1;40\r\n");
    for (const auto& opts : {InputOptions {}, forced_semicolon}) {
      const gtopt::test::LogCapture logs;
      const auto table = csv_read_table(stem, {}, std::nullopt, opts);
      REQUIRE(table.has_value());
      const auto values = values_of(*table);
      REQUIRE(values.size() == 2);
      CHECK(values[0] == doctest::Approx(50.5));
      CHECK(values[1] == doctest::Approx(40.0));
      CHECK(column_is_int32(*table, "stage"));
      const auto msgs = logs.messages();
      CHECK(std::ranges::count_if(
                msgs,
                [](const std::string& m)
                {
                  return m.contains("semicolon/decimal-comma dialect detected");
                })
            == 1);
      CHECK(logs.contains("lmax.csv"));
    }
    const auto strict = csv_read_table(stem, {}, std::nullopt, forced_comma);
    REQUIRE_FALSE(strict.has_value());
    CHECK(contains(strict.error(), "lmax.csv line 1"));
  }
  SUBCASE("',' file: no warning")
  {
    write_file(stem.string() + ".csv", "stage,uid,value\n1,1,2.5\n");
    const gtopt::test::LogCapture logs;
    const auto table = csv_read_table(stem);
    REQUIRE(table.has_value());
    CHECK_FALSE(logs.contains("dialect detected"));
  }
  SUBCASE("compressed .csv.zst is sniffed too")
  {
    write_zst(stem.string() + ".csv.zst", "stage;uid;value\n1;1;2,5\n");
    const auto table = csv_read_table(stem);
    REQUIRE(table.has_value());
    CHECK(values_of(*table).at(0) == doctest::Approx(2.5));
    CHECK_FALSE(
        csv_read_table(stem, {}, std::nullopt, forced_comma).has_value());
  }
  SUBCASE("BOM + CRLF plain CSV reads by default")
  {
    write_file(stem.string() + ".csv",
               "\xEF\xBB\xBFstage,uid,value\r\n1,1,2.5\r\n");
    const auto table = csv_read_table(stem);
    REQUIRE(table.has_value());
    CHECK((*table)->GetColumnByName("stage") != nullptr);
    CHECK(values_of(*table).at(0) == doctest::Approx(2.5));
  }
  SUBCASE("Latin-1 file is an error")
  {
    write_file(stem.string() + ".csv", "stage,uid,value\n1,1,2.5\n\xE9\n");
    const auto table = csv_read_table(stem);
    REQUIRE_FALSE(table.has_value());
    CHECK(contains(table.error(), "not UTF-8"));
  }

  std::filesystem::remove_all(dir);
}

TEST_CASE("csv_read_table: LF, CRLF and lone-CR line endings")  // NOLINT
{
  // Arrow's CSV lexer ends a row at LF, CRLF or a lone CR; the reader
  // without Arrow refuses the lone CR.  Every other combination below must
  // read 2 rows with a DOUBLE `value` column (a '\r' left in the last field
  // would turn it into a string column).
  const auto dir = gtopt::test::unique_test_dir("csv_line_endings");
  const auto stem = dir / "pmax";
  for (const std::string_view eol : {"\n", "\r\n", "\r"}) {
    for (const bool final_break : {true, false}) {
      for (const bool semicolon : {false, true}) {
        for (const bool zst : {false, true}) {
          CAPTURE(eol.size());
          CAPTURE(final_break);
          CAPTURE(semicolon);
          CAPTURE(zst);
          std::string body = semicolon ? "stage;uid;value" : "stage,uid,value";
          body += eol;
          body += semicolon ? "1;1;1,5" : "1,1,1.5";
          body += eol;
          body += semicolon ? "2;1;2,5" : "2,1,2.5";
          if (final_break) {
            body += eol;
          }
          std::filesystem::remove(stem.string() + ".csv");
          std::filesystem::remove(stem.string() + ".csv.zst");
          if (zst) {
            write_zst(stem.string() + ".csv.zst", body);
          } else {
            write_file(stem.string() + ".csv", body);
          }
          const auto table = csv_read_table(stem);
#if !GTOPT_USE_ARROW
          if (eol == "\r") {
            REQUIRE_FALSE(table.has_value());
            CHECK(contains(table.error(), "carriage return"));
            continue;
          }
#endif
          REQUIRE(table.has_value());
          REQUIRE((*table)->num_rows() == 2);
          REQUIRE(column_is_double(*table, "value"));
          const auto values = values_of(*table);
          CHECK(values.at(0) == doctest::Approx(1.5));
          CHECK(values.at(1) == doctest::Approx(2.5));
        }
      }
    }
  }
  SUBCASE("a trailing CR on an integer last field is not kept")
  {
    // Input tables are numeric-only (a text column is rejected), so the
    // check is the type: a kept '\r' would make `uid` a string column.
    std::filesystem::remove(stem.string() + ".csv.zst");
    for (const std::string_view eol : {"\r\n", "\r"}) {
      CAPTURE(eol.size());
      write_file(stem.string() + ".csv",
                 std::format("stage,value,uid{0}1,1.5,1{0}2,2.5,2{0}", eol));
      const auto table = csv_read_table(stem);
#if !GTOPT_USE_ARROW
      if (eol == "\r") {
        REQUIRE_FALSE(table.has_value());
        CHECK(contains(table.error(), "carriage return"));
        continue;
      }
#endif
      REQUIRE(table.has_value());
      CHECK(column_is_integer(*table, "uid"));
      CHECK(values_of(*table).at(1) == doctest::Approx(2.5));
    }
  }

  std::filesystem::remove_all(dir);
}
