/**
 * @file      cut_audit.cpp
 * @brief     Auditable text Benders cut files
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Format, canonical hash, manifest, verification and splice arithmetic.
 * The Python twin is `scripts/gtopt_cuts`; both sides are pinned to the
 * same fixtures (test/fixtures/cuts/).
 */

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include <daw/json/daw_json_link.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/cut_audit.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/run_policy.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/units.hpp>
#include <gtopt/utils.hpp>
#ifndef _WIN32
#  include <unistd.h>
#endif

namespace gtopt::cuts
{

namespace
{

constexpr double k_hours_per_year = 8760.0;
/// A representative-time mismatch above this many hours is reported.
constexpr double k_time_match_tol_hours = 1.0;

[[nodiscard]] std::string trim(std::string_view s)
{
  constexpr std::string_view ws = " \t\r\n";
  const auto b = s.find_first_not_of(ws);
  if (b == std::string_view::npos) {
    return {};
  }
  const auto e = s.find_last_not_of(ws);
  return std::string {s.substr(b, e - b + 1)};
}

[[nodiscard]] std::expected<double, std::string> parse_double(
    std::string_view s)
{
  if (s.empty()) {
    // A blank number is never a silent 0: a truncated or hand-edited
    // cut must not load as a cut with zero coefficients.
    return std::unexpected("empty number field");
  }
  if (s.front() == '+') {
    s.remove_prefix(1);
  }
  double v {};
  const char* const first = std::to_address(s.begin());
  const char* const end = first + s.size();
  const auto [ptr, ec] = std::from_chars(first, end, v);
  if (ec != std::errc {} || ptr != end) {
    return std::unexpected(std::format("'{}' is not a number", s));
  }
  if (!std::isfinite(v)) {
    return std::unexpected(std::format("'{}' is not finite", s));
  }
  return v;
}

[[nodiscard]] std::expected<std::optional<int>, std::string> parse_int(
    std::string_view s)
{
  if (s.empty()) {
    return std::optional<int> {};
  }
  int v {};
  const char* const first = std::to_address(s.begin());
  const char* const end = first + s.size();
  const auto [ptr, ec] = std::from_chars(first, end, v);
  if (ec != std::errc {} || ptr != end) {
    // Accept integral floats ("3.0") written by spreadsheet tools.
    auto d = parse_double(s);
    if (!d || *d != std::floor(*d) || std::abs(*d) > 2.0e9) {
      return std::unexpected(std::format("'{}' is not an integer", s));
    }
    return std::optional<int> {static_cast<int>(*d)};
  }
  return std::optional<int> {v};
}

[[nodiscard]] std::string opt_int(const std::optional<int>& v)
{
  return v ? std::to_string(*v) : std::string {"-"};
}

[[nodiscard]] std::string q(std::string_view s)
{
  return std::format("\"{}\"", json_escape_string(s));
}

[[nodiscard]] std::string num(double v)
{
  return canonical_number(v);
}

[[nodiscard]] std::string j_str(const JsonValue& v)
{
  return v.is_string() ? v.as<std::string>() : std::string {};
}

[[nodiscard]] double j_num(const JsonValue& v, double dflt = 0.0)
{
  return v.is_number() ? v.as<double>() : dflt;
}

/// Integer member: @p dflt when absent / not a number.  A number that is
/// not an exact `int` (1.5, 1e300, -1e300) throws: `members()` prefixes
/// the member name and the parser returns it as its error, instead of the
/// undefined float->int conversion.
[[nodiscard]] int j_int(const JsonValue& v, int dflt = 0)
{
  if (!v.is_number()) {
    return dflt;
  }
  const auto d = v.as<double>();
  if (const auto i = checked_integral<int>(d)) {
    return *i;
  }
  throw std::invalid_argument(std::format("{} is not an integer", d));
}

/// Non-negative 64-bit count / size member, same rules as `j_int`.
[[nodiscard]] std::uint64_t j_u64(const JsonValue& v)
{
  if (!v.is_number()) {
    return 0;
  }
  const auto d = v.as<double>();
  if (const auto i = checked_integral<std::uint64_t>(d)) {
    return *i;
  }
  throw std::invalid_argument(
      std::format("{} is not a non-negative integer", d));
}

[[nodiscard]] bool j_bool(const JsonValue& v, bool dflt)
{
  return v.is_bool() ? v.as<bool>() : dflt;
}

template<typename F>
void members(const JsonValue& obj, const F& f)
{
  if (!obj.is_class()) {
    return;
  }
  for (const auto& jp : obj) {
    if (jp.name) {
      const std::string_view name {jp.name->data(), jp.name->size()};
      try {
        f(name, jp.value);
      } catch (const std::invalid_argument& e) {
        // Prefix the member path: "payload: num_cuts: -1 is not ...".
        throw std::invalid_argument(std::format("{}: {}", name, e.what()));
      }
    }
  }
}

template<typename F>
void items(const JsonValue& arr, const F& f)
{
  if (!arr.is_array()) {
    return;
  }
  for (const auto& jp : arr) {
    f(jp.value);
  }
}

/// Raw JSON text of a value (for operations / opaque members).
[[nodiscard]] std::string raw_json(const JsonValue& v)
{
  const auto sv = v.get_string_view();
  return std::string {sv.data(), sv.size()};
}

}  // namespace

std::expected<std::optional<int>, std::string> parse_cut_row_type(
    std::string_view text)
{
  const auto s = trim(text);
  if (s.empty()) {
    return std::optional<int> {};
  }
  if (s == "optimality" || s == "0") {
    return std::optional<int> {0};
  }
  if (s == "feasibility" || s == std::to_string(cut_row_feasibility)) {
    return std::optional<int> {cut_row_feasibility};
  }
  return std::unexpected(
      std::format("'{}' is neither optimality / 0 nor feasibility / {}",
                  s,
                  cut_row_feasibility));
}

// ─── Payload ──────────────────────────────────────────────────────────────

std::expected<CutTable, std::string> parse_cut_csv(std::string_view text)
{
  if (text.starts_with("\xEF\xBB\xBF")) {
    text.remove_prefix(3);
  }
  if (trim(text).empty()) {
    return std::unexpected("cut CSV: empty file");
  }
  // The CSV structure (quotes, delimiters, line ends) is Arrow's; cells
  // come back as text and are trimmed + parsed here.
  auto csv = read_csv_strings(text);
  if (!csv) {
    return std::unexpected(std::format("cut CSV: {}", csv.error()));
  }
  std::vector<std::string> header;
  header.reserve(csv->header.size());
  for (const auto& h : csv->header) {
    header.push_back(trim(h));
  }

  CutTable t;
  t.has_scene = false;
  int meta_phase = -1;
  int meta_iter = -1;
  int meta_scene = -1;
  int meta_type = -1;
  int meta_rhs = -1;
  // A leading `name` column (cut identifier) is read and ignored, as the
  // boundary-cut loader does (sddp_boundary_cuts.cpp).
  const std::size_t first_meta =
      (!header.empty() && header.front() == "name") ? 1 : 0;
  std::size_t nmeta = first_meta;
  for (std::size_t i = first_meta; i < header.size(); ++i) {
    const auto& h = header[i];
    const auto idx = static_cast<int>(i);
    if (h == "phase" && meta_phase < 0) {
      meta_phase = idx;
    } else if (h == "iteration" && meta_iter < 0) {
      meta_iter = idx;
    } else if (h == "scene" && meta_scene < 0) {
      meta_scene = idx;
    } else if (h == "type" && meta_type < 0) {
      meta_type = idx;
    } else if (h == "rhs" && meta_rhs < 0) {
      meta_rhs = idx;
    } else {
      break;
    }
    nmeta = i + 1;
  }
  if (meta_rhs < 0) {
    return std::unexpected(
        "cut CSV: the header must start with the metadata columns "
        "[name,][phase,][iteration,][scene,][type,]rhs");
  }
  t.has_phase = meta_phase >= 0;
  t.has_iteration = meta_iter >= 0;
  t.has_scene = meta_scene >= 0;
  t.has_type = meta_type >= 0;
  std::set<std::string> seen;
  for (std::size_t i = nmeta; i < header.size(); ++i) {
    const auto& h = header[i];
    if (h.empty() || h.find_first_of("\t\n") != std::string::npos) {
      return std::unexpected(
          std::format("cut CSV: bad state column header '{}'", h));
    }
    if (!seen.insert(h).second) {
      return std::unexpected(
          std::format("cut CSV: duplicate state column '{}'", h));
    }
    t.states.push_back(h);
  }

  t.rows.reserve(csv->rows.size());
  for (std::size_t r = 0; r < csv->rows.size(); ++r) {
    const auto& cells = csv->rows[r];
    const auto row_no = r + 1;
    const auto cell = [&](int idx)
    { return trim(cells[static_cast<std::size_t>(idx)]); };
    CutRow row;
    const auto get_int =
        [&](int idx) -> std::expected<std::optional<int>, std::string>
    {
      if (idx < 0) {
        return std::optional<int> {};
      }
      return parse_int(cell(idx));
    };
    auto ph = get_int(meta_phase);
    auto it = get_int(meta_iter);
    auto sc = get_int(meta_scene);
    auto rhs = parse_double(cell(meta_rhs));
    for (const auto* e : {&ph, &it, &sc}) {
      if (!*e) {
        return std::unexpected(
            std::format("cut CSV row {}: {}", row_no, e->error()));
      }
    }
    if (!rhs) {
      return std::unexpected(
          std::format("cut CSV row {}: rhs {}", row_no, rhs.error()));
    }
    row.phase = *ph;
    row.iteration = *it;
    row.scene = *sc;
    if (meta_type >= 0) {
      auto ty = parse_cut_row_type(cell(meta_type));
      if (!ty) {
        return std::unexpected(
            std::format("cut CSV row {}: type {}", row_no, ty.error()));
      }
      row.type = *ty;
    }
    row.rhs = *rhs;
    row.coeffs.reserve(t.states.size());
    for (std::size_t i = nmeta; i < header.size(); ++i) {
      auto v = parse_double(cell(static_cast<int>(i)));
      if (!v) {
        return std::unexpected(std::format(
            "cut CSV row {} column '{}': {}", row_no, header[i], v.error()));
      }
      row.coeffs.push_back(*v);
    }
    t.rows.push_back(std::move(row));
  }
  return t;
}

std::expected<CutTable, std::string> read_cut_csv(
    const std::filesystem::path& path)
{
  // `.csv.gz` / `.csv.zst` are decompressed; `x.csv` named but only
  // `x.csv.zst` present reads the latter (resolve_csv_file).
  const auto text = read_csv_file_text(path);
  if (!text) {
    return std::unexpected(std::format("cannot open {}", text.error()));
  }
  auto t = parse_cut_csv(*text);
  if (!t) {
    return std::unexpected(std::format("{}: {}", path.string(), t.error()));
  }
  return t;
}

std::string canonical_number(double v)
{
  if (v == 0.0) {
    return "0";
  }
  return std::format("{:.17g}", v);
}

CsvTable cut_csv_table(const CutTable& t)
{
  std::vector<CsvColumn> cols;
  if (t.has_phase) {
    cols.push_back({.name = "phase", .kind = CsvKind::number});
  }
  if (t.has_iteration) {
    cols.push_back({.name = "iteration", .kind = CsvKind::number});
  }
  if (t.has_scene) {
    cols.push_back({.name = "scene", .kind = CsvKind::number});
  }
  if (t.has_type) {
    cols.push_back({.name = "type", .kind = CsvKind::number});
  }
  cols.push_back({.name = "rhs", .kind = CsvKind::number});
  for (const auto& s : t.states) {
    cols.push_back({.name = s, .kind = CsvKind::number});
  }
  CsvTable table {std::move(cols)};
  const auto int_cell = [](const std::optional<int>& v)
  { return v ? std::to_string(*v) : std::string {}; };
  for (const auto& r : t.rows) {
    std::vector<std::string> cells;
    cells.reserve(table.num_columns());
    if (t.has_phase) {
      cells.push_back(int_cell(r.phase));
    }
    if (t.has_iteration) {
      cells.push_back(int_cell(r.iteration));
    }
    if (t.has_scene) {
      cells.push_back(int_cell(r.scene));
    }
    if (t.has_type) {
      cells.push_back(std::to_string(r.type.value_or(0)));
    }
    cells.push_back(canonical_number(r.rhs));
    for (const double c : r.coeffs) {
      cells.push_back(canonical_number(c));
    }
    table.add_row(std::move(cells));
  }
  return table;
}

std::string write_cut_csv(const CutTable& t)
{
  // Arrow writes the structure; a state header with a comma or a quote
  // is quoted by it (the old hand-written quoting).
  auto csv = cut_csv_table(t).to_csv();
  if (!csv) {
    SPDLOG_ERROR("cut CSV: {}", csv.error());
    return {};
  }
  return std::move(csv).value();
}

std::string canonical_payload(const CutTable& t)
{
  std::vector<std::size_t> order(t.states.size());
  for (std::size_t i = 0; i < order.size(); ++i) {
    order[i] = i;
  }
  std::ranges::sort(order,
                    [&](std::size_t a, std::size_t b)
                    { return t.states[a] < t.states[b]; });
  std::string out {payload_spec};
  out += "\nstates";
  for (const auto i : order) {
    out += '\t';
    out += t.states[i];
  }
  out += '\n';
  std::vector<std::string> lines;
  lines.reserve(t.rows.size());
  for (const auto& r : t.rows) {
    std::string line = std::format("{}\t{}\t{}\t{}",
                                   opt_int(r.phase),
                                   opt_int(r.scene),
                                   opt_int(r.iteration),
                                   canonical_number(r.rhs));
    for (const auto i : order) {
      line += '\t';
      line += canonical_number(i < r.coeffs.size() ? r.coeffs[i] : 0.0);
    }
    // A feasibility row (no α) is marked; optimality rows keep the
    // payload of files without a `type` column (same hash as before).
    if (r.type.value_or(0) == cut_row_feasibility) {
      line += "\tfeasibility";
    }
    line += '\n';
    lines.push_back(std::move(line));
  }
  std::ranges::sort(lines);
  for (const auto& l : lines) {
    out += l;
  }
  return out;
}

std::string payload_sha256(const CutTable& t)
{
  return sha256_hex(canonical_payload(t));
}

// ─── State identity ───────────────────────────────────────────────────────

std::string StateKey::header() const
{
  if (cls.empty()) {
    return name;
  }
  if (attribute == default_state_attribute || attribute.empty()) {
    return std::format("{}:{}", cls, name);
  }
  return std::format("{}:{}:{}", cls, name, attribute);
}

StateKey parse_state_header(std::string_view h)
{
  StateKey k;
  const auto c1 = h.find(':');
  if (c1 == std::string_view::npos) {
    k.name = std::string {h};
    return k;
  }
  k.cls = std::string {h.substr(0, c1)};
  const auto rest = h.substr(c1 + 1);
  const auto c2 = rest.rfind(':');
  if (c2 == std::string_view::npos) {
    k.name = std::string {rest};
  } else {
    k.name = std::string {rest.substr(0, c2)};
    k.attribute = std::string {rest.substr(c2 + 1)};
  }
  return k;
}

std::string_view state_unit(std::string_view cls, std::string_view attribute)
{
  if (attribute != default_state_attribute) {
    return "unknown";
  }
  if (cls == "Battery") {
    return "MWh";
  }
  if (cls == "LngTerminal") {
    return "unknown";
  }
  return "hm3";  // Reservoir, VolumeRight, bare reservoir names
}

std::expected<void, std::string> validate_unit(std::string_view symbol)
{
  if (symbol == "unknown") {
    return {};
  }
  auto u =
      units::UnitCatalog::instance().parse(symbol, units::UnitMode::strict);
  if (!u) {
    return std::unexpected(std::format(
        "unit '{}': {} (strict catalog share/gtopt/units_catalog.json)",
        symbol,
        u.error().message));
  }
  return {};
}

std::expected<double, std::string> unit_conversion(std::string_view from,
                                                   std::string_view to)
{
  // no from == to shortcut: an invalid symbol fails even onto itself
  auto f = units::UnitCatalog::instance().conversion_factor(
      from, to, units::UnitMode::strict);
  if (!f) {
    return std::unexpected(
        std::format("units '{}' -> '{}': {}", from, to, f.error().message));
  }
  return *f;
}

std::string state_meaning(const CutStateInfo& s)
{
  const auto what = s.attribute == default_state_attribute
      ? std::format("{} of {} '{}' at the end of the phase",
                    s.cls == "Battery" ? "stored energy" : "stored volume",
                    s.cls.empty() ? std::string {"element"} : s.cls,
                    s.name)
      : std::format("state '{}' of {} '{}' at the end of the phase",
                    s.attribute,
                    s.cls,
                    s.name);
  return std::format(
      "coefficient = d(alpha)/d({}) [{}]: the cut reads alpha >= rhs + "
      "coef * state, so -coef is the marginal value of the state "
      "(physical = stored x scale)",
      what,
      s.coefficient_unit.empty() ? std::string {"currency per state unit"}
                                 : s.coefficient_unit);
}

// ─── Manifest ─────────────────────────────────────────────────────────────

std::filesystem::path manifest_path_for(const std::filesystem::path& cuts)
{
  return std::filesystem::path {cuts.string() + std::string {manifest_suffix}};
}

std::filesystem::path signature_path_for(const std::filesystem::path& cuts)
{
  return std::filesystem::path {manifest_path_for(cuts).string()
                                + std::string {signature_suffix}};
}

namespace
{
/// @p cuts without a trailing `.gz` / `.zst` (nullopt when it has none).
std::optional<std::filesystem::path> uncompressed_cut_name(
    const std::filesystem::path& cuts)
{
  const auto ext = cuts.extension();
  if (ext != ".zst" && ext != ".gz") {
    return std::nullopt;
  }
  auto plain = cuts;
  plain.replace_extension();
  return plain;
}
}  // namespace

std::filesystem::path find_manifest_path_for(const std::filesystem::path& cuts)
{
  auto own = manifest_path_for(cuts);
  std::error_code ec;
  if (std::filesystem::is_regular_file(own, ec)) {
    return own;
  }
  if (const auto plain = uncompressed_cut_name(cuts)) {
    auto shared = manifest_path_for(*plain);
    if (std::filesystem::is_regular_file(shared, ec)) {
      return shared;
    }
  }
  return own;
}

std::filesystem::path find_signature_path_for(const std::filesystem::path& cuts)
{
  return std::filesystem::path {find_manifest_path_for(cuts).string()
                                + std::string {signature_suffix}};
}

std::string manifest_to_json(const CutManifest& m)
{
  std::string o;
  o += "{\n";
  o += std::format("  \"format\": {},\n", q(manifest_format));
  o += std::format("  \"format_version\": {},\n", m.format_version);
  o += std::format("  \"origin\": {},\n", q(m.origin));
  o += std::format("  \"status\": {},\n", q(m.status));
  o += "  \"payload\": {\n";
  o += std::format("    \"file\": {},\n", q(m.payload_file));
  o += std::format("    \"canonicalization\": {},\n", q(payload_spec));
  o += std::format("    \"canonical_sha256\": {},\n", q(m.payload_sha256));
  o += std::format("    \"file_sha256\": {},\n", q(m.file_sha256));
  o += std::format("    \"num_cuts\": {}\n", m.num_cuts);
  o += "  },\n";
  o += "  \"producer\": {\n";
  o += std::format("    \"tool\": {},\n", q(m.tool));
  o += std::format("    \"version\": {},\n", q(m.version));
  o += std::format("    \"git_sha\": {},\n", q(m.git_sha));
  o += std::format("    \"run_id\": {},\n", q(m.run_id));
  o += std::format("    \"created_at\": {},\n", q(m.created_at));
  o += std::format("    \"method\": {}\n", q(m.method));
  o += "  },\n";
  o += "  \"case\": {\n";
  o += std::format("    \"name\": {},\n", q(m.case_name));
  o += std::format("    \"case_hash\": {},\n", q(m.case_hash));
  o += std::format("    \"planning_sha256\": {},\n", q(m.planning_sha256));
  o += std::format("    \"options_sha256\": {}\n", q(m.options_sha256));
  o += "  },\n";
  o += "  \"horizon\": {\n";
  o += std::format(
      "    \"time_origin\": \"t = 0 h at the simulation start\",\n");
  o += std::format("    \"start_date\": {},\n", q(m.start_date));
  o += std::format("    \"hours\": {},\n", num(m.horizon_hours));
  o += std::format("    \"years\": {},\n",
                   num(m.horizon_hours / k_hours_per_year));
  o += std::format("    \"num_stages\": {},\n", m.num_stages);
  o += std::format("    \"num_phases\": {},\n", m.num_phases);
  o += "    \"phases\": [";
  for (std::size_t i = 0; i < m.phases.size(); ++i) {
    const auto& p = m.phases[i];
    o += std::format(
        "{}\n      {{\"uid\": {}, \"start_hours\": {}, \"end_hours\": {}, "
        "\"num_stages\": {}, \"discount_factor_end\": {}, "
        "\"discount_factor_last\": {}}}",
        i == 0 ? "" : ",",
        p.uid,
        num(p.start_hours),
        num(p.end_hours),
        p.num_stages,
        num(p.discount_factor_end),
        num(p.discount_factor_last.value_or(p.discount_factor_end)));
  }
  o += m.phases.empty() ? "]\n" : "\n    ]\n";
  o += "  },\n";
  o += "  \"representative\": {\n";
  o += std::format("    \"phase_uid\": {},\n",
                   m.representative_phase_uid
                       ? std::to_string(*m.representative_phase_uid)
                       : std::string {"null"});
  o += std::format("    \"hours\": {},\n", num(m.representative_hours));
  o += std::format("    \"cost_to_go_to_source_end\": {}\n",
                   m.cost_to_go_to_source_end ? "true" : "false");
  o += "  },\n";
  o += "  \"discount\": {\n";
  o += std::format("    \"annual_discount_rate\": {},\n",
                   num(m.annual_discount_rate));
  o += std::format("    \"convention\": {},\n", q(m.discount_convention));
  o += std::format("    \"pv_reference\": {},\n", q(m.pv_reference));
  o += std::format("    \"stage_discount_overrides\": {},\n",
                   m.stage_discount_overrides ? "true" : "false");
  o += std::format("    \"probability_folded\": {}\n",
                   m.probability_folded ? "true" : "false");
  o += "  },\n";
  o += "  \"units\": {\n";
  o += std::format("    \"currency\": {},\n", q(m.currency));
  o += std::format("    \"rhs\": {{\"unit\": {}, \"scale\": {}}},\n",
                   q(m.currency),
                   num(m.rhs_scale));
  o += std::format("    \"scale_objective\": {},\n", num(m.scale_objective));
  o += std::format("    \"coefficients\": {},\n", q(m.coefficient_basis));
  o += "    \"objective\": \"physical currency units (scale_objective "
       "undone)\",\n";
  o += "    \"cut_form\": \"alpha >= rhs + sum(coef * state)\"\n";
  o += "  },\n";
  o += "  \"states\": [";
  for (std::size_t i = 0; i < m.states.size(); ++i) {
    const auto& s = m.states[i];
    o += std::format("{}\n    {{\n", i == 0 ? "" : ",");
    o += std::format("      \"header\": {},\n", q(s.header));
    o += std::format("      \"class\": {},\n", q(s.cls));
    o += std::format("      \"name\": {},\n", q(s.name));
    o += std::format("      \"uid\": {},\n", s.uid);
    o += std::format("      \"attribute\": {},\n", q(s.attribute));
    o += std::format("      \"state\": {{\"unit\": {}, \"scale\": {}}},\n",
                     q(s.unit),
                     num(s.scale));
    o +=
        std::format("      \"coefficient\": {{\"unit\": {}, \"scale\": {}}},\n",
                    q(s.coefficient_unit),
                    num(s.coefficient_scale));
    o += std::format("      \"meaning\": {},\n", q(s.meaning));
    o += std::format("      \"source_variable\": {},\n", q(s.source_variable));
    o += "      \"phases\": [";
    for (std::size_t k = 0; k < s.phases.size(); ++k) {
      const auto& p = s.phases[k];
      o += std::format(
          "{}{{\"phase_uid\": {}, \"stage_uid\": {}, \"lp_name\": {}, "
          "\"var_scale\": {}}}",
          k == 0 ? "" : ", ",
          p.phase_uid,
          p.stage_uid,
          q(p.lp_name),
          num(p.var_scale));
    }
    o += "]\n    }";
  }
  o += m.states.empty() ? "],\n" : "\n  ],\n";
  o += "  \"scenarios\": {\n";
  o += std::format("    \"cut_sharing\": {},\n", q(m.cut_sharing));
  o += std::format("    \"layout\": {},\n", q(m.cut_layout));
  o += "    \"scenes\": [";
  for (std::size_t i = 0; i < m.scenes.size(); ++i) {
    o += std::format(R"({}{{"uid": {}, "probability": {}}})",
                     i == 0 ? "" : ", ",
                     m.scenes[i].uid,
                     num(m.scenes[i].probability));
  }
  o += "]\n  },\n";
  o += "  \"lineage\": [";
  for (std::size_t i = 0; i < m.lineage.size(); ++i) {
    const auto& l = m.lineage[i];
    o += std::format(
        "{}\n    {{\"role\": {}, \"manifest_sha256\": {}, \"path\": {}, "
        "\"origin\": {}}}",
        i == 0 ? "" : ",",
        q(l.role),
        q(l.manifest_sha256),
        q(l.path),
        q(l.origin));
  }
  o += m.lineage.empty() ? "],\n" : "\n  ],\n";
  o += "  \"transform\": {\n";
  o += std::format("    \"parent_manifest_sha256\": {},\n",
                   q(m.parent_manifest_sha256));
  o += std::format(
      "    \"operations\": {}\n",
      m.operations_json.empty() ? std::string {"[]"} : m.operations_json);
  o += "  },\n";
  o += "  \"certification\": {\n";
  o += std::format("    \"level\": {},\n", q(m.certification_level));
  o += std::format("    \"key_id\": {}\n", q(m.certification_key_id));
  o += "  }\n";
  o += "}\n";
  return o;
}

std::expected<CutManifest, std::string> parse_manifest(std::string_view json)
{
  try {
    const auto first = json.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
      return std::unexpected("empty manifest");
    }
    json.remove_prefix(first);
    if (auto err = validate_json_syntax(json)) {
      return std::unexpected(std::format("manifest: invalid JSON {}", *err));
    }
    const JsonValue doc {daw::string_view {json.data(), json.size()}};
    if (!doc.is_class()) {
      return std::unexpected("manifest is not a JSON object");
    }
    CutManifest m;
    std::string format;
    members(
        doc,
        [&](std::string_view name, const JsonValue& v)
        {
          if (name == "format") {
            format = j_str(v);
          } else if (name == "format_version") {
            m.format_version = j_int(v, 0);
          } else if (name == "origin") {
            m.origin = j_str(v);
          } else if (name == "status") {
            m.status = j_str(v);
          } else if (name == "payload") {
            members(v,
                    [&](std::string_view n, const JsonValue& x)
                    {
                      if (n == "file") {
                        m.payload_file = j_str(x);
                      } else if (n == "canonical_sha256") {
                        m.payload_sha256 = j_str(x);
                      } else if (n == "file_sha256") {
                        m.file_sha256 = j_str(x);
                      } else if (n == "num_cuts") {
                        m.num_cuts = j_u64(x);
                      }
                    });
          } else if (name == "producer") {
            members(v,
                    [&](std::string_view n, const JsonValue& x)
                    {
                      if (n == "tool") {
                        m.tool = j_str(x);
                      } else if (n == "version") {
                        m.version = j_str(x);
                      } else if (n == "git_sha") {
                        m.git_sha = j_str(x);
                      } else if (n == "run_id") {
                        m.run_id = j_str(x);
                      } else if (n == "created_at") {
                        m.created_at = j_str(x);
                      } else if (n == "method") {
                        m.method = j_str(x);
                      }
                    });
          } else if (name == "case") {
            members(v,
                    [&](std::string_view n, const JsonValue& x)
                    {
                      if (n == "name") {
                        m.case_name = j_str(x);
                      } else if (n == "case_hash") {
                        m.case_hash = j_str(x);
                      } else if (n == "planning_sha256") {
                        m.planning_sha256 = j_str(x);
                      } else if (n == "options_sha256") {
                        m.options_sha256 = j_str(x);
                      }
                    });
          } else if (name == "horizon") {
            members(v,
                    [&](std::string_view n, const JsonValue& x)
                    {
                      if (n == "hours") {
                        m.horizon_hours = j_num(x);
                      } else if (n == "start_date") {
                        m.start_date = j_str(x);
                      } else if (n == "num_stages") {
                        m.num_stages = j_int(x);
                      } else if (n == "num_phases") {
                        m.num_phases = j_int(x);
                      } else if (n == "phases") {
                        items(x,
                              [&](const JsonValue& p)
                              {
                                CutPhaseInfo pi;
                                members(
                                    p,
                                    [&](std::string_view k, const JsonValue& y)
                                    {
                                      if (k == "uid") {
                                        pi.uid = j_int(y);
                                      } else if (k == "start_hours") {
                                        pi.start_hours = j_num(y);
                                      } else if (k == "end_hours") {
                                        pi.end_hours = j_num(y);
                                      } else if (k == "num_stages") {
                                        pi.num_stages = j_int(y);
                                      } else if (k == "discount_factor_end") {
                                        pi.discount_factor_end = j_num(y, 1.0);
                                      } else if (k == "discount_factor_last") {
                                        pi.discount_factor_last = j_num(y, 1.0);
                                      }
                                    });
                                m.phases.push_back(pi);
                              });
                      }
                    });
          } else if (name == "representative") {
            members(v,
                    [&](std::string_view n, const JsonValue& x)
                    {
                      if (n == "phase_uid" && x.is_number()) {
                        m.representative_phase_uid = j_int(x);
                      } else if (n == "hours") {
                        m.representative_hours = j_num(x);
                      } else if (n == "cost_to_go_to_source_end") {
                        m.cost_to_go_to_source_end = j_bool(x, /*dflt=*/true);
                      }
                    });
          } else if (name == "discount") {
            members(v,
                    [&](std::string_view n, const JsonValue& x)
                    {
                      if (n == "annual_discount_rate") {
                        m.annual_discount_rate = j_num(x);
                      } else if (n == "convention") {
                        m.discount_convention = j_str(x);
                      } else if (n == "pv_reference") {
                        m.pv_reference = j_str(x);
                      } else if (n == "stage_discount_overrides") {
                        m.stage_discount_overrides = j_bool(x, /*dflt=*/false);
                      } else if (n == "probability_folded") {
                        m.probability_folded = j_bool(x, /*dflt=*/true);
                      }
                    });
          } else if (name == "units") {
            members(v,
                    [&](std::string_view n, const JsonValue& x)
                    {
                      if (n == "currency") {
                        m.currency = j_str(x);
                      } else if (n == "rhs") {
                        members(x,
                                [&](std::string_view k, const JsonValue& y)
                                {
                                  if (k == "scale") {
                                    m.rhs_scale = j_num(y, 1.0);
                                  }
                                });
                      } else if (n == "scale_objective") {
                        m.scale_objective = j_num(x, 1.0);
                      } else if (n == "coefficients") {
                        m.coefficient_basis = j_str(x);
                      }
                    });
          } else if (name == "states") {
            items(v,
                  [&](const JsonValue& s)
                  {
                    CutStateInfo si;
                    members(
                        s,
                        [&](std::string_view n, const JsonValue& x)
                        {
                          if (n == "header") {
                            si.header = j_str(x);
                          } else if (n == "class") {
                            si.cls = j_str(x);
                          } else if (n == "name") {
                            si.name = j_str(x);
                          } else if (n == "uid") {
                            si.uid = j_int(x, -1);
                          } else if (n == "attribute") {
                            si.attribute = j_str(x);
                          } else if (n == "state") {
                            members(x,
                                    [&](std::string_view k, const JsonValue& y)
                                    {
                                      if (k == "unit") {
                                        si.unit = j_str(y);
                                      } else if (k == "scale") {
                                        si.scale = j_num(y, 1.0);
                                      }
                                    });
                          } else if (n == "coefficient") {
                            members(x,
                                    [&](std::string_view k, const JsonValue& y)
                                    {
                                      if (k == "unit") {
                                        si.coefficient_unit = j_str(y);
                                      } else if (k == "scale") {
                                        si.coefficient_scale = j_num(y, 1.0);
                                      }
                                    });
                          } else if (n == "meaning") {
                            si.meaning = j_str(x);
                          } else if (n == "source_variable") {
                            si.source_variable = j_str(x);
                          } else if (n == "phases") {
                            items(x,
                                  [&](const JsonValue& p)
                                  {
                                    StatePhaseInfo sp;
                                    members(p,
                                            [&](std::string_view k,
                                                const JsonValue& y)
                                            {
                                              if (k == "phase_uid") {
                                                sp.phase_uid = j_int(y);
                                              } else if (k == "stage_uid") {
                                                sp.stage_uid = j_int(y);
                                              } else if (k == "lp_name") {
                                                sp.lp_name = j_str(y);
                                              } else if (k == "var_scale") {
                                                sp.var_scale = j_num(y, 1.0);
                                              }
                                            });
                                    si.phases.push_back(std::move(sp));
                                  });
                          }
                        });
                    m.states.push_back(std::move(si));
                  });
          } else if (name == "scenarios") {
            members(v,
                    [&](std::string_view n, const JsonValue& x)
                    {
                      if (n == "cut_sharing") {
                        m.cut_sharing = j_str(x);
                      } else if (n == "layout") {
                        m.cut_layout = j_str(x);
                      } else if (n == "scenes") {
                        items(x,
                              [&](const JsonValue& sc)
                              {
                                CutSceneInfo ci;
                                members(
                                    sc,
                                    [&](std::string_view k, const JsonValue& y)
                                    {
                                      if (k == "uid") {
                                        ci.uid = j_int(y);
                                      } else if (k == "probability") {
                                        ci.probability = j_num(y, 1.0);
                                      }
                                    });
                                m.scenes.push_back(ci);
                              });
                      }
                    });
          } else if (name == "lineage") {
            items(v,
                  [&](const JsonValue& l)
                  {
                    CutLineageEntry e;
                    members(l,
                            [&](std::string_view n, const JsonValue& x)
                            {
                              if (n == "role") {
                                e.role = j_str(x);
                              } else if (n == "manifest_sha256") {
                                e.manifest_sha256 = j_str(x);
                              } else if (n == "path") {
                                e.path = j_str(x);
                              } else if (n == "origin") {
                                e.origin = j_str(x);
                              }
                            });
                    m.lineage.push_back(std::move(e));
                  });
          } else if (name == "transform") {
            members(v,
                    [&](std::string_view n, const JsonValue& x)
                    {
                      if (n == "parent_manifest_sha256") {
                        m.parent_manifest_sha256 = j_str(x);
                      } else if (n == "operations") {
                        m.operations_json = raw_json(x);
                      }
                    });
          } else if (name == "certification") {
            members(v,
                    [&](std::string_view n, const JsonValue& x)
                    {
                      if (n == "level") {
                        m.certification_level = j_str(x);
                      } else if (n == "key_id") {
                        m.certification_key_id = j_str(x);
                      }
                    });
          }
        });
    if (format != manifest_format) {
      return std::unexpected(std::format(
          "not a {} document (format '{}')", manifest_format, format));
    }
    if (m.format_version < 1 || m.format_version > manifest_format_version) {
      return std::unexpected(std::format(
          "unsupported manifest format_version {}", m.format_version));
    }
    return m;
  } catch (const daw::json::json_exception& e) {
    return std::unexpected(
        std::format("malformed manifest JSON ({})", e.reason()));
  } catch (const std::exception& e) {
    return std::unexpected(std::format("malformed manifest: {}", e.what()));
  }
}

// ─── Verification ─────────────────────────────────────────────────────────

std::optional<CutVerifyMode> parse_cut_verify_mode(std::string_view s)
{
  if (s == "off") {
    return CutVerifyMode::off;
  }
  if (s == "warn") {
    return CutVerifyMode::warn;
  }
  if (s == "strict") {
    return CutVerifyMode::strict;
  }
  return std::nullopt;
}

std::string_view cut_verify_mode_name(CutVerifyMode m)
{
  switch (m) {
    case CutVerifyMode::off:
      return "off";
    case CutVerifyMode::warn:
      return "warn";
    case CutVerifyMode::strict:
      return "strict";
  }
  return "warn";
}

std::string_view CutVerifyReport::signature_state() const
{
  if (!has_manifest) {
    return "no-manifest";
  }
  if (!has_signature) {
    return "unsigned";
  }
  return signature_ok ? "verified" : "invalid";
}

std::string CutVerifyReport::to_json() const
{
  std::string probs;
  for (const auto& p : problems) {
    probs += (probs.empty() ? "" : ", ") + q(p);
  }
  std::string nts;
  for (const auto& n : notes) {
    nts += (nts.empty() ? "" : ", ") + q(n);
  }
  return std::format(
      "{{\"path\": {}, \"format\": {}, \"manifest_sha256\": {}, "
      "\"payload_sha256\": {}, "
      "\"payload_ok\": {}, \"signature\": {}, \"key_id\": {}, \"origin\": {}, "
      "\"status\": {}, \"problems\": [{}], \"notes\": [{}]}}",
      q(path.string()),
      q(cut_file_format_name(format)),
      q(manifest_sha256),
      q(payload_sha256),
      payload_ok ? "true" : "false",
      q(signature_state()),
      q(key_id),
      q(manifest ? manifest->origin : std::string {}),
      q(manifest ? manifest->status : std::string {}),
      probs,
      nts);
}

CutVerifyReport verify_cut_file(const std::filesystem::path& path,
                                const std::vector<MinisignPublicKey>& trusted,
                                std::string_view case_hash)
{
  CutVerifyReport r;
  r.path = path;
  const bool parquet = is_parquet_file(path);
  auto contents = read_cut_file(path);
  if (!contents) {
    r.format = parquet ? CutFileFormat::parquet : CutFileFormat::text;
    r.problems.push_back(contents.error());
    if (contents.error().contains("no provenance manifest")) {
      r.format = CutFileFormat::internal_parquet;
    }
    return r;
  }
  r.format = contents->format;
  r.payload_sha256 = payload_sha256(contents->table);

  const auto mpath = find_manifest_path_for(path);
  if (!contents->manifest_text) {
    r.problems.push_back(
        std::format("no provenance manifest ({}{}): the file is unaudited",
                    parquet ? std::format("{} metadata or ", kv_cut_manifest)
                            : std::string {},
                    mpath.string()));
    return r;
  }
  const auto& mtext = *contents->manifest_text;
  const auto mlabel = contents->manifest_embedded
      ? std::format("{} [{}]", path.string(), kv_cut_manifest)
      : mpath.string();
  r.has_manifest = true;
  r.manifest_sha256 = sha256_hex(mtext);
  auto m = parse_manifest(mtext);
  if (!m) {
    r.problems.push_back(std::format("{}: {}", mlabel, m.error()));
    return r;
  }
  r.manifest = *m;
  r.payload_ok = m->payload_sha256 == r.payload_sha256;
  if (!r.payload_ok) {
    r.problems.push_back(std::format(
        "payload hash mismatch: the manifest pins {} but the file hashes to "
        "{} (a coefficient, rhs or row was changed)",
        m->payload_sha256,
        r.payload_sha256));
  }
  // every unit of the manifest must be a strict catalog expression
  const auto check_unit = [&](std::string_view what, std::string_view u)
  {
    if (u.empty()) {
      return;
    }
    if (auto ok = validate_unit(u); !ok) {
      r.problems.push_back(std::format("manifest {}: {}", what, ok.error()));
    }
  };
  check_unit("currency", m->currency);
  for (const auto& st : m->states) {
    check_unit(std::format("state '{}' unit", st.header), st.unit);
    check_unit(std::format("state '{}' coefficient unit", st.header),
               st.coefficient_unit);
  }

  const auto spath = find_signature_path_for(path);
  if (!contents->signature_text) {
    r.problems.push_back(
        std::format("unsigned: no signature {}{}",
                    parquet ? std::format("({} metadata or) ", kv_cut_signature)
                            : std::string {},
                    spath.string()));
  } else {
    r.has_signature = true;
    const auto slabel = contents->signature_embedded
        ? std::format("{} [{}]", path.string(), kv_cut_signature)
        : spath.string();
    auto sig = parse_minisign_signature(*contents->signature_text);
    if (!sig) {
      r.problems.push_back(std::format("{}: {}", slabel, sig.error()));
    } else if (trusted.empty()) {
      r.key_id = sig->key_id_hex();
      r.problems.push_back(
          std::format("signed by key {} but no trusted cut key is configured "
                      "(integrity_options.cut_trust_dir)",
                      r.key_id));
    } else {
      auto ok = verify_minisign(mtext, *sig, trusted);
      r.key_id = sig->key_id_hex();
      if (ok) {
        r.signature_ok = true;
      } else {
        r.problems.push_back(std::format("manifest signature: {}", ok.error()));
      }
    }
  }

  if (!case_hash.empty() && !m->case_hash.empty() && m->case_hash != case_hash)
  {
    r.notes.push_back(std::format(
        "cuts were produced by another case (case hash {} vs this run's {}); "
        "fine for boundary cuts from another system",
        m->case_hash.substr(0, 12),
        case_hash.substr(0, 12)));
  }
  if (m->coefficient_basis != "physical") {
    r.notes.push_back(std::format(
        "coefficients are '{}', not physical: an explicit cut_scale is needed",
        m->coefficient_basis));
  }
  return r;
}

// ─── Splice ───────────────────────────────────────────────────────────────

double discount_factor_at(double annual_rate, double hours)
{
  return std::exp(-std::log1p(annual_rate) * (hours / k_hours_per_year));
}

std::optional<SpliceMode> parse_splice_mode(std::string_view s)
{
  if (s == "off") {
    return SpliceMode::off;
  }
  if (s == "auto") {
    return SpliceMode::automatic;
  }
  return std::nullopt;
}

std::optional<bool> parse_target_discount_mode(std::string_view s)
{
  if (s == "stage") {
    return true;
  }
  if (s == "annual") {
    return false;
  }
  return std::nullopt;
}

std::expected<std::vector<std::pair<std::string, std::string>>, std::string>
parse_pair_list(std::string_view text)
{
  std::vector<std::pair<std::string, std::string>> out;
  std::size_t pos = 0;
  while (pos <= text.size()) {
    auto end = text.find_first_of(",;", pos);
    if (end == std::string_view::npos) {
      end = text.size();
    }
    const auto item = trim(text.substr(pos, end - pos));
    pos = end + 1;
    if (!item.empty()) {
      // Split at the LAST separator so `Reservoir:A:Reservoir:B` is not
      // ambiguous: prefer '=' when present.
      auto sep = item.find('=');
      if (sep == std::string::npos) {
        // `old:new` where old / new may carry a `Class:` prefix: split in
        // half on an odd number of ':' -> use the middle one.
        std::vector<std::size_t> colons;
        for (std::size_t i = 0; i < item.size(); ++i) {
          if (item[i] == ':') {
            colons.push_back(i);
          }
        }
        if (colons.empty()) {
          return std::unexpected(
              std::format("'{}': expected 'from:to' or 'from=to'", item));
        }
        sep = colons[colons.size() / 2];
      }
      out.emplace_back(trim(item.substr(0, sep)), trim(item.substr(sep + 1)));
    }
    if (end >= text.size()) {
      break;
    }
  }
  return out;
}

bool SplicePlan::identity() const noexcept
{
  if (select_phase || !renames.empty() || !drops.empty() || !unit_factor.empty()
      || rhs_factor != 1.0 || !drop_phases.empty())
  {
    return false;
  }
  if (std::ranges::any_of(phase_map,
                          [](const auto& kv) { return kv.first != kv.second; }))
  {
    return false;
  }
  if (!manual_scale
      && std::ranges::any_of(phase_time_factor,
                             [](const auto& kv) { return kv.second != 1.0; }))
  {
    return false;
  }
  if (manual_scale) {
    return *manual_scale == 1.0;
  }
  if (time_factor != 1.0) {
    return false;
  }
  return std::ranges::all_of(scene_factor,
                             [](const auto& kv) { return kv.second == 1.0; });
}

std::string SplicePlan::operations_json() const
{
  std::vector<std::string> ops;
  if (select_phase) {
    ops.push_back(
        std::format(R"({{"op": "select_phase", "phase": {}}})", *select_phase));
  }
  for (const auto& [a, b] : phase_map) {
    if (a != b) {
      ops.push_back(
          std::format(R"({{"op": "map_phase", "from": {}, "to": {}}})", a, b));
    }
  }
  for (const int p : drop_phases) {
    ops.push_back(std::format(R"({{"op": "drop_phase", "phase": {}}})", p));
  }
  for (const auto& [a, b] : renames) {
    ops.push_back(std::format(
        R"({{"op": "rename_state", "from": {}, "to": {}}})", q(a), q(b)));
  }
  for (const auto& d : drops) {
    ops.push_back(std::format(R"({{"op": "drop_state", "state": {}}})", q(d)));
  }
  if (manual_scale) {
    ops.push_back(
        std::format(R"({{"op": "scale", "factor": {}}})", num(*manual_scale)));
  } else if (role == SpliceRole::hot_start) {
    std::string sf;
    for (const auto& [s, f] : scene_factor) {
      sf += std::format("{}\"{}\": {}", sf.empty() ? "" : ", ", s, num(f));
    }
    for (const auto& [p, f] : phase_time_factor) {
      if (f != 1.0 || !sf.empty()) {
        ops.push_back(
            std::format("{{\"op\": \"discount_shift\", \"phase\": {}, "
                        "\"time_factor\": {}, \"scene_factor\": {{{}}}}}",
                        p,
                        num(f),
                        sf));
      }
    }
  } else {
    std::string sf;
    for (const auto& [s, f] : scene_factor) {
      sf += std::format("{}\"{}\": {}", sf.empty() ? "" : ", ", s, num(f));
    }
    if (time_factor != 1.0 || !sf.empty()) {
      ops.push_back(
          std::format("{{\"op\": \"discount_shift\", \"time_factor\": {}, "
                      "\"scene_factor\": {{{}}}}}",
                      num(time_factor),
                      sf));
    }
  }
  for (const auto& [h, f] : unit_factor) {
    ops.push_back(
        std::format(R"({{"op": "unit_rescale", "state": {}, "factor": {}}})",
                    q(h),
                    num(f)));
  }
  if (rhs_factor != 1.0) {
    ops.push_back(std::format(R"({{"op": "rhs_rescale", "factor": {}}})",
                              num(rhs_factor)));
  }
  std::string out = "[";
  for (std::size_t i = 0; i < ops.size(); ++i) {
    out += (i == 0 ? "" : ", ") + ops[i];
  }
  return out + "]";
}

namespace
{

/// Hot start: source phase → target phase map and the dropped phases.
[[nodiscard]] std::expected<void, std::string> plan_hot_start_phases(
    const CutTable& table,
    const SpliceTarget& target,
    const SpliceOverrides& ov,
    const std::set<int>& file_phases,
    SplicePlan& plan)
{
  if (!table.has_phase) {
    return std::unexpected(
        "hot-start cuts need a phase column (one cut set per phase)");
  }
  if (!ov.phase_map.empty()) {
    auto pairs = parse_pair_list(ov.phase_map);
    if (!pairs) {
      return std::unexpected(
          std::format("hot_start_cut_phase_map: {}", pairs.error()));
    }
    for (const auto& [a, b] : *pairs) {
      auto src = parse_int(a);
      auto dst = parse_int(b);
      if (!src || !*src || !dst || !*dst) {
        return std::unexpected(std::format(
            "hot_start_cut_phase_map: '{}:{}' is not 'int:int'", a, b));
      }
      if (!plan.phase_map.emplace(**src, **dst).second) {
        return std::unexpected(std::format(
            "hot_start_cut_phase_map: source phase {} mapped twice", **src));
      }
    }
  }
  std::set<int> target_uids;
  for (const auto& p : target.phases) {
    target_uids.insert(p.uid);
  }
  for (const int p : file_phases) {
    int dst = p;
    if (!plan.phase_map.empty()) {
      const auto it = plan.phase_map.find(p);
      if (it == plan.phase_map.end()) {
        plan.drop_phases.insert(p);
        plan.log.push_back(std::format(
            "phase {} dropped (not in hot_start_cut_phase_map)", p));
        continue;
      }
      dst = it->second;
    }
    if (!target_uids.empty() && !target_uids.contains(dst)) {
      plan.drop_phases.insert(p);
      plan.warnings.push_back(std::format(
          "source phase {} maps to phase {}, which the target does not "
          "have: its cuts are dropped",
          p,
          dst));
      continue;
    }
    if (dst != p) {
      plan.log.push_back(std::format("phase {} -> phase {}", p, dst));
    }
  }
  return {};
}

/// Source present-value factor at @p hours (source clock).
///
/// An explicit `cut_source_discount_rate`, or a source run without stage
/// discount overrides, uses the annual rate.  A source that overrides the
/// stage discount factors (plp2gtopt carries PLP's `1/FactTasa` there)
/// records the factor its cuts carry at each phase end in the manifest
/// phase table: that recorded factor is used when a phase ends at
/// @p hours (by uid when @p phase_uid is set).  Without one the annual
/// rate is used with a warning.
///
/// The recorded factor must follow the same stage-override rule as the
/// target factor it is compared with.  @p own_last selects
/// `discount_factor_last` (override of the phase's own last stage: the
/// rule of a target horizon end, i.e. a boundary or the target's last
/// phase); otherwise `discount_factor_end` (override of the first stage
/// after the phase: the rule of a non-last target phase).  A manifest
/// written before 1.4.0 has no `discount_factor_last`: for the source's
/// last phase `discount_factor_end` is the same factor by definition; for
/// an earlier phase `discount_factor_end` is used with a warning (it may
/// differ by the ratio of the two stage overrides; set `cut_scale` then).
[[nodiscard]] double source_discount_factor(const CutManifest* manifest,
                                            const SpliceOverrides& ov,
                                            double r_src,
                                            std::optional<int> phase_uid,
                                            double hours,
                                            bool own_last,
                                            SplicePlan& plan)
{
  if (ov.source_discount_rate || manifest == nullptr
      || !manifest->stage_discount_overrides)
  {
    return discount_factor_at(r_src, hours);
  }
  const auto usable = [](double df) { return df > 0.0 && std::isfinite(df); };
  double last_end = -std::numeric_limits<double>::infinity();
  for (const auto& p : manifest->phases) {
    last_end = std::max(last_end, p.end_hours);
  }
  for (const auto& p : manifest->phases) {
    const bool hit = phase_uid
        ? p.uid == *phase_uid
        : std::abs(p.end_hours - hours) <= k_time_match_tol_hours;
    if (!hit) {
      continue;
    }
    double df = p.discount_factor_end;
    std::string_view field = "discount_factor_end";
    if (own_last) {
      if (p.discount_factor_last && usable(*p.discount_factor_last)) {
        df = *p.discount_factor_last;
        field = "discount_factor_last";
      } else if (p.end_hours < last_end && usable(df)) {
        plan.warnings.push_back(std::format(
            "the manifest records no discount_factor_last for source phase "
            "{} (written before 1.4.0); its discount_factor_end {:.9g} is "
            "used, which carries the override of the next phase's first "
            "stage: check the present-value shift or set cut_scale",
            p.uid,
            df));
      }
    }
    if (usable(df)) {
      plan.log.push_back(std::format(
          "source discount factor {:.9g} at {:.1f} h from the manifest "
          "phase table ({}; the source overrides stage discount factors)",
          df,
          p.end_hours,
          field));
      return df;
    }
  }
  plan.warnings.emplace_back(
      "the source run overrides stage discount factors and the manifest "
      "records no factor at the cut time; the present-value shift uses the "
      "annual rate only");
  return discount_factor_at(r_src, hours);
}

/// Whether the target is the source run truncated at a phase boundary:
/// every target phase is a source phase with the same uid, end time and
/// own-last-stage factor (`discount_factor_last`: same rate and the same
/// stage overrides up to there), on the same clock (no PV offset).  Then
/// the cuts already are in the target's money, and the source factor must
/// follow the target's horizon-end rule (override of the phase's own last
/// stage), so the splice is the identity.  Otherwise the source factor is
/// the next-stage one (`discount_factor_end`), the factor the source
/// applied to the first cost after the phase end (e.g. a PLP-style source,
/// whose overrides are the discount at each stage start, into a
/// rate-based target).  A source manifest written before 1.4.0 (no
/// `discount_factor_last`) matches on the times alone.
[[nodiscard]] bool target_truncates_source(const CutManifest* manifest,
                                           const SpliceTarget& target,
                                           const SpliceOverrides& ov,
                                           double offset,
                                           SplicePlan& plan)
{
  if (manifest == nullptr || !manifest->stage_discount_overrides
      || ov.source_discount_rate || offset != 0.0 || target.phases.empty())
  {
    return false;
  }
  constexpr double rel_tol = 1e-9;
  for (const auto& tp : target.phases) {
    const auto sit = std::ranges::find_if(
        manifest->phases, [&](const auto& sp) { return sp.uid == tp.uid; });
    if (sit == manifest->phases.end()
        || std::abs(sit->end_hours - tp.end_hours) > k_time_match_tol_hours)
    {
      return false;
    }
    if (sit->discount_factor_last && tp.discount_factor_last
        && std::abs(*sit->discount_factor_last - *tp.discount_factor_last)
            > rel_tol * std::abs(*tp.discount_factor_last))
    {
      return false;
    }
  }
  plan.log.emplace_back(
      "the target is the source run truncated at a phase boundary (same "
      "phase times and discount factors): the source factor uses the "
      "override of the phase's own last stage (discount_factor_last)");
  return true;
}

/// Target present-value factor at @p hours: the annual factor at the
/// target rate times the target's stage `discount_factor` override
/// @p override_end — the factor the target LP applies to the cost after
/// that time (`StageLP::discount_factor`).  `cut_target_discount = annual`
/// (`ov.target_stage_discount == false`) drops the override (the behaviour
/// before). For a same-case splice this equals the source
/// factor of the manifest phase table, so the shift is exactly 1.
[[nodiscard]] double target_discount_factor(const SpliceOverrides& ov,
                                            double r_tgt,
                                            double hours,
                                            double override_end,
                                            SplicePlan& plan)
{
  const double annual = discount_factor_at(r_tgt, hours);
  if (!ov.target_stage_discount || override_end == 1.0
      || !std::isfinite(override_end) || override_end <= 0.0)
  {
    return annual;
  }
  plan.log.push_back(std::format(
      "target discount factor at {:.1f} h includes the stage discount_factor "
      "override {:.9g} (cut_target_discount = stage)",
      hours,
      override_end));
  return annual * override_end;
}

/// Hot start: per-source-phase present-value factor
/// `df_t(r_t, E_t(dst)) / df_s(r_s, E_s(p))`.
void plan_hot_start_discount(const CutManifest* manifest,
                             const SpliceTarget& target,
                             const SpliceOverrides& ov,
                             double r_src,
                             const std::set<int>& file_phases,
                             double offset,
                             SplicePlan& plan,
                             std::vector<std::string>& missing)
{
  const double r_tgt =
      ov.target_discount_rate.value_or(target.annual_discount_rate);
  std::map<int, double> tgt_end;
  std::optional<int> tgt_last_uid;
  double tgt_last_end = -std::numeric_limits<double>::infinity();
  for (const auto& p : target.phases) {
    tgt_end[p.uid] = p.end_hours;
    if (p.end_hours >= tgt_last_end) {
      tgt_last_end = p.end_hours;
      tgt_last_uid = p.uid;
    }
  }
  const bool truncation =
      target_truncates_source(manifest, target, ov, offset, plan);
  std::map<int, double> src_end;
  if (manifest != nullptr) {
    for (const auto& p : manifest->phases) {
      src_end[p.uid] = p.end_hours;
    }
  }
  for (const int p : file_phases) {
    if (plan.drop_phases.contains(p)) {
      continue;
    }
    const auto mit = plan.phase_map.find(p);
    const int dst = mit == plan.phase_map.end() ? p : mit->second;
    const auto tit = tgt_end.find(dst);
    if (tit == tgt_end.end()) {
      missing.push_back(std::format("end time of target phase {}", dst));
      continue;
    }
    const double e_t = tit->second;
    const auto sit = src_end.find(p);
    const double e_s = sit == src_end.end() ? e_t + offset : sit->second;
    if (sit == src_end.end()) {
      plan.log.push_back(std::format(
          "phase {}: no source phase time; assumed aligned ({:.1f} h)",
          p,
          e_s));
    } else if (std::abs(e_s - (e_t + offset)) > k_time_match_tol_hours) {
      plan.warnings.push_back(std::format(
          "representative-date mismatch: source phase {} ends at {:.1f} h, "
          "target phase {} at {:.1f} h on the source clock",
          p,
          e_s,
          dst,
          e_t + offset));
    }
    // The target's last phase carries the override of its own last stage
    // (horizon-end rule); compare it with the source factor of the same
    // rule, else with the next-stage rule of `discount_factor_end`.
    const double df_s = sit == src_end.end()
        ? discount_factor_at(r_src, e_s)
        : source_discount_factor(manifest,
                                 ov,
                                 r_src,
                                 p,
                                 e_s,
                                 truncation && dst == tgt_last_uid,
                                 plan);
    const auto oit = target.phase_discount_override.find(dst);
    const double df_t = target_discount_factor(
        ov,
        r_tgt,
        e_t,
        oit == target.phase_discount_override.end() ? 1.0 : oit->second,
        plan);
    const double f = df_t / df_s;
    plan.phase_time_factor[p] = f;
    if (f != 1.0) {
      plan.log.push_back(
          std::format("phase {}: present-value shift x{:.9g}", p, f));
    }
  }
  if (r_src != r_tgt) {
    plan.warnings.push_back(std::format(
        "discount rate changes ({} -> {}): the cost after each phase stays "
        "discounted at the source rate inside the cuts",
        num(r_src),
        num(r_tgt)));
  }
}

}  // namespace

std::expected<SplicePlan, std::string> plan_splice(const CutTable& table,
                                                   const CutManifest* manifest,
                                                   const SpliceTarget& target,
                                                   const SpliceOverrides& ov,
                                                   SpliceMode mode,
                                                   SpliceRole role)
{
  SplicePlan plan;
  plan.role = role;
  const bool hot_start = role == SpliceRole::hot_start;
  const bool automatic = mode == SpliceMode::automatic;
  std::vector<std::string> missing;

  // ── phase selection ──────────────────────────────────────────────────
  std::set<int> file_phases;
  for (const auto& r : table.rows) {
    if (r.phase) {
      file_phases.insert(*r.phase);
    }
  }
  const double offset = ov.pv_offset_hours.value_or(0.0);
  const double t_target = target.horizon_hours;
  double t_source = t_target + offset;  // time the cuts are taken at
  if (hot_start) {
    if (auto r = plan_hot_start_phases(table, target, ov, file_phases, plan);
        !r)
    {
      return std::unexpected(r.error());
    }
  } else if (!ov.phase_map.empty()) {
    auto pairs = parse_pair_list(ov.phase_map);
    if (!pairs) {
      return std::unexpected(std::format("cut_phase_map: {}", pairs.error()));
    }
    if (pairs->size() != 1) {
      return std::unexpected(
          "cut_phase_map: a boundary takes the cuts of ONE source phase "
          "('src:dst')");
    }
    if (!table.has_phase) {
      return std::unexpected(
          "cut_phase_map is set but the cut file has no phase column");
    }
    auto src = parse_int(pairs->front().first);
    if (!src || !*src) {
      return std::unexpected("cut_phase_map: the source phase is not an int");
    }
    if (!file_phases.contains(**src)) {
      return std::unexpected(std::format(
          "cut_phase_map: source phase {} has no cuts in the file", **src));
    }
    plan.select_phase = *src;
    plan.log.push_back(
        std::format("phase {} selected (cut_phase_map)", *plan.select_phase));
  } else if (table.has_phase && file_phases.size() > 1) {
    if (!automatic || manifest == nullptr || manifest->phases.empty()) {
      return std::unexpected(std::format(
          "the cut file holds {} phases; a boundary needs one: set "
          "cut_phase_map{}",
          file_phases.size(),
          manifest == nullptr ? " (no manifest: the phase times are unknown)"
                              : ""));
    }
    // Representative-date alignment: the phase whose end is closest to
    // the target boundary (target horizon + PV offset on the source clock).
    double best = std::numeric_limits<double>::infinity();
    for (const auto& p : manifest->phases) {
      if (!file_phases.contains(p.uid)) {
        continue;
      }
      const double d = std::abs(p.end_hours - t_source);
      if (d < best) {
        best = d;
        plan.select_phase = p.uid;
      }
    }
    if (!plan.select_phase) {
      return std::unexpected(
          "the manifest phase table does not cover the file's phases");
    }
    plan.log.push_back(std::format(
        "phase {} selected: its end is {:.1f} h from the target boundary "
        "({:.1f} h on the source clock)",
        *plan.select_phase,
        best,
        t_source));
  } else if (table.has_phase && file_phases.size() == 1) {
    plan.select_phase = *file_phases.begin();
  }

  // ── time / present-value shift ───────────────────────────────────────
  if (ov.scale) {
    plan.manual_scale = ov.scale;
    plan.log.push_back(std::format(
        "manual cut_scale {} (replaces the automatic factor)", num(*ov.scale)));
  } else if (automatic && hot_start) {
    std::optional<double> r_src = ov.source_discount_rate;
    if (!r_src && manifest != nullptr) {
      r_src = manifest->annual_discount_rate;
    }
    if (!r_src) {
      missing.emplace_back("source discount rate (cut_source_discount_rate)");
    } else {
      plan_hot_start_discount(
          manifest, target, ov, *r_src, file_phases, offset, plan, missing);
    }
  }
  if (automatic && !ov.scale && !hot_start) {
    double t_cuts = t_source;
    std::optional<double> r_src = ov.source_discount_rate;
    std::optional<int> src_phase;
    if (manifest != nullptr) {
      if (!r_src) {
        r_src = manifest->annual_discount_rate;
      }
      bool from_phase = false;
      if (plan.select_phase) {
        for (const auto& p : manifest->phases) {
          if (p.uid == *plan.select_phase) {
            t_cuts = p.end_hours;
            from_phase = true;
          }
        }
      }
      if (!from_phase) {
        if (manifest->representative_hours > 0.0) {
          t_cuts = manifest->representative_hours;
        } else if (manifest->horizon_hours > 0.0) {
          t_cuts = manifest->horizon_hours;
        } else {
          missing.emplace_back("representative time (representative.hours)");
        }
      }
      if (from_phase) {
        src_phase = plan.select_phase;
      }
    } else if (!r_src) {
      missing.emplace_back("source discount rate (cut_source_discount_rate)");
    }
    if (std::abs(t_cuts - t_source) > k_time_match_tol_hours) {
      plan.warnings.push_back(std::format(
          "representative-date mismatch: the cuts sit at {:.1f} h of the "
          "source run, the target boundary is at {:.1f} h on the source "
          "clock (target horizon {:.1f} h + offset {:.1f} h)",
          t_cuts,
          t_source,
          t_target,
          offset));
    }
    if (r_src) {
      const double r_tgt =
          ov.target_discount_rate.value_or(target.annual_discount_rate);
      // A truncation of the source run: the boundary future cost carries
      // the target's last-stage override (horizon-end rule), compare with
      // the source factor of the same rule (`discount_factor_last`).
      const bool own_last =
          target_truncates_source(manifest, target, ov, offset, plan);
      const double df_src = source_discount_factor(
          manifest, ov, *r_src, src_phase, t_cuts, own_last, plan);
      const double df_tgt = target_discount_factor(
          ov, r_tgt, t_target, target.boundary_discount_override, plan);
      plan.time_factor = df_tgt / df_src;
      if (plan.time_factor != 1.0) {
        plan.log.push_back(std::format(
            "present-value shift x{:.9g}: source df({:.1f} h, r={}) = {:.9g} "
            "-> target df({:.1f} h, r={}) = {:.9g}",
            plan.time_factor,
            t_cuts,
            num(*r_src),
            df_src,
            t_target,
            num(r_tgt),
            df_tgt));
      }
      if (*r_src != r_tgt) {
        plan.warnings.push_back(std::format(
            "discount rate changes ({} -> {}): the cost beyond the boundary "
            "stays discounted at the source rate inside the cuts",
            num(*r_src),
            num(r_tgt)));
      }
    }
  }
  if (automatic && !ov.scale) {
    // Probability folding: a manifest with `probability_folded` holds
    // cuts weighted by their source scene's probability p_s.  Spliced
    // cuts are written at UNIT probability (the loaders weigh them by
    // the probability the scene has in the target run), so the source
    // weight is divided out: factor 1/p_s.  Unfolded cuts (PLP, PLEXOS,
    // gtopt since cut schema v5) pass as they are.
    if (manifest != nullptr && manifest->probability_folded) {
      for (const auto& s : manifest->scenes) {
        if (s.probability > 0.0 && s.probability != 1.0) {
          plan.scene_factor[s.uid] = 1.0 / s.probability;
        }
      }
      if (!plan.scene_factor.empty()) {
        plan.log.push_back(
            std::format("scene probability divided out on {} scene(s) "
                        "(cuts to unit probability)",
                        plan.scene_factor.size()));
      }
    }
  }

  // ── states ───────────────────────────────────────────────────────────
  std::map<std::string, std::string> manual;
  if (!ov.state_map.empty()) {
    auto pairs = parse_pair_list(ov.state_map);
    if (!pairs) {
      return std::unexpected(std::format("cut_state_map: {}", pairs.error()));
    }
    for (auto& [a, b] : *pairs) {
      manual[a] = b;
    }
  }
  std::set<std::string> used_targets;
  std::set<std::string> new_headers;
  std::string tgt_currency = ov.target_currency;
  if (tgt_currency.empty()) {
    tgt_currency = manifest != nullptr ? manifest->currency : "USD";
  }
  if (automatic && manifest != nullptr) {
    auto conv = unit_conversion(manifest->currency, tgt_currency);
    if (!conv) {
      return std::unexpected(std::format("rhs currency: {}", conv.error()));
    }
    plan.rhs_factor = manifest->rhs_scale * *conv;
    if (plan.rhs_factor != 1.0) {
      plan.log.push_back(std::format("rhs {} (scale {}) -> {} (x{})",
                                     manifest->currency,
                                     num(manifest->rhs_scale),
                                     tgt_currency,
                                     num(plan.rhs_factor)));
    }
  }
  for (const auto& h : table.states) {
    std::string cur = h;
    if (const auto it = manual.find(h); it != manual.end()) {
      if (it->second.empty()) {
        plan.drops.push_back(h);
        plan.log.push_back(
            std::format("state '{}' dropped (cut_state_map)", h));
        continue;
      }
      cur = it->second;
    } else if (const auto it2 = manual.find(parse_state_header(h).name);
               it2 != manual.end())
    {
      if (it2->second.empty()) {
        plan.drops.push_back(h);
        continue;
      }
      const auto k = parse_state_header(h);
      auto nk = parse_state_header(it2->second);
      if (nk.cls.empty()) {
        nk.cls = k.cls;
        nk.attribute = k.attribute;
      }
      cur = nk.header();
    }
    if (automatic && !target.elements.empty()) {
      const auto key = parse_state_header(cur);
      const SpliceTarget::Element* hit = nullptr;
      for (const auto& e : target.elements) {
        if (e.name == key.name && (key.cls.empty() || key.cls == e.cls)) {
          hit = &e;
          break;
        }
      }
      if (hit == nullptr && manifest != nullptr) {
        // secondary key: same class + uid
        for (const auto& s : manifest->states) {
          if (s.header != h || s.uid < 0) {
            continue;
          }
          for (const auto& e : target.elements) {
            if (e.cls == s.cls && e.uid == s.uid) {
              hit = &e;
              plan.log.push_back(
                  std::format("state '{}' matched by uid to {} '{}' (uid {})",
                              h,
                              e.cls,
                              e.name,
                              e.uid));
              break;
            }
          }
        }
      }
      if (hit == nullptr) {
        if (ov.fail_on_missing_state) {
          return std::unexpected(std::format(
              "state '{}' of the cuts has no match in the target (class + "
              "name, then uid); map it with cut_state_map",
              h));
        }
        plan.warnings.push_back(std::format(
            "state '{}' has no match in the target: its coefficient is "
            "dropped by the loader (missing_cut_var_mode)",
            h));
      } else {
        used_targets.insert(hit->cls + ":" + hit->name);
        cur =
            StateKey {
                .cls = hit->cls, .name = hit->name, .attribute = key.attribute}
                .header();
      }
    }
    // unit + scale certification: physical = stored x scale, converted to
    // the target's canonical units through the unit catalog
    if (automatic && manifest != nullptr) {
      for (const auto& s : manifest->states) {
        if (s.header != h) {
          continue;
        }
        const auto nk = parse_state_header(cur);
        const auto canon =
            state_unit(nk.cls.empty() ? s.cls : nk.cls, nk.attribute);
        if (canon == "unknown" || s.unit.empty() || s.unit == "unknown") {
          if (s.coefficient_scale != 1.0) {
            plan.unit_factor[cur] = s.coefficient_scale;
          }
          continue;
        }
        const auto src_unit = s.coefficient_unit.empty()
            ? std::format("{}/{}", manifest->currency, s.unit)
            : s.coefficient_unit;
        const auto dst_unit = std::format("{}/{}", tgt_currency, canon);
        auto conv = unit_conversion(src_unit, dst_unit);
        if (!conv) {
          return std::unexpected(
              std::format("state '{}': {}", h, conv.error()));
        }
        const double f = s.coefficient_scale * *conv;
        if (f != 1.0) {
          plan.unit_factor[cur] = f;
          plan.log.push_back(
              std::format("state '{}' coefficient {} (scale {}) -> {} (x{})",
                          cur,
                          src_unit,
                          num(s.coefficient_scale),
                          dst_unit,
                          num(f)));
        }
      }
    }
    if (!new_headers.insert(cur).second) {
      return std::unexpected(
          std::format("two cut states map to the same target state '{}'", cur));
    }
    if (cur != h) {
      plan.renames.emplace_back(h, cur);
    }
  }
  if (automatic) {
    for (const auto& e : target.elements) {
      if (e.cls == "Junction") {
        continue;
      }
      if (!used_targets.contains(e.cls + ":" + e.name)) {
        plan.warnings.push_back(std::format(
            "target state {} '{}' has no cut coefficient (coefficient 0)",
            e.cls,
            e.name));
      }
    }
  }

  if (!missing.empty()) {
    std::string list;
    for (const auto& m : missing) {
      list += (list.empty() ? "" : "; ") + m;
    }
    return std::unexpected(std::format(
        "cannot splice the cuts automatically, missing: {}.  Provide a "
        "manifest, pass the parameters explicitly (cut_scale, "
        "cut_phase_map, cut_source_discount_rate, cut_pv_offset_hours) or "
        "set cut_splice = off",
        list));
  }
  return plan;
}

std::expected<CutTable, std::string> apply_splice(const CutTable& table,
                                                  const SplicePlan& plan)
{
  CutTable out;
  out.has_phase = table.has_phase && !plan.select_phase;
  out.has_iteration = table.has_iteration;
  out.has_scene = table.has_scene;
  out.has_type = table.has_type;
  std::vector<std::size_t> keep;
  std::vector<double> ufac;
  for (std::size_t i = 0; i < table.states.size(); ++i) {
    const auto& h = table.states[i];
    if (std::ranges::find(plan.drops, h) != plan.drops.end()) {
      continue;
    }
    std::string nh = h;
    for (const auto& [a, b] : plan.renames) {
      if (a == h) {
        nh = b;
      }
    }
    if (std::ranges::find(out.states, nh) != out.states.end()) {
      return std::unexpected(
          std::format("duplicate state '{}' after splice", nh));
    }
    keep.push_back(i);
    const auto it = plan.unit_factor.find(nh);
    ufac.push_back(it == plan.unit_factor.end() ? 1.0 : it->second);
    out.states.push_back(std::move(nh));
  }
  const bool hot_start = plan.role == SpliceRole::hot_start;
  for (const auto& r : table.rows) {
    if (plan.select_phase && r.phase != plan.select_phase) {
      continue;
    }
    if (hot_start && r.phase && plan.drop_phases.contains(*r.phase)) {
      continue;
    }
    double tf = plan.time_factor;
    std::optional<int> phase = r.phase;
    if (hot_start && r.phase) {
      if (const auto it = plan.phase_time_factor.find(*r.phase);
          it != plan.phase_time_factor.end())
      {
        tf = it->second;
      }
      if (const auto it = plan.phase_map.find(*r.phase);
          it != plan.phase_map.end())
      {
        phase = it->second;
      }
    }
    double f = 1.0;
    if (plan.manual_scale) {
      f = *plan.manual_scale;
    } else {
      double sf = 1.0;
      if (r.scene) {
        if (const auto it = plan.scene_factor.find(*r.scene);
            it != plan.scene_factor.end())
        {
          sf = it->second;
        }
      }
      f = sf * tf;
    }
    CutRow nr;
    nr.phase = out.has_phase ? phase : std::nullopt;
    nr.iteration = r.iteration;
    nr.scene = r.scene;
    nr.type = r.type;
    // A feasibility row (no α) is a constraint on the state: scaled by the
    // positive time / probability factor like an optimality row, but its
    // rhs is in state units, not money (no `rhs_factor`).
    nr.rhs = r.type.value_or(0) == cut_row_feasibility
        ? r.rhs * f
        : (r.rhs * f) * plan.rhs_factor;
    nr.coeffs.reserve(keep.size());
    for (std::size_t k = 0; k < keep.size(); ++k) {
      const double c = keep[k] < r.coeffs.size() ? r.coeffs[keep[k]] : 0.0;
      nr.coeffs.push_back((c * f) * ufac[k]);
    }
    out.rows.push_back(std::move(nr));
  }
  return out;
}

// ─── Lineage registry ─────────────────────────────────────────────────────

CutLineage& CutLineage::instance()
{
  static CutLineage inst;
  return inst;
}

void CutLineage::reset()
{
  const std::scoped_lock lock(m_mutex_);
  m_loaded_.clear();
  m_written_.clear();
  m_audit_.clear();
}

void CutLineage::add_loaded(CutLineageEntry entry)
{
  const std::scoped_lock lock(m_mutex_);
  for (const auto& e : m_loaded_) {
    if (e.manifest_sha256 == entry.manifest_sha256 && e.role == entry.role) {
      return;
    }
  }
  m_loaded_.push_back(std::move(entry));
}

void CutLineage::add_written(const std::filesystem::path& path,
                             CutLineageEntry entry)
{
  const std::scoped_lock lock(m_mutex_);
  const auto key = path.lexically_normal().string();
  std::erase_if(m_written_, [&](const auto& kv) { return kv.first == key; });
  m_written_.emplace_back(key, std::move(entry));
}

std::vector<CutLineageEntry> CutLineage::lineage_for(
    const std::filesystem::path& self) const
{
  const std::scoped_lock lock(m_mutex_);
  auto out = m_loaded_;
  const auto key = self.lexically_normal().string();
  for (const auto& [p, e] : m_written_) {
    if (p != key) {
      out.push_back(e);
    }
  }
  return out;
}

void CutLineage::add_audit_record(std::string json_object)
{
  const std::scoped_lock lock(m_mutex_);
  m_audit_.push_back(std::move(json_object));
}

std::string CutLineage::audit_json() const
{
  const std::scoped_lock lock(m_mutex_);
  std::string out = "[";
  for (std::size_t i = 0; i < m_audit_.size(); ++i) {
    out += (i == 0 ? "" : ", ") + m_audit_[i];
  }
  return out + "]";
}

}  // namespace gtopt::cuts
