/**
 * @file      json_canonical.cpp
 * @brief     RFC 8785 (JCS) writer and schema-less JSON tree
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The string / number helpers moved here from attestation.cpp (same
 * code, same bytes: the certification vectors pin them); the tree and
 * its writer are shared by the attestations and merge_by_uid.
 */

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <format>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/json_canonical.hpp>
#include <gtopt/number_text.hpp>

namespace gtopt::jcs
{

namespace
{

constexpr int max_depth = 256;

/// Unescaped member name (the parser hands out the raw, escaped text).
[[nodiscard]] std::string member_name(std::string_view raw)
{
  if (!raw.contains('\\')) {
    return std::string {raw};
  }
  // Re-parse `"<raw>"` as a JSON string to unescape it.
  const std::string quoted = "\"" + std::string {raw} + "\"";
  const JsonValue v {daw::string_view {quoted.data(), quoted.size()}};
  return v.as<std::string>();
}

[[nodiscard]] bool integer_literal(std::string_view raw) noexcept
{
  return !raw.empty() && raw.find_first_of(".eE") == std::string_view::npos;
}

/// Every member name of @p members is ASCII: its bytes then compare and
/// sort as its UTF-16 code units do.
[[nodiscard]] bool ascii_names(const std::vector<JsonMember>& members) noexcept
{
  return std::ranges::all_of(
      members,
      [](const JsonMember& m)
      {
        return std::ranges::all_of(
            m.first,
            [](char c) { return static_cast<unsigned char>(c) < 0x80U; });
      });
}

/// The members of an object sorted by name (UTF-16 code units, RFC 8785).
[[nodiscard]] std::vector<const JsonMember*> sorted_members(
    const std::vector<JsonMember>& members)
{
  std::vector<const JsonMember*> out;
  out.reserve(members.size());
  if (ascii_names(members)) {
    for (const auto& m : members) {
      out.push_back(&m);
    }
    std::ranges::sort(out, {}, [](const auto* m) -> auto& { return m->first; });
    return out;
  }
  std::vector<std::pair<std::u16string, const JsonMember*>> keyed;
  keyed.reserve(members.size());
  for (const auto& m : members) {
    keyed.emplace_back(to_utf16(m.first), &m);
  }
  std::ranges::sort(keyed, {}, [](const auto& k) -> auto& { return k.first; });
  for (const auto& k : keyed) {
    out.push_back(k.second);
  }
  return out;
}

/// Throws when two members of an object have one name.
void refuse_duplicates(const std::vector<JsonMember>& members)
{
  // the elements of a case: a few names, compared in place
  constexpr std::size_t few = 24;
  if (members.size() <= few && ascii_names(members)) {
    bool unique = true;
    for (auto it = members.begin(); unique && it != members.end(); ++it) {
      unique = !std::ranges::contains(
          members.begin(), it, it->first, &JsonMember::first);
    }
    if (unique) {
      return;
    }
  }
  // the first duplicate in name order
  const auto sorted = sorted_members(members);
  const auto dup = std::ranges::adjacent_find(
      sorted,
      [](const auto* a, const auto* b)
      {
        return a->first == b->first || to_utf16(a->first) == to_utf16(b->first);
      });
  if (dup != sorted.end()) {
    throw std::runtime_error(
        std::format("duplicate member '{}'", (*std::next(dup))->first));
  }
}

// NOLINTNEXTLINE(misc-no-recursion)
[[nodiscard]] JsonNode to_node(const JsonValue& v,
                               int depth,
                               const ParseOptions& options)
{
  if (depth > max_depth) {
    throw std::runtime_error("JSON nested too deeply");
  }
  JsonNode node;
  if (v.is_class()) {
    node.kind = JsonNode::Kind::object;
    node.members.reserve(8);  // the size of a usual case element
    for (const auto& jp : v) {
      if (!jp.name) {
        continue;
      }
      auto name =
          member_name(std::string_view {jp.name->data(), jp.name->size()});
      node.members.emplace_back(std::move(name),
                                to_node(jp.value, depth + 1, options));
    }
    // Duplicates over ALL members (exclusions never change validity).
    refuse_duplicates(node.members);
  } else if (v.is_array()) {
    node.kind = JsonNode::Kind::array;
    for (const auto& jp : v) {
      node.items.push_back(to_node(jp.value, depth + 1, options));
    }
  } else if (v.is_string()) {
    node.kind = JsonNode::Kind::string;
    node.text = v.as<std::string>();
  } else if (v.is_number()) {
    // The value from the raw token with std::from_chars (correctly
    // rounded): daw's as<double>() may be off by an ulp or more, which
    // the shortest round-trip form would then show (0.23076923076923078
    // came back as 0.2307692307692307).
    const auto raw = v.get_string_view();
    double d = 0.0;
    const auto res = std::from_chars(raw.data(), raw.data() + raw.size(), d);
    if (res.ec == std::errc::result_out_of_range) {
      d = v.as<double>();  // underflow -> 0, overflow -> inf (refused)
    } else if (res.ec != std::errc {}) {
      throw std::runtime_error("malformed JSON number");
    }
    if (!std::isfinite(d)) {
      throw std::runtime_error("number out of the IEEE-754 double range");
    }
    node.kind = JsonNode::Kind::number;
    node.raw = std::string {raw};
    node.text = options.integer_digits && integer_literal(raw)
        ? number_text(raw)
        : es_number(d);
  } else if (v.is_bool()) {
    node.kind = JsonNode::Kind::boolean;
    node.boolean = v.as<bool>();
  } else if (v.is_null()) {
    node.kind = JsonNode::Kind::null;
  } else {
    throw std::runtime_error("unrecognised JSON value");
  }
  return node;
}

// NOLINTNEXTLINE(misc-no-recursion)
void emit(std::string& out, const JsonNode& n, const WriteOptions& options)
{
  switch (n.kind) {
    case JsonNode::Kind::null:
      out += "null";
      return;
    case JsonNode::Kind::boolean:
      out += n.boolean ? "true" : "false";
      return;
    case JsonNode::Kind::number:
      out += options.raw_numbers && !n.raw.empty() ? n.raw : n.text;
      return;
    case JsonNode::Kind::string:
      append_string(out, n.text);
      return;
    case JsonNode::Kind::array: {
      out += '[';
      for (bool first = true; const auto& item : n.items) {
        if (!first) {
          out += ',';
        }
        first = false;
        emit(out, item, options);
      }
      out += ']';
      return;
    }
    case JsonNode::Kind::object: {
      out += '{';
      bool first = true;
      for (const auto* m : sorted_members(n.members)) {
        if (options.drop_null_members && m->second.is_null()) {
          continue;
        }
        if (!first) {
          out += ',';
        }
        first = false;
        append_string(out, m->first);
        out += ':';
        emit(out, m->second, options);
      }
      out += '}';
      return;
    }
  }
}

void erase_paths(JsonNode& node,
                 std::string_view path,
                 std::span<const std::string_view> paths)
{
  if (!node.is_object()) {
    return;
  }
  std::erase_if(
      node.members,
      [&](const auto& m)
      {
        const auto full =
            path.empty() ? m.first : std::format("{}.{}", path, m.first);
        return std::ranges::find(paths, std::string_view {full}) != paths.end();
      });
  for (auto& m : node.members) {
    const auto sub =
        path.empty() ? m.first : std::format("{}.{}", path, m.first);
    erase_paths(m.second, sub, paths);
  }
}

}  // namespace

/// UTF-8 -> UTF-16 code units (RFC 8785 sorts member names by them).
/// Malformed UTF-8 bytes map to themselves; JSON text from the parser is
/// valid UTF-8, so this never matters for well-formed input.
std::u16string to_utf16(std::string_view s)
{
  std::u16string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size();) {
    const auto c = static_cast<unsigned char>(s[i]);
    char32_t cp = c;
    std::size_t len = 1;
    if (c >= 0xF0U) {
      len = 4;
      cp = c & 0x07U;
    } else if (c >= 0xE0U) {
      len = 3;
      cp = c & 0x0FU;
    } else if (c >= 0xC0U) {
      len = 2;
      cp = c & 0x1FU;
    }
    if (i + len > s.size()) {
      len = 1;
      cp = c;
    }
    for (std::size_t k = 1; k < len; ++k) {
      cp = (cp << 6U) | (static_cast<unsigned char>(s[i + k]) & 0x3FU);
    }
    if (cp >= 0x10000U) {
      cp -= 0x10000U;
      out.push_back(static_cast<char16_t>(0xD800U + (cp >> 10U)));
      out.push_back(static_cast<char16_t>(0xDC00U + (cp & 0x3FFU)));
    } else {
      out.push_back(static_cast<char16_t>(cp));
    }
    i += len;
  }
  return out;
}

void append_string(std::string& out, std::string_view s)
{
  const auto plain = [](char ch)
  {
    return static_cast<unsigned char>(ch) >= 0x20U && ch != '"' && ch != '\\';
  };
  out += '"';
  while (true) {
    // the run up to the next character to escape in one append
    const auto* const stop = std::ranges::find_if_not(s, plain);
    const auto n = static_cast<std::size_t>(stop - s.begin());
    out += s.substr(0, n);
    if (n == s.size()) {
      break;
    }
    const auto c = static_cast<unsigned char>(s[n]);
    s.remove_prefix(n + 1);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out += std::format("\\u{:04x}", c);
    }
  }
  out += '"';
}

std::string es_number(double v)
{
  if (!std::isfinite(v)) {
    return {};
  }
  if (v == 0.0) {
    return "0";  // also -0
  }
  std::array<char, number_text_capacity> buf {};
  const auto* const end =
      write_shortest_number(buf.data(), v, ecmascript_max_int_digits);
  return std::string {std::string_view {buf.data(), end}};
}

std::string number_text(std::string_view raw)
{
  if (integer_literal(raw)) {
    if (raw == "-0") {
      return "0";
    }
    return std::string {raw};
  }
  double v = 0.0;
  const auto* first = raw.data();
  const auto* last = raw.data() + raw.size();
  if (const auto res = std::from_chars(first, last, v); res.ec != std::errc {})
  {
    return {};
  }
  return es_number(v);
}

const JsonNode* JsonNode::find(std::string_view name) const noexcept
{
  if (kind != Kind::object) {
    return nullptr;
  }
  const auto it = std::ranges::find_if(
      members, [&](const auto& m) { return m.first == name; });
  return it == members.end() ? nullptr : &it->second;
}

JsonNode* JsonNode::find(std::string_view name) noexcept
{
  if (kind != Kind::object) {
    return nullptr;
  }
  const auto it = std::ranges::find_if(
      members, [&](const auto& m) { return m.first == name; });
  return it == members.end() ? nullptr : &it->second;
}

std::expected<JsonNode, std::string> parse(std::string_view json,
                                           const ParseOptions& options)
{
  try {
    const auto first = json.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
      return std::unexpected("empty JSON text");
    }
    json.remove_prefix(first);
    if (auto err = validate_json_syntax(json)) {
      return std::unexpected(std::format("malformed JSON {}", *err));
    }
    // Own, NUL-backed copy ending in '\n' (json_document): daw may look
    // one byte past a bare view (audit D-02, D-13).
    std::string text {json};
    const auto view = json_document(text);
    const JsonValue doc {daw::string_view {view.data(), view.size()}};
    return to_node(doc, 0, options);
  } catch (const daw::json::json_exception& e) {
    return std::unexpected(std::format("malformed JSON ({})", e.reason()));
  } catch (const std::exception& e) {
    return std::unexpected(std::format("cannot canonicalize: {}", e.what()));
  }
}

void erase_member_paths(JsonNode& root, std::span<const std::string_view> paths)
{
  if (!paths.empty()) {
    erase_paths(root, {}, paths);
  }
}

std::string write(const JsonNode& node, const WriteOptions& options)
{
  std::string out;
  emit(out, node, options);
  return out;
}

}  // namespace gtopt::jcs
