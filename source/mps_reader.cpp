/**
 * @file      mps_reader.cpp
 * @brief     MPS reader and plugin solve for `gtopt --solve-mps`
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <format>
#include <numeric>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtopt/error.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/mps_reader.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/resource_limits.hpp>
#include <gtopt/sparse_col.hpp>

namespace gtopt
{

namespace
{

using Unexpected = std::unexpected<std::string>;

/// Read @p path through the shared file layer and decode it by @p codec.
[[nodiscard]] std::expected<std::string, std::string> mps_read_file(
    const std::filesystem::path& path, fio::FileCodec codec)
{
  // The gtopt input cap: a `.mps.zst` decompression bomb fails here
  // instead of exhausting memory.
  static_assert(fio::k_default_max_decompressed_bytes
                == ResourceLimits::default_max_input_file_size);
  auto text = fio::read_file_decompressed(
      path, codec, ResourceLimits::default_max_input_file_size);
  if (!text) {
    return Unexpected {text.error().message()};
  }
  return std::move(*text);
}

/// Blank-separated fields of one line.
[[nodiscard]] std::vector<std::string_view> mps_fields(std::string_view line)
{
  std::vector<std::string_view> out;
  std::size_t i = 0;
  const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r'; };
  while (i < line.size()) {
    while (i < line.size() && blank(line[i])) {
      ++i;
    }
    const auto start = i;
    while (i < line.size() && !blank(line[i])) {
      ++i;
    }
    if (i > start) {
      out.push_back(line.substr(start, i - start));
    }
  }
  return out;
}

/// True when the valid decimal literal @p s, which does not fit a double,
/// is too SMALL (1e-400) rather than too large (1e400).  `from_chars`
/// reports both as result_out_of_range; the decimal exponent of the
/// leading non-zero digit tells them apart.
[[nodiscard]] bool mps_literal_underflows(std::string_view s) noexcept
{
  if (s.starts_with('-')) {
    s.remove_prefix(1);
  }
  const auto exp_at = std::min(s.find_first_of("eE"), s.size());
  const auto mantissa = s.substr(0, exp_at);
  auto exponent = s.substr(std::min(exp_at + 1, s.size()));
  const auto lead = mantissa.find_first_of("123456789");
  if (lead == std::string_view::npos) {
    return true;  // a zero, whatever its exponent
  }
  const auto point = std::min(mantissa.find('.'), mantissa.size());
  // 12.5 -> 1, 1.25 -> 0, 0.125 -> -1
  const auto order = lead < point ? static_cast<std::int64_t>(point - lead) - 1
                                  : -static_cast<std::int64_t>(lead - point);
  if (exponent.starts_with('+')) {
    exponent.remove_prefix(1);
  }
  std::int64_t exp10 = 0;
  const auto [ptr, ec] = std::from_chars(
      exponent.data(), exponent.data() + exponent.size(), exp10);
  if (ec == std::errc::result_out_of_range) {
    return exponent.starts_with('-');
  }
  // exp10 < -order, written without overflow (order is a string length)
  return exp10 < -order;
}

[[nodiscard]] std::optional<double> mps_number(std::string_view s)
{
  // from_chars rejects a leading '+'; MPS writers sometimes emit one.
  if (s.starts_with('+')) {
    s.remove_prefix(1);
  }
  double value = 0.0;
  const std::string buf {s};
  const auto* const end = buf.data() + buf.size();
  const auto [ptr, ec] = std::from_chars(buf.data(), end, value);
  if (ec != std::errc {} || ptr != end) {
    // Out-of-range literals such as 1e+400 mean infinity in MPS files;
    // 1e-400 is a zero.
    if (ec == std::errc::result_out_of_range && ptr == end) {
      if (mps_literal_underflows(buf)) {
        return 0.0;
      }
      return buf.starts_with('-') ? -DblMax : DblMax;
    }
    return std::nullopt;
  }
  if (value >= 1e30) {
    return DblMax;
  }
  if (value <= -1e30) {
    return -DblMax;
  }
  return value;
}

enum class MpsSection : std::uint8_t
{
  none,
  objsense,
  objname,
  rows,
  columns,
  rhs,
  ranges,
  bounds,
  endata,
};

/// Row slot for the objective and for dropped free rows.
constexpr std::int32_t k_obj_row = -1;
constexpr std::int32_t k_free_row = -2;

enum class MpsRowType : std::uint8_t
{
  equal,
  less,
  greater,
};

struct MpsTriplet
{
  std::int32_t col;
  std::int32_t row;
  double value;
};

class MpsParser
{
public:
  [[nodiscard]] std::expected<MpsModel, std::string> parse(
      std::string_view text)
  {
    std::size_t pos = 0;
    while (pos <= text.size() && m_section_ != MpsSection::endata) {
      auto eol = text.find('\n', pos);
      if (eol == std::string_view::npos) {
        eol = text.size();
      }
      ++m_line_no_;
      const auto line = text.substr(pos, eol - pos);
      pos = eol + 1;
      if (auto ok = parse_line(line); !ok) {
        return Unexpected {std::format("line {}: {}", m_line_no_, ok.error())};
      }
      if (eol == text.size()) {
        break;
      }
    }
    if (!m_seen_rows_) {
      return Unexpected {"no ROWS section"};
    }
    if (m_section_ != MpsSection::endata) {
      return Unexpected {"missing ENDATA"};
    }
    return finish();
  }

private:
  [[nodiscard]] std::expected<void, std::string> parse_line(
      std::string_view line)
  {
    if (line.empty() || line.front() == '*') {
      return {};
    }
    const auto fields = mps_fields(line);
    if (fields.empty()) {
      return {};
    }
    if (line.front() != ' ' && line.front() != '\t') {
      return header(fields);
    }
    switch (m_section_) {
      case MpsSection::objsense:
        return objsense(fields.front());
      case MpsSection::objname:
        m_obj_name_ = std::string {fields.front()};
        return {};
      case MpsSection::rows:
        return row(fields);
      case MpsSection::columns:
        return column(fields);
      case MpsSection::rhs:
        return rhs_or_range(fields, /*is_range=*/false);
      case MpsSection::ranges:
        return rhs_or_range(fields, /*is_range=*/true);
      case MpsSection::bounds:
        return bound(fields);
      case MpsSection::none:
      case MpsSection::endata:
        break;
    }
    return Unexpected {"data line outside a section"};
  }

  [[nodiscard]] std::expected<void, std::string> header(
      const std::vector<std::string_view>& fields)
  {
    const auto name = fields.front();
    if (name == "NAME") {
      m_model_.name = fields.size() > 1 ? std::string {fields[1]} : "";
      m_section_ = MpsSection::none;
      return {};
    }
    if (name == "OBJSENSE") {
      m_section_ = MpsSection::objsense;
      return fields.size() > 1 ? objsense(fields[1])
                               : std::expected<void, std::string> {};
    }
    if (name == "OBJSENCE") {  // misspelling some writers use
      m_section_ = MpsSection::objsense;
      return {};
    }
    if (name == "OBJNAME") {
      m_section_ = MpsSection::objname;
      if (fields.size() > 1) {
        m_obj_name_ = std::string {fields[1]};
      }
      return {};
    }
    if (name == "ROWS") {
      m_section_ = MpsSection::rows;
      m_seen_rows_ = true;
      return {};
    }
    if (name == "COLUMNS") {
      m_section_ = MpsSection::columns;
      return {};
    }
    if (name == "RHS") {
      m_section_ = MpsSection::rhs;
      return {};
    }
    if (name == "RANGES") {
      m_section_ = MpsSection::ranges;
      return {};
    }
    if (name == "BOUNDS") {
      m_section_ = MpsSection::bounds;
      return {};
    }
    if (name == "ENDATA") {
      m_section_ = MpsSection::endata;
      return {};
    }
    return Unexpected {
        std::format("unsupported MPS section '{}' (only linear LP/MIP: "
                    "ROWS, COLUMNS, RHS, RANGES, BOUNDS)",
                    name)};
  }

  [[nodiscard]] std::expected<void, std::string> objsense(
      std::string_view sense)
  {
    if (sense == "MAX" || sense == "MAXIMIZE") {
      m_model_.maximize = true;
      return {};
    }
    if (sense == "MIN" || sense == "MINIMIZE") {
      m_model_.maximize = false;
      return {};
    }
    return Unexpected {std::format("unknown OBJSENSE '{}'", sense)};
  }

  [[nodiscard]] std::expected<void, std::string> row(
      const std::vector<std::string_view>& fields)
  {
    if (fields.size() < 2) {
      return Unexpected {"ROWS line needs a type and a name"};
    }
    const auto type = fields[0];
    const std::string name {fields[1]};
    if (m_rows_.contains(name)) {
      return Unexpected {std::format("duplicate row '{}'", name)};
    }
    if (type == "N" || type == "n") {
      const bool is_obj =
          m_obj_name_.empty() ? !m_have_obj_ : name == m_obj_name_;
      if (is_obj) {
        m_have_obj_ = true;
      }
      m_rows_.emplace(name, is_obj ? k_obj_row : k_free_row);
      return {};
    }
    MpsRowType kind {};
    if (type == "E" || type == "e") {
      kind = MpsRowType::equal;
    } else if (type == "L" || type == "l") {
      kind = MpsRowType::less;
    } else if (type == "G" || type == "g") {
      kind = MpsRowType::greater;
    } else {
      return Unexpected {std::format("unknown row type '{}'", type)};
    }
    m_rows_.emplace(name, static_cast<std::int32_t>(m_row_types_.size()));
    m_row_types_.push_back(kind);
    m_model_.row_names.push_back(name);
    m_rhs_.push_back(0.0);
    m_range_.emplace_back();
    return {};
  }

  [[nodiscard]] std::expected<std::int32_t, std::string> row_index(
      std::string_view name) const
  {
    const auto it = m_rows_.find(std::string {name});
    if (it == m_rows_.end()) {
      return Unexpected {std::format("unknown row '{}'", name)};
    }
    return it->second;
  }

  [[nodiscard]] std::expected<void, std::string> column(
      const std::vector<std::string_view>& fields)
  {
    if (fields.size() >= 3 && fields[1] == "'MARKER'") {
      if (fields[2] == "'INTORG'") {
        m_in_int_ = true;
        return {};
      }
      if (fields[2] == "'INTEND'") {
        m_in_int_ = false;
        return {};
      }
      return Unexpected {std::format("unknown MARKER '{}'", fields[2])};
    }
    if (fields.size() != 3 && fields.size() != 5) {
      return Unexpected {"COLUMNS line needs a column and 1 or 2 entries"};
    }
    const std::string name {fields[0]};
    auto [it, added] =
        m_cols_.try_emplace(name, static_cast<std::int32_t>(m_cols_.size()));
    const auto col = it->second;
    if (added) {
      m_model_.col_names.push_back(name);
      m_model_.obj.push_back(0.0);
      m_model_.col_lb.push_back(0.0);
      m_model_.col_ub.push_back(DblMax);
      m_lb_set_.push_back(false);
      m_is_int_.push_back(m_in_int_);
    }
    for (std::size_t k = 1; k + 1 < fields.size(); k += 2) {
      const auto r = row_index(fields[k]);
      if (!r) {
        return Unexpected {r.error()};
      }
      const auto value = mps_number(fields[k + 1]);
      if (!value) {
        return Unexpected {std::format("bad number '{}'", fields[k + 1])};
      }
      if (*r == k_obj_row) {
        m_model_.obj[static_cast<std::size_t>(col)] += *value;
      } else if (*r >= 0) {
        m_triplets_.push_back({
            .col = col,
            .row = *r,
            .value = *value,
        });
      }
    }
    return {};
  }

  [[nodiscard]] std::expected<void, std::string> rhs_or_range(
      const std::vector<std::string_view>& fields, bool is_range)
  {
    // An odd field count carries the set name first; an even one has none.
    const std::size_t first = fields.size() % 2;
    if (fields.size() < 2 + first) {
      return Unexpected {"RHS/RANGES line needs a row and a value"};
    }
    for (std::size_t k = first; k + 1 < fields.size(); k += 2) {
      const auto r = row_index(fields[k]);
      if (!r) {
        return Unexpected {r.error()};
      }
      const auto value = mps_number(fields[k + 1]);
      if (!value) {
        return Unexpected {std::format("bad number '{}'", fields[k + 1])};
      }
      if (*r == k_free_row) {
        continue;
      }
      if (*r == k_obj_row) {
        if (is_range) {
          return Unexpected {"RANGES entry on the objective row"};
        }
        m_model_.obj_constant = -*value;
        continue;
      }
      const auto idx = static_cast<std::size_t>(*r);
      if (is_range) {
        m_range_[idx] = value;
      } else {
        m_rhs_[idx] = *value;
      }
    }
    return {};
  }

  [[nodiscard]] std::expected<void, std::string> bound(
      const std::vector<std::string_view>& fields)
  {
    if (fields.size() < 2) {
      return Unexpected {"BOUNDS line needs a type and a column"};
    }
    const auto type = fields[0];
    const bool no_value =
        type == "FR" || type == "MI" || type == "PL" || type == "BV";
    // [set] column [value]
    const std::size_t want = no_value ? 1 : 2;
    const std::size_t rest = fields.size() - 1;
    if (rest != want && rest != want + 1) {
      return Unexpected {std::format("bad BOUNDS line for type '{}'", type)};
    }
    const auto col_field = fields[rest == want ? 1 : 2];
    const auto it = m_cols_.find(std::string {col_field});
    if (it == m_cols_.end()) {
      return Unexpected {std::format("unknown column '{}'", col_field)};
    }
    const auto c = static_cast<std::size_t>(it->second);
    double value = 0.0;
    if (!no_value) {
      const auto v = mps_number(fields.back());
      if (!v) {
        return Unexpected {std::format("bad number '{}'", fields.back())};
      }
      value = *v;
    }
    auto& lb = m_model_.col_lb[c];
    auto& ub = m_model_.col_ub[c];
    if (type == "UP" || type == "UI") {
      ub = value;
      if (value < 0.0 && lb == 0.0 && !m_lb_set_[c]) {
        lb = -DblMax;
      }
    } else if (type == "LO" || type == "LI") {
      lb = value;
      m_lb_set_[c] = true;
    } else if (type == "FX") {
      lb = value;
      ub = value;
      m_lb_set_[c] = true;
    } else if (type == "FR") {
      lb = -DblMax;
      ub = DblMax;
      m_lb_set_[c] = true;
    } else if (type == "MI") {
      lb = -DblMax;
      m_lb_set_[c] = true;
    } else if (type == "PL") {
      ub = DblMax;
    } else if (type == "BV") {
      lb = 0.0;
      ub = 1.0;
      m_lb_set_[c] = true;
    } else {
      return Unexpected {std::format("unsupported bound type '{}'", type)};
    }
    if (type == "BV" || type == "LI" || type == "UI") {
      m_is_int_[c] = true;
    }
    return {};
  }

  [[nodiscard]] std::expected<MpsModel, std::string> finish()
  {
    if (!m_have_obj_) {
      return Unexpected {"no objective (N) row"};
    }
    finish_rows();
    for (std::size_t c = 0; c < m_is_int_.size(); ++c) {
      if (m_is_int_[c]) {
        m_model_.int_cols.push_back(static_cast<std::int32_t>(c));
      }
    }
    return finish_matrix();
  }

  void finish_rows()
  {
    const auto nrows = m_row_types_.size();
    m_model_.row_lb.assign(nrows, -DblMax);
    m_model_.row_ub.assign(nrows, DblMax);
    for (std::size_t r = 0; r < nrows; ++r) {
      const double rhs = m_rhs_[r];
      auto& lo = m_model_.row_lb[r];
      auto& up = m_model_.row_ub[r];
      switch (m_row_types_[r]) {
        case MpsRowType::equal:
          lo = rhs;
          up = rhs;
          break;
        case MpsRowType::less:
          up = rhs;
          break;
        case MpsRowType::greater:
          lo = rhs;
          break;
      }
      if (!m_range_[r].has_value()) {
        continue;
      }
      const double range = m_range_[r].value_or(0.0);
      const double width = std::abs(range);
      switch (m_row_types_[r]) {
        case MpsRowType::equal:
          if (range >= 0.0) {
            up = rhs + width;
          } else {
            lo = rhs - width;
          }
          break;
        case MpsRowType::less:
          lo = rhs - width;
          break;
        case MpsRowType::greater:
          up = rhs + width;
          break;
      }
    }
  }

  [[nodiscard]] std::expected<MpsModel, std::string> finish_matrix()
  {
    const auto ncols = m_model_.col_names.size();
    std::ranges::stable_sort(
        m_triplets_,
        [](const MpsTriplet& a, const MpsTriplet& b)
        { return std::pair {a.col, a.row} < std::pair {b.col, b.row}; });
    m_model_.matbeg.assign(ncols + 1, 0);
    m_model_.matind.reserve(m_triplets_.size());
    m_model_.matval.reserve(m_triplets_.size());
    for (std::size_t k = 0; k < m_triplets_.size(); ++k) {
      const auto& t = m_triplets_[k];
      if (k > 0 && m_triplets_[k - 1].col == t.col
          && m_triplets_[k - 1].row == t.row)
      {
        return Unexpected {
            std::format("duplicate entry for column '{}', row '{}'",
                        m_model_.col_names[static_cast<std::size_t>(t.col)],
                        m_model_.row_names[static_cast<std::size_t>(t.row)])};
      }
      ++m_model_.matbeg[static_cast<std::size_t>(t.col) + 1];
      m_model_.matind.push_back(t.row);
      m_model_.matval.push_back(t.value);
    }
    std::partial_sum(m_model_.matbeg.begin(),
                     m_model_.matbeg.end(),
                     m_model_.matbeg.begin());
    return std::move(m_model_);
  }

  MpsModel m_model_ {};
  MpsSection m_section_ {MpsSection::none};
  std::size_t m_line_no_ {0};
  bool m_seen_rows_ {false};
  bool m_have_obj_ {false};
  bool m_in_int_ {false};
  std::string m_obj_name_ {};
  std::unordered_map<std::string, std::int32_t> m_rows_ {};
  std::unordered_map<std::string, std::int32_t> m_cols_ {};
  std::vector<MpsRowType> m_row_types_ {};
  std::vector<double> m_rhs_ {};
  std::vector<std::optional<double>> m_range_ {};
  std::vector<bool> m_lb_set_ {};
  std::vector<bool> m_is_int_ {};
  std::vector<MpsTriplet> m_triplets_ {};
};

[[nodiscard]] double mps_to_solver_inf(double value, double infinity) noexcept
{
  if (value >= DblMax) {
    return infinity;
  }
  if (value <= -DblMax) {
    return -infinity;
  }
  return value;
}

}  // namespace

std::expected<std::string, std::string> read_mps_text(
    const std::filesystem::path& path)
{
  // Under --sandbox-root the model file must lie inside the sandbox like
  // every other case file (#1214 H9).
  if (auto ok = sandbox_check(path, SandboxAccess::read); !ok) {
    return Unexpected {ok.error()};
  }
  const auto ext = path.extension().string();
  if (ext == ".gz") {
    return mps_read_file(path, fio::FileCodec::gzip);
  }
  if (ext == ".zst") {
    return mps_read_file(path, fio::FileCodec::zstd);
  }
  if (ext == ".xz" || ext == ".bz2") {
    return Unexpected {std::format(
        "'{}': {} is not supported; decompress it or recompress with zstd "
        "(.mps.zst) or gzip (.mps.gz)",
        path.string(),
        ext)};
  }
  return mps_read_file(path, fio::FileCodec::none);
}

std::expected<MpsModel, std::string> parse_mps(std::string_view text)
{
  MpsParser parser;
  return parser.parse(text);
}

std::expected<MpsModel, std::string> read_mps(const std::filesystem::path& path)
{
  auto text = read_mps_text(path);
  if (!text) {
    return Unexpected {text.error()};
  }
  auto model = parse_mps(*text);
  if (!model) {
    return Unexpected {std::format("{}: {}", path.string(), model.error())};
  }
  return model;
}

FlatLinearProblem mps_to_flat(const MpsModel& model, double infinity)
{
  const double sign = model.maximize ? -1.0 : 1.0;
  const auto to_inf = [infinity](const std::vector<double>& v)
  {
    std::vector<double> out;
    out.reserve(v.size());
    for (const double x : v) {
      out.push_back(mps_to_solver_inf(x, infinity));
    }
    return out;
  };
  FlatLinearProblem flat;
  flat.ncols = model.ncols();
  flat.nrows = model.nrows();
  flat.matbeg = model.matbeg;
  flat.matind = model.matind;
  flat.matval = model.matval;
  flat.collb = to_inf(model.col_lb);
  flat.colub = to_inf(model.col_ub);
  flat.objval.reserve(model.obj.size());
  for (const double c : model.obj) {
    flat.objval.push_back(sign * c);
  }
  flat.rowlb = to_inf(model.row_lb);
  flat.rowub = to_inf(model.row_ub);
  flat.colint = model.int_cols;
  flat.col_scales.assign(model.col_names.size(), 1.0);
  flat.colnm = model.col_names;
  flat.rownm = model.row_names;
  flat.obj_constant_raw = sign * model.obj_constant;
  flat.name = model.name;
  return flat;
}

std::expected<MpsSolveResult, std::string> solve_mps(
    const MpsModel& model,
    std::string_view solver,
    const SolverOptions& options)
{
  try {
    LinearInterface li {solver};
    li.load_flat(mps_to_flat(model, li.infinity()));
    MpsSolveResult result;
    result.solver = li.solver_id();
    const auto t0 = std::chrono::steady_clock::now();
    const auto solved = li.initial_solve(options);
    result.solve_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
            .count();
    // A non-optimal end (infeasible, unbounded, limit) is a SolverError
    // with the status classified below; anything else is a real error.
    if (!solved && solved.error().code != ErrorCode::SolverError) {
      return Unexpected {std::format(
          "{} solve error: {}", result.solver, solved.error().message)};
    }
    result.raw_status = li.get_status();
    const bool optimal = li.is_optimal();
    const bool incumbent = !optimal && li.has_mip_incumbent();
    result.objective = mps_reported_objective(
        optimal,
        incumbent,
        (optimal || incumbent) ? li.get_obj_value() : 0.0,
        model.maximize);
    if (optimal) {
      result.status = "optimal";
    } else if (li.is_prim_infeasible()) {
      result.status = "infeasible";
    } else if (li.is_dual_infeasible()) {
      result.status = "unbounded";
    } else {
      result.status = "not_optimal";
    }
    return result;
  } catch (const std::exception& e) {
    return Unexpected {e.what()};
  }
}

}  // namespace gtopt
