/**
 * @file      csv_table_writer.hpp
 * @brief     Small CSV tables written and read through Apache Arrow
 * @date      2026-12-02
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt never formats or parses CSV structure by hand: quoting, escaping,
 * delimiters and line ends belong to `arrow::csv`.  `CsvTable` is the one
 * helper for the small diagnostic / summary tables (`pricing.csv`,
 * `risk_measure.csv`, `cascade_levels.csv`, AC-check reports, ...): the
 * caller formats every cell's TEXT (numbers with `std::format`, so the
 * precision is exactly the one it always used) and the library writes the
 * table.
 *
 * Quoting (all decided by Arrow, see `CsvTable::to_csv`):
 *  1. The table is first rendered with `QuotingStyle::None` for both the
 *     header and the values.  Arrow refuses that whenever a value contains
 *     a delimiter, a quote or a line end; when it accepts, the bytes are
 *     the plain `a,b,c` lines gtopt always wrote.
 *  2. Otherwise text columns are quoted by Arrow (`QuotingStyle::Needed`,
 *     embedded quotes doubled) and number columns are typed Arrow columns
 *     (int32 when every cell is an integer -- an integer outside int32 is
 *     an error --, float64 otherwise or when the column is declared
 *     `CsvKind::real`; never quoted).
 *  3. A header name with structural characters gets the header quoted too.
 *
 * `CsvRows` is the typed, row-by-row variant (text / real / integer
 * cells, Arrow number rendering), same quoting.  `read_csv_strings` /
 * `read_csv_strings_file` read any CSV back through
 * `arrow::csv::TableReader` with every column as a string (embedded line
 * ends allowed), for consumers and tests that need the cell text.
 *
 * `read_csv_table` / `read_csv_table_file` / `read_csv_output_table` are
 * the general TYPED readers for tables gtopt itself writes (solution
 * fields, logs, reports, AcOpf tables, calibration logs, ...): Arrow infers
 * every column's type, so text columns (`zone`, `bus`, `status`, ...) stay
 * string columns.  They are not the model-input reader: input data goes
 * through `csv_read_table` (array_index_traits.hpp), which rejects any
 * non-numeric column.
 *
 * The header line is never quoted unless a column name needs it, so the
 * move to Arrow changes no file for plain identifiers.
 *
 * In a build without Arrow (`GTOPT_USE_ARROW=OFF`) rapidcsv reads and
 * writes the same data (csv_reader.hpp, csv_writer.hpp) with its own
 * quoting: only the cells and header names that hold a comma, a quote or
 * white space.
 */

#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/arrow_types.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/resource_limits.hpp>
#include <gtopt/table.hpp>

#if GTOPT_USE_ARROW
namespace arrow
{
class Status;
namespace io
{
class OutputStream;
}  // namespace io
}  // namespace arrow
#endif

namespace gtopt
{

/// How a CSV column is rendered when quoting is needed (see file comment).
enum class CsvKind : std::uint8_t
{
  number,  ///< numeric text (`std::format` output); never quoted; an
           ///< all-integer column is int32, else float64
  text,  ///< free text / identifiers; quoted by Arrow when needed
  real,  ///< numeric text that is always a float64 column (a value such
         ///< as an objective that may happen to be integral); never quoted
};

/// One column of a `CsvTable`.
struct CsvColumn
{
  std::string name;
  CsvKind kind {CsvKind::number};
};

/// A small table of pre-formatted cells, written as CSV by Arrow.
class CsvTable
{
public:
  explicit CsvTable(std::vector<CsvColumn> columns);

  /// Append one row.  @p cells must hold one cell per column; a short row
  /// is padded with empty cells, extra cells are dropped (and reported by
  /// `to_csv` / `write` as an error).
  void add_row(std::vector<std::string> cells);

  [[nodiscard]] std::size_t num_rows() const noexcept { return m_num_rows_; }
  [[nodiscard]] std::size_t num_columns() const noexcept
  {
    return m_columns_.size();
  }
  [[nodiscard]] const std::vector<CsvColumn>& columns() const noexcept
  {
    return m_columns_;
  }
  /// Column-major cells: `cells()[column][row]`.
  [[nodiscard]] const std::vector<std::vector<std::string>>& cells()
      const noexcept
  {
    return m_cells_;
  }
  /// A row had the wrong number of cells (`to_csv` / `write` then fail).
  [[nodiscard]] bool ragged() const noexcept { return m_ragged_; }

  /// The CSV text (header line + one line per row, `\n` line ends).
  [[nodiscard]] std::expected<std::string, std::string> to_csv() const;

  /// Write the CSV to @p path atomically (`fio::write_output_atomic`:
  /// staging name, path sandbox, the output certificate's hashing stream
  /// and the confidential output policy -- sealed to `<path>.gtseal`
  /// under `encrypt_outputs`).  @p confidential: a confidential market
  /// table, sealed or omitted in confidential market mode whatever its
  /// name.  @p cls: the fsync class (`critical` for `solution.csv`).  A
  /// failure never leaves a truncated file under the final name.
  [[nodiscard]] std::expected<void, std::string> write(
      const std::filesystem::path& path,
      bool confidential = false,
      fio::FileClass cls = fio::FileClass::bulk) const;

private:
  std::vector<CsvColumn> m_columns_;
  /// Column-major cells: `m_cells_[col][row]`.
  std::vector<std::vector<std::string>> m_cells_;
  std::size_t m_num_rows_ {0};
  bool m_ragged_ {false};
};

/// Write several tables to one file, an empty line between them (the
/// historical layout of `ac_check_s*_p*.csv`: iterations, then summary).
/// Each table is rendered by Arrow exactly like `CsvTable::write`.
[[nodiscard]] std::expected<void, std::string> write_csv_sections(
    const std::filesystem::path& path,
    std::initializer_list<const CsvTable*> tables,
    bool confidential = false,
    fio::FileClass cls = fio::FileClass::bulk);

/// Row-by-row builder of a TYPED table (text / real / integer columns),
/// written by Arrow with the same minimal quoting as `CsvTable` (header
/// unquoted; cells unquoted unless Arrow needs quotes).  Reals use Arrow's
/// shortest round-trip rendering.  Cells are appended in column order.
class CsvRows
{
public:
  enum class Kind : std::uint8_t
  {
    text,
    real,
    integer,
  };
  using Column = std::pair<std::string, Kind>;

  /// @p quote_text = false: the table must need no quotes at all (Arrow
  /// `QuotingStyle::None`; a text cell with a quote, comma or line break
  /// is then an error).
  explicit CsvRows(std::vector<Column> columns, bool quote_text = true);

  /// Next cell of the current row (column order); a mismatching kind or
  /// a cell past the last column is a programming error (throws).
  CsvRows& text(std::string_view v);
  CsvRows& real(double v);
  CsvRows& real(std::optional<double> v);  ///< empty cell when unset
  /// Integer cell, stored and written as an int32 column (the standard
  /// integer type of every gtopt table).  A value outside the int32 range
  /// is an error (throws std::out_of_range), never silently widened.
  template<std::integral T>
  CsvRows& integer(T v)
  {
    if (!std::in_range<std::int32_t>(v)) {
      throw_integer_out_of_range();
    }
    return append_integer(static_cast<std::int32_t>(v));
  }

  /// Number of complete rows.
  [[nodiscard]] std::size_t rows() const noexcept { return m_rows_; }

  /// The Arrow table (every row complete).
  [[nodiscard]] std::expected<ArrowTable, std::string> table() const;
  /// The table as CSV text, written by Arrow.
  [[nodiscard]] std::expected<std::string, std::string> csv() const;
  /// Write the CSV to @p path (sandboxed, hashed for the certificate,
  /// confidential output policy as `CsvTable::write`).
  [[nodiscard]] std::expected<void, std::string> write(
      const std::filesystem::path& path,
      bool confidential = false,
      fio::FileClass cls = fio::FileClass::bulk) const;

private:
  template<typename T>
  [[nodiscard]] std::vector<T>& cell(Kind kind);
  void advance() noexcept;
  CsvRows& append_integer(std::int32_t v);
  [[noreturn]] void throw_integer_out_of_range() const;

  std::vector<Column> m_columns_;
  std::vector<std::variant<std::vector<std::string>,
                           std::vector<std::optional<double>>,
                           std::vector<std::int32_t>>>
      m_cells_;
  bool m_quote_text_ {true};
  std::size_t m_cell_ {0};
  std::size_t m_rows_ {0};
};

/// @p table as CSV text, written by `arrow::csv::WriteCSV` with the
/// minimal quoting of `CsvTable` (@p quote_text = false: no quotes at all,
/// an error when a cell needs them).
[[nodiscard]] std::expected<std::string, std::string> table_to_csv(
    const TableRef& table, bool quote_text = true);

#if GTOPT_USE_ARROW
/// How `write_csv_stream` quotes: Arrow's two layouts gtopt writes.
enum class CsvStreamQuoting : std::uint8_t
{
  /// Nothing quoted; a header name or text cell holding a delimiter, a
  /// quote or a line end is an error (`QuotingStyle::None`).
  none,
  /// The header and every text cell quoted, embedded quotes doubled
  /// (`WriteOptions::Defaults()`, the layout of the result streams).
  text,
};

/// Append @p table to @p out as CSV, written by `arrow::csv::WriteCSV`.
/// @p header false: the rows only (the later batches of one file).
[[nodiscard]] arrow::Status write_csv_stream(const arrow::Table& table,
                                             CsvStreamQuoting quoting,
                                             bool header,
                                             arrow::io::OutputStream& out);
#endif

/// A CSV read by Arrow with every column as text: the header and the
/// row-major cells (exactly as written, unquoted; empty cells are "").
struct CsvStrings
{
  std::vector<std::string> header {};
  std::vector<std::vector<std::string>> rows {};

  /// Index of column @p name, or nullopt.
  [[nodiscard]] std::optional<std::size_t> column(
      std::string_view name) const noexcept;
  /// Cell (@p row, @p name), "" when either is absent.
  [[nodiscard]] std::string at(std::size_t row, std::string_view name) const;
};

/// Parse CSV @p text with `arrow::csv`; every column is read as a string
/// (no type inference), embedded line ends allowed.
[[nodiscard]] std::expected<CsvStrings, std::string> read_csv_strings(
    std::string_view text);

/// Read the CSV file @p path like `read_csv_strings`, through the path
/// sandbox.
[[nodiscard]] std::expected<CsvStrings, std::string> read_csv_strings_file(
    const std::filesystem::path& path);

/// Parse CSV @p text with `arrow::csv` into a TYPED table: column types are
/// inferred by Arrow (int64 / double / bool / string / null for an empty
/// column), so text columns are allowed — this is the reader for tables
/// gtopt writes (outputs, logs, reports), never for model input data (see
/// `csv_read_table`, which rejects text columns).  Empty text cells stay
/// "" (not null); empty number cells are null.  Embedded line ends are
/// allowed.  A column named in @p types is converted to that field's type
/// instead of the inferred one (e.g. the schema of the same table read from
/// Parquet, so a whole-valued double column is not read back as int64).
[[nodiscard]] std::expected<ArrowTable, std::string> read_csv_table(
    std::string_view text, const SchemaOverrides& types = {});

/// Read the CSV file @p path like `read_csv_table`, through the path
/// sandbox.  A `.gz` / `.zst` file name is decompressed (gzip / zstd).
/// @p max_bytes caps the DECOMPRESSED size (default
/// `ResourceLimits::default_max_input_file_size`, the decompression-bomb
/// cap; `std::nullopt` = no cap).
[[nodiscard]] std::expected<ArrowTable, std::string> read_csv_table_file(
    const std::filesystem::path& path,
    const SchemaOverrides& types = {},
    std::optional<std::uint64_t> max_bytes =
        ResourceLimits::default_max_input_file_size);

/// CSV file name suffixes in reader precedence: the plain `.csv` first,
/// then the gzip and zstd variants.  Every CSV reader of gtopt accepts all
/// three; committed files use `.csv.zst` (zstd, level 19) when the raw
/// file is >= 4 KiB and stay plain below (docs/input-data.md,
/// "Compressed CSV files").
inline constexpr std::array<std::string_view, 3> csv_file_suffixes {
    ".csv",
    ".csv.gz",
    ".csv.zst",
};

/// The variants `<stem>.csv`, `<stem>.csv.gz`, `<stem>.csv.zst` that exist,
/// in `csv_file_suffixes` precedence.
[[nodiscard]] std::vector<std::filesystem::path> existing_csv_variants(
    const std::filesystem::path& stem);

/// Warn (once per call) when @p variants holds more than one file: the
/// reader uses @p chosen and ignores the others.
void warn_shadowed_csv_variants(
    const std::vector<std::filesystem::path>& variants,
    const std::filesystem::path& chosen);

/// Resolve an explicitly named CSV file (`x.csv`, `x.csv.gz`, `x.csv.zst`):
/// @p path when it exists, else the first existing variant of the same stem
/// (`x.csv` named but only `x.csv.zst` committed reads the latter).  When
/// several variants exist a warning names the ignored ones.  Any other name,
/// or no existing variant, returns @p path unchanged (the caller's open then
/// reports it missing).
[[nodiscard]] std::filesystem::path resolve_csv_file(
    const std::filesystem::path& path);

/// The whole text of the CSV file @p path, resolved by `resolve_csv_file`
/// and read through the path sandbox; a `.gz` / `.zst` file is
/// decompressed.  @p max_bytes caps the (decompressed) size, so a small
/// compressed file cannot bypass an input size limit; the default is the
/// finite `ResourceLimits::default_max_input_file_size` (pass
/// `std::nullopt` for no cap).
[[nodiscard]] std::expected<std::string, std::string> read_csv_file_text(
    const std::filesystem::path& path,
    std::optional<std::uint64_t> max_bytes =
        ResourceLimits::default_max_input_file_size);

/// Read the output table @p stem (no extension) written as CSV: the first
/// of `<stem>.csv`, `<stem>.csv.gz`, `<stem>.csv.zst` that exists (a
/// warning names the others when several exist), like
/// `read_csv_table_file` (text columns allowed).  Error when none exists or
/// the existing one cannot be read.
[[nodiscard]] std::expected<ArrowTable, std::string> read_csv_output_table(
    const std::filesystem::path& stem, const SchemaOverrides& types = {});

}  // namespace gtopt
