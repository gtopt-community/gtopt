/**
 * @file      case_file_filter.cpp
 * @brief     Leave the elements of some case files out of a System
 * @date      2026-12-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <exception>
#include <expected>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <gtopt/case_file_filter.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json_canonical.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/system_arrays.hpp>

namespace gtopt
{

namespace
{

/// `[...]` class of a glob at @p i (pointing at `[`) against @p c.
/// Returns nullopt for an unterminated class (then `[` is a literal);
/// otherwise moves @p i past the closing `]`.
[[nodiscard]] std::optional<bool> case_file_glob_class(std::string_view p,
                                                       std::size_t& i,
                                                       char c) noexcept
{
  std::size_t j = i + 1;
  bool negate = false;
  if (j < p.size() && (p[j] == '!' || p[j] == '^')) {
    negate = true;
    ++j;
  }
  bool found = false;
  bool first = true;
  while (j < p.size() && (first || p[j] != ']')) {
    first = false;
    const char lo = p[j];
    if (j + 2 < p.size() && p[j + 1] == '-' && p[j + 2] != ']') {
      const char hi = p[j + 2];
      if (lo <= c && c <= hi) {
        found = true;
      }
      j += 3;
    } else {
      if (lo == c) {
        found = true;
      }
      ++j;
    }
  }
  if (j >= p.size()) {
    return std::nullopt;
  }
  i = j + 1;
  return found != negate;
}

/// One element the filter left out.
struct CaseFileDropped
{
  std::string array {};
  Uid uid {unknown_uid};
  std::string name {};
  std::string file {};
};

[[nodiscard]] constexpr bool case_file_ident_start(char c) noexcept
{
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

[[nodiscard]] constexpr bool case_file_ident_char(char c) noexcept
{
  return case_file_ident_start(c) || (c >= '0' && c <= '9');
}

[[nodiscard]] constexpr bool case_file_space(char c) noexcept
{
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/// Walk a user-constraint expression: @p on_quoted gets every quoted
/// string ('...' or "..."), @p on_ident every bare identifier that is not
/// an attribute (`.x`) nor a call (`x(`).
template<typename Quoted, typename Ident>
void case_file_scan_expression(std::string_view expr,
                               const Quoted& on_quoted,
                               const Ident& on_ident)
{
  std::size_t i = 0;
  while (i < expr.size()) {
    const char c = expr[i];
    if (c == '\'' || c == '"') {
      const auto end = expr.find(c, i + 1);
      const auto stop = end == std::string_view::npos ? expr.size() : end;
      on_quoted(expr.substr(i + 1, stop - i - 1));
      i = stop == expr.size() ? stop : stop + 1;
      continue;
    }
    if (c >= '0' && c <= '9') {
      // a number (1e3, 2.5): never a name
      while (i < expr.size()
             && (case_file_ident_char(expr[i]) || expr[i] == '.'))
      {
        ++i;
      }
      continue;
    }
    if (case_file_ident_start(c)) {
      std::size_t j = i + 1;
      while (j < expr.size() && case_file_ident_char(expr[j])) {
        ++j;
      }
      std::size_t k = i;
      while (k > 0 && case_file_space(expr[k - 1])) {
        --k;
      }
      const bool attribute = k > 0 && expr[k - 1] == '.';
      std::size_t n = j;
      while (n < expr.size() && case_file_space(expr[n])) {
        ++n;
      }
      const bool call = n < expr.size() && expr[n] == '(';
      if (!attribute && !call) {
        on_ident(expr.substr(i, j - i));
      }
      i = j;
      continue;
    }
    ++i;
  }
}

/// The arrays whose elements a bare expression identifier can name.
[[nodiscard]] bool case_file_named_data_array(std::string_view array) noexcept
{
  return array == "user_param_array" || array == "user_set_array"
      || array == "user_table_array";
}

}  // namespace

bool case_file_pattern_matches(std::string_view p, std::string_view s) noexcept
{
  constexpr auto npos = std::string_view::npos;
  std::size_t pi = 0;
  std::size_t si = 0;
  std::size_t star_p = npos;
  std::size_t star_s = 0;
  while (si < s.size()) {
    if (pi < p.size()) {
      const char pc = p[pi];
      if (pc == '*') {
        star_p = pi++;
        star_s = si;
        continue;
      }
      if (pc == '?') {
        ++pi;
        ++si;
        continue;
      }
      if (pc == '[') {
        std::size_t next = pi;
        if (const auto m = case_file_glob_class(p, next, s[si]); m.has_value())
        {
          if (*m) {
            pi = next;
            ++si;
            continue;
          }
        } else if (pc == s[si]) {
          ++pi;
          ++si;
          continue;
        }
      } else if (pc == s[si]) {
        ++pi;
        ++si;
        continue;
      }
    }
    if (star_p != npos) {
      pi = star_p + 1;
      si = ++star_s;
      continue;
    }
    return false;
  }
  while (pi < p.size() && p[pi] == '*') {
    ++pi;
  }
  return pi == p.size();
}

std::expected<CaseFileFilterReport, std::string> apply_case_file_filter(
    System& sys,
    std::span<const Name> exclude_files,
    std::span<const Name> only_files)
{
  CaseFileFilterReport report;
  if (exclude_files.empty() && only_files.empty()) {
    return report;
  }
  if (!exclude_files.empty() && !only_files.empty()) {
    return std::unexpected(std::string {
        "exclude_files and only_files are both set: give one of them"});
  }
  const bool exclude = !exclude_files.empty();
  const auto patterns = exclude ? exclude_files : only_files;
  const auto& origins = sys.element_origins;
  const auto case_files = origins.files();

  // Every entry must name a case file: a typo would keep everything.
  const auto join = [](const auto& range)
  {
    std::string out;
    for (const auto& x : range) {
      if (!out.empty()) {
        out += ", ";
      }
      out += x;
    }
    return out;
  };
  for (const auto& pat : patterns) {
    const bool any =
        std::ranges::any_of(case_files,
                            [&](const std::string& f)
                            { return case_file_pattern_matches(pat, f); });
    if (!any) {
      return std::unexpected(std::format(
          "{} entry '{}' matches no case file (the case files are: {})",
          exclude ? "exclude_files" : "only_files",
          pat,
          case_files.empty() ? std::string {"none recorded"}
                             : join(case_files)));
    }
  }

  const auto listed = [&](const std::string& f)
  {
    return std::ranges::any_of(patterns,
                               [&](const Name& pat)
                               { return case_file_pattern_matches(pat, f); });
  };
  // A file is selected out when (exclude) it is listed, or (only) it is not.
  for (const auto& f : case_files) {
    if (listed(f) == exclude) {
      report.files.push_back(f);
    }
  }

  std::vector<CaseFileDropped> dropped;
  for_each_system_array(
      sys,
      [&](std::string_view key, auto& array)
      {
        std::erase_if(array,
                      [&](const auto& element)
                      {
                        const auto [uid, name] = element_identity(element);
                        const auto* files = origins.files_of(key, uid, name);
                        if (files == nullptr || files->empty()) {
                          return false;  // synthesised: always kept
                        }
                        const bool drop = exclude
                            ? std::ranges::all_of(*files, listed)
                            : std::ranges::none_of(*files, listed);
                        if (drop) {
                          dropped.push_back(CaseFileDropped {
                              .array = std::string {key},
                              .uid = uid,
                              .name = std::string {name},
                              .file = files->front(),
                          });
                        }
                        return drop;
                      });
      });

  for (const auto& d : dropped) {
    ++report.dropped[d.file][d.array];
  }
  report.total = dropped.size();
  if (dropped.empty()) {
    return report;
  }

  // ── Dangling references ──
  // Only a name that no kept element carries can be dangling.
  std::set<std::string, std::less<>> kept_names;
  for_each_system_array(sys,
                        [&](std::string_view /*key*/, const auto& array)
                        {
                          for (const auto& element : array) {
                            const auto name = element_identity(element).second;
                            if (!name.empty()) {
                              kept_names.emplace(name);
                            }
                          }
                        });
  std::map<std::string, const CaseFileDropped*, std::less<>> dropped_by_name;
  for (const auto& d : dropped) {
    if (!d.name.empty() && !kept_names.contains(d.name)) {
      dropped_by_name.try_emplace(d.name, &d);
    }
  }
  if (dropped_by_name.empty()) {
    return report;
  }

  std::set<std::string> problems;
  const auto file_of = [&](std::string_view array, Uid uid, std::string_view n)
  {
    const auto* files = origins.files_of(array, uid, n);
    return files == nullptr || files->empty() ? std::string {"no case file"}
                                              : files->front();
  };
  const auto flag = [&](std::string_view array,
                        Uid uid,
                        std::string_view name,
                        std::string_view via,
                        const CaseFileDropped& target)
  {
    problems.insert(std::format(
        "{} '{}' (kept, from {}) references '{}' via '{}': {} '{}' is only "
        "defined by the left-out file {}",
        array,
        name.empty() ? std::format("uid {}", uid) : std::string {name},
        file_of(array, uid, name),
        target.name,
        via,
        target.array,
        target.name,
        target.file));
  };
  const auto find_dropped =
      [&](std::string_view value) -> const CaseFileDropped*
  {
    const auto it = dropped_by_name.find(value);
    return it == dropped_by_name.end() ? nullptr : it->second;
  };
  const auto check_expression = [&](std::string_view array,
                                    Uid uid,
                                    std::string_view name,
                                    std::string_view expr)
  {
    case_file_scan_expression(
        expr,
        [&](std::string_view quoted)
        {
          if (const auto* d = find_dropped(quoted)) {
            flag(array, uid, name, "expression", *d);
          }
        },
        [&](std::string_view ident)
        {
          if (const auto* d = find_dropped(ident);
              d != nullptr && case_file_named_data_array(d->array))
          {
            flag(array, uid, name, "expression", *d);
          }
        });
  };

  // User constraints: their expressions.
  for (const auto& uc : sys.user_constraint_array) {
    check_expression("user_constraint_array", uc.uid, uc.name, uc.expression);
  }

  // Every other element: its string members, through the JSON image of
  // the kept system (one walk covers every class and nested member).
  std::string text;
  {
    Planning probe;
    probe.system = std::move(sys);
    try {
      text = planning_to_json_string(probe);
    } catch (const std::exception& ex) {
      SPDLOG_WARN(
          "case file filter: the kept system could not be serialised for "
          "the reference check of its JSON elements ({}); only the user "
          "constraints were checked",
          ex.what());
    }
    sys = std::move(probe.system);
  }
  if (!text.empty()) {
    auto doc = jcs::parse(text);
    const auto* system_node = doc ? doc->find("system") : nullptr;
    if (system_node != nullptr && system_node->is_object()) {
      for (const auto& member : system_node->members) {
        const auto& array_key = member.first;
        if (!array_key.ends_with("_array") || !member.second.is_array()
            || array_key == "user_constraint_array")
        {
          continue;
        }
        for (const auto& el : member.second.items) {
          if (!el.is_object()) {
            continue;
          }
          std::string el_name;
          if (const auto* n = el.find("name"); n != nullptr && n->is_string()) {
            el_name = n->text;
          }
          Uid el_uid {unknown_uid};
          if (const auto* u = el.find("uid");
              u != nullptr && u->kind == jcs::JsonNode::Kind::number)
          {
            Uid v {};
            const char* const first = u->text.data();
            const char* const last = first + u->text.size();
            if (const auto [ptr, ec] = std::from_chars(first, last, v);
                ec == std::errc {} && ptr == last)
            {
              el_uid = v;
            }
          }
          const auto walk = [&](this const auto& self,
                                const jcs::JsonNode& node,
                                std::string_view key) -> void
          {
            if (node.is_string()) {
              if (key == "name" || key == "description") {
                return;
              }
              if (key == "expression") {
                check_expression(array_key, el_uid, el_name, node.text);
                return;
              }
              if (const auto* d = find_dropped(node.text)) {
                flag(array_key, el_uid, el_name, key, *d);
              }
              return;
            }
            if (node.is_array()) {
              for (const auto& item : node.items) {
                self(item, key);
              }
              return;
            }
            if (node.is_object()) {
              for (const auto& m : node.members) {
                self(m.second, m.first);
              }
            }
          };
          for (const auto& m : el.members) {
            walk(m.second, m.first);
          }
        }
      }
    }
  }

  if (problems.empty()) {
    return report;
  }
  constexpr std::size_t max_listed = 50;
  std::string msg = std::format(
      "{} kept element reference(s) to elements of the left-out file(s) "
      "{}:",
      problems.size(),
      join(report.files));
  std::size_t listed_count = 0;
  for (const auto& p : problems) {
    if (listed_count++ == max_listed) {
      msg += std::format("\n  ... and {} more", problems.size() - max_listed);
      break;
    }
    msg += "\n  ";
    msg += p;
  }
  msg +=
      "\nLeave the referencing file out too, or move the referencing "
      "element into the left-out file (a model's fragment must be "
      "self-contained)";
  return std::unexpected(std::move(msg));
}

std::vector<std::string> format_case_file_filter_report(
    const CaseFileFilterReport& report)
{
  std::vector<std::string> lines;
  lines.reserve(report.files.size());
  for (const auto& file : report.files) {
    const auto it = report.dropped.find(file);
    if (it == report.dropped.end()) {
      lines.push_back(std::format("{}: no element left out", file));
      continue;
    }
    std::string line = std::format("{}:", file);
    bool first = true;
    for (const auto& [array, count] : it->second) {
      line += std::format("{} {} {}", first ? "" : ",", count, array);
      first = false;
    }
    lines.push_back(std::move(line));
  }
  return lines;
}

}  // namespace gtopt
