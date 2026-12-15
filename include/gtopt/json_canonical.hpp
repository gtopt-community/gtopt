/**
 * @file      json_canonical.hpp
 * @brief     RFC 8785 (JCS) canonical JSON: the shared writer pieces and a
 *            small JSON document tree for schema-less JSON (merge_by_uid)
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt reads and writes JSON with a fixed schema through daw_json_link
 * contracts.  Two places need JSON *without* a schema and in a canonical
 * byte layout: the attestations (attestation.hpp, RFC 8785 over signed
 * documents) and the multi-file case merge (merge_by_uid.hpp, which must
 * compare elements of any type and print the merged case).  Both use the
 * one writer here:
 *
 * - object members sorted by their UTF-16 code units, no whitespace;
 * - strings with the minimal RFC 8785 escapes;
 * - numbers in ECMAScript form (`1.0` -> `1`, `1e21` -> `1e+21`), except
 *   integer literals, which keep their digits (a uid or a seed above 2^53
 *   must not be rounded through a double).  For every integer up to 2^53
 *   both forms are the same bytes.
 *
 * Parsing goes through daw's `json_value` after `validate_json_syntax`
 * (RFC 8259 syntax and the double range), so the tree never holds a
 * token daw would read leniently.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gtopt::jcs
{

/// UTF-8 -> UTF-16 code units (RFC 8785 sorts member names by them).
[[nodiscard]] std::u16string to_utf16(std::string_view s);

/// Append @p s as a JSON string literal (quotes included) with the RFC
/// 8785 escapes: `\"`, `\\`, `\b`, `\f`, `\n`, `\r`, `\t`, `\u00XX` for the
/// other control characters; every other byte verbatim.
void append_string(std::string& out, std::string_view s);

/// ECMAScript `Number.prototype.toString` of @p v (RFC 8785 sec. 3.2.2.3).
/// Non-finite values are not JSON and yield an empty string.
[[nodiscard]] std::string es_number(double v);

/// Canonical text of a JSON number token @p raw (already validated): an
/// integer literal keeps its digits (`-0` -> `0`), any other number is
/// `es_number`.  Empty for a non-finite value.
[[nodiscard]] std::string number_text(std::string_view raw);

/// One JSON value of a schema-less document.  Object members keep their
/// input order (the writer sorts them); arrays keep their order.
struct JsonMember;

struct JsonNode
{
  enum class Kind : std::uint8_t
  {
    null,
    boolean,
    number,
    string,
    array,
    object,
  };

  Kind kind {Kind::null};
  bool boolean {false};
  /// number: the canonical number text (`number_text`); string: the
  /// unescaped value.
  std::string text {};
  /// number only: the token as written in the input (empty when built in
  /// code); written instead of `text` under `WriteOptions::raw_numbers`.
  std::string raw {};
  std::vector<JsonNode> items {};
  // no `{}` initializer: it would instantiate the vector while
  // JsonMember is incomplete (clang); the vector starts empty anyway
  std::vector<JsonMember> members;  ///< object: name, value

  [[nodiscard]] bool is_null() const noexcept { return kind == Kind::null; }
  [[nodiscard]] bool is_object() const noexcept { return kind == Kind::object; }
  [[nodiscard]] bool is_array() const noexcept { return kind == Kind::array; }
  [[nodiscard]] bool is_string() const noexcept { return kind == Kind::string; }

  /// The member @p name of an object, or nullptr (also for a non-object).
  [[nodiscard]] const JsonNode* find(std::string_view name) const noexcept;
  [[nodiscard]] JsonNode* find(std::string_view name) noexcept;

  // Defined below JsonMember: they need the complete member type.
  [[nodiscard]] static JsonNode make_object();
  [[nodiscard]] static JsonNode make_array();
  [[nodiscard]] static JsonNode make_string(std::string s);
  [[nodiscard]] static JsonNode make_bool(bool b);
  /// A number from an integer.
  [[nodiscard]] static JsonNode make_int(std::int64_t v);
};

/// One object member (a struct, not std::pair: JsonNode is incomplete
/// where `members` is declared).
struct JsonMember
{
  std::string first {};  ///< member name
  JsonNode second {};  ///< member value
};

inline JsonNode JsonNode::make_object()
{
  JsonNode n;
  n.kind = Kind::object;
  return n;
}
inline JsonNode JsonNode::make_array()
{
  JsonNode n;
  n.kind = Kind::array;
  return n;
}
inline JsonNode JsonNode::make_string(std::string s)
{
  JsonNode n;
  n.kind = Kind::string;
  n.text = std::move(s);
  return n;
}
inline JsonNode JsonNode::make_bool(bool b)
{
  JsonNode n;
  n.kind = Kind::boolean;
  n.boolean = b;
  return n;
}
inline JsonNode JsonNode::make_int(std::int64_t v)
{
  JsonNode n;
  n.kind = Kind::number;
  n.text = std::to_string(v);
  return n;
}

/// How `parse` reads numbers.
struct ParseOptions
{
  /// true: an integer literal keeps its digits (`number_text`); false:
  /// every number is `es_number` of its double value (the attestation
  /// byte layout, pinned by the certification vectors).
  bool integer_digits {true};
};

/// Parse the JSON text @p json into a tree.  Errors (the messages of the
/// attestation canonicalizer): "empty JSON text", "malformed JSON ...",
/// "cannot canonicalize: duplicate member '<name>'", "... JSON nested too
/// deeply" (more than 256 levels), "... number out of the IEEE-754 double
/// range".
[[nodiscard]] std::expected<JsonNode, std::string> parse(
    std::string_view json, const ParseOptions& options = {});

/// Remove from the object @p root the members whose dotted path (`a.b.c`,
/// from the root) is in @p paths; arrays are never entered by a path.
void erase_member_paths(JsonNode& root,
                        std::span<const std::string_view> paths);

/// How `write` prints a tree.
struct WriteOptions
{
  /// Leave out object members whose value is null (at every depth): the
  /// canonical form used to compare elements, where `{"a": null}` and
  /// `{}` are the same element (an unset optional).
  bool drop_null_members {false};
  /// Write numbers as their input tokens (`JsonNode::raw`) instead of the
  /// canonical form: a merged case keeps the author's digits, so a typed
  /// parse of it reads exactly the values of a parse of the inputs.
  /// Deterministic for a given input, not canonical.
  bool raw_numbers {false};
};

/// RFC 8785 text of @p node (members sorted by UTF-16 code units, no
/// whitespace; numbers as stored, see `number_text`).
[[nodiscard]] std::string write(const JsonNode& node,
                                const WriteOptions& options = {});

}  // namespace gtopt::jcs
