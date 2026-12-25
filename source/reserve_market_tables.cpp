/**
 * @file      reserve_market_tables.cpp
 * @brief     Load the reserve-market book tables and the operator δ table
 * @date      Tue Dec  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every `<table>_table` name of a ReserveMarket (and
 * `reserve_market_options.delta_table`) is read with the standard input
 * reader (`try_read_table`: Parquet, CSV, compressed variants, sandbox,
 * size limit) from `<input_directory>/ReserveMarket/<name>` and recorded
 * in the run manifest as an `input_table`, like every other input file.
 * The rows are appended to the matching inline array, so the same
 * validation applies to both forms.
 */

#include <expected>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#endif
#if GTOPT_USE_ARROW
#  include <arrow/csv/api.h>
#endif
#include <arrow/io/memory.h>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/arrow_input_guards.hpp>
#include <gtopt/arrow_types.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/csv_reader.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/reserve_market_book.hpp>
#include <gtopt/reserve_market_raw.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/secure_file.hpp>
#include <gtopt/utils.hpp>
#if GTOPT_USE_ARROW
#  include <parquet/arrow/reader.h>
#endif

namespace gtopt
{

namespace
{

/// One column of a loaded table, read cell by cell.
class TableColumn
{
public:
  TableColumn(const ArrowTable& table, std::string_view name)
#if GTOPT_USE_ARROW
      : m_col_(table->GetColumnByName(std::string {name}))
#else
      : m_col_(table->get_column(name))
#endif
  {
  }

  [[nodiscard]] bool exists() const noexcept { return m_col_ != nullptr; }

  [[nodiscard]] std::optional<std::string> str(std::int64_t row) const
  {
    const auto [arr, i] = locate(row);
    if (arr == nullptr || is_null(*arr, i)) {
      return std::nullopt;
    }
#if GTOPT_USE_ARROW
    if (const auto* s = dynamic_cast<const arrow::StringArray*>(arr)) {
      return std::string {s->GetView(i)};
    }
    if (const auto* s = dynamic_cast<const arrow::LargeStringArray*>(arr)) {
      return std::string {s->GetView(i)};
    }
#else
    if (const auto* s = dynamic_cast<const StringArray*>(arr)) {
      return std::string {s->value(i)};
    }
#endif
    if (const auto v = num(row)) {
      // An integer-typed id column (uid) read as text.
      return std::format("{}", std::llround(*v));
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<double> num(std::int64_t row) const
  {
    const auto [arr, i] = locate(row);
    if (arr == nullptr || is_null(*arr, i)) {
      return std::nullopt;
    }
#if GTOPT_USE_ARROW
    if (const auto* a = dynamic_cast<const arrow::DoubleArray*>(arr)) {
      return a->Value(i);
    }
    if (const auto* a = dynamic_cast<const arrow::FloatArray*>(arr)) {
      return static_cast<double>(a->Value(i));
    }
    // Integer columns are int32: tables are normalised when read.
    if (const auto* a = dynamic_cast<const arrow::Int32Array*>(arr)) {
      return static_cast<double>(a->Value(i));
    }
    if (const auto* a = dynamic_cast<const arrow::BooleanArray*>(arr)) {
      return a->Value(i) ? 1.0 : 0.0;
    }
#else
    if (const auto* a = dynamic_cast<const DoubleArray*>(arr)) {
      return a->value(i);
    }
    if (const auto* a = dynamic_cast<const FloatArray*>(arr)) {
      return static_cast<double>(a->value(i));
    }
    // Integer columns are int32: tables are normalised when read.
    if (const auto* a = dynamic_cast<const Int32Array*>(arr)) {
      return static_cast<double>(a->value(i));
    }
    if (const auto* a = dynamic_cast<const BooleanArray*>(arr)) {
      return a->value(i) ? 1.0 : 0.0;
    }
#endif
    return std::nullopt;
  }

  [[nodiscard]] std::optional<bool> boolean(std::int64_t row) const
  {
    if (const auto v = num(row)) {
      return *v != 0.0;
    }
    if (const auto s = str(row)) {
      return *s == "true" || *s == "1" || *s == "True";
    }
    return std::nullopt;
  }

private:
  [[nodiscard]] static bool is_null(const ArrayElement& a, std::int64_t i)
#if GTOPT_USE_ARROW
  {
    return a.IsNull(i);
  }
#else
  {
    return a.is_null(i);
  }
#endif

  [[nodiscard]] std::pair<const ArrayElement*, std::int64_t> locate(
      std::int64_t row) const
  {
    if (m_col_ == nullptr) {
      return {nullptr, 0};
    }
    for (const auto& chunk : m_col_->chunks()) {
      if (row < chunk->length()) {
        return {chunk.get(), row};
      }
      row -= chunk->length();
    }
    return {nullptr, 0};
  }

  ArrowChunkedArray m_col_;
};

#if GTOPT_USE_ARROW
/// arrow::Buffer over decrypted bytes; keeps the guarded memory alive
/// (zeroed when the last reference goes).
class PlainArrowBuffer final : public arrow::Buffer
{
public:
  explicit PlainArrowBuffer(std::shared_ptr<seal::PlainBuffer> plain)
      : arrow::Buffer(plain->data(), static_cast<std::int64_t>(plain->size()))
      , m_plain_(std::move(plain))
  {
  }

private:
  std::shared_ptr<seal::PlainBuffer> m_plain_;
};
#endif

/// `<path>.parquet.gtseal`, decrypted in memory; nullopt when absent.
/// Arrow's messages are withheld: they could quote a cell.
[[nodiscard]] std::optional<ArrowTable> read_sealed_table(
    const std::filesystem::path& path,
    std::string_view class_dir,
    std::string_view name,
    std::uint64_t max_bytes)
{
#if GTOPT_USE_ARROW
  auto sealed = path;
  sealed += ".parquet";
  sealed += seal::file_suffix;
  if (!std::filesystem::exists(sealed)) {
    return std::nullopt;
  }
  for (const auto* ext : {".parquet",
                          ".parquet.gz",
                          ".parquet.zst",
                          ".csv",
                          ".csv.gz",
                          ".csv.zst"})
  {
    auto plain = path;
    plain += ext;
    if (std::filesystem::exists(plain)) {
      throw std::runtime_error(std::format(
          "table '{}': both {} and its sealed twin exist; remove one",
          name,
          plain.string()));
    }
  }
  const auto role = std::format("table:{}/{}.parquet", class_dir, name);
  auto plain = ConfidentialMode::instance().open_sealed(
      sealed,
      role,
      manifest_role::input_table,
      "parquet",
      static_cast<std::size_t>(max_bytes));
  if (!plain) {
    throw std::runtime_error(
        std::format("table '{}': {}", name, plain.error()));
  }
  const auto input = std::make_shared<arrow::io::BufferReader>(
      std::make_shared<PlainArrowBuffer>(std::move(*plain)));
  auto reader = parquet::arrow::OpenFile(input, arrow::default_memory_pool());
  if (!reader.ok()) {
    throw std::runtime_error(std::format(
        "table '{}': the decrypted content is not a Parquet file ({})",
        name,
        reader.status().CodeAsString()));
  }
  auto table = (*reader)->ReadTable();
  if (!table.ok()) {
    throw std::runtime_error(
        std::format("table '{}': cannot read the decrypted Parquet table ({})",
                    name,
                    table.status().CodeAsString()));
  }
  reject_nan_in_float_columns(**table, sealed.string());
  return *table;
#else
  // No Arrow (issue #1053): the sealed twin is the CSV variant.
  auto sealed = path;
  sealed += ".csv";
  sealed += seal::file_suffix;
  if (!std::filesystem::exists(sealed)) {
    return std::nullopt;
  }
  const auto role = std::format("table:{}/{}.csv", class_dir, name);
  auto plain = ConfidentialMode::instance().open_sealed(
      sealed,
      role,
      manifest_role::input_table,
      "csv",
      static_cast<std::size_t>(max_bytes));
  if (!plain) {
    throw std::runtime_error(
        std::format("table '{}': {}", name, plain.error()));
  }
  CsvParseOptions parse;
  parse.newlines_in_values = false;
  auto parsed = parse_csv_table((*plain)->view(), parse, sealed.string());
  if (!parsed) {
    throw std::runtime_error(
        std::format("table '{}': {}", name, parsed.error()));
  }
  std::vector<Field> fields;
  fields.reserve(parsed->header.size());
  for (std::size_t i = 0; i < parsed->header.size(); ++i) {
    fields.push_back(
        {.name = std::move(parsed->header[i]), .type = parsed->types[i]});
  }
  auto table = make_table(std::move(fields), std::move(parsed->columns));
  reject_nan_in_float_columns(*table, sealed.string());
  return table;
#endif
}

struct TableReader
{
  const PlanningOptionsLP* opts {nullptr};

  /// Read one table; throws std::runtime_error when it cannot be read.
  [[nodiscard]] ArrowTable read(std::string_view name) const
  {
    const auto path = build_table_path(
        opts->input_directory(), ReserveMarket::class_name.full_name(), name);
    const auto limit = opts->resource_limits().effective_max_input_file_size();
    if (auto sealed =
            read_sealed_table(path,
                              path.parent_path().filename().string(),
                              path.filename().string(),
                              limit.value_or(std::uint64_t {1} << 34U)))
    {
      return normalize_integer_columns_to_int32(*sealed, path.string());
    }
    auto t = try_read_table(path,
                            opts->input_format(),
                            opts->resource_limits().input_file_cap(),
                            opts->input_options());
    if (!t) {
      throw std::runtime_error(std::format("table '{}': {}", name, t.error()));
    }
    // Every integer column of any width becomes int32 here, once
    // (range-checked): the readers below only see int32.
    return normalize_integer_columns_to_int32(*t, path.string());
  }
};

[[nodiscard]] std::string req_str(const TableColumn& col,
                                  std::int64_t row,
                                  std::string_view table,
                                  std::string_view name)
{
  if (auto v = col.str(row)) {
    return *v;
  }
  throw std::runtime_error(
      std::format("table '{}': row {} has no '{}'", table, row, name));
}

[[nodiscard]] double req_num(const TableColumn& col,
                             std::int64_t row,
                             std::string_view table,
                             std::string_view name)
{
  if (auto v = col.num(row)) {
    return *v;
  }
  throw std::runtime_error(
      std::format("table '{}': row {} has no numeric '{}'", table, row, name));
}

/// Optional integer `day` (time scope) of one row.
[[nodiscard]] OptInt day_of(const TableColumn& col,
                            std::int64_t row,
                            std::string_view table)
{
  const auto v = col.num(row);
  if (!v) {
    return std::nullopt;
  }
  const auto day = checked_integral<Int>(*v);
  if (!day) {
    throw std::runtime_error(std::format(
        "table '{}': row {} has a 'day' {} that is not an integer in the "
        "int range",
        table,
        row,
        *v));
  }
  return day;
}

/// Integer `band` of one raw offer row (1 when the column is absent / null).
[[nodiscard]] Int band_of(const TableColumn& col,
                          std::int64_t row,
                          std::string_view table)
{
  const auto v = col.num(row);
  if (!v) {
    return 1;
  }
  const auto band = checked_integral<Int>(*v);
  if (!band) {
    throw std::runtime_error(std::format(
        "table '{}': row {} has a 'band' {} that is not an integer in the "
        "int range",
        table,
        row,
        *v));
  }
  return *band;
}

#if GTOPT_USE_ARROW
/// arrow::Buffer owning a std::string (a plaintext raw CSV file).
class StringArrowBuffer final : public arrow::Buffer
{
public:
  explicit StringArrowBuffer(std::shared_ptr<std::string> s)
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes
      : arrow::Buffer(reinterpret_cast<const std::uint8_t*>(s->data()),
                      static_cast<std::int64_t>(s->size()))
      , m_s_(std::move(s))
  {
  }

private:
  std::shared_ptr<std::string> m_s_;
};
#endif

/// The option that selects each raw schema (for the messages).
[[nodiscard]] std::string_view quantity_source_text(bool offer_quantity)
{
  return offer_quantity ? R"(offer_quantity_source = "offer")"
                        : R"(offer_quantity_source = "availability")";
}

/// The schema tag of a raw table, when present, must be the one of the
/// quantity source: price-only rows (default) or rows with mw.
void check_raw_schema(std::string_view tag,
                      std::string_view name,
                      bool offer_quantity)
{
  const auto expected = raw_offer_schema(offer_quantity);
  if (tag.empty() || tag == expected) {
    return;
  }
  if (tag == raw_offer_schema(!offer_quantity)) {
    throw std::runtime_error(std::format(
        "raw offer table '{}': schema '{}' needs reserve_market_options.{} "
        "(the run has {}, schema '{}')",
        name,
        tag,
        quantity_source_text(!offer_quantity),
        quantity_source_text(offer_quantity),
        expected));
  }
  throw std::runtime_error(
      std::format("raw offer table '{}': schema '{}' is not supported "
                  "(expected '{}')",
                  name,
                  tag,
                  expected));
}

/// A raw CSV buffer -> table.  An optional first line
/// `# gtopt_schema: <tag>` is checked and skipped.  Arrow's messages are
/// withheld (they could quote a cell).
[[nodiscard]] ArrowTable parse_raw_csv(std::string_view text,
                                       std::string_view name,
                                       bool offer_quantity)
{
  constexpr std::string_view tag_prefix = "# gtopt_schema:";
  if (text.starts_with('#')) {
    const auto nl = text.find('\n');
    auto line = text.substr(0, nl);
    if (line.ends_with('\r')) {
      line.remove_suffix(1);
    }
    if (line.starts_with(tag_prefix)) {
      auto tag = line.substr(tag_prefix.size());
      while (!tag.empty() && tag.front() == ' ') {
        tag.remove_prefix(1);
      }
      check_raw_schema(tag, name, offer_quantity);
    }
    // The schema line is not part of the table: skip it.
    text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
  }
#if GTOPT_USE_ARROW
  auto read_opts = arrow::csv::ReadOptions::Defaults();
  read_opts.use_threads = false;
  const auto parse_opts = arrow::csv::ParseOptions::Defaults();
  auto conv = arrow::csv::ConvertOptions::Defaults();
  for (const auto* c : {"config_id", "service", "block", "owner"}) {
    conv.column_types[c] = arrow::utf8();
  }
  for (const auto* c : {"hour", "mw", "price"}) {
    conv.column_types[c] = arrow::float64();
  }
  // int32 like every integer column gtopt reads and writes; a value
  // outside int32 fails the read.  Parquet raw tables of any integer
  // width (older files: int64) are normalised to int32 when read.
  conv.column_types["band"] = arrow::int32();
  conv.column_types["day"] = arrow::int32();
  auto reader = arrow::csv::TableReader::Make(
      arrow::io::default_io_context(),
      std::make_shared<arrow::io::BufferReader>(
          arrow::Buffer::FromString(std::string {text})),
      read_opts,
      parse_opts,
      conv);
  if (!reader.ok()) {
    throw std::runtime_error(
        std::format("raw offer table '{}': cannot read the CSV ({})",
                    name,
                    reader.status().CodeAsString()));
  }
  auto table = (*reader)->Read();
  if (!table.ok()) {
    throw std::runtime_error(
        std::format("raw offer table '{}': cannot read the CSV ({})",
                    name,
                    table.status().CodeAsString()));
  }
  return *table;
#else
  // The native CSV reader (issue #1053) with the raw offer's typed
  // columns.
  CsvParseOptions parse;
  parse.newlines_in_values = false;
  const std::vector<CsvColumnTypeOverride> overrides {
      {.name = "config_id", .type = ColumnType::string},
      {.name = "service", .type = ColumnType::string},
      {.name = "block", .type = ColumnType::string},
      {.name = "owner", .type = ColumnType::string},
      {.name = "hour", .type = ColumnType::float64},
      {.name = "mw", .type = ColumnType::float64},
      {.name = "price", .type = ColumnType::float64},
      {.name = "band", .type = ColumnType::int32},
      {.name = "day", .type = ColumnType::int32},
  };
  auto parsed = parse_csv_table(text, parse, name, overrides);
  if (!parsed) {
    throw std::runtime_error(
        std::format("raw offer table '{}': cannot read the CSV ({})",
                    name,
                    parsed.error()));
  }
  std::vector<Field> fields;
  fields.reserve(parsed->header.size());
  for (std::size_t i = 0; i < parsed->header.size(); ++i) {
    fields.push_back(
        {.name = std::move(parsed->header[i]), .type = parsed->types[i]});
  }
  return make_table(std::move(fields), std::move(parsed->columns));
#endif
}

/// Read the raw offer table `<name>`: `.parquet.gtseal`, `.csv.gtseal`,
/// `.parquet` (standard reader) or `.csv` / `.csv.gz` / `.csv.zst` (typed
/// raw CSV reader).
[[nodiscard]] ArrowTable read_raw_table(std::string_view name,
                                        const TableReader& reader,
                                        bool offer_quantity)
{
  const auto& opts = *reader.opts;
  const auto path = build_table_path(
      opts.input_directory(), ReserveMarket::class_name.full_name(), name);
  const auto max_bytes = static_cast<std::size_t>(
      opts.resource_limits().effective_max_input_file_size().value_or(
          std::uint64_t {1} << 34U));
  const auto with = [&](std::string_view ext)
  {
    auto p = path;
    p += ext;
    return p;
  };
  const auto class_dir = path.parent_path().filename().string();
  const auto base = path.filename().string();
  const auto sealed_csv = with(std::format(".csv{}", seal::file_suffix));
  if (std::filesystem::exists(sealed_csv)) {
    for (const auto* ext : {".csv", ".csv.gz", ".csv.zst", ".parquet"}) {
      if (std::filesystem::exists(with(ext))) {
        throw std::runtime_error(std::format(
            "table '{}': both {} and a sealed twin exist; remove one",
            name,
            with(ext).string()));
      }
    }
    auto plain = ConfidentialMode::instance().open_sealed(
        sealed_csv,
        std::format("table:{}/{}.csv", class_dir, base),
        manifest_role::input_table,
        "csv",
        max_bytes);
    if (!plain) {
      throw std::runtime_error(
          std::format("table '{}': {}", name, plain.error()));
    }
    // parse_raw_csv takes the text in both backends (its ON branch wraps
    // it in an arrow Buffer itself); the sealed buffer's guarded memory
    // stays alive through `plain` for the whole call.
    const auto t = parse_raw_csv((*plain)->view(), name, offer_quantity);
    reject_nan_in_float_columns(*t, sealed_csv.string());
    return normalize_integer_columns_to_int32(t, sealed_csv.string());
  }
  ArrowTable t;
  // The raw CSV: `<name>.csv`, else `<name>.csv.gz` / `<name>.csv.zst`
  // (committed raw tables >= 4 KiB are `.csv.zst`), read by the typed raw
  // reader in every variant, so the `# gtopt_schema:` line and the column
  // types are the same; only when no Parquet twin exists.
  const auto csv_variants = existing_csv_variants(path);
  if (!csv_variants.empty() && !std::filesystem::exists(with(".parquet"))
      && !std::filesystem::exists(
          with(std::format(".parquet{}", seal::file_suffix))))
  {
    const auto& csv = csv_variants.front();
    warn_shadowed_csv_variants(csv_variants, csv);
    if (auto ok = sandbox_check(csv, SandboxAccess::read); !ok) {
      throw std::runtime_error(ok.error());
    }
    std::string content;
    std::string_view variant = "csv";
    if (csv.extension() == ".csv") {
      auto plain = read_file_nofollow(csv, max_bytes);
      if (!plain) {
        throw std::runtime_error(
            std::format("table '{}': {}", name, plain.error()));
      }
      content = std::move(plain->content);
    } else {
      auto text = read_csv_file_text(csv, max_bytes);
      if (!text) {
        throw std::runtime_error(
            std::format("table '{}': {}", name, text.error()));
      }
      content = std::move(*text);
      variant = csv.extension() == ".gz" ? "csv.gz" : "csv.zst";
    }
    record_input_file(manifest_role::input_table, csv, variant);
    t = parse_raw_csv(content, name, offer_quantity);
    reject_nan_in_float_columns(*t, csv.string());
    t = normalize_integer_columns_to_int32(t, csv.string());
  } else {
    t = reader.read(name);
#if GTOPT_USE_ARROW
    if (const auto& md = t->schema()->metadata()) {
      if (const auto i = md->FindKey("gtopt_schema"); i >= 0) {
        check_raw_schema(md->value(i), name, offer_quantity);
      }
    }
#else
    if (const auto* tag = t->schema()->metadata() != nullptr
            ? t->schema()->metadata()->get("gtopt_schema")
            : nullptr)
    {
      check_raw_schema(*tag, name, offer_quantity);
    }
#endif
  }
  return t;
}

/// Raw rows of a table.  Messages name the column and row, never a value.
[[nodiscard]] std::vector<RawOfferRow> raw_rows(const ArrowTable& t,
                                                std::string_view tn,
                                                bool offer_quantity)
{
  const TableColumn cfg(t, "config_id");
  const TableColumn svc(t, "service");
  const TableColumn hour(t, "hour");
  const TableColumn blk(t, "block");
  const TableColumn day(t, "day");
  const TableColumn band(t, "band");
  const TableColumn mw(t, "mw");
  const TableColumn price(t, "price");
  const TableColumn owner(t, "owner");
  if (!hour.exists() && !blk.exists()) {
    throw std::runtime_error(std::format(
        "raw offer table '{}': needs an 'hour' or a 'block' column", tn));
  }
  // Schema of the quantity source: price only (default, schema
  // kRawPriceSchema, no mw column) or with the offered maximum mw.
  if (mw.exists() && !offer_quantity) {
    throw std::runtime_error(std::format(
        "raw offer table '{}': has an 'mw' column, but offers are price "
        "only under reserve_market_options.{} (schema '{}'); set "
        "reserve_market_options.{} to use the offered quantity",
        tn,
        quantity_source_text(/*offer_quantity=*/false),
        kRawPriceSchema,
        quantity_source_text(/*offer_quantity=*/true)));
  }
  if (!mw.exists() && offer_quantity) {
    throw std::runtime_error(
        std::format("raw offer table '{}': needs an 'mw' column under "
                    "reserve_market_options.{} (schema '{}')",
                    tn,
                    quantity_source_text(/*offer_quantity=*/true),
                    kRawOfferSchema));
  }
  std::vector<RawOfferRow> rows;
  rows.reserve(static_cast<std::size_t>(t->num_rows()));
  for (std::int64_t r = 0; r < t->num_rows(); ++r) {
    rows.push_back({
        .config_id = req_str(cfg, r, tn, "config_id"),
        .service = req_str(svc, r, tn, "service"),
        .hour = hour.num(r),
        .block = blk.str(r),
        .day = day_of(day, r, tn),
        .band = band_of(band, r, tn),
        .mw = offer_quantity ? std::optional {req_num(mw, r, tn, "mw")}
                             : std::nullopt,
        .price = req_num(price, r, tn, "price"),
        .owner = owner.str(r),
    });
  }
  return rows;
}

void load_book_tables(ReserveMarket& m,
                      const TableReader& reader,
                      const ReserveMarketOptions& rmo)
{
  if (m.participant_table) {
    const auto t = reader.read(*m.participant_table);
    const TableColumn name(t, "name");
    const TableColumn group(t, "group");
    for (std::int64_t r = 0; r < t->num_rows(); ++r) {
      const auto n = req_str(name, r, *m.participant_table, "name");
      const auto g = req_str(group, r, *m.participant_table, "group");
      m.participant_array.push_back({.name = n, .group = g});
    }
  }
  if (m.configuration_table) {
    const auto& tn = *m.configuration_table;
    const auto t = reader.read(tn);
    const TableColumn name(t, "name");
    const TableColumn part(t, "participant");
    const TableColumn gen(t, "generator");
    const TableColumn prov(t, "reserve_provision");
    const TableColumn tech(t, "technology");
    const TableColumn status(t, "status");
    const TableColumn pnom(t, "nominal_capacity");
    const TableColumn mid(t, "market_id");
    for (std::int64_t r = 0; r < t->num_rows(); ++r) {
      const auto n = req_str(name, r, tn, "name");
      const auto p = req_str(part, r, tn, "participant");
      const auto g = req_str(gen, r, tn, "generator");
      const auto te = req_str(tech, r, tn, "technology");
      ReserveMarketConfiguration c {
          .name = n,
          .participant = p,
          .generator = SingleId {g},
          .technology = te,
          .status = status.str(r),
          .nominal_capacity = pnom.num(r),
          .market_id = mid.str(r),
      };
      if (auto pv = prov.str(r)) {
        c.reserve_provision = SingleId {*pv};
      }
      m.configuration_array.push_back(std::move(c));
    }
  }
  if (m.capacity_table) {
    const auto& tn = *m.capacity_table;
    const auto t = reader.read(tn);
    const TableColumn cfg(t, "configuration");
    const TableColumn svc(t, "service");
    const TableColumn en(t, "enabled");
    const TableColumn maxc(t, "max_mw");
    const TableColumn lim(t, "limitation");
    const TableColumn avail(t, "available");
    const TableColumn day(t, "day");
    for (std::int64_t r = 0; r < t->num_rows(); ++r) {
      const auto c = req_str(cfg, r, tn, "configuration");
      const auto s = req_str(svc, r, tn, "service");
      const auto mx = req_num(maxc, r, tn, "max_mw");
      m.capacity_array.push_back({
          .configuration = c,
          .service = s,
          .enabled = en.boolean(r),
          .max_mw = mx,
          .limitation = lim.num(r),
          .available = avail.num(r),
          .day = day_of(day, r, tn),
      });
    }
  }
  if (m.theta_table) {
    const auto& tn = *m.theta_table;
    const auto t = reader.read(tn);
    const TableColumn tech(t, "technology");
    const TableColumn svc(t, "service");
    const TableColumn th(t, "theta");
    for (std::int64_t r = 0; r < t->num_rows(); ++r) {
      const auto te = req_str(tech, r, tn, "technology");
      const auto s = req_str(svc, r, tn, "service");
      const auto v = req_num(th, r, tn, "theta");
      m.theta_array.push_back({.technology = te, .service = s, .theta = v});
    }
  }
  if (m.offer_table) {
    const auto& tn = *m.offer_table;
    const auto t = reader.read(tn);
    const TableColumn cfg(t, "configuration");
    const TableColumn svc(t, "service");
    const TableColumn blk(t, "block");
    const TableColumn price(t, "price");
    const TableColumn day(t, "day");
    // Offered quantity (offer_quantity_source = "offer"); the book
    // rejects it under the default "availability".
    const TableColumn mw(t, "mw");
    for (std::int64_t r = 0; r < t->num_rows(); ++r) {
      const auto c = req_str(cfg, r, tn, "configuration");
      const auto s = req_str(svc, r, tn, "service");
      const auto b = req_str(blk, r, tn, "block");
      const auto p = req_num(price, r, tn, "price");
      m.offer_array.push_back({
          .configuration = c,
          .service = s,
          .block = b,
          .price = p,
          .day = day_of(day, r, tn),
          .mw = mw.num(r),
      });
    }
  }
  if (m.pivotal_table) {
    const auto& tn = *m.pivotal_table;
    const auto t = reader.read(tn);
    const TableColumn svc(t, "service");
    const TableColumn blk(t, "block");
    const TableColumn grp(t, "group");
    const TableColumn day(t, "day");
    for (std::int64_t r = 0; r < t->num_rows(); ++r) {
      const auto s = req_str(svc, r, tn, "service");
      const auto b = req_str(blk, r, tn, "block");
      const auto g = req_str(grp, r, tn, "group");
      m.pivotal_array.push_back({
          .service = s,
          .block = b,
          .group = g,
          .day = day_of(day, r, tn),
      });
    }
  }
  // The tables are now inline rows: clear the names so a re-load (or a
  // JSON write-back) does not append them twice.
  m.participant_table.reset();
  m.configuration_table.reset();
  m.capacity_table.reset();
  m.theta_table.reset();
  m.offer_table.reset();
  m.pivotal_table.reset();

  if (m.raw_offer_table) {
    const auto tn = *m.raw_offer_table;
    const bool offer_quantity = rmo.use_offer_quantity();
    const auto rows = raw_rows(
        read_raw_table(tn, reader, offer_quantity), tn, offer_quantity);
    auto ex = expand_raw_offers(
        m, rows, RawOfferOptions::from(rmo, confidential_mode_active()));
    if (!ex) {
      throw std::runtime_error(
          std::format("raw offer table '{}': {}", tn, ex.error()));
    }
    SPDLOG_INFO(
        "ReserveMarket '{}': raw offers '{}': {}", m.name, tn, ex->summary());
    apply_raw_offers(m, std::move(*ex));
    m.raw_offer_table.reset();
  }
}

}  // namespace

std::expected<void, std::string> load_reserve_market_tables(Planning& planning,
                                                            bool reset_rejects)
{
  auto& markets = planning.system.reserve_market_array;
  auto& rmo = planning.options.reserve_market_options;
  if (reset_rejects) {
    clear_raw_offer_rejects();
  }
  if (markets.empty() && !rmo.delta_table) {
    return {};
  }
  ConfidentialMode::instance().offer_options(
      planning.options.integrity_options);
  const PlanningOptionsLP opts(planning.options);
  const TableReader reader {.opts = &opts};
  for (auto& m : markets) {
    try {
      load_book_tables(m, reader, rmo);
    } catch (const std::exception& ex) {
      return std::unexpected(
          std::format("ReserveMarket '{}': {}", m.name, ex.what()));
    }
  }
  if (rmo.delta_table) {
    try {
      const auto tn = *rmo.delta_table;
      const auto t = reader.read(tn);
      const TableColumn mk(t, "market");
      const TableColumn svc(t, "service");
      const TableColumn blk(t, "block");
      const TableColumn dl(t, "delta");
      for (std::int64_t r = 0; r < t->num_rows(); ++r) {
        const auto s = req_str(svc, r, tn, "service");
        const auto b = req_str(blk, r, tn, "block");
        const auto d = req_num(dl, r, tn, "delta");
        rmo.delta_array.push_back(
            {.market = mk.str(r), .service = s, .block = b, .delta = d});
      }
      rmo.delta_table.reset();
      SPDLOG_INFO("Loaded {} reserve-market operator delta row(s) from '{}'",
                  t->num_rows(),
                  tn);
    } catch (const std::exception& ex) {
      return std::unexpected(
          std::format("reserve_market_options.delta_table: {}", ex.what()));
    }
  }
  return {};
}

}  // namespace gtopt
