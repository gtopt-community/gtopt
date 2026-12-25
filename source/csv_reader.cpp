/**
 * @file      csv_reader.cpp
 * @brief     CSV reader without Apache Arrow, on rapidcsv (issue #1053)
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements include/gtopt/csv_reader.hpp: rapidcsv splits the text into
 * cells and takes the quotes off, `scan_records` checks its result and
 * the rest of the file types the columns.  See the header for the
 * security contract; this file is fuzzed by fuzz/fuzz_table_csv.cpp and
 * fuzz/fuzz_csv_native.cpp (ClusterFuzzLite).
 */

#include <algorithm>
#include <charconv>
#include <exception>
#include <format>
#include <sstream>

#include <fast_float/fast_float.h>
#include <gtopt/csv_reader.hpp>
#include <rapidcsv.h>

namespace gtopt
{

namespace
{

/// One cell of a scanned record.
struct CsvField
{
  std::string_view text;  ///< unescaped cell text
  bool quoted {false};
};

/// One scanned CSV record.
struct CsvRecord
{
  std::size_t line {1};  ///< 1-based line where the record starts
  std::vector<CsvField> fields;
};

/// Storage of the unquoted / decimal-translated cell texts: the views it
/// returns stay valid while more strings are added.
class Scratch
{
public:
  /// A view of @p s (kept alive by this scratch).
  [[nodiscard]] auto keep(std::string s) -> std::string_view
  {
    return *m_strings_.emplace_back(
        std::make_unique<std::string>(std::move(s)));
  }

  /// @p s with every @p from replaced by @p to (kept alive).
  [[nodiscard]] auto translate(std::string_view s, char from, char to)
      -> std::string_view
  {
    auto str = std::make_unique<std::string>(s);
    std::replace(str->begin(), str->end(), from, to);
    const auto view = std::string_view(*str);
    m_strings_.push_back(std::move(str));
    return view;
  }

private:
  std::vector<std::unique_ptr<std::string>> m_strings_;
};

/// @p text split into rows of cells by rapidcsv.  With @p unquote the
/// cells come without their quotes, else as they are in the text.
[[nodiscard]] auto csvr_document(std::string_view text,
                                 char delimiter,
                                 bool unquote) -> rapidcsv::Document
{
  std::istringstream in {std::string {text}};
  return rapidcsv::Document {
      in,
      rapidcsv::LabelParams {-1, -1},
      rapidcsv::SeparatorParams {delimiter,
                                 /*pTrim=*/false,
                                 /*pHasCR=*/false,
                                 /*pQuotedLinebreaks=*/true,
                                 /*pAutoQuote=*/unquote},
  };
}

/// The rows of @p text with every cell as it stands in the text, quotes
/// included; @p any_quoted tells whether some cell has them.
///
/// rapidcsv drops a carriage return that no line feed follows and joins
/// the text at its sides, so each cell is compared with the text it came
/// from: together the cells, delimiters and row ends must give @p text.
[[nodiscard]] auto csvr_raw_records(std::string_view text,
                                    const CsvParseOptions& options,
                                    std::string_view label,
                                    bool& any_quoted)
    -> std::expected<std::vector<CsvRecord>, std::string>
{
  const auto document =
      csvr_document(text, options.delimiter, /*unquote=*/false);

  constexpr std::string_view bom = "\xEF\xBB\xBF";
  std::size_t pos = text.starts_with(bom) ? bom.size() : 0;
  std::size_t line = 1;
  const auto lone_cr = [&]
  {
    return std::unexpected(
        std::format("{}: line {}: carriage return without a line feed (lines "
                    "must end in LF or CRLF)",
                    label,
                    line));
  };

  std::vector<CsvRecord> records;
  records.reserve(document.GetRowCount());
  for (std::size_t r = 0; r < document.GetRowCount(); ++r) {
    auto& record = records.emplace_back(CsvRecord {.line = line, .fields = {}});
    const auto cells = document.GetRow<std::string>(r);
    record.fields.reserve(cells.size());
    for (const auto& cell : cells) {
      if (!record.fields.empty()) {
        if (pos >= text.size() || text[pos] != options.delimiter) {
          return lone_cr();
        }
        ++pos;
      }
      const auto raw = text.substr(pos, cell.size());
      if (raw != cell) {
        return lone_cr();
      }
      pos += raw.size();
      const bool quoted = raw.starts_with('"');
      if (quoted) {
        any_quoted = true;
        if (!options.newlines_in_values
            && raw.find_first_of("\r\n") != std::string_view::npos)
        {
          return std::unexpected(std::format(
              "{}: line {}: newline inside a quoted value (the model "
              "input reader does not allow embedded line ends)",
              label,
              line));
        }
        line += static_cast<std::size_t>(std::ranges::count(raw, '\n'));
      }
      record.fields.push_back({.text = raw, .quoted = quoted});
    }
    // the row end; the last row may have none
    if (text.substr(pos).starts_with("\r\n")) {
      pos += 2;
    } else if (pos < text.size() && text[pos] == '\n') {
      ++pos;
    } else if (pos < text.size()) {
      return lone_cr();
    }
    ++line;
  }
  if (pos != text.size()) {
    return lone_cr();
  }
  return records;
}

/// Replace the quoted cells of @p records by rapidcsv's unquoted values.
///
/// A well-formed quoted cell is its value plus the two outer quotes plus
/// one more per quote of the value.  rapidcsv accepts other cells too (an
/// open quote, text after the closing one): these are errors here.
[[nodiscard]] auto csvr_unquote(std::string_view text,
                                const CsvParseOptions& options,
                                std::string_view label,
                                Scratch& scratch,
                                std::vector<CsvRecord>& records)
    -> std::expected<void, std::string>
{
  const auto document =
      csvr_document(text, options.delimiter, /*unquote=*/true);
  for (std::size_t r = 0; r < records.size(); ++r) {
    auto& [line, fields] = records[r];
    if (std::ranges::none_of(fields, &CsvField::quoted)) {
      continue;
    }
    auto values = document.GetRow<std::string>(r);
    std::size_t field_line = line;
    for (std::size_t c = 0; c < fields.size(); ++c) {
      auto& field = fields[c];
      if (!field.quoted) {
        continue;
      }
      const auto raw = field.text;
      auto& value = values.at(c);
      const auto inner =
          static_cast<std::size_t>(std::ranges::count(value, '"'));
      if (raw.size() != value.size() + 2 + inner) {
        const bool open = std::ranges::count(raw, '"') % 2 != 0;
        return std::unexpected(
            std::format("{}: line {}: {}",
                        label,
                        field_line,
                        open ? "unterminated quoted value"
                             : "unexpected character after a closing quote"));
      }
      field_line += static_cast<std::size_t>(std::ranges::count(raw, '\n'));
      field.text = scratch.keep(std::move(value));
    }
  }
  return {};
}

/// Split @p text into records (RFC-4180 quoting).  A blank line is a row
/// with a single empty (null) cell, the contract of gtopt's readers (a
/// missing value, common in spreadsheet exports); in a multi-column file
/// the ragged-row check rejects it naming the line.  Every error carries
/// @p label and, where there is one, a 1-based line number.
[[nodiscard]] auto scan_records(std::string_view text,
                                const CsvParseOptions& options,
                                std::string_view label,
                                Scratch& scratch,
                                std::vector<CsvRecord>& records)
    -> std::expected<void, std::string>
{
  if (text.starts_with("\xFF\xFE") || text.starts_with("\xFE\xFF")) {
    return std::unexpected(
        std::format("{}: UTF-16 text; save the file as UTF-8", label));
  }
  try {
    bool any_quoted = false;
    auto raw = csvr_raw_records(text, options, label, any_quoted);
    if (!raw) {
      return std::unexpected(std::move(raw.error()));
    }
    records = std::move(*raw);
    if (any_quoted) {
      return csvr_unquote(text, options, label, scratch, records);
    }
    return {};
  } catch (const std::exception& e) {
    return std::unexpected(std::format("{}: {}", label, e.what()));
  }
}

/// Exact match of @p value against @p tokens.
[[nodiscard]] auto is_token(std::string_view value,
                            const std::vector<std::string>& tokens) noexcept
    -> bool
{
  return std::ranges::any_of(tokens,
                             [value](const auto& t) { return value == t; });
}

/// The cell's null status under the quoted/quoted-strings rules.
[[nodiscard]] auto cell_is_null(const CsvField& cell,
                                const CsvParseOptions& options) noexcept -> bool
{
  if (cell.quoted && !options.quoted_strings_can_be_null) {
    return false;
  }
  return is_token(cell.text, options.null_values);
}

/// Strict integer parse (optional '-', digits only, full consumption —
/// Arrow's StringToInt64 semantics; no '+', no whitespace).
[[nodiscard]] auto parse_int64(std::string_view s, std::int64_t& out) noexcept
    -> bool
{
  if (s.empty()) {
    return false;
  }
  const auto* const first = s.data();
  const auto* const last = first + s.size();
  const auto [ptr, ec] = std::from_chars(first, last, out);
  return ec == std::errc {} && ptr == last;
}

/// Correctly-rounded double parse via fast_float, with the dialect's
/// decimal mark translated to '.' (Arrow's StringToFloat semantics: any
/// other character fails the parse, so a stray '.' with a ',' decimal
/// mark is an error, not a thousands separator).
[[nodiscard]] auto parse_double(std::string_view s,
                                char decimal_point,
                                double& out,
                                Scratch& scratch) -> bool
{
  if (decimal_point != '.') {
    s = scratch.translate(s, decimal_point, '.');
  }
  // Arrow's StringToFloat accepts a leading '+' ("+5" is a double);
  // fast_float (like std::from_chars) does not — strip it here.  The int
  // path above deliberately keeps rejecting it (StringToInt semantics).
  if (!s.empty() && s.front() == '+') {
    s.remove_prefix(1);
  }
  if (s.empty()) {
    return false;
  }
  const auto* const first = s.data();
  const auto* const last = first + s.size();
  const auto result = fast_float::from_chars(first, last, out);
  return result.ec == std::errc {} && result.ptr == last;
}

enum class CellKind : std::uint8_t
{
  null,
  int64,
  boolean,
  real,
  text,
};

/// Classify one cell for type inference (null → int64 → bool → real → text).
[[nodiscard]] auto classify(const CsvField& cell,
                            const CsvParseOptions& options,
                            Scratch& scratch) -> CellKind
{
  if (cell_is_null(cell, options)) {
    return CellKind::null;
  }
  std::int64_t i {};
  if (parse_int64(cell.text, i)) {
    return CellKind::int64;
  }
  if (is_token(cell.text, options.true_values)
      || is_token(cell.text, options.false_values))
  {
    return CellKind::boolean;
  }
  double d {};
  if (parse_double(cell.text, options.decimal_point, d, scratch)) {
    return CellKind::real;
  }
  return CellKind::text;
}

/// Build one typed column of @p type from the records' column @p col.
[[nodiscard]] auto build_typed_column(const std::vector<CsvRecord>& records,
                                      std::size_t col,
                                      ColumnType type,
                                      const CsvParseOptions& options,
                                      std::string_view label,
                                      Scratch& scratch)
    -> std::expected<std::shared_ptr<ColumnArray>, std::string>
{
  const std::size_t num_rows = records.size() - 1;

  const auto null_cell = [&](const CsvField& cell)
  { return cell_is_null(cell, options); };

  switch (type) {
    case ColumnType::int64:
    case ColumnType::int32: {
      const bool is32 = type == ColumnType::int32;
      Int64Builder builder;
      builder.reserve(num_rows);
      for (std::size_t r = 0; r < num_rows; ++r) {
        const auto& cell = records[r + 1].fields[col];
        if (null_cell(cell)) {
          builder.append_null();
          continue;
        }
        std::int64_t v {};
        if (!parse_int64(cell.text, v)) {
          return std::unexpected(
              std::format("{}: line {}: could not parse '{}' as an integer",
                          label,
                          records[r + 1].line,
                          cell.text));
        }
        if (is32 && !std::in_range<std::int32_t>(v)) {
          return std::unexpected(
              std::format("{}: line {}: integer {} is outside the int32 range",
                          label,
                          records[r + 1].line,
                          v));
        }
        builder.append(v);
      }
      if (!is32) {
        return builder.finish();
      }
      // Narrow the verified-in-range int64 column to int32.
      const auto arr = std::static_pointer_cast<Int64Array>(builder.finish());
      Int32Builder narrow;
      narrow.reserve(num_rows);
      for (std::int64_t i = 0; i < arr->length(); ++i) {
        if (arr->is_null(i)) {
          narrow.append_null();
        } else {
          narrow.append(static_cast<std::int32_t>(arr->value(i)));
        }
      }
      return narrow.finish();
    }
    case ColumnType::float64: {
      DoubleBuilder builder;
      builder.reserve(num_rows);
      for (std::size_t r = 0; r < num_rows; ++r) {
        const auto& cell = records[r + 1].fields[col];
        if (null_cell(cell)) {
          builder.append_null();
          continue;
        }
        double v {};
        if (!parse_double(cell.text, options.decimal_point, v, scratch)) {
          return std::unexpected(
              std::format("{}: line {}: could not parse '{}' as a number",
                          label,
                          records[r + 1].line,
                          cell.text));
        }
        builder.append(v);
      }
      return builder.finish();
    }
    case ColumnType::boolean: {
      BooleanBuilder builder;
      builder.reserve(num_rows);
      for (std::size_t r = 0; r < num_rows; ++r) {
        const auto& cell = records[r + 1].fields[col];
        if (null_cell(cell)) {
          builder.append_null();
          continue;
        }
        if (is_token(cell.text, options.true_values)) {
          builder.append(/*v=*/true);
        } else if (is_token(cell.text, options.false_values)) {
          builder.append(/*v=*/false);
        } else {
          return std::unexpected(
              std::format("{}: line {}: could not parse '{}' as true/false",
                          label,
                          records[r + 1].line,
                          cell.text));
        }
      }
      return builder.finish();
    }
    case ColumnType::string: {
      StringBuilder builder;
      builder.reserve(num_rows);
      for (std::size_t r = 0; r < num_rows; ++r) {
        const auto& cell = records[r + 1].fields[col];
        if (options.strings_can_be_null && null_cell(cell)) {
          builder.append_null();
          continue;
        }
        builder.append(cell.text);
      }
      return builder.finish();
    }
    case ColumnType::null:
      return make_null_array(ColumnType::null,
                             static_cast<std::int64_t>(num_rows));
    default:
      return std::unexpected(
          std::format("{}: unsupported column type override '{}' for column {}",
                      label,
                      column_type_name(type),
                      col));
  }
}

}  // namespace

auto CsvParsedTable::column_index(std::string_view name) const noexcept
    -> std::ptrdiff_t
{
  for (std::size_t i = 0; i < header.size(); ++i) {
    if (header[i] == name) {
      return static_cast<std::ptrdiff_t>(i);
    }
  }
  return -1;
}

auto parse_csv_table(std::string_view text,
                     const CsvParseOptions& options,
                     std::string_view label,
                     const std::vector<CsvColumnTypeOverride>& overrides)
    -> std::expected<CsvParsedTable, std::string>
{
  std::vector<CsvRecord> records;
  Scratch scratch;
  if (auto scanned = scan_records(text, options, label, scratch, records);
      !scanned)
  {
    return std::unexpected(std::move(scanned.error()));
  }

  CsvParsedTable out;
  if (records.empty()) {
    return out;  // an empty file is an empty table (0 columns, 0 rows)
  }

  out.header.reserve(records.front().fields.size());
  for (const auto& f : records.front().fields) {
    out.header.emplace_back(f.text);
  }
  const std::size_t num_cols = out.header.size();
  for (std::size_t i = 0; i < num_cols; ++i) {
    for (std::size_t j = i + 1; j < num_cols; ++j) {
      if (out.header[i] == out.header[j]) {
        return std::unexpected(std::format(
            "{}: duplicate column name '{}'", label, out.header[i]));
      }
    }
  }

  // Ragged rows are a hard error naming the line (arrow's default invalid
  // row behaviour; gtopt never enables padding).
  for (std::size_t r = 1; r < records.size(); ++r) {
    if (records[r].fields.size() != num_cols) {
      return std::unexpected(
          std::format("{}: line {}: expected {} columns, got {}",
                      label,
                      records[r].line,
                      num_cols,
                      records[r].fields.size()));
    }
  }
  out.num_rows = static_cast<std::int64_t>(records.size() - 1);

  out.types.resize(num_cols);
  out.columns.resize(num_cols);
  for (std::size_t c = 0; c < num_cols; ++c) {
    // Override?
    const CsvColumnTypeOverride* ov = nullptr;
    for (const auto& o : overrides) {
      if (o.name == out.header[c]) {
        ov = &o;
        break;
      }
    }
    ColumnType type = ColumnType::null;
    if (ov != nullptr) {
      type = ov->type;
    } else {
      // Infer: any text → string; else any real → double; else any int →
      // int64; else any bool → boolean; else all-null.
      bool any_text = false;
      bool any_real = false;
      bool any_int = false;
      bool any_bool = false;
      for (std::size_t r = 1; r < records.size(); ++r) {
        switch (classify(records[r].fields[c], options, scratch)) {
          case CellKind::null:
            break;
          case CellKind::int64:
            any_int = true;
            break;
          case CellKind::boolean:
            any_bool = true;
            break;
          case CellKind::real:
            any_real = true;
            break;
          case CellKind::text:
            any_text = true;
            break;
        }
        if (any_text) {
          break;
        }
      }
      if (any_text) {
        type = ColumnType::string;
      } else if (any_real) {
        type = ColumnType::float64;
      } else if (any_int) {
        type = ColumnType::int64;
      } else if (any_bool) {
        type = ColumnType::boolean;
      } else {
        type = ColumnType::null;
      }
    }

    auto column = build_typed_column(records, c, type, options, label, scratch);
    if (!column) {
      return std::unexpected(std::move(column.error()));
    }
    out.types[c] = type;
    out.columns[c] = std::move(*column);
  }

  // Declared-but-absent columns (include_missing_columns).
  for (const auto& o : overrides) {
    if (o.include_if_missing && out.column_index(o.name) < 0) {
      out.header.push_back(o.name);
      out.types.push_back(o.type);
      out.columns.push_back(make_null_array(o.type, out.num_rows));
    }
  }
  return out;
}

auto parse_csv_text(std::string_view text,
                    const CsvParseOptions& options,
                    std::string_view label)
    -> std::expected<CsvTextTable, std::string>
{
  std::vector<CsvRecord> records;
  Scratch scratch;
  if (auto scanned = scan_records(text, options, label, scratch, records);
      !scanned)
  {
    return std::unexpected(std::move(scanned.error()));
  }

  CsvTextTable out;
  if (records.empty()) {
    return out;
  }
  for (const auto& f : records.front().fields) {
    out.header.emplace_back(f.text);
  }
  const std::size_t num_cols = out.header.size();
  for (std::size_t r = 1; r < records.size(); ++r) {
    if (records[r].fields.size() != num_cols) {
      return std::unexpected(
          std::format("{}: line {}: expected {} columns, got {}",
                      label,
                      records[r].line,
                      num_cols,
                      records[r].fields.size()));
    }
  }
  out.rows.reserve(records.size() - 1);
  for (std::size_t r = 1; r < records.size(); ++r) {
    std::vector<std::string> row;
    row.reserve(num_cols);
    for (const auto& f : records[r].fields) {
      row.emplace_back(f.text);
    }
    out.rows.push_back(std::move(row));
  }
  return out;
}

}  // namespace gtopt
