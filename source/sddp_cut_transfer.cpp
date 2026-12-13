/**
 * @file      sddp_cut_transfer.cpp
 * @brief     Cut fingerprints, state maps and the coefficient transform
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <optional>
#include <ranges>
#include <unordered_map>

#include <gtopt/csv_table_writer.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/sddp_cut_transfer.hpp>
#include <gtopt/sddp_types.hpp>

namespace gtopt
{

namespace
{

/// Trim ASCII blanks (and a trailing CR) from both ends.
[[nodiscard]] auto cut_transfer_trim(std::string_view s) -> std::string_view
{
  const auto first = s.find_first_not_of(" \t\r");
  if (first == std::string_view::npos) {
    return {};
  }
  const auto last = s.find_last_not_of(" \t\r");
  return s.substr(first, last - first + 1);
}

/// Split @p s on @p sep (empty fields kept).
[[nodiscard]] auto split(std::string_view s, char sep)
    -> std::vector<std::string_view>
{
  std::vector<std::string_view> out;
  for (const auto part : std::views::split(s, sep)) {
    out.emplace_back(part.begin(), part.end());
  }
  return out;
}

template<typename T>
[[nodiscard]] auto parse_number(std::string_view s) -> std::optional<T>
{
  s = cut_transfer_trim(s);
  T value {};
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
  if (ec != std::errc {} || ptr != s.data() + s.size()) {
    return std::nullopt;
  }
  return value;
}

/// Names go into a tab/newline-separated block: neutralise both.
[[nodiscard]] auto sanitize(std::string_view s) -> std::string
{
  std::string out {s};
  std::ranges::replace(out, '\t', ' ');
  std::ranges::replace(out, '\n', ' ');
  return out;
}

[[nodiscard]] auto join_uids(const std::vector<Uid>& uids) -> std::string
{
  std::string out;
  for (const auto uid : uids) {
    if (!out.empty()) {
      out += ',';
    }
    out += std::to_string(uid);
  }
  return out;
}

[[nodiscard]] auto parse_uids(std::string_view s)
    -> std::optional<std::vector<Uid>>
{
  std::vector<Uid> out;
  if (cut_transfer_trim(s).empty()) {
    return out;
  }
  for (const auto part : split(s, ',')) {
    const auto v = parse_number<Uid>(part);
    if (!v) {
      return std::nullopt;
    }
    out.push_back(*v);
  }
  return out;
}

}  // namespace

auto StateKey::label() const -> std::string
{
  return std::format("{}:{}:{}", cls, var, uid);
}

// ─── StateMap ──────────────────────────────────────────────────────────────

void StateMap::add(StateKey from, StateKey to, double coeff)
{
  m_rows_[std::move(from)].push_back({
      .to = std::move(to),
      .coeff = coeff,
  });
}

auto StateMap::find(const StateKey& from) const -> std::vector<StateMapTerm>
{
  if (const auto it = m_rows_.find(from); it != m_rows_.end()) {
    return it->second;
  }
  const auto wild = StateKey {
      .cls = from.cls,
      .var = std::string {any_var},
      .uid = from.uid,
  };
  const auto it = m_rows_.find(wild);
  if (it == m_rows_.end()) {
    return {};
  }
  auto terms = it->second;
  for (auto& term : terms) {
    if (term.to.var == any_var) {
      term.to.var = from.var;
    }
  }
  return terms;
}

namespace
{

/// The state-map columns, in the documented order.
constexpr std::array<std::string_view, 7> state_map_columns {
    "from_class",
    "from_var",
    "from_uid",
    "to_class",
    "to_var",
    "to_uid",
    "coeff",
};

/// Blank out `#` comment lines (first non-blank character `#`) so the
/// CSV text handed to Arrow holds only the header and the data rows.
/// The line is kept (empty) so the file keeps its line structure; Arrow
/// skips empty lines.  This is comment removal, not CSV parsing: quotes,
/// delimiters and line ends stay with `arrow::csv`.
[[nodiscard]] auto strip_comment_lines(std::string_view text) -> std::string
{
  std::string out;
  out.reserve(text.size());
  for (const auto raw : std::views::split(text, '\n')) {
    const std::string_view line {raw.begin(), raw.end()};
    if (!cut_transfer_trim(line).starts_with('#')) {
      out += line;
    }
    out += '\n';
  }
  return out;
}

}  // namespace

auto parse_state_map_csv(std::string_view text, std::string_view origin)
    -> std::expected<StateMap, Error>
{
  const auto fail = [&](std::string_view why)
  {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message = std::format("state map {}: {}", origin, why),
    });
  };
  const auto body = strip_comment_lines(text);
  if (cut_transfer_trim(body).find_first_not_of('\n') == std::string_view::npos)
  {
    return fail("missing header line (from_class,...)");
  }
  // The CSV structure (quotes, delimiters, line ends, field counts) is
  // Arrow's: a row with a field count other than the header's is an error.
  auto csv = read_csv_strings(body);
  if (!csv) {
    return fail(csv.error());
  }
  std::array<std::size_t, state_map_columns.size()> col {};
  for (std::size_t i = 0; i < state_map_columns.size(); ++i) {
    std::optional<std::size_t> found;
    for (std::size_t c = 0; c < csv->header.size(); ++c) {
      if (cut_transfer_trim(csv->header[c]) == state_map_columns[i]) {
        found = c;
        break;
      }
    }
    if (!found) {
      return fail(std::format(
          "missing header line (from_class,...): no column '{}' in the "
          "header; expected "
          "from_class,from_var,from_uid,to_class,to_var,to_uid,coeff",
          state_map_columns[i]));
    }
    col[i] = *found;
  }

  StateMap map;
  for (std::size_t r = 0; r < csv->rows.size(); ++r) {
    const auto& cells = csv->rows[r];
    const auto cell = [&](std::size_t i)
    { return cut_transfer_trim(cells[col[i]]); };
    const auto row_fail = [&](std::string_view why)
    { return fail(std::format("data row {}: {}", r + 1, why)); };
    const auto from_uid = parse_number<Uid>(cell(2));
    const auto to_uid = parse_number<Uid>(cell(5));
    const auto coeff = parse_number<double>(cell(6));
    if (!from_uid || !to_uid || !coeff) {
      return row_fail(std::format(
          "uid / coeff is not a number (from_uid '{}', to_uid '{}', "
          "coeff '{}')",
          cell(2),
          cell(5),
          cell(6)));
    }
    const auto from_var = cell(1);
    const auto to_var = cell(4);
    if ((from_var == StateMap::any_var) != (to_var == StateMap::any_var)) {
      return row_fail("a '*' var must appear on both sides of the row");
    }
    if (cell(0).empty() || cell(3).empty() || from_var.empty()
        || to_var.empty())
    {
      return row_fail("empty class / var");
    }
    map.add(
        StateKey {
            .cls = std::string {cell(0)},
            .var = std::string {from_var},
            .uid = *from_uid,
        },
        StateKey {
            .cls = std::string {cell(3)},
            .var = std::string {to_var},
            .uid = *to_uid,
        },
        *coeff);
  }
  return map;
}

auto load_state_map_csv(const std::string& path)
    -> std::expected<StateMap, Error>
{
  if (auto ok = sandbox_check(path, SandboxAccess::read); !ok) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format("state map file '{}': {}", path, ok.error()),
    });
  }
  // `.csv.gz` / `.csv.zst` are decompressed; `x.csv` named but only
  // `x.csv.zst` present reads the latter (resolve_csv_file).
  auto text = read_csv_file_text(path);
  if (!text) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format(
            "cannot open state map file '{}': {}", path, text.error()),
    });
  }
  return parse_state_map_csv(*text, path);
}

// ─── CutFingerprint ────────────────────────────────────────────────────────
//
// Text block, one record per line, tab-separated:
//   cut_space\t<space>
//   scale_objective\t<g>
//   sharing\t<mode>
//   scenes\t<uid,uid,...>
//   phases\t<uid,uid,...>
//   name\t<class>\t<uid>\t<element name>

auto CutFingerprint::encode() const -> std::string
{
  std::string out;
  out += std::format("cut_space\t{}\n", sanitize(cut_space));
  out += std::format("scale_objective\t{:.17g}\n", scale_objective);
  out += std::format("sharing\t{}\n", sanitize(sharing_mode));
  out += std::format("scenes\t{}\n", join_uids(scene_uids));
  out += std::format("phases\t{}\n", join_uids(phase_uids));
  for (const auto& [key, name] : names) {
    out += std::format(
        "name\t{}\t{}\t{}\n", sanitize(key.first), key.second, sanitize(name));
  }
  return out;
}

auto CutFingerprint::decode(std::string_view text)
    -> std::expected<CutFingerprint, std::string>
{
  CutFingerprint fp;
  fp.cut_space.clear();
  for (const auto raw : std::views::split(text, '\n')) {
    const std::string_view line {raw.begin(), raw.end()};
    if (cut_transfer_trim(line).empty()) {
      continue;
    }
    const auto fields = split(line, '\t');
    const auto tag = fields.front();
    if (tag == "name") {
      if (fields.size() != 4) {
        return std::unexpected(std::format("bad name record '{}'", line));
      }
      const auto uid = parse_number<Uid>(fields[2]);
      if (!uid) {
        return std::unexpected(std::format("bad uid in '{}'", line));
      }
      fp.names.insert_or_assign({std::string {fields[1]}, *uid},
                                std::string {fields[3]});
      continue;
    }
    if (fields.size() != 2) {
      return std::unexpected(std::format("bad record '{}'", line));
    }
    const auto value = fields[1];
    if (tag == "cut_space") {
      fp.cut_space = value;
    } else if (tag == "scale_objective") {
      const auto v = parse_number<double>(value);
      if (!v) {
        return std::unexpected(std::format("bad scale_objective '{}'", value));
      }
      fp.scale_objective = *v;
    } else if (tag == "sharing") {
      fp.sharing_mode = value;
    } else if (tag == "scenes" || tag == "phases") {
      auto uids = parse_uids(value);
      if (!uids) {
        return std::unexpected(std::format("bad uid list '{}'", line));
      }
      (tag == "scenes" ? fp.scene_uids : fp.phase_uids) = std::move(*uids);
    }
    // Unknown tags are ignored (forward compatibility).
  }
  return fp;
}

auto CutFingerprint::name_of(std::string_view cls, Uid uid) const
    -> std::string_view
{
  const auto it = names.find({std::string {cls}, uid});
  return it == names.end() ? std::string_view {}
                           : std::string_view {it->second};
}

// ─── transform ─────────────────────────────────────────────────────────────

auto transform_cut_coefficients(
    std::span<const std::pair<StateKey, double>> coeffs,
    const CutFingerprint* fingerprint,
    const CutLoadOptions& opts,
    const CutKeyResolver& resolver) -> TransformedCut
{
  TransformedCut out;
  // Position of each column in `out.cols` (first-seen order kept, so the
  // cut row is the same as before): O(1) per coefficient instead of a
  // linear search of the row built so far.
  std::unordered_map<int, std::size_t> slot_of;
  slot_of.reserve(coeffs.size());
  const auto push = [&out, &slot_of](int col, double value)
  {
    const auto [it, inserted] = slot_of.try_emplace(col, out.cols.size());
    if (inserted) {
      out.cols.emplace_back(col, value);
    } else {
      out.cols[it->second].second += value;
    }
  };
  const auto find_col = [&](const StateKey& key) -> std::optional<int>
  { return resolver.find_col ? resolver.find_col(key) : std::nullopt; };

  for (const auto& [key, value] : coeffs) {
    if (value == 0.0) {
      continue;
    }
    ++out.total;

    // Multicut α: re-route by scene uid (the column uid is the scene
    // INDEX offset of the writer, which a reordered scene array breaks).
    if (key.cls == sddp_alpha_class_name && key.var == sddp_alpha_col_name
        && resolver.remap_alpha)
    {
      const auto uid = resolver.remap_alpha(key.uid);
      const auto col = uid ? find_col(StateKey {
                                 .cls = key.cls,
                                 .var = key.var,
                                 .uid = *uid,
                             })
                           : std::nullopt;
      if (col) {
        push(*col, value);
        ++out.identity;
        if (*uid != key.uid) {
          ++out.alpha_remapped;
        }
      } else {
        ++out.unmapped;
        out.unmapped_keys.push_back(key.label());
      }
      continue;
    }

    const auto file_name = fingerprint != nullptr
        ? fingerprint->name_of(key.cls, key.uid)
        : std::string_view {};

    // 1. by uid, checking the element name when the file recorded one.
    bool try_name = opts.key_match == CutKeyMatchMode::uid_or_name;
    if (const auto col = find_col(key)) {
      const auto cur_name = (!file_name.empty() && resolver.name_of)
          ? resolver.name_of(key.cls, key.uid)
          : std::string {};
      if (file_name.empty() || cur_name.empty() || cur_name == file_name) {
        push(*col, value);
        ++out.identity;
        continue;
      }
      ++out.mismatched;
      out.mismatch_keys.push_back(
          std::format("{} (cut written on '{}', this LP has '{}')",
                      key.label(),
                      file_name,
                      cur_name));
      if (opts.key_mismatch == CutKeyMismatchMode::error) {
        continue;  // the caller fails the load
      }
      try_name = true;  // warn: re-resolve by the recorded name
    }

    // 2. by element name (renumbered element).
    if (try_name && !file_name.empty() && resolver.uid_of) {
      if (const auto uid = resolver.uid_of(key.cls, file_name)) {
        if (const auto col = find_col(StateKey {
                .cls = key.cls,
                .var = key.var,
                .uid = *uid,
            }))
        {
          push(*col, value);
          ++out.by_name;
          continue;
        }
      }
    }

    // 3. through the transition's state map: x_prev = Σ M · x_next, so
    //    b · x_prev = Σ (M · b) · x_next.  All terms must resolve.
    if (opts.state_map != nullptr) {
      const auto terms = opts.state_map->find(key);
      if (!terms.empty()) {
        std::vector<std::pair<int, double>> resolved;
        resolved.reserve(terms.size());
        for (const auto& term : terms) {
          const auto col = find_col(term.to);
          if (!col) {
            resolved.clear();
            break;
          }
          resolved.emplace_back(*col, term.coeff * value);
        }
        if (!resolved.empty()) {
          for (const auto& [col, v] : resolved) {
            push(col, v);
          }
          ++out.mapped;
          continue;
        }
      }
    }

    ++out.unmapped;
    out.unmapped_keys.push_back(key.label());
  }
  return out;
}

}  // namespace gtopt
