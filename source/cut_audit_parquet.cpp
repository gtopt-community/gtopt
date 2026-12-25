/**
 * @file      cut_audit_parquet.cpp
 * @brief     Parquet forms of the auditable cut files (part 2):
 *            certified Parquet (`gtopt-cuts-parquet/1`), the logical payload
 *            of internal SDDP cut files, and format detection
 * @date      2026-11-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The payload hash is format-independent: every reader here produces the
 * same `CutTable` the text reader produces, so `payload_sha256` (and with
 * it the manifest and its signature) certifies the cuts in any format.
 * See docs/cut-auditing.md, "Parquet cut files".
 */

#include <array>
#include <cerrno>
#include <cmath>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <tuple>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#  include <arrow/io/api.h>
#  include <gtopt/path_sandbox_arrow.hpp>
#  include <parquet/arrow/reader.h>
#  include <parquet/arrow/writer.h>
#  include <parquet/file_reader.h>
#  include <parquet/properties.h>
#endif
#include <gtopt/arrow_input_guards.hpp>
#include <gtopt/arrow_types.hpp>
#include <gtopt/atomic_file.hpp>
#include <gtopt/cut_audit.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/scope_exit.hpp>
#include <unistd.h>

namespace gtopt::cuts
{

namespace
{

constexpr std::string_view alpha_class = "Sddp";
constexpr std::string_view alpha_var = "alpha";

[[nodiscard]] std::optional<std::string> slurp_if_exists(
    const std::filesystem::path& p)
{
  std::error_code ec;
  if (!std::filesystem::is_regular_file(p, ec)) {
    return std::nullopt;
  }
  // Through the path sandbox, like the cut file itself: a sidecar that
  // leads outside the sandbox (a symlink) is refused and treated as absent
  //.
  const auto in = sandbox_ifstream(p, std::ios::binary);
  if (!in || !in.is_open()) {
    return std::nullopt;
  }
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

#if GTOPT_USE_ARROW
namespace arrow_only
{

struct ArrowFile
{
  std::shared_ptr<arrow::Table> table;
  std::shared_ptr<const arrow::KeyValueMetadata> kv;
};

[[nodiscard]] std::expected<ArrowFile, std::string> read_arrow(
    const std::filesystem::path& path)
{
  auto in = sandbox_open_readable(path.string());
  if (!in.ok()) {
    return std::unexpected(std::format(
        "cannot open {}: {}", path.string(), in.status().message()));
  }
  // Close the OS handle on every exit, after the reader is gone: the
  // parquet reader's pre-buffer may keep a reference to the file past
  // ReadTable(), and Windows cannot delete a file that is still open.
  const ScopeExit close_input {[file = *in] { std::ignore = file->Close(); }};
  std::unique_ptr<parquet::arrow::FileReader> reader;
#  if ARROW_VERSION_MAJOR >= 19
  auto of = parquet::arrow::OpenFile(*in, arrow::default_memory_pool());
  if (!of.ok()) {
    return std::unexpected(
        std::format("{}: {}", path.string(), of.status().message()));
  }
  reader = std::move(of).ValueUnsafe();
#  else
  if (auto st =
          parquet::arrow::OpenFile(*in, arrow::default_memory_pool(), &reader);
      !st.ok())
  {
    return std::unexpected(std::format("{}: {}", path.string(), st.message()));
  }
#  endif
  auto otable = reader->ReadTable();
  if (!otable.ok()) {
    return std::unexpected(
        std::format("{}: {}", path.string(), otable.status().message()));
  }
  const std::shared_ptr<arrow::Table> table = std::move(otable).ValueUnsafe();
  auto combined = table->CombineChunks();
  if (!combined.ok()) {
    return std::unexpected(
        std::format("{}: {}", path.string(), combined.status().message()));
  }
  ArrowFile f;
  // Every integer column of any width becomes int32 here, once
  // (range-checked): the readers below only see int32.
  try {
    f.table = normalize_integer_columns_to_int32(*combined, path.string());
  } catch (const std::runtime_error& e) {
    return std::unexpected(std::string {e.what()});
  }
  // The footer key-value metadata is authoritative (every writer puts the
  // manifest there); the Arrow schema metadata fills in missing keys.
  auto kv = std::make_shared<arrow::KeyValueMetadata>();
  const auto add = [&](const std::shared_ptr<const arrow::KeyValueMetadata>& m)
  {
    if (!m) {
      return;
    }
    for (int64_t i = 0; i < m->size(); ++i) {
      if (kv->FindKey(m->key(i)) < 0) {
        kv->Append(m->key(i), m->value(i));
      }
    }
  };
  if (const auto meta = reader->parquet_reader()->metadata()) {
    add(meta->key_value_metadata());
  }
  add(f.table->schema()->metadata());
  f.kv = std::move(kv);
  return f;
}

[[nodiscard]] std::optional<std::string> kv_get(
    const std::shared_ptr<const arrow::KeyValueMetadata>& kv,
    std::string_view key)
{
  if (!kv) {
    return std::nullopt;
  }
  const auto i = kv->FindKey(key);
  if (i < 0) {
    return std::nullopt;
  }
  return kv->value(i);
}

/// The single chunk of a combined column (nullptr for an empty column).
[[nodiscard]] std::shared_ptr<arrow::Array> chunk0(
    const std::shared_ptr<arrow::ChunkedArray>& col)
{
  if (!col || col->num_chunks() == 0) {
    return nullptr;
  }
  return col->chunk(0);
}

/// Integer cell (int32: the table is normalised when read; null →
/// nullopt).
[[nodiscard]] std::expected<std::optional<int>, std::string> int_cell(
    const std::shared_ptr<arrow::Array>& a, std::int64_t i, std::string_view n)
{
  if (a->IsNull(i)) {
    return std::optional<int> {};
  }
  if (const auto i32 = as_int32_array(a)) {
    return std::optional<int> {i32->Value(i)};
  }
  return std::unexpected(
      std::format("column '{}' must be an integer column, got {}",
                  n,
                  a->type()->ToString()));
}

[[nodiscard]] std::expected<CutTable, std::string> certified_to_table(
    const arrow::Table& tbl)
{
  CutTable t;
  t.has_phase = false;
  t.has_iteration = false;
  t.has_scene = false;
  std::shared_ptr<arrow::Array> phase;
  std::shared_ptr<arrow::Array> iteration;
  std::shared_ptr<arrow::Array> scene;
  std::shared_ptr<arrow::Array> type_col;
  std::shared_ptr<arrow::DoubleArray> rhs;
  std::vector<std::shared_ptr<arrow::DoubleArray>> states;
  bool has_rhs = false;
  const auto& schema = *tbl.schema();
  for (int c = 0; c < tbl.num_columns(); ++c) {
    const auto& name = schema.field(c)->name();
    const auto& type = *schema.field(c)->type();
    const auto arr = chunk0(tbl.column(c));
    const bool is_int = type.id() == arrow::Type::INT32;
    if (name == "phase" || name == "iteration" || name == "scene"
        || name == "type")
    {
      if (!is_int) {
        return std::unexpected(
            std::format("column '{}' must be an integer column, got {}",
                        name,
                        type.ToString()));
      }
      if (name == "phase") {
        phase = arr;
        t.has_phase = true;
      } else if (name == "iteration") {
        iteration = arr;
        t.has_iteration = true;
      } else if (name == "type") {
        type_col = arr;
        t.has_type = true;
      } else {
        scene = arr;
        t.has_scene = true;
      }
      continue;
    }
    if (type.id() != arrow::Type::DOUBLE) {
      return std::unexpected(std::format(
          "column '{}' must be float64, got {}", name, type.ToString()));
    }
    auto d = std::static_pointer_cast<arrow::DoubleArray>(arr);
    if (name == "rhs") {
      rhs = d;
      has_rhs = true;
      continue;
    }
    if (!has_rhs) {
      return std::unexpected(
          std::format("state column '{}' before 'rhs' (layout {})",
                      name,
                      parquet_format_tag));
    }
    t.states.push_back(name);
    states.push_back(std::move(d));
  }
  if (!has_rhs) {
    return std::unexpected("missing 'rhs' column");
  }
  const auto n = tbl.num_rows();
  t.rows.reserve(static_cast<std::size_t>(n));
  for (std::int64_t i = 0; i < n; ++i) {
    CutRow r;
    if (phase) {
      auto v = int_cell(phase, i, "phase");
      if (!v) {
        return std::unexpected(v.error());
      }
      r.phase = *v;
    }
    if (iteration) {
      auto v = int_cell(iteration, i, "iteration");
      if (!v) {
        return std::unexpected(v.error());
      }
      r.iteration = *v;
    }
    if (scene) {
      auto v = int_cell(scene, i, "scene");
      if (!v) {
        return std::unexpected(v.error());
      }
      r.scene = *v;
    }
    if (type_col) {
      auto v = int_cell(type_col, i, "type");
      if (!v) {
        return std::unexpected(v.error());
      }
      if (*v && *v != 0 && *v != cut_row_feasibility) {
        return std::unexpected(std::format(
            "row {}: type {} is neither 0 (optimality) nor {} (feasibility)",
            i,
            **v,
            cut_row_feasibility));
      }
      r.type = *v;
    }
    if (rhs->IsNull(i) || !std::isfinite(rhs->Value(i))) {
      return std::unexpected(
          std::format("row {}: rhs is null or not finite", i));
    }
    r.rhs = rhs->Value(i);
    r.coeffs.reserve(states.size());
    for (std::size_t k = 0; k < states.size(); ++k) {
      const auto& a = states[k];
      const double v =
          a->IsNull(i) ? std::numeric_limits<double>::quiet_NaN() : a->Value(i);
      if (!std::isfinite(v)) {
        return std::unexpected(std::format(
            "row {}: coefficient '{}' is null or not finite", i, t.states[k]));
      }
      r.coeffs.push_back(v);
    }
    t.rows.push_back(std::move(r));
  }
  return t;
}

[[nodiscard]] std::expected<std::vector<InternalCutRow>, std::string>
internal_rows(const arrow::Table& tbl)
{
  const auto col = [&](std::string_view n)
  { return chunk0(tbl.GetColumnByName(std::string {n})); };
  // `type` is int8 on disk; the read boundary widened it to int32.
  const auto type = std::dynamic_pointer_cast<arrow::Int32Array>(col("type"));
  const auto phase = std::dynamic_pointer_cast<arrow::Int32Array>(col("phase"));
  const auto scene = std::dynamic_pointer_cast<arrow::Int32Array>(col("scene"));
  const auto iter =
      std::dynamic_pointer_cast<arrow::Int32Array>(col("iteration"));
  const auto rhs = std::dynamic_pointer_cast<arrow::DoubleArray>(col("rhs"));
  const auto coeffs =
      std::dynamic_pointer_cast<arrow::ListArray>(col("coeffs"));
  std::vector<InternalCutRow> out;
  if (tbl.num_rows() == 0) {
    return out;
  }
  if (!type || !phase || !scene || !iter || !rhs || !coeffs) {
    return std::unexpected(
        "internal SDDP cut file: unexpected column types (schema v4)");
  }
  const auto st =
      std::dynamic_pointer_cast<arrow::StructArray>(coeffs->values());
  if (!st) {
    return std::unexpected(
        "internal SDDP cut file: coeffs is not list<struct>");
  }
  const auto cls =
      std::dynamic_pointer_cast<arrow::StringArray>(st->GetFieldByName("cls"));
  const auto var =
      std::dynamic_pointer_cast<arrow::StringArray>(st->GetFieldByName("var"));
  const auto uid =
      std::dynamic_pointer_cast<arrow::Int32Array>(st->GetFieldByName("uid"));
  const auto val =
      std::dynamic_pointer_cast<arrow::DoubleArray>(st->GetFieldByName("val"));
  if (!cls || !var || !uid || !val) {
    return std::unexpected(
        "internal SDDP cut file: coeffs struct missing cls/var/uid/val");
  }
  const auto n = tbl.num_rows();
  out.reserve(static_cast<std::size_t>(n));
  for (std::int64_t i = 0; i < n; ++i) {
    InternalCutRow r {
        .type = type->Value(i),
        .phase = phase->Value(i),
        .scene = scene->Value(i),
        .iteration = iter->Value(i),
        .rhs = rhs->Value(i),
        .coeffs = {},
    };
    const auto b = coeffs->value_offset(i);
    const auto e = coeffs->value_offset(i + 1);
    if (b < 0 || e < b || e > st->length()) {
      return std::unexpected(
          std::format("internal SDDP cut file: bad list offsets at row {}", i));
    }
    r.coeffs.reserve(static_cast<std::size_t>(e - b));
    for (auto k = b; k < e; ++k) {
      r.coeffs.push_back(InternalCoeff {
          .cls = std::string {cls->GetView(k)},
          .var = std::string {var->GetView(k)},
          .uid = uid->Value(k),
          .val = val->Value(k),
      });
    }
    out.push_back(std::move(r));
  }
  return out;
}

}  // namespace arrow_only
#endif  // GTOPT_USE_ARROW

}  // namespace

std::string_view cut_file_format_name(CutFileFormat f)
{
  switch (f) {
    case CutFileFormat::text:
      return "text";
    case CutFileFormat::parquet:
      return "parquet";
    case CutFileFormat::internal_parquet:
      return "internal_parquet";
  }
  return "text";
}

bool is_parquet_file(const std::filesystem::path& path)
{
  std::ifstream in(path, std::ios::binary);
  std::array<char, 4> magic {};
  if (!in.read(magic.data(), magic.size())) {
    return false;
  }
  return std::string_view {magic.data(), magic.size()} == "PAR1";
}

std::expected<CutFilePeek, std::string> peek_cut_file(
    const std::filesystem::path& path)
{
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec)) {
    return std::unexpected(std::format("{}: not a file", path.string()));
  }
  CutFilePeek p;
  const bool sidecar =
      std::filesystem::is_regular_file(find_manifest_path_for(path), ec);
  if (!is_parquet_file(path)) {
    p.format = CutFileFormat::text;
#if !GTOPT_USE_ARROW
    // The internal SDDP file of this build is a flat CSV: its header, not
    // the wide `[phase,][iteration,][scene,]rhs,<states>` of a text file.
    std::ifstream in(path);
    if (std::string header; std::getline(in, header)
        && header == "type,phase,scene,iteration,extra,rhs,cls,var,uid,val")
    {
      p.format = CutFileFormat::internal_parquet;
    }
#endif
    p.has_manifest = sidecar;
    return p;
  }
#if GTOPT_USE_ARROW
  auto in = sandbox_open_readable(path.string());
  if (!in.ok()) {
    return std::unexpected(std::format(
        "cannot open {}: {}", path.string(), in.status().message()));
  }
  std::unique_ptr<parquet::arrow::FileReader> reader;
#  if ARROW_VERSION_MAJOR >= 19
  auto of = parquet::arrow::OpenFile(*in, arrow::default_memory_pool());
  if (!of.ok()) {
    return std::unexpected(
        std::format("{}: {}", path.string(), of.status().message()));
  }
  reader = std::move(of).ValueUnsafe();
#  else
  if (auto st =
          parquet::arrow::OpenFile(*in, arrow::default_memory_pool(), &reader);
      !st.ok())
  {
    return std::unexpected(std::format("{}: {}", path.string(), st.message()));
  }
#  endif
  std::shared_ptr<arrow::Schema> schema;
  if (const auto st = reader->GetSchema(&schema); !st.ok()) {
    return std::unexpected(std::format("{}: {}", path.string(), st.message()));
  }
  p.format = schema->GetFieldByName("coeffs") != nullptr
      ? CutFileFormat::internal_parquet
      : CutFileFormat::parquet;
  p.has_manifest =
      sidecar || arrow_only::kv_get(schema->metadata(), kv_cut_manifest);
  return p;
#else
  // A file with the parquet magic in a no-Arrow build can only be a cut
  // file this build cannot read (issue #1053): name it clearly instead
  // of mis-parsing binary as CSV.
  return std::unexpected(std::format(
      "{}: parquet cut file, but this gtopt was built without Arrow "
      "(GTOPT_USE_ARROW=OFF reads the flat CSV cut format only)",
      path.string()));
#endif
}

CutTable internal_rows_to_table(std::span<const InternalCutRow> rows,
                                std::span<const CutStateInfo> states,
                                std::size_t& skipped,
                                bool keep_feasibility)
{
  // (class, attribute, uid) → header
  std::map<std::tuple<std::string, std::string, int>, std::string> header_of;
  for (const auto& s : states) {
    header_of.emplace(std::tuple {s.cls, s.attribute, s.uid}, s.header);
  }
  CutTable t;
  t.has_phase = true;
  t.has_iteration = true;
  t.has_scene = true;
  std::map<std::string, std::size_t> index;
  struct Pending
  {
    CutRow row;
    std::vector<std::pair<std::size_t, double>> coeffs;
  };
  std::vector<Pending> pending;
  for (const auto& r : rows) {
    const bool feas = r.type == cut_row_feasibility;
    if (r.type != 0 && !(feas && keep_feasibility)) {
      ++skipped;
      continue;
    }
    double a = 0.0;
    int na = 0;
    for (const auto& c : r.coeffs) {
      if (c.cls == alpha_class && c.var == alpha_var) {
        a = c.val;
        ++na;
      }
    }
    if (feas) {
      // A feasibility row has no α: `Σ val·x ≥ rhs` is the optimality
      // arithmetic at a = 1 with the α term dropped.
      if (na != 0) {
        ++skipped;
        continue;
      }
      a = 1.0;
    } else if (na != 1 || a == 0.0) {
      ++skipped;
      continue;
    }
    Pending p;
    p.row.phase = r.phase;
    p.row.iteration = r.iteration;
    p.row.scene = r.scene;
    if (feas) {
      p.row.type = cut_row_feasibility;
      t.has_type = true;
    }
    p.row.rhs = r.rhs / a;
    bool ok = true;
    for (const auto& c : r.coeffs) {
      if (c.cls == alpha_class && c.var == alpha_var) {
        continue;
      }
      const auto it = header_of.find(std::tuple {c.cls, c.var, c.uid});
      if (it == header_of.end()) {
        ok = false;
        break;
      }
      auto [hit, inserted] = index.try_emplace(it->second, index.size());
      p.coeffs.emplace_back(hit->second, -c.val / a);
    }
    if (!ok) {
      ++skipped;
      continue;
    }
    pending.push_back(std::move(p));
  }
  t.states.resize(index.size());
  for (const auto& [h, i] : index) {
    t.states[i] = h;
  }
  for (auto& p : pending) {
    p.row.coeffs.assign(t.states.size(), 0.0);
    for (const auto& [i, v] : p.coeffs) {
      p.row.coeffs[i] += v;
    }
    t.rows.push_back(std::move(p.row));
  }
  return t;
}

std::expected<CutFileContents, std::string> read_cut_file(
    const std::filesystem::path& path, bool keep_feasibility)
{
#if !GTOPT_USE_ARROW
  (void)keep_feasibility;  // the CSV path below parses the same rows
#endif
  CutFileContents c;
  if (!is_parquet_file(path)) {
    auto t = read_cut_csv(path);
    if (!t) {
      return std::unexpected(t.error());
    }
    c.format = CutFileFormat::text;
    c.table = std::move(*t);
    c.manifest_text = slurp_if_exists(find_manifest_path_for(path));
    c.signature_text = slurp_if_exists(find_signature_path_for(path));
    return c;
  }
#if GTOPT_USE_ARROW
  auto f = arrow_only::read_arrow(path);
  if (!f) {
    return std::unexpected(f.error());
  }
  c.manifest_text = arrow_only::kv_get(f->kv, kv_cut_manifest);
  c.manifest_embedded = c.manifest_text.has_value();
  if (!c.manifest_text) {
    c.manifest_text = slurp_if_exists(find_manifest_path_for(path));
  }
  c.signature_text = arrow_only::kv_get(f->kv, kv_cut_signature);
  c.signature_embedded = c.signature_text.has_value();
  if (!c.signature_text) {
    c.signature_text = slurp_if_exists(find_signature_path_for(path));
  }
  const bool internal = f->table->schema()->GetFieldByName("coeffs") != nullptr;
  if (!internal) {
    if (const auto tag = arrow_only::kv_get(f->kv, kv_cut_format);
        tag && *tag != parquet_format_tag)
    {
      return std::unexpected(
          std::format("{}: unsupported cut format '{}' (expected {})",
                      path.string(),
                      *tag,
                      parquet_format_tag));
    }
    auto t = arrow_only::certified_to_table(*f->table);
    if (!t) {
      return std::unexpected(std::format("{}: {}", path.string(), t.error()));
    }
    c.format = CutFileFormat::parquet;
    c.table = std::move(*t);
    return c;
  }
  c.format = CutFileFormat::internal_parquet;
  if (!c.manifest_text) {
    return std::unexpected(std::format(
        "no provenance manifest ({} metadata or {}): the internal SDDP cut "
        "file is unaudited",
        kv_cut_manifest,
        manifest_path_for(path).string()));
  }
  auto m = parse_manifest(*c.manifest_text);
  if (!m) {
    return std::unexpected(
        std::format("{}: manifest: {}", path.string(), m.error()));
  }
  auto rows = arrow_only::internal_rows(*f->table);
  if (!rows) {
    return std::unexpected(std::format("{}: {}", path.string(), rows.error()));
  }
  std::size_t skipped = 0;
  c.table = internal_rows_to_table(*rows, m->states, skipped, keep_feasibility);
  return c;
#else
  return std::unexpected(
      std::format("{}: Parquet cut files require Arrow; this build has "
                  "GTOPT_USE_ARROW=OFF (issue #1053) — use the CSV cut format",
                  path.string()));
#endif
}

#if GTOPT_USE_ARROW
std::expected<std::shared_ptr<arrow::Table>, std::string> cut_table_to_arrow(
    const CutTable& t)
{
  auto* pool = arrow::default_memory_pool();
  std::vector<std::shared_ptr<arrow::Field>> fields;
  std::vector<std::shared_ptr<arrow::Array>> arrays;
  const auto fail = [](const arrow::Status& s)
  { return std::unexpected(std::string {s.message()}); };
  const auto add_int = [&](std::string_view name, auto get) -> arrow::Status
  {
    arrow::Int32Builder b {pool};
    ARROW_RETURN_NOT_OK(b.Reserve(static_cast<std::int64_t>(t.rows.size())));
    for (const auto& r : t.rows) {
      const std::optional<int> v = get(r);
      ARROW_RETURN_NOT_OK(v ? b.Append(*v) : b.AppendNull());
    }
    std::shared_ptr<arrow::Array> a;
    ARROW_RETURN_NOT_OK(b.Finish(&a));
    fields.push_back(arrow::field(std::string {name}, arrow::int32(), true));
    arrays.push_back(std::move(a));
    return arrow::Status::OK();
  };
  const auto add_double = [&](const std::string& name,
                              auto get) -> arrow::Status
  {
    arrow::DoubleBuilder b {pool};
    ARROW_RETURN_NOT_OK(b.Reserve(static_cast<std::int64_t>(t.rows.size())));
    for (const auto& r : t.rows) {
      ARROW_RETURN_NOT_OK(b.Append(get(r)));
    }
    std::shared_ptr<arrow::Array> a;
    ARROW_RETURN_NOT_OK(b.Finish(&a));
    fields.push_back(arrow::field(name, arrow::float64(), false));
    arrays.push_back(std::move(a));
    return arrow::Status::OK();
  };
  if (t.has_phase) {
    if (const auto s =
            add_int("phase", [](const CutRow& r) { return r.phase; });
        !s.ok())
    {
      return fail(s);
    }
  }
  if (t.has_iteration) {
    if (const auto s =
            add_int("iteration", [](const CutRow& r) { return r.iteration; });
        !s.ok())
    {
      return fail(s);
    }
  }
  if (t.has_scene) {
    if (const auto s =
            add_int("scene", [](const CutRow& r) { return r.scene; });
        !s.ok())
    {
      return fail(s);
    }
  }
  if (t.has_type) {
    if (const auto s = add_int("type", [](const CutRow& r) { return r.type; });
        !s.ok())
    {
      return fail(s);
    }
  }
  if (const auto s = add_double("rhs", [](const CutRow& r) { return r.rhs; });
      !s.ok())
  {
    return fail(s);
  }
  for (std::size_t k = 0; k < t.states.size(); ++k) {
    if (const auto s =
            add_double(t.states[k],
                       [k](const CutRow& r)
                       { return k < r.coeffs.size() ? r.coeffs[k] : 0.0; });
        !s.ok())
    {
      return fail(s);
    }
  }
  return arrow::Table::Make(arrow::schema(std::move(fields)),
                            arrays,
                            static_cast<std::int64_t>(t.rows.size()));
}
#else
std::expected<ArrowTable, std::string> cut_table_to_arrow(const CutTable& t)
{
  std::vector<Field> fields;
  std::vector<std::shared_ptr<ColumnArray>> arrays;
  const auto add_int = [&](std::string_view name, auto get)
  {
    Int32Builder b;
    b.reserve(t.rows.size());
    for (const auto& r : t.rows) {
      const std::optional<int> v = get(r);
      if (v) {
        b.append(*v);
      } else {
        b.append_null();
      }
    }
    fields.push_back({.name = std::string {name}, .type = ColumnType::int32});
    arrays.push_back(b.finish());
  };
  const auto add_double = [&](const std::string& name, auto get)
  {
    DoubleBuilder b;
    b.reserve(t.rows.size());
    for (const auto& r : t.rows) {
      b.append(get(r));
    }
    fields.push_back({.name = name, .type = ColumnType::float64});
    arrays.push_back(b.finish());
  };
  if (t.has_phase) {
    add_int("phase", [](const CutRow& r) { return r.phase; });
  }
  if (t.has_iteration) {
    add_int("iteration", [](const CutRow& r) { return r.iteration; });
  }
  if (t.has_scene) {
    add_int("scene", [](const CutRow& r) { return r.scene; });
  }
  if (t.has_type) {
    add_int("type", [](const CutRow& r) { return r.type; });
  }
  add_double("rhs", [](const CutRow& r) { return r.rhs; });
  for (std::size_t k = 0; k < t.states.size(); ++k) {
    add_double(t.states[k],
               [k](const CutRow& r)
               { return k < r.coeffs.size() ? r.coeffs[k] : 0.0; });
  }
  return make_table(std::move(fields), std::move(arrays));
}
#endif

#if GTOPT_USE_ARROW
std::expected<void, std::string> write_cut_parquet(
    const std::filesystem::path& path,
    const CutTable& t,
    std::string_view manifest_text,
    std::string_view signature_text)
{
  auto* pool = arrow::default_memory_pool();
  const auto fail = [&](std::string_view msg)
  { return std::unexpected(std::format("{}: {}", path.string(), msg)); };
  auto base = cut_table_to_arrow(t);
  if (!base) {
    return fail(base.error());
  }
  std::vector<std::string> keys {std::string {kv_cut_format}};
  std::vector<std::string> vals {std::string {parquet_format_tag}};
  if (!manifest_text.empty()) {
    keys.emplace_back(kv_cut_manifest);
    vals.emplace_back(manifest_text);
  }
  if (!signature_text.empty()) {
    keys.emplace_back(kv_cut_signature);
    vals.emplace_back(signature_text);
  }
  const auto table = (*base)->ReplaceSchemaMetadata(
      arrow::KeyValueMetadata::Make(std::move(keys), std::move(vals)));

  // Streamed through the shared atomic writer: Arrow gets a dup() of the
  // temporary's descriptor (it closes its own copy), the helper fsyncs,
  // closes and renames it.
  return with_atomic_fd(
      path,
      [&](int fd) -> std::expected<void, std::string>
      {
        const int own = ::dup(fd);
        if (own < 0) {
          return fail(std::format(
              "cannot duplicate the descriptor: {}",
              std::error_code {errno, std::generic_category()}.message()));
        }
        auto out = arrow::io::FileOutputStream::Open(own);
        if (!out.ok()) {
          // Not closed here: Arrow may already own `own` (a leaked
          // descriptor on this rare path beats a double close).
          return fail(out.status().message());
        }
        parquet::WriterProperties::Builder pb;
        pb.compression(parquet::Compression::UNCOMPRESSED);
        pb.disable_statistics();
        parquet::ArrowWriterProperties::Builder ab;
        ab.store_schema();
        const auto s = parquet::arrow::WriteTable(*table,
                                                  pool,
                                                  *out,
                                                  /*chunk_size=*/1024L * 1024L,
                                                  pb.build(),
                                                  ab.build());
        // Close in every case (it owns `own`); the write error wins.
        const auto c = (*out)->Close();
        if (!s.ok()) {
          return fail(s.message());
        }
        if (!c.ok()) {
          return fail(c.message());
        }
        return {};
      });
}
#else
std::expected<void, std::string> write_cut_parquet(
    const std::filesystem::path& path,
    const CutTable& /*t*/,
    std::string_view /*manifest_text*/,
    std::string_view /*signature_text*/)
{
  return std::unexpected(std::format(
      "{}: certified Parquet cut files require Arrow; this build has "
      "GTOPT_USE_ARROW=OFF (issue #1053) — use the CSV cut format",
      path.string()));
}
#endif

std::expected<void, std::string> write_cut_file(
    const std::filesystem::path& path,
    CutFileFormat format,
    const CutTable& t,
    std::string_view manifest_text,
    std::string_view signature_text)
{
  if (format == CutFileFormat::parquet) {
    return write_cut_parquet(path, t, manifest_text, signature_text);
  }
  if (format != CutFileFormat::text) {
    return std::unexpected(
        "the internal SDDP layout is written by the SDDP solver only");
  }
  const auto spit = [](const std::filesystem::path& p, std::string_view text)
  { return write_file_atomic(p, text); };
  if (auto r = spit(path, write_cut_csv(t)); !r) {
    return r;
  }
  if (!manifest_text.empty()) {
    if (auto r = spit(manifest_path_for(path), manifest_text); !r) {
      return r;
    }
  }
  if (!signature_text.empty()) {
    if (auto r = spit(signature_path_for(path), signature_text); !r) {
      return r;
    }
  }
  return {};
}

}  // namespace gtopt::cuts
