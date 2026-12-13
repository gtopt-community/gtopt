/**
 * @file      csv_dialect_sniff.cpp
 * @brief     Sniff the separator / decimal mark of a CSV input table
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstddef>
#include <format>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/csv_dialect_sniff.hpp>
#include <gtopt/logging.hpp>

namespace gtopt
{

namespace
{

/// Lines (and their fields) the sniffer looks at.
constexpr std::size_t sniff_max_lines = 200;

constexpr std::string_view utf8_bom = "\xEF\xBB\xBF";

[[nodiscard]] constexpr auto is_digit(char c) noexcept -> bool
{
  return c >= '0' && c <= '9';
}

/// Byte offset of the first byte that is not valid UTF-8, or nullopt.
/// With @p complete false, a multi-byte sequence cut by the end of
/// @p text is not an error.
[[nodiscard]] auto first_invalid_utf8(std::string_view text,
                                      bool complete) noexcept
    -> std::optional<std::size_t>
{
  std::size_t i = 0;
  while (i < text.size()) {
    const auto c = static_cast<unsigned char>(text[i]);
    std::size_t len = 0;
    if (c < 0x80U) {
      ++i;
      continue;
    }
    if ((c & 0xE0U) == 0xC0U && c >= 0xC2U) {
      len = 2;
    } else if ((c & 0xF0U) == 0xE0U) {
      len = 3;
    } else if ((c & 0xF8U) == 0xF0U && c <= 0xF4U) {
      len = 4;
    } else {
      return i;
    }
    if (i + len > text.size()) {
      return complete ? std::optional {i} : std::nullopt;
    }
    for (std::size_t k = 1; k < len; ++k) {
      if ((static_cast<unsigned char>(text[i + k]) & 0xC0U) != 0x80U) {
        return i;
      }
    }
    i += len;
  }
  return std::nullopt;
}

/// Count of @p sep outside double quotes in @p line.
[[nodiscard]] auto count_unquoted(std::string_view line, char sep) noexcept
    -> std::size_t
{
  bool quoted = false;
  std::size_t n = 0;
  for (const char c : line) {
    if (c == '"') {
      quoted = !quoted;
    } else if (c == sep && !quoted) {
      ++n;
    }
  }
  return n;
}

/// Fields of @p line split at @p sep outside double quotes, unquoted.
[[nodiscard]] auto split_fields(std::string_view line, char sep)
    -> std::vector<std::string>
{
  std::vector<std::string> out(1);
  bool quoted = false;
  for (std::size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (c == '"') {
      if (quoted && i + 1 < line.size() && line[i + 1] == '"') {
        out.back() += '"';
        ++i;
      } else {
        quoted = !quoted;
      }
    } else if (c == sep && !quoted) {
      out.emplace_back();
    } else {
      out.back() += c;
    }
  }
  return out;
}

struct SniffLine
{
  std::size_t number {};  ///< 1-based line number in the file
  std::string_view text;
};

/// Non-empty lines of @p text, ended by LF, CRLF or a lone CR (old
/// macOS); the trailing partial line dropped unless @p complete.
[[nodiscard]] auto sniff_lines(std::string_view text, bool complete)
    -> std::vector<SniffLine>
{
  std::vector<SniffLine> lines;
  std::size_t number = 0;
  while (!text.empty() && lines.size() < sniff_max_lines) {
    const auto eol = text.find_first_of("\r\n");
    if (eol == std::string_view::npos && !complete) {
      break;  // partial last line of a head buffer
    }
    // A CR as the last byte of a head buffer may be the first half of
    // a CRLF: the line is complete either way.
    const auto line = text.substr(0, eol);
    auto next = eol == std::string_view::npos ? text.size() : eol + 1;
    if (eol != std::string_view::npos && text[eol] == '\r' && next < text.size()
        && text[next] == '\n')
    {
      ++next;
    }
    text.remove_prefix(next);
    ++number;
    if (!line.empty()) {
      lines.push_back({.number = number, .text = line});
    }
  }
  return lines;
}

/// Line breaks (LF, CRLF or a lone CR) in @p text.
[[nodiscard]] auto count_line_breaks(std::string_view text) noexcept
    -> std::size_t
{
  std::size_t n = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\n'
        || (text[i] == '\r' && (i + 1 == text.size() || text[i + 1] != '\n')))
    {
      ++n;
    }
  }
  return n;
}

}  // namespace

auto classify_csv_number(std::string_view field) noexcept -> CsvNumberShape
{
  // Trim blanks.
  while (!field.empty() && (field.front() == ' ' || field.front() == '\t')) {
    field.remove_prefix(1);
  }
  while (!field.empty() && (field.back() == ' ' || field.back() == '\t')) {
    field.remove_suffix(1);
  }
  if (!field.empty() && (field.front() == '-' || field.front() == '+')) {
    field.remove_prefix(1);
  }
  // Mantissa [digits . ,]; optional exponent e[+-]digits.
  auto mantissa = field;
  if (const auto e = field.find_first_of("eE"); e != std::string_view::npos) {
    auto exponent = field.substr(e + 1);
    if (!exponent.empty()
        && (exponent.front() == '-' || exponent.front() == '+'))
    {
      exponent.remove_prefix(1);
    }
    if (exponent.empty() || !std::ranges::all_of(exponent, is_digit)) {
      return CsvNumberShape::not_number;
    }
    mantissa = field.substr(0, e);
  }
  if (mantissa.empty() || !is_digit(mantissa.back())) {
    return CsvNumberShape::not_number;
  }
  std::size_t dots = 0;
  std::size_t commas = 0;
  for (const char c : mantissa) {
    if (c == '.') {
      ++dots;
    } else if (c == ',') {
      ++commas;
    } else if (!is_digit(c)) {
      return CsvNumberShape::not_number;
    }
  }
  if (dots + commas == 0) {
    return CsvNumberShape::integer;
  }
  if (dots + commas > 1) {
    return CsvNumberShape::grouped;
  }
  return dots == 1 ? CsvNumberShape::point_decimal
                   : CsvNumberShape::comma_decimal;
}

auto sniff_csv_format(std::string_view head,
                      bool complete,
                      std::string_view label,
                      CsvDelimiter dialect,
                      CsvDecimal decimal)
    -> std::expected<CsvFormat, std::string>
{
  const auto fail = [&](std::size_t line, const std::string& what)
  { return std::unexpected(std::format("{} line {}: {}", label, line, what)); };

  // A UTF-8 byte-order mark (Excel "CSV UTF-8") is safe to skip; Arrow
  // skips it too.
  if (head.starts_with(utf8_bom)) {
    head.remove_prefix(utf8_bom.size());
  }

  if (const auto bad = first_invalid_utf8(head, complete)) {
    const auto line = 1 + count_line_breaks(head.substr(0, *bad));
    return fail(line,
                std::format("byte 0x{:02X} is not UTF-8 (a Latin-1 / cp1252 "
                            "spreadsheet export?).  Re-save the file as UTF-8 "
                            "(Excel: \"CSV UTF-8\"), e.g. `iconv -f cp1252 -t "
                            "utf-8`",
                            static_cast<unsigned char>(head[*bad])));
  }

  const auto lines = sniff_lines(head, complete);
  if (lines.empty()) {
    return CsvFormat {};  // empty file: Arrow reports it
  }
  const auto& header = lines.front();

  // ── Separator ────────────────────────────────────────────────────────
  const auto commas = count_unquoted(header.text, ',');
  const auto semis = count_unquoted(header.text, ';');
  const auto tabs = count_unquoted(header.text, '\t');
  if (tabs > 0 && commas == 0 && semis == 0) {
    return fail(header.number,
                "the header is tab-separated, which gtopt does not read; "
                "re-save the file with ',' (or ';') separators");
  }

  CsvFormat format;
  switch (dialect) {
    case CsvDelimiter::comma:
      if (semis > 0 && commas == 0) {
        return fail(header.number,
                    std::format("the header '{}' is ';'-separated, but "
                                "options.input_options.csv_delimiter = "
                                "\"comma\"; use \"semicolon\" or \"auto\"",
                                header.text));
      }
      format.delimiter = ',';
      break;
    case CsvDelimiter::semicolon:
      if (commas > 0 && semis == 0) {
        return fail(header.number,
                    std::format("the header '{}' is ','-separated, but "
                                "options.input_options.csv_delimiter = "
                                "\"semicolon\"; use \"comma\" or \"auto\"",
                                header.text));
      }
      format.delimiter = ';';
      break;
    case CsvDelimiter::auto_detect:
      if (commas > 0 && semis > 0) {
        return fail(header.number,
                    std::format("cannot tell the separator: the header '{}' "
                                "has both ',' and ';'.  Set "
                                "options.input_options.csv_delimiter = "
                                "\"comma\" or \"semicolon\"",
                                header.text));
      }
      if (commas == 0 && semis == 0) {
        // One column: the separator does not matter, unless the rows
        // have one (then the header is not the header we think it is).
        const auto row_semis = std::ranges::any_of(
            lines | std::views::drop(1),
            [](const SniffLine& l) { return count_unquoted(l.text, ';') > 0; });
        if (row_semis) {
          return fail(header.number,
                      std::format("cannot tell the separator: the header "
                                  "'{}' has neither ',' nor ';' but the rows "
                                  "have ';'.  Set "
                                  "options.input_options.csv_delimiter = "
                                  "\"comma\" or \"semicolon\"",
                                  header.text));
        }
      }
      format.delimiter = semis > 0 ? ';' : ',';
      break;
  }

  // ── Field counts and number shapes ───────────────────────────────────
  const auto n_header = split_fields(header.text, format.delimiter).size();
  std::optional<SniffLine> comma_decimal;
  std::optional<std::string> comma_decimal_text;
  std::optional<SniffLine> point_decimal;
  std::optional<std::string> point_decimal_text;
  for (const auto& line : lines | std::views::drop(1)) {
    const auto fields = split_fields(line.text, format.delimiter);
    if (fields.size() != n_header) {
      const bool comma_split = format.delimiter == ','
          && fields.size() > n_header
          && std::ranges::any_of(fields,
                                 [](const auto& f)
                                 { return !f.empty() && is_digit(f.front()); });
      return fail(
          line.number,
          std::format("{} fields, but the header has {}{}",
                      fields.size(),
                      n_header,
                      comma_split
                          ? " (a decimal comma such as 1,5 in a ','-separated "
                            "file splits one number into two fields; re-save "
                            "the file with '.' decimals, or with ';' "
                            "separators (read as the semicolon/decimal-comma "
                            "dialect by csv_delimiter = \"auto\")"
                          : ""));
    }
    for (const auto& field : fields) {
      switch (classify_csv_number(field)) {
        case CsvNumberShape::grouped:
          return fail(line.number,
                      std::format("'{}' has a thousands separator, which "
                                  "gtopt does not read.  Format the column "
                                  "without digit grouping and re-export",
                                  field));
        case CsvNumberShape::comma_decimal:
          if (!comma_decimal) {
            comma_decimal = line;
            comma_decimal_text = field;
          }
          break;
        case CsvNumberShape::point_decimal:
          if (!point_decimal) {
            point_decimal = line;
            point_decimal_text = field;
          }
          break;
        case CsvNumberShape::not_number:
        case CsvNumberShape::integer:
          break;
      }
    }
  }

  // ── Decimal mark ─────────────────────────────────────────────────────
  if (comma_decimal && point_decimal) {
    return fail(std::max(comma_decimal->number, point_decimal->number),
                std::format("mixes decimal commas ('{}', line {}) and decimal "
                            "points ('{}', line {}); use one convention",
                            *comma_decimal_text,
                            comma_decimal->number,
                            *point_decimal_text,
                            point_decimal->number));
  }
  switch (decimal) {
    case CsvDecimal::point:
      if (comma_decimal) {
        return fail(comma_decimal->number,
                    std::format("'{}' uses a decimal comma, but "
                                "options.input_options.csv_decimal = "
                                "\"point\"; use \"comma\" or \"auto\"",
                                *comma_decimal_text));
      }
      break;
    case CsvDecimal::comma:
      if (point_decimal) {
        return fail(point_decimal->number,
                    std::format("'{}' has a '.', but "
                                "options.input_options.csv_decimal = "
                                "\"comma\" (a thousands separator?)",
                                *point_decimal_text));
      }
      format.decimal_point = ',';
      break;
    case CsvDecimal::auto_detect:
      // `;` comes with a decimal comma (spreadsheet export); a `;` file
      // with decimal points is unambiguous too.  In a `,` file a quoted
      // "1,5" is the only way a decimal comma survives the field split:
      // that is not a convention gtopt guesses.
      if (comma_decimal && format.delimiter == ',') {
        return fail(comma_decimal->number,
                    std::format("'{}' uses a decimal comma in a "
                                "','-separated file.  Re-save the file with "
                                "'.' decimals (or with ';' separators), or "
                                "set options.input_options.csv_decimal = "
                                "\"comma\"",
                                *comma_decimal_text));
      }
      format.decimal_point = comma_decimal ? ',' : '.';
      break;
  }
  if (format.delimiter == ';') {
    SPDLOG_WARN(
        "CSV '{}': semicolon/decimal-comma dialect detected (separator ';', "
        "decimal mark '{}')",
        label,
        format.decimal_point);
  }
  return format;
}

}  // namespace gtopt
