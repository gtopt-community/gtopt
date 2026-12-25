// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_csv_native.cpp
 * @brief     The no-Arrow CSV layer: round-trip, quoting, dialect, errors
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The CSV reader/writer on rapidcsv (include/gtopt/csv_reader.hpp,
 * csv_writer.hpp, issue #1053) is compiled and fuzzed in EVERY build —
 * with Arrow ON too — so these tests run under both backends.  The
 * headline property: a double written by `format_csv_double` and read
 * back through `parse_csv_table` is bit-for-bit identical (shortest
 * round-trip rendering + correctly-rounded parsing), for millions of
 * random bit patterns including denormals, +-0 and the extremes.
 */

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/csv_reader.hpp>
#include <gtopt/csv_writer.hpp>
#include <gtopt/table.hpp>

using namespace gtopt;

namespace
{

/// xorshift64* — deterministic, fast, good enough for a property test.
class Rng
{
public:
  explicit Rng(std::uint64_t seed)
      : m_s_(seed == 0 ? 0x9E3779B97F4A7C15 : seed)
  {
  }
  auto next() -> std::uint64_t
  {
    m_s_ ^= m_s_ >> 12U;
    m_s_ ^= m_s_ << 25U;
    m_s_ ^= m_s_ >> 27U;
    return m_s_ * 0x2545F4914F6CDD1DULL;
  }
  /// A random double: 75% random bit patterns (many NaN/inf — skip those
  /// for round-trip), 25% "nice" magnitudes in a decimal-friendly range.
  auto nice_double() -> double
  {
    switch (next() % 4) {
      case 0:
        return static_cast<double>(static_cast<std::int64_t>(next() % 2000001))
            - 1000000.0;
      case 1:
        return (static_cast<double>(next() % 1000000) + 0.5) / 256.0;
      case 2:
        return std::ldexp(1.0, static_cast<int>(next() % 120) - 60)
            * static_cast<double>((next() % 1000) + 1);
      default: {
        const auto bits = next();
        return std::bit_cast<double>(bits);
      }
    }
  }
  auto finite_double() -> double
  {
    for (;;) {
      const double v = nice_double();
      if (std::isfinite(v)) {
        return v;
      }
    }
  }

private:
  std::uint64_t m_s_;
};

/// Parse one CSV text into a typed table (test default options).
[[nodiscard]] auto parse(std::string_view text,
                         std::string_view label = "t.csv")
    -> std::expected<CsvParsedTable, std::string>
{
  return parse_csv_table(text, {}, label);
}

/// The double column of a parsed single-column table.
[[nodiscard]] auto double_column(const CsvParsedTable& t)
    -> std::shared_ptr<DoubleArray>
{
  if (t.columns.size() != 1 || t.types[0] != ColumnType::float64) {
    return {};
  }
  return std::static_pointer_cast<DoubleArray>(t.columns[0]);
}

/// A table of one text column `c`.
[[nodiscard]] auto text_table(const std::vector<std::string>& cells)
    -> std::shared_ptr<Table>
{
  StringBuilder b;
  for (const auto& cell : cells) {
    b.append(cell);
  }
  return make_table({{.name = "c", .type = ColumnType::string}}, {b.finish()});
}

/// The cells of @p text as raw text, header included; the error in one
/// cell when it is refused.
[[nodiscard]] auto cells_of(std::string_view text,
                            const CsvParseOptions& options = {})
    -> std::vector<std::vector<std::string>>
{
  auto t = parse_csv_text(text, options, "t.csv");
  if (!t) {
    return {{t.error()}};
  }
  auto rows = std::move(t->rows);
  if (!t->header.empty()) {
    rows.insert(rows.begin(), t->header);
  }
  return rows;
}

using Cells = std::vector<std::vector<std::string>>;

}  // namespace

TEST_CASE("csv native: double round-trip is bit-for-bit")  // NOLINT
{
  constexpr std::size_t kBatch = 250000;
  constexpr int kBatches = 8;  // 2M values
  Rng rng {42};
  std::size_t checked = 0;

  for (int b = 0; b < kBatches; ++b) {
    std::string csv = "v\n";
    std::vector<double> expected;
    expected.reserve(kBatch);
    for (std::size_t i = 0; i < kBatch; ++i) {
      double v = rng.finite_double();
      if (i % 997 == 0) {
        // Pin the special finite values every so often.
        switch ((i / 997) % 6) {
          case 0:
            v = 0.0;
            break;
          case 1:
            v = -0.0;
            break;
          case 2:
            v = std::numeric_limits<double>::denorm_min();
            break;
          case 3:
            v = -std::numeric_limits<double>::denorm_min();
            break;
          case 4:
            v = std::numeric_limits<double>::max();
            break;
          case 5:
          default:
            v = std::numeric_limits<double>::lowest();
            break;
        }
      }
      expected.push_back(v);
      csv.append(format_csv_double(v));
      csv.push_back('\n');
    }

    const auto table = parse(csv);
    REQUIRE(table.has_value());
    const auto col = double_column(*table);
    REQUIRE(col != nullptr);
    REQUIRE(col->length() == static_cast<std::int64_t>(expected.size()));
    for (std::size_t i = 0; i < expected.size(); ++i) {
      CHECK(
          std::bit_cast<std::uint64_t>(col->value(static_cast<std::int64_t>(i)))
          == std::bit_cast<std::uint64_t>(expected[i]));
    }
    checked += expected.size();
  }
  CHECK(checked == 2000000);
}

TEST_CASE("csv native: inf/nan policy")  // NOLINT
{
  CHECK(format_csv_double(std::numeric_limits<double>::infinity()) == "inf");
  CHECK(format_csv_double(-std::numeric_limits<double>::infinity()) == "-inf");
  CHECK(format_csv_double(std::numeric_limits<double>::quiet_NaN()) == "nan");

  const auto t = parse("v\ninf\n-inf\nnan\n");
  REQUIRE(t.has_value());
  const auto col = double_column(*t);
  REQUIRE(col != nullptr);
  CHECK(std::isinf(col->value(0)));
  CHECK(col->value(0) > 0);
  CHECK(std::isinf(col->value(1)));
  CHECK(col->value(1) < 0);
  CHECK(std::isnan(col->value(2)));
}

TEST_CASE("csv native: integer round-trip incl. int64 extremes")  // NOLINT
{
  const std::string csv =
      "i\n0\n-1\n2147483647\n-2147483648\n"
      "9223372036854775807\n-9223372036854775808\n";
  const auto t = parse(csv);
  REQUIRE(t.has_value());
  REQUIRE(t->types[0] == ColumnType::int64);
  const auto col = std::static_pointer_cast<Int64Array>(t->columns[0]);
  CHECK(col->value(0) == 0);
  CHECK(col->value(1) == -1);
  CHECK(col->value(2) == 2147483647);
  CHECK(col->value(3) == -2147483648);
  CHECK(col->value(4) == std::numeric_limits<std::int64_t>::max());
  CHECK(col->value(5) == std::numeric_limits<std::int64_t>::min());
}

TEST_CASE("csv native: type inference mirrors arrow::csv")  // NOLINT
{
  SUBCASE("int column -> int64")
  {
    const auto t = parse("a\n1\n-5\n3000000000\n");
    REQUIRE(t.has_value());
    CHECK(t->types[0] == ColumnType::int64);
  }
  SUBCASE("mixed int/float -> double")
  {
    const auto t = parse("a\n1\n1.5\n-3\n");
    REQUIRE(t.has_value());
    CHECK(t->types[0] == ColumnType::float64);
    const auto col = double_column(*t);
    CHECK(col->value(0) == 1.0);
    CHECK(col->value(1) == 1.5);
  }
  SUBCASE("bool tokens -> boolean")
  {
    const auto t = parse("a\ntrue\nFalse\nTRUE\n");
    REQUIRE(t.has_value());
    CHECK(t->types[0] == ColumnType::boolean);
  }
  SUBCASE("text -> string")
  {
    const auto t = parse("a\nfoo\nbar\n");
    REQUIRE(t.has_value());
    CHECK(t->types[0] == ColumnType::string);
    const auto col = std::static_pointer_cast<StringArray>(t->columns[0]);
    CHECK(col->value(0) == "foo");
  }
  SUBCASE("null tokens: empty, NA, null, NaN, NULL, N/A")
  {
    const auto t = parse("a\n1\n\nNA\nnull\nNaN\nNULL\nN/A\n5\n");
    REQUIRE(t.has_value());
    CHECK(t->types[0] == ColumnType::int64);
    const auto& col = t->columns[0];
    CHECK(!col->is_null(0));
    for (std::int64_t i = 1; i <= 6; ++i) {
      CHECK(col->is_null(i));
    }
    CHECK(!col->is_null(7));
    CHECK(std::static_pointer_cast<Int64Array>(col)->value(7) == 5);
  }
  SUBCASE("int64 overflow cell falls back to double (arrow behaviour)")
  {
    const auto t = parse("a\n99999999999999999999\n1\n");
    REQUIRE(t.has_value());
    CHECK(t->types[0] == ColumnType::float64);
    const auto col = double_column(*t);
    CHECK(col->value(0) == 1.0e20);
  }
  SUBCASE("a stray non-numeric token makes the column text")
  {
    const auto t = parse("a\n1\nfoo\n3\n");
    REQUIRE(t.has_value());
    CHECK(t->types[0] == ColumnType::string);
  }
  SUBCASE("all-empty column -> null type")
  {
    const auto t = parse("a\n\n\n");
    REQUIRE(t.has_value());
    CHECK(t->types[0] == ColumnType::null);
    CHECK(t->columns[0]->is_null(0));
    CHECK(t->columns[0]->is_null(1));
  }
}

TEST_CASE("csv native: decimal-comma dialect")  // NOLINT
{
  CsvParseOptions opts;
  opts.delimiter = ';';
  opts.decimal_point = ',';
  const auto t = parse_csv_table("a;b\n1,5;2\n3;4,25\n", opts, "d.csv");
  REQUIRE(t.has_value());
  CHECK(t->types[0] == ColumnType::float64);
  CHECK(t->types[1] == ColumnType::float64);
  const auto a = std::static_pointer_cast<DoubleArray>(t->columns[0]);
  CHECK(a->value(0) == 1.5);
  CHECK(a->value(1) == 3.0);
  const auto b = std::static_pointer_cast<DoubleArray>(t->columns[1]);
  CHECK(b->value(0) == 2.0);
  CHECK(b->value(1) == 4.25);
}

TEST_CASE("csv native: plus-sign float matches arrow/fast_float")  // NOLINT
{
  const auto t = parse("a\n+5\n3\n");
  REQUIRE(t.has_value());
  // "+5" is not an integer (arrow's StringToInt rejects the sign) but is
  // a double, so the column infers as double — exactly like arrow::csv.
  CHECK(t->types[0] == ColumnType::float64);
  CHECK(double_column(*t)->value(0) == 5.0);
}

TEST_CASE("csv native: quoting and escapes round-trip")  // NOLINT
{
  const std::vector<std::string> cells {
      "plain",
      "with,comma",
      "with\"quote",
      "with\nnewline",
      "with\rreturn",
      "",
      "  spaces  ",
      "\"leading quote",
      "trailing quote\"",
      "comma, and \"quote\" and\nnewline",
  };
  const auto t = parse(render_csv_table(*text_table(cells)));
  REQUIRE(t.has_value());
  REQUIRE(t->types[0] == ColumnType::string);
  const auto col = std::static_pointer_cast<StringArray>(t->columns[0]);
  REQUIRE(col->length() == static_cast<std::int64_t>(cells.size()));
  for (std::size_t i = 0; i < cells.size(); ++i) {
    CHECK(std::string(col->value(static_cast<std::int64_t>(i))) == cells[i]);
  }
}

TEST_CASE("csv native: a cell is quoted only when needed")  // NOLINT
{
  CHECK(render_csv_table(*text_table({"plain", "a,b", "say \"hi\"", "a b", ""}))
        == "c\nplain\n\"a,b\"\n\"say \"\"hi\"\"\"\n\"a b\"\n\n");
  CHECK(render_csv_rows(*text_table({"plain", "a,b"})) == "plain\n\"a,b\"\n");

  // without quotes: a space needs none, a comma is refused
  CHECK(render_csv_table_unquoted(*text_table({"a b"})).value_or("")
        == "c\na b\n");
  for (const auto* const cell : {"a,b", "a\"b", "a\nb", "a\rb"}) {
    CAPTURE(cell);
    CHECK_FALSE(render_csv_table_unquoted(*text_table({cell})).has_value());
  }
  Int32Builder ib;
  ib.append(1);
  const auto odd =
      make_table({{.name = "x,y", .type = ColumnType::int32}}, {ib.finish()});
  CHECK(render_csv_table(*odd) == "\"x,y\"\n1\n");
  CHECK_FALSE(render_csv_table_unquoted(*odd).has_value());
}

TEST_CASE("csv native: a table longer than the writer's blocks")  // NOLINT
{
  for (const int rows : {0, 1, 1023, 1024, 1025, 5000}) {
    CAPTURE(rows);
    Int32Builder ib;
    StringBuilder sb;
    std::string expected = "i,s\n";
    for (int i = 0; i < rows; ++i) {
      ib.append(i);
      sb.append(i % 7 == 0 ? "a,b" : "c");
      expected += std::to_string(i) + (i % 7 == 0 ? ",\"a,b\"\n" : ",c\n");
    }
    const auto table = make_table(
        {
            {.name = "i", .type = ColumnType::int32},
            {.name = "s", .type = ColumnType::string},
        },
        {ib.finish(), sb.finish()});
    CHECK(render_csv_table(*table) == expected);
    CHECK("i,s\n" + render_csv_rows(*table) == expected);
  }
}

TEST_CASE("csv native: line ends, blank lines and empty cells")  // NOLINT
{
  const Cells two {{"a", "b"}, {"1", "2"}};
  CHECK(cells_of("a,b\n1,2\n") == two);
  CHECK(cells_of("a,b\n1,2") == two);
  CHECK(cells_of("a,b\r\n1,2\r\n") == two);
  CHECK(cells_of("a,b\r\n1,2") == two);
  CHECK(cells_of("\xEF\xBB\xBF"
                 "a,b\n1,2\n")
        == two);
  CHECK(cells_of("").empty());
  CHECK(cells_of("\xEF\xBB\xBF").empty());
  CHECK(cells_of("a,b\n") == Cells {{"a", "b"}});
  CHECK(cells_of("a\n1\n\n3\n") == Cells {{"a"}, {"1"}, {""}, {"3"}});
  CHECK(cells_of("a\r\n\r\n3\r\n") == Cells {{"a"}, {""}, {"3"}});
  CHECK(cells_of("a,b\n1,\n,\n") == Cells {{"a", "b"}, {"1", ""}, {"", ""}});
  CHECK(cells_of("a,b\n1,") == Cells {{"a", "b"}, {"1", ""}});
  using namespace std::string_view_literals;
  CHECK(cells_of("a,b\n1\0002,3\n"sv)
        == Cells {{"a", "b"}, {std::string {"1\0002"sv}, "3"}});
  // a blank line in a file of two columns is a ragged row
  CHECK(cells_of("a,b\n1,2\n\n3,4\n").front().front().contains("line 3"));
}

TEST_CASE("csv native: quotes are read as the text says")  // NOLINT
{
  CHECK(cells_of("a,b\n\"x,\"\"y\"\"\",2\n")
        == Cells {{"a", "b"}, {"x,\"y\"", "2"}});
  CHECK(cells_of("a,b\n\"x\r\ny\",2\n") == Cells {{"a", "b"}, {"x\r\ny", "2"}});
  CHECK(cells_of("a,b\n\"x\ry\",2\n") == Cells {{"a", "b"}, {"x\ry", "2"}});
  CHECK(cells_of("\"a\",\"b\"\n\"\"\"\",\"\"\n")
        == Cells {{"a", "b"}, {"\"", ""}});
  CHECK(cells_of("a\n\"\"\"x\"\"\"\n") == Cells {{"a"}, {"\"x\""}});
  // a quote inside a cell without quotes is data
  CHECK(cells_of("a,b\nx\"y,2\n") == Cells {{"a", "b"}, {"x\"y", "2"}});
  CHECK(cells_of("a,b\nx\"\"y,2\n") == Cells {{"a", "b"}, {"x\"\"y", "2"}});

  // a quoted null token is text unless the reader takes it as null
  CsvParseOptions options;
  options.quoted_strings_can_be_null = false;
  const auto text = parse_csv_table("a,b\n\"NA\",1\n", options, "t.csv");
  REQUIRE(text.has_value());
  CHECK(text->types[0] == ColumnType::string);
  const auto null = parse("a,b\n\"NA\",1\n");
  REQUIRE(null.has_value());
  CHECK(null->types[0] == ColumnType::null);
}

TEST_CASE("csv native: what rapidcsv lets pass is refused")  // NOLINT
{
  struct Case
  {
    std::string_view text;
    std::string_view error;
  };
  constexpr std::string_view open = "line 2: unterminated quoted value";
  constexpr std::string_view after =
      "line 2: unexpected character after a closing quote";
  constexpr std::string_view cr = "carriage return without a line feed";
  for (const auto& [text, error] :
       {
           Case {.text = "a,b\n\"x,2\n3,4\n", .error = open},
           Case {.text = "a\n\"", .error = open},
           Case {.text = "a\n\"\"\"\n", .error = open},
           Case {.text = "a,b\n\"x\"y,2\n", .error = after},
           Case {.text = "a,b\n\"x\" ,2\n", .error = after},
           Case {.text = "a,b\n\"x\"y\"z\",2\n", .error = after},
           Case {.text = "a,b\n\"x\" \"y\",2\n", .error = after},
           Case {.text = "a,b\r1,2\r", .error = "line 1: carriage return"},
           Case {.text = "a,b\n1,2\r", .error = "line 2: carriage return"},
           Case {.text = "a,b\n1\r,2\n", .error = cr},
           Case {.text = "a,b\n1,\r2\n", .error = cr},
           Case {.text = "a,b\n1,2\r\r\n", .error = cr},
           Case {.text = "a,b\n\"1\"\r,2\n", .error = cr},
           Case {.text = "a\n1\n\r", .error = "line 3: carriage return"},
           Case {.text = "\r", .error = cr},
           Case {.text = "\xFF\xFE"
                         "a",
                 .error = "UTF-16"},
           Case {.text = "\xFE\xFF"
                         "a",
                 .error = "UTF-16"},
       })
  {
    CAPTURE(text);
    const auto cells = parse_csv_text(text, {}, "bad.csv");
    REQUIRE_FALSE(cells.has_value());
    CHECK(cells.error().starts_with("bad.csv: "));
    CHECK(cells.error().contains(error));
    CHECK_FALSE(parse(text).has_value());
  }
}

TEST_CASE("csv native: the line number counts the lines in quotes")  // NOLINT
{
  const auto ragged = parse("a,b\n\"x\ny\r\nz\",1\n2\n");
  REQUIRE_FALSE(ragged.has_value());
  CHECK(ragged.error().contains("line 5"));
  const auto second = parse("a,b\n\"x\ny\",\"z\"w\n");
  REQUIRE_FALSE(second.has_value());
  CHECK(second.error().contains("line 3"));
}

TEST_CASE(
    "csv native: ragged rows are an error naming the file and line")  // NOLINT
{
  const auto short_row = parse("a,b\n1,2\n3\n", "ragged.csv");
  REQUIRE(!short_row.has_value());
  CHECK(short_row.error().find("ragged.csv") != std::string::npos);
  CHECK(short_row.error().find("line 3") != std::string::npos);

  const auto long_row = parse("a,b\n1,2,3\n", "ragged.csv");
  REQUIRE(!long_row.has_value());
  CHECK(long_row.error().find("line 2") != std::string::npos);
}

TEST_CASE("csv native: malformed quotes are errors, never crashes")  // NOLINT
{
  SUBCASE("unterminated quote")
  {
    const auto t = parse("a,b\n\"open,1\n", "q.csv");
    REQUIRE(!t.has_value());
    CHECK(t.error().find("q.csv") != std::string::npos);
  }
  SUBCASE("character after closing quote")
  {
    const auto t = parse("a,b\n\"x\"y,1\n", "q.csv");
    REQUIRE(!t.has_value());
  }
  SUBCASE("newline inside quote disallowed for model input")
  {
    CsvParseOptions opts;
    opts.newlines_in_values = false;
    const auto t = parse_csv_table("a,b\n\"x\ny\",1\n", opts, "m.csv");
    REQUIRE(!t.has_value());
    CHECK(t.error().find("m.csv") != std::string::npos);
  }
  SUBCASE("newline inside quote allowed for string readers")
  {
    const auto t = parse("a\n\"x\ny\"\n", "s.csv");
    REQUIRE(t.has_value());
    const auto col = std::static_pointer_cast<StringArray>(t->columns[0]);
    CHECK(col->value(0) == "x\ny");
  }
}

TEST_CASE(
    "csv native: duplicate columns, type override, include-missing")  // NOLINT
{
  SUBCASE("duplicate header names are an error")
  {
    const auto t = parse("a,a\n1,2\n");
    REQUIRE(!t.has_value());
  }
  SUBCASE("per-column type override")
  {
    const std::vector<CsvColumnTypeOverride> ov {
        {.name = "scenario", .type = ColumnType::int32},
    };
    const auto t =
        parse_csv_table("scenario,value\n1,2.5\n3,4.5\n", {}, "o.csv", ov);
    REQUIRE(t.has_value());
    CHECK(t->types[0] == ColumnType::int32);
    CHECK(t->types[1] == ColumnType::float64);
  }
  SUBCASE("declared-but-absent column is added all-null")
  {
    const std::vector<CsvColumnTypeOverride> ov {
        {.name = "block",
         .type = ColumnType::int32,
         .include_if_missing = true},
    };
    const auto t = parse_csv_table("value\n2.5\n4.5\n", {}, "o.csv", ov);
    REQUIRE(t.has_value());
    CHECK(t->header.size() == 2);
    CHECK(t->header[1] == "block");
    CHECK(t->types[1] == ColumnType::int32);
    CHECK(t->columns[1]->is_null(0));
    CHECK(t->columns[1]->is_null(1));
  }
  SUBCASE("override rejecting a bad value names the line")
  {
    const std::vector<CsvColumnTypeOverride> ov {
        {.name = "scenario", .type = ColumnType::int32},
    };
    const auto t = parse_csv_table("scenario\n1\nx\n", {}, "bad.csv", ov);
    REQUIRE(!t.has_value());
    CHECK(t.error().find("bad.csv") != std::string::npos);
    CHECK(t.error().find("line 3") != std::string::npos);
  }
}

TEST_CASE("csv native: parse_csv_text keeps cells verbatim")  // NOLINT
{
  const auto t = parse_csv_text("a,b\n\"x,y\",1\nNA,\"\"\n", {}, "t.csv");
  REQUIRE(t.has_value());
  REQUIRE(t->header.size() == 2);
  REQUIRE(t->rows.size() == 2);
  CHECK(t->rows[0][0] == "x,y");
  CHECK(t->rows[0][1] == "1");
  CHECK(t->rows[1][0] == "NA");
  CHECK(t->rows[1][1] == "");
}

TEST_CASE("csv native: table writer values through the typed arrays")  // NOLINT
{
  Int32Builder ib;
  ib.append(-7);
  ib.append(42);
  DoubleBuilder db;
  db.append(0.1);
  db.append_null();
  StringBuilder sb;
  sb.append("a,b");
  sb.append("c");

  // finish() consumes the builder ("Builders are consumed", table.hpp):
  // one call per builder, then reuse the column.
  const auto ibc = ib.finish();
  const auto dbc = db.finish();
  const auto sbc = sb.finish();

  const auto table = make_table(
      {
          {.name = "i", .type = ColumnType::int32},
          {.name = "d", .type = ColumnType::float64},
          {.name = "s", .type = ColumnType::string},
      },
      {ibc, dbc, sbc});
  CHECK(render_csv_table(*table) == "i,d,s\n-7,0.1,\"a,b\"\n42,,c\n");
}
