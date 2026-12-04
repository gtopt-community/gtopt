/**
 * @file      csv_table_writer.cpp
 * @brief     Small CSV tables written and read through Apache Arrow
 * @date      2026-12-02
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <arrow/api.h>
#include <arrow/csv/api.h>
#include <arrow/io/api.h>
#include <arrow/io/compressed.h>
#include <arrow/io/memory.h>
#include <arrow/util/compression.h>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/path_sandbox_arrow.hpp>

namespace gtopt
{

namespace
{

using ArrayPtr = std::shared_ptr<arrow::Array>;

[[nodiscard]] arrow::Result<ArrayPtr> text_array(
    const std::vector<std::string>& cells)
{
  arrow::StringBuilder builder;
  ARROW_RETURN_NOT_OK(builder.Reserve(static_cast<int64_t>(cells.size())));
  for (const auto& cell : cells) {
    ARROW_RETURN_NOT_OK(builder.Append(cell));
  }
  return builder.Finish();
}

/// Number column as a typed Arrow column, never int64: int32 when every
/// non-empty cell is an integer in the int32 range (a `CsvKind::number`
/// column); float64 when one is a floating-point number or the column is
/// declared `CsvKind::real`, or when an integral cell is beyond int32 (a
/// large integral value formatted "{:.10g}" is a real, not an id: every
/// gtopt id / index is int32).  Empty cells are nulls.  Not a number →
/// nullptr (the caller keeps it text).
[[nodiscard]] arrow::Result<ArrayPtr> number_array(
    const std::vector<std::string>& cells, const CsvColumn& column)
{
  const auto parse_int = [](const std::string& s, std::int64_t& v)
  {
    const auto* const end = s.data() + s.size();
    const auto [ptr, ec] = std::from_chars(s.data(), end, v);
    return ec == std::errc {} && ptr == end;
  };
  const auto parse_double = [](const std::string& s, double& v)
  {
    const auto* const end = s.data() + s.size();
    const auto [ptr, ec] = std::from_chars(s.data(), end, v);
    return ec == std::errc {} && ptr == end;
  };

  bool all_int = column.kind == CsvKind::number;
  std::vector<std::int64_t> ints(cells.size());
  for (std::size_t i = 0; i < cells.size(); ++i) {
    const auto& cell = cells[i];
    if (cell.empty() || (all_int && parse_int(cell, ints[i]))) {
      continue;
    }
    all_int = false;
    if (double v {}; !parse_double(cell, v)) {
      return ArrayPtr {};
    }
  }

  all_int =
      all_int
      && std::ranges::all_of(
          ints, [](std::int64_t v) { return std::in_range<std::int32_t>(v); });
  if (all_int) {
    arrow::Int32Builder builder;
    ARROW_RETURN_NOT_OK(builder.Reserve(static_cast<int64_t>(cells.size())));
    for (std::size_t i = 0; i < cells.size(); ++i) {
      if (cells[i].empty()) {
        ARROW_RETURN_NOT_OK(builder.AppendNull());
      } else {
        ARROW_RETURN_NOT_OK(builder.Append(static_cast<std::int32_t>(ints[i])));
      }
    }
    return builder.Finish();
  }

  arrow::DoubleBuilder builder;
  ARROW_RETURN_NOT_OK(builder.Reserve(static_cast<int64_t>(cells.size())));
  for (const auto& cell : cells) {
    double v {};
    if (cell.empty() || !parse_double(cell, v)) {
      ARROW_RETURN_NOT_OK(builder.AppendNull());
      continue;
    }
    ARROW_RETURN_NOT_OK(builder.Append(v));
  }
  return builder.Finish();
}

/// @p typed_numbers: number columns become int32 / float64 Arrow columns,
/// real columns float64
/// (else every column is a string column).
[[nodiscard]] arrow::Result<std::shared_ptr<arrow::Table>> make_table(
    const std::vector<CsvColumn>& columns,
    const std::vector<std::vector<std::string>>& cells,
    bool typed_numbers)
{
  arrow::FieldVector fields;
  std::vector<ArrayPtr> arrays;
  fields.reserve(columns.size());
  arrays.reserve(columns.size());
  for (std::size_t i = 0; i < columns.size(); ++i) {
    ArrayPtr array;
    if (typed_numbers && columns[i].kind != CsvKind::text) {
      ARROW_ASSIGN_OR_RAISE(array, number_array(cells[i], columns[i]));
    }
    if (!array) {
      ARROW_ASSIGN_OR_RAISE(array, text_array(cells[i]));
    }
    // ARROW_ASSIGN_OR_RAISE either sets array or returns early.
    // cppcheck-suppress nullPointerRedundantCheck
    fields.push_back(arrow::field(columns[i].name, array->type()));
    arrays.push_back(std::move(array));
  }
  return arrow::Table::Make(arrow::schema(std::move(fields)), arrays);
}

[[nodiscard]] arrow::Result<std::shared_ptr<arrow::Buffer>> render(
    const arrow::Table& table,
    arrow::csv::QuotingStyle values,
    arrow::csv::QuotingStyle header)
{
  auto options = arrow::csv::WriteOptions::Defaults();
  options.quoting_style = values;
  options.quoting_header = header;
  ARROW_ASSIGN_OR_RAISE(const auto sink,
                        arrow::io::BufferOutputStream::Create());
  ARROW_RETURN_NOT_OK(arrow::csv::WriteCSV(table, options, sink.get()));
  return sink->Finish();
}

/// Minimal quoting of an already typed table: no quotes at all when Arrow
/// accepts that, else text quoted where needed (header unquoted unless a
/// name needs it).  @p strict: only the unquoted form (error otherwise).
[[nodiscard]] arrow::Result<std::shared_ptr<arrow::Buffer>> render_typed(
    const arrow::Table& table, bool strict)
{
  using arrow::csv::QuotingStyle;
  auto buffer = render(table, QuotingStyle::None, QuotingStyle::None);
  if (strict || buffer.ok() || !buffer.status().IsInvalid()) {
    return buffer;
  }
  buffer = render(table, QuotingStyle::Needed, QuotingStyle::None);
  if (buffer.ok() || !buffer.status().IsInvalid()) {
    return buffer;
  }
  return render(table, QuotingStyle::Needed, QuotingStyle::Needed);
}

[[nodiscard]] arrow::Result<std::shared_ptr<arrow::Buffer>> render_table(
    const std::vector<CsvColumn>& columns,
    const std::vector<std::vector<std::string>>& cells)
{
  using arrow::csv::QuotingStyle;
  // 1. no quoting at all (Arrow rejects it when a value needs quotes)
  {
    ARROW_ASSIGN_OR_RAISE(const auto table, make_table(columns, cells, false));
    auto buffer = render(*table, QuotingStyle::None, QuotingStyle::None);
    if (buffer.ok() || !buffer.status().IsInvalid()) {
      return buffer;
    }
  }
  // 2. text quoted where needed, numbers typed; 3. header quoted too.
  ARROW_ASSIGN_OR_RAISE(const auto table, make_table(columns, cells, true));
  return render_typed(*table, /*strict=*/false);
}

/// Write @p buffers to @p path (sandboxed, hashed), an empty line between
/// two of them.  Through `open_output_stream`, so every table written
/// here follows the confidential output policy: sealed to
/// `<path>.gtseal` under `integrity_options.encrypt_outputs`, sealed or
/// omitted when it is a price-revealing output, plain otherwise
/// (confidential_mode.hpp).
[[nodiscard]] arrow::Status write_buffers(
    const std::filesystem::path& path,
    const std::vector<std::shared_ptr<arrow::Buffer>>& buffers,
    bool confidential)
{
  std::string target = path.string();
  auto opened = open_output_stream(target, confidential);
  if (!opened) {
    return arrow::Status::IOError(opened.error());
  }
  const auto output = std::move(*opened);
  for (std::size_t i = 0; i < buffers.size(); ++i) {
    if (i > 0) {
      ARROW_RETURN_NOT_OK(output->Write(std::string_view {"\n"}));
    }
    ARROW_RETURN_NOT_OK(output->Write(buffers[i]));
  }
  return output->Close();
}

[[nodiscard]] arrow::Result<CsvStrings> read_all_text(
    const std::function<
        arrow::Result<std::shared_ptr<arrow::io::InputStream>>()>& open)
{
  auto read_options = arrow::csv::ReadOptions::Defaults();
  read_options.use_threads = false;
  auto parse_options = arrow::csv::ParseOptions::Defaults();
  parse_options.newlines_in_values = true;
  auto convert_options = arrow::csv::ConvertOptions::Defaults();
  convert_options.strings_can_be_null = false;
  convert_options.quoted_strings_can_be_null = false;

  // Pass 1: the column names (types inferred, unused).
  std::vector<std::string> names;
  {
    ARROW_ASSIGN_OR_RAISE(const auto input, open());
    ARROW_ASSIGN_OR_RAISE(
        const auto reader,
        arrow::csv::TableReader::Make(arrow::io::default_io_context(),
                                      input,
                                      read_options,
                                      parse_options,
                                      convert_options));
    ARROW_ASSIGN_OR_RAISE(const auto table, reader->Read());
    names = table->schema()->field_names();
  }

  // Pass 2: every column as a string.
  for (const auto& name : names) {
    convert_options.column_types[name] = arrow::utf8();
  }
  ARROW_ASSIGN_OR_RAISE(const auto input, open());
  ARROW_ASSIGN_OR_RAISE(
      const auto reader,
      arrow::csv::TableReader::Make(arrow::io::default_io_context(),
                                    input,
                                    read_options,
                                    parse_options,
                                    convert_options));
  ARROW_ASSIGN_OR_RAISE(const auto table, reader->Read());

  CsvStrings out;
  out.header = table->schema()->field_names();
  out.rows.assign(static_cast<std::size_t>(table->num_rows()),
                  std::vector<std::string>(out.header.size()));
  for (int c = 0; c < table->num_columns(); ++c) {
    std::size_t row = 0;
    for (const auto& chunk : table->column(c)->chunks()) {
      const auto strings = std::static_pointer_cast<arrow::StringArray>(chunk);
      for (int64_t i = 0; i < strings->length(); ++i) {
        if (strings->IsValid(i)) {
          out.rows[row][static_cast<std::size_t>(c)] =
              std::string {strings->GetView(i)};
        }
        ++row;
      }
    }
  }
  return out;
}

using InputOpener =
    std::function<arrow::Result<std::shared_ptr<arrow::io::InputStream>>()>;

/// Open the CSV file @p path through the sandbox; a `.gz` / `.zst` name is
/// decompressed into memory (the codec only lives inside this call, so the
/// whole file is expanded here rather than streamed).
[[nodiscard]] arrow::Result<std::shared_ptr<arrow::io::InputStream>>
open_csv_file(const std::filesystem::path& path)
{
  ARROW_ASSIGN_OR_RAISE(auto file, sandbox_open_readable(path.string()));
  const auto ext = path.extension().string();
  if (ext != ".gz" && ext != ".zst") {
    return std::shared_ptr<arrow::io::InputStream> {std::move(file)};
  }
  ARROW_ASSIGN_OR_RAISE(
      const auto codec,
      arrow::util::Codec::Create(ext == ".gz" ? arrow::Compression::GZIP
                                              : arrow::Compression::ZSTD));
  ARROW_ASSIGN_OR_RAISE(
      const auto stream,
      arrow::io::CompressedInputStream::Make(codec.get(), file));
  arrow::BufferBuilder builder;
  constexpr auto chunk_size = static_cast<int64_t>(1U << 20U);
  while (true) {
    ARROW_ASSIGN_OR_RAISE(const auto chunk, stream->Read(chunk_size));
    if (chunk->size() == 0) {
      break;
    }
    ARROW_RETURN_NOT_OK(builder.Append(chunk->data(), chunk->size()));
  }
  ARROW_RETURN_NOT_OK(stream->Close());
  ARROW_ASSIGN_OR_RAISE(auto buffer, builder.Finish());
  return std::shared_ptr<arrow::io::InputStream> {
      std::make_shared<arrow::io::BufferReader>(std::move(buffer))};
}

/// One typed read: Arrow infers the column types (text allowed); the
/// columns named in @p types get that type instead.
[[nodiscard]] arrow::Result<std::shared_ptr<arrow::Table>> read_typed(
    const InputOpener& open, const std::shared_ptr<arrow::Schema>& types)
{
  auto read_options = arrow::csv::ReadOptions::Defaults();
  read_options.use_threads = false;
  auto parse_options = arrow::csv::ParseOptions::Defaults();
  parse_options.newlines_in_values = true;
  auto convert_options = arrow::csv::ConvertOptions::Defaults();
  convert_options.strings_can_be_null = false;
  convert_options.quoted_strings_can_be_null = false;
  if (types) {
    for (const auto& field : types->fields()) {
      convert_options.column_types[field->name()] = field->type();
    }
  }
  ARROW_ASSIGN_OR_RAISE(auto input, open());
  ARROW_ASSIGN_OR_RAISE(
      const auto reader,
      arrow::csv::TableReader::Make(arrow::io::default_io_context(),
                                    std::move(input),
                                    read_options,
                                    parse_options,
                                    convert_options));
  return reader->Read();
}

}  // namespace

CsvTable::CsvTable(std::vector<CsvColumn> columns)
    : m_columns_(std::move(columns))
    , m_cells_(m_columns_.size())
{
}

void CsvTable::add_row(std::vector<std::string> cells)
{
  if (cells.size() != m_columns_.size()) {
    m_ragged_ = true;
    cells.resize(m_columns_.size());
  }
  for (std::size_t i = 0; i < cells.size(); ++i) {
    m_cells_[i].push_back(std::move(cells[i]));
  }
  ++m_num_rows_;
}

std::expected<std::string, std::string> CsvTable::to_csv() const
{
  if (m_ragged_) {
    return std::unexpected(
        std::string {"CSV row with a wrong number of cells"});
  }
  auto buffer = render_table(m_columns_, m_cells_);
  if (!buffer.ok()) {
    return std::unexpected(buffer.status().ToString());
  }
  return (*buffer)->ToString();
}

namespace
{

[[nodiscard]] std::expected<void, std::string> write_or_error(
    const std::filesystem::path& path,
    const std::vector<std::shared_ptr<arrow::Buffer>>& buffers,
    bool confidential)
{
  if (const auto status = write_buffers(path, buffers, confidential);
      !status.ok())
  {
    return std::unexpected(
        std::format("CSV '{}': {}", path.string(), status.ToString()));
  }
  return {};
}

}  // namespace

std::expected<void, std::string> CsvTable::write(
    const std::filesystem::path& path, bool confidential) const
{
  return write_csv_sections(path, {this}, confidential);
}

std::expected<void, std::string> write_csv_sections(
    const std::filesystem::path& path,
    std::initializer_list<const CsvTable*> tables,
    bool confidential)
{
  std::vector<std::shared_ptr<arrow::Buffer>> buffers;
  for (const auto* const table : tables) {
    if (table == nullptr) {
      continue;
    }
    if (table->ragged()) {
      return std::unexpected(std::format(
          "CSV '{}': row with a wrong number of cells", path.string()));
    }
    auto buffer = render_table(table->columns(), table->cells());
    if (!buffer.ok()) {
      return std::unexpected(std::format(
          "CSV '{}': {}", path.string(), buffer.status().ToString()));
    }
    buffers.push_back(std::move(buffer).ValueUnsafe());
  }
  return write_or_error(path, buffers, confidential);
}

// ─── CsvRows ────────────────────────────────────────────────────────────

CsvRows::CsvRows(std::vector<Column> columns, bool quote_text)
    : m_columns_(std::move(columns))
    , m_quote_text_(quote_text)
{
  m_cells_.reserve(m_columns_.size());
  for (const auto& [name, kind] : m_columns_) {
    switch (kind) {
      case Kind::text:
        m_cells_.emplace_back(std::vector<std::string> {});
        break;
      case Kind::real:
        m_cells_.emplace_back(std::vector<std::optional<double>> {});
        break;
      case Kind::integer:
        m_cells_.emplace_back(std::vector<std::int32_t> {});
        break;
    }
  }
}

template<typename T>
std::vector<T>& CsvRows::cell(Kind kind)
{
  if (m_cell_ >= m_columns_.size() || m_columns_[m_cell_].second != kind) {
    throw std::logic_error(
        std::format("CsvRows: cell {} does not match the columns", m_cell_));
  }
  return std::get<std::vector<T>>(m_cells_[m_cell_]);
}

void CsvRows::advance() noexcept
{
  if (++m_cell_ == m_columns_.size()) {
    m_cell_ = 0;
    ++m_rows_;
  }
}

CsvRows& CsvRows::text(std::string_view v)
{
  cell<std::string>(Kind::text).emplace_back(v);
  advance();
  return *this;
}

CsvRows& CsvRows::real(double v)
{
  cell<std::optional<double>>(Kind::real).emplace_back(v);
  advance();
  return *this;
}

CsvRows& CsvRows::real(std::optional<double> v)
{
  cell<std::optional<double>>(Kind::real).push_back(v);
  advance();
  return *this;
}

CsvRows& CsvRows::append_integer(std::int32_t v)
{
  cell<std::int32_t>(Kind::integer).push_back(v);
  advance();
  return *this;
}

void CsvRows::throw_integer_out_of_range() const
{
  const auto& name =
      m_cell_ < m_columns_.size() ? m_columns_[m_cell_].first : "?";
  throw std::out_of_range(std::format(
      "CsvRows: integer cell of column '{}' outside the int32 range", name));
}

std::expected<std::shared_ptr<arrow::Table>, std::string> CsvRows::table() const
{
  if (m_cell_ != 0) {
    return std::unexpected(std::string {"CsvRows: incomplete last row"});
  }
  const auto build = [&] -> arrow::Result<std::shared_ptr<arrow::Table>>
  {
    arrow::FieldVector fields;
    arrow::ArrayVector arrays;
    for (std::size_t i = 0; i < m_columns_.size(); ++i) {
      std::shared_ptr<arrow::Array> array;
      if (const auto* t = std::get_if<std::vector<std::string>>(&m_cells_[i])) {
        ARROW_ASSIGN_OR_RAISE(array, text_array(*t));
      } else if (const auto* r =
                     std::get_if<std::vector<std::optional<double>>>(
                         &m_cells_[i]))
      {
        arrow::DoubleBuilder b;
        ARROW_RETURN_NOT_OK(b.Reserve(static_cast<int64_t>(r->size())));
        for (const auto& v : *r) {
          ARROW_RETURN_NOT_OK(v ? b.Append(*v) : b.AppendNull());
        }
        ARROW_ASSIGN_OR_RAISE(array, b.Finish());
      } else {
        const auto& n = std::get<std::vector<std::int32_t>>(m_cells_[i]);
        arrow::Int32Builder b;
        ARROW_RETURN_NOT_OK(b.AppendValues(n));
        ARROW_ASSIGN_OR_RAISE(array, b.Finish());
      }
      fields.push_back(arrow::field(m_columns_[i].first, array->type()));
      arrays.push_back(std::move(array));
    }
    return arrow::Table::Make(arrow::schema(std::move(fields)),
                              arrays,
                              static_cast<std::int64_t>(m_rows_));
  };
  auto t = build();
  if (!t.ok()) {
    return std::unexpected(t.status().ToString());
  }
  return std::move(t).ValueUnsafe();
}

std::expected<std::string, std::string> CsvRows::csv() const
{
  auto t = table();
  if (!t) {
    return std::unexpected(std::move(t.error()));
  }
  return table_to_csv(**t, m_quote_text_);
}

std::expected<void, std::string> CsvRows::write(
    const std::filesystem::path& path, bool confidential) const
{
  auto t = table();
  if (!t) {
    return std::unexpected(
        std::format("CSV '{}': {}", path.string(), t.error()));
  }
  auto buffer = render_typed(**t, !m_quote_text_);
  if (!buffer.ok()) {
    return std::unexpected(
        std::format("CSV '{}': {}", path.string(), buffer.status().ToString()));
  }
  return write_or_error(path, {std::move(buffer).ValueUnsafe()}, confidential);
}

std::expected<std::string, std::string> table_to_csv(const arrow::Table& table,
                                                     bool quote_text)
{
  auto buffer = render_typed(table, !quote_text);
  if (!buffer.ok()) {
    return std::unexpected(buffer.status().ToString());
  }
  return (*buffer)->ToString();
}

// ─── CsvStrings ─────────────────────────────────────────────────────────

std::optional<std::size_t> CsvStrings::column(
    std::string_view name) const noexcept
{
  for (std::size_t i = 0; i < header.size(); ++i) {
    if (header[i] == name) {
      return i;
    }
  }
  return std::nullopt;
}

std::string CsvStrings::at(std::size_t row, std::string_view name) const
{
  const auto c = column(name);
  if (!c || row >= rows.size() || *c >= rows[row].size()) {
    return {};
  }
  return rows[row][*c];
}

std::expected<CsvStrings, std::string> read_csv_strings(std::string_view text)
{
  const auto buffer = arrow::Buffer::FromString(std::string {text});
  auto result = read_all_text(
      [&] -> arrow::Result<std::shared_ptr<arrow::io::InputStream>>
      {
        return std::shared_ptr<arrow::io::InputStream> {
            std::make_shared<arrow::io::BufferReader>(buffer)};
      });
  if (!result.ok()) {
    return std::unexpected(result.status().ToString());
  }
  return std::move(result).ValueUnsafe();
}

std::expected<CsvStrings, std::string> read_csv_strings_file(
    const std::filesystem::path& path)
{
  auto result = read_all_text([&] { return open_csv_file(path); });
  if (!result.ok()) {
    return std::unexpected(
        std::format("CSV '{}': {}", path.string(), result.status().ToString()));
  }
  return std::move(result).ValueUnsafe();
}

// ─── typed general reader (outputs, logs, reports) ─────────────────────

std::expected<std::shared_ptr<arrow::Table>, std::string> read_csv_table(
    std::string_view text, const std::shared_ptr<arrow::Schema>& types)
{
  const auto buffer = arrow::Buffer::FromString(std::string {text});
  auto result = read_typed(
      [&] -> arrow::Result<std::shared_ptr<arrow::io::InputStream>>
      {
        return std::shared_ptr<arrow::io::InputStream> {
            std::make_shared<arrow::io::BufferReader>(buffer)};
      },
      types);
  if (!result.ok()) {
    return std::unexpected(result.status().ToString());
  }
  return std::move(result).ValueUnsafe();
}

std::expected<std::shared_ptr<arrow::Table>, std::string> read_csv_table_file(
    const std::filesystem::path& path,
    const std::shared_ptr<arrow::Schema>& types)
{
  auto result = read_typed([&] { return open_csv_file(path); }, types);
  if (!result.ok()) {
    return std::unexpected(
        std::format("CSV '{}': {}", path.string(), result.status().ToString()));
  }
  return std::move(result).ValueUnsafe();
}

std::expected<std::shared_ptr<arrow::Table>, std::string> read_csv_output_table(
    const std::filesystem::path& stem,
    const std::shared_ptr<arrow::Schema>& types)
{
  // Confinement is checked on the stem, so an escaping name fails loudly
  // instead of as "none exists".
  if (auto ok = sandbox_check(stem, SandboxAccess::read); !ok) {
    return std::unexpected(ok.error());
  }
  constexpr std::array<std::string_view, 3> suffixes {
      ".csv",
      ".csv.gz",
      ".csv.zst",
  };
  for (const auto suffix : suffixes) {
    auto path = stem;
    path += suffix;
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
      return read_csv_table_file(path, types);
    }
  }
  return std::unexpected(std::format(
      "CSV output '{0}': none of '{0}.csv', '{0}.csv.gz', '{0}.csv.zst' "
      "exists",
      stem.string()));
}

}  // namespace gtopt
