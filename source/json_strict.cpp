/**
 * @file      json_strict.cpp
 * @brief     Strict, schema-driven validation of JSON input before daw
 * @date      2026-11-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See include/gtopt/json/json_strict.hpp.  Two parts:
 *
 * - `ShapeBuilder` walks the daw `json_data_contract` member lists of
 *   Planning / UserConstraint at compile time (the same walk as
 *   json_schema.cpp) into a small runtime tree of `Shape`s: the JSON type
 *   of every member, integer ranges, nullability, variant alternatives and
 *   the valid names of enum-valued members.
 * - `Validator` is a recursive-descent RFC 8259 scanner (plus `#`
 *   comments where the planning policy allows them) that checks the
 *   document against that tree in one pass.
 */

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <exception>
#include <format>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/enum_option.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/json/json_user_constraint.hpp>
#include <gtopt/path_sandbox.hpp>

namespace gtopt
{

namespace
{

using daw::json::JsonParseTypes;

/// Expected JSON shape of one value.
struct Shape
{
  enum class Kind : std::uint8_t
  {
    any,  ///< not checked beyond JSON syntax
    number,
    integer,
    boolean,
    string,
    array,  ///< `elem` = element shape
    object,  ///< `members` = (name, shape), sorted by name
    variant,  ///< `alts` = alternatives, chosen by the JSON type
    nullable,  ///< `null` or `elem`
  };

  Kind kind {Kind::any};
  std::int64_t imin {0};  ///< integer range
  std::uint64_t imax {0};
  std::string_view type_label {};  ///< e.g. "32-bit integer"
  const Shape* elem {nullptr};
  std::vector<std::pair<std::string_view, const Shape*>> members {};
  std::vector<const Shape*> alts {};
  bool (*valid_name)(std::string_view) = nullptr;  ///< enum strings
  std::string_view enum_names {};  ///< for the error message
};

template<typename E>
[[nodiscard]] bool is_enum_name(std::string_view name)
{
  return enum_from_name<E>(name).has_value();
}

template<typename E>
[[nodiscard]] std::string_view enum_names_of()
{
  static const std::string names = []
  {
    std::string out;
    for (const auto& entry : enum_entries(E {})) {
      out += out.empty() ? "" : ", ";
      out += entry.name;
    }
    return out;
  }();
  return names;
}

template<typename T>
[[nodiscard]] constexpr std::string_view integer_label()
{
  if constexpr (std::is_signed_v<T>) {
    return sizeof(T) <= 4 ? "32-bit integer" : "64-bit integer";
  } else {
    return sizeof(T) <= 4 ? "unsigned 32-bit integer"
                          : "unsigned 64-bit integer";
  }
}

/// Compile-time walk of the daw contracts into `Shape`s (built once).
class ShapeBuilder
{
public:
  template<typename T>
  const Shape* class_shape()
  {
    // One slot per contract type: set before the members are filled so
    // recursive contracts terminate.
    static Shape* slot = nullptr;
    if (slot == nullptr) {
      slot = &m_store_.emplace_back();
      slot->kind = Shape::Kind::object;
      fill_class(
          *slot,
          static_cast<daw::json::json_data_contract_trait_t<T>*>(nullptr));
    }
    return slot;
  }

  template<typename M>
  const Shape* member_shape()
  {
    constexpr auto kind = M::expected_type;
    if constexpr (kind == JsonParseTypes::Null) {
      auto& s = m_store_.emplace_back();
      s.kind = Shape::Kind::nullable;
      s.elem = member_shape<typename M::member_type>();
      return &s;
    } else if constexpr (kind == JsonParseTypes::Real) {
      return &leaf(Shape::Kind::number);
    } else if constexpr (kind == JsonParseTypes::Signed
                         || kind == JsonParseTypes::Unsigned)
    {
      using B = daw::json::json_details::json_base_type_t<M>;
      using I = std::conditional_t<std::is_enum_v<B>,
                                   std::underlying_type<B>,
                                   std::type_identity<B>>::type;
      auto& s = m_store_.emplace_back();
      s.kind = Shape::Kind::integer;
      s.imin = static_cast<std::int64_t>(std::numeric_limits<I>::min());
      s.imax = static_cast<std::uint64_t>(std::numeric_limits<I>::max());
      s.type_label = integer_label<I>();
      return &s;
    } else if constexpr (kind == JsonParseTypes::Bool) {
      return &leaf(Shape::Kind::boolean);
    } else if constexpr (kind == JsonParseTypes::StringRaw
                         || kind == JsonParseTypes::StringEscaped
                         || kind == JsonParseTypes::Date)
    {
      return &leaf(Shape::Kind::string);
    } else if constexpr (kind == JsonParseTypes::Custom) {
      using B = daw::json::json_details::json_base_type_t<M>;
      auto& s = m_store_.emplace_back();
      s.kind = Shape::Kind::string;
      if constexpr (NamedEnum<B>) {
        s.valid_name = &is_enum_name<B>;
        s.enum_names = enum_names_of<B>();
      }
      return &s;
    } else if constexpr (kind == JsonParseTypes::Class) {
      return class_shape<daw::json::json_details::json_base_type_t<M>>();
    } else if constexpr (kind == JsonParseTypes::Array
                         || kind == JsonParseTypes::SizedArray)
    {
      auto& s = m_store_.emplace_back();
      s.kind = Shape::Kind::array;
      s.elem = member_shape<typename M::json_element_t>();
      return &s;
    } else if constexpr (kind == JsonParseTypes::Variant) {
      return variant_shape(static_cast<M::json_elements*>(nullptr));
    } else {
      return &leaf(Shape::Kind::any);  // not used by gtopt contracts
    }
  }

private:
  Shape& leaf(Shape::Kind kind)
  {
    auto& s = m_store_.emplace_back();
    s.kind = kind;
    return s;
  }

  template<typename... Members>
  void fill_class(Shape& shape,
                  daw::json::json_member_list<Members...>* /*tag*/)
  {
    (
        [&]
        {
          const std::string_view key {Members::name.data(),
                                      Members::name.size()};
          if (std::ranges::find(shape.members,
                                key,
                                &decltype(shape.members)::value_type::first)
              == shape.members.end())
          {
            shape.members.emplace_back(key, member_shape<Members>());
          }
        }(),
        ...);
    std::ranges::sort(
        shape.members, {}, &decltype(shape.members)::value_type::first);
  }

  template<typename... Elements>
  const Shape* variant_shape(
      daw::json::json_variant_type_list<Elements...>* /*tag*/)
  {
    auto& s = m_store_.emplace_back();
    s.kind = Shape::Kind::variant;
    (s.alts.push_back(member_shape<daw::json::json_link_no_name<Elements>>()),
     ...);
    return &s;
  }

  std::deque<Shape> m_store_;
};

/// Both roots, built by ONE thread-safe static initialiser.  The builder
/// is not synchronised (per-type `class_shape` slots, one shared
/// `std::deque` store) and `Planning` contains `UserConstraint`, so two
/// independently initialised roots could fill the same slots and store
/// concurrently on a first call from two threads.
/// Built in place (never moved: the shapes point into `builder`'s store).
struct RootShapes
{
  RootShapes()
      : planning(builder.class_shape<Planning>())
      , user_constraints(
            builder.member_shape<
                daw::json::json_link_no_name<std::vector<UserConstraint>>>())
  {
  }

  ShapeBuilder builder;
  const Shape* planning;
  const Shape* user_constraints;
};

[[nodiscard]] const RootShapes& root_shapes()
{
  static const RootShapes roots;
  return roots;
}

[[nodiscard]] const Shape* root_shape(JsonStrictRoot root)
{
  const auto& roots = root_shapes();
  return root == JsonStrictRoot::planning ? roots.planning
                                          : roots.user_constraints;
}

/// A validation failure at a byte offset.
struct Failure : std::exception
{
  Failure(std::size_t at, std::string text)
      : offset(at)
      , message(std::move(text))
  {
  }
  [[nodiscard]] const char* what() const noexcept override
  {
    return message.c_str();
  }

  std::size_t offset;
  std::string message;
};

/// Number tokens longer than this (sign, digits, point) can exceed the
/// double range without an exponent (DBL_MAX has 309 integer digits).
constexpr std::size_t k_max_plain_number_length = 300;

/// True when a well-formed number token may lie outside the double
/// range and must be checked with `in_double_range`.  Every other token
/// (no exponent, at most 300 characters) is finite and, if nonzero, at
/// least 1e-300: this is the hot-path filter, one compare per number.
[[nodiscard]] constexpr bool may_leave_double_range(bool has_exponent,
                                                    std::size_t length) noexcept
{
  return has_exponent || length > k_max_plain_number_length;
}

/// False when the number @p token is outside the range of a double:
/// overflow (`1e309`) or underflow to zero (`1e-400`, `-2e-324`).
/// Subnormals (`1e-320`, `4.9e-324`) are in range.  daw 3.31 maps both
/// overflow and underflow to +-inf under `IEEE754Precise::yes` (audit
/// D-07), so gtopt rejects them before daw parses the document.
[[nodiscard]] bool in_double_range(std::string_view token) noexcept
{
  double value = 0.0;
  const auto res =
      std::from_chars(token.data(), token.data() + token.size(), value);
  return res.ec != std::errc::result_out_of_range;
}

[[nodiscard]] std::string out_of_double_range_message(std::string_view token)
{
  return std::format(
      "number {} is outside the range of a double (|x| must be 0 or in "
      "[4.9e-324, 1.8e308]; write 0 for a value that underflows)",
      token);
}

[[nodiscard]] constexpr bool is_digit(char c) noexcept
{
  return c >= '0' && c <= '9';
}

[[nodiscard]] constexpr bool is_hex(char c) noexcept
{
  return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

[[nodiscard]] constexpr unsigned hex_value(char c) noexcept
{
  if (is_digit(c)) {
    return static_cast<unsigned>(c - '0');
  }
  return (static_cast<unsigned char>(c) | 0x20U) - unsigned {'a'} + 10U;
}

/// One pass over the document against a `Shape` tree.
class Validator
{
public:
  Validator(std::string_view text, bool comments) noexcept
      : m_text_(text)
      , m_comments_(comments)
  {
  }

  void run(const Shape* root)
  {
    skip_ws();
    value(root);
    skip_ws();
    if (m_pos_ != m_text_.size()) {
      fail(m_pos_, "unexpected data after the end of the document");
    }
  }

  /// JSON path of the value being checked (`system.bus_array[3].uid`).
  [[nodiscard]] std::string path() const
  {
    std::string out;
    for (const auto& seg : m_path_) {
      if (seg.key.data() != nullptr) {
        out += out.empty() ? "" : ".";
        out += seg.key;
      } else {
        out += std::format("[{}]", seg.index);
      }
    }
    return out.empty() ? std::string {"<document>"} : out;
  }

private:
  struct Segment
  {
    std::string_view key {};
    std::size_t index {0};
  };

  static constexpr std::size_t max_depth = 512;

  [[noreturn]] static void fail(std::size_t offset, std::string message)
  {
    throw Failure {offset, std::move(message)};
  }

  [[nodiscard]] bool at_end() const noexcept
  {
    return m_pos_ >= m_text_.size();
  }

  [[nodiscard]] char peek() const noexcept
  {
    return at_end() ? '\0' : m_text_[m_pos_];
  }

  void skip_ws() noexcept
  {
    while (!at_end()) {
      const char c = m_text_[m_pos_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        ++m_pos_;
      } else if (c == '#' && m_comments_) {
        const auto nl = m_text_.find('\n', m_pos_);
        m_pos_ = nl == std::string_view::npos ? m_text_.size() : nl + 1;
      } else {
        break;
      }
    }
  }

  [[nodiscard]] bool at_delimiter() const noexcept
  {
    const char c = peek();
    return at_end() || c == ',' || c == ']' || c == '}' || c == ' ' || c == '\t'
        || c == '\n' || c == '\r' || (c == '#' && m_comments_);
  }

  [[nodiscard]] static std::string_view json_type_name(char c) noexcept
  {
    switch (c) {
      case '{':
        return "an object";
      case '[':
        return "an array";
      case '"':
        return "a string";
      case 't':
      case 'f':
        return "a boolean";
      case 'n':
        return "null";
      default:
        return "a number";
    }
  }

  [[nodiscard]] static std::string_view expected_name(const Shape& s) noexcept
  {
    switch (s.kind) {
      case Shape::Kind::number:
        return "a number";
      case Shape::Kind::integer:
        return "an integer";
      case Shape::Kind::boolean:
        return "true or false";
      case Shape::Kind::string:
        return "a string";
      case Shape::Kind::array:
        return "an array";
      case Shape::Kind::object:
        return "an object";
      default:
        return "a value";
    }
  }

  /// Does a value starting with @p c fit @p s (variant dispatch)?
  [[nodiscard]] static bool fits(const Shape& s, char c) noexcept
  {
    switch (s.kind) {
      case Shape::Kind::any:
        return true;
      case Shape::Kind::number:
      case Shape::Kind::integer:
        return c == '-' || is_digit(c);
      case Shape::Kind::boolean:
        return c == 't' || c == 'f';
      case Shape::Kind::string:
        return c == '"';
      case Shape::Kind::array:
        return c == '[';
      case Shape::Kind::object:
        return c == '{';
      case Shape::Kind::nullable:
        return c == 'n' || (s.elem != nullptr && fits(*s.elem, c));
      case Shape::Kind::variant:
        return std::ranges::any_of(s.alts,
                                   [c](const Shape* a) { return fits(*a, c); });
    }
    return false;
  }

  void value(const Shape* shape)
  {
    if (at_end()) {
      fail(m_pos_, "unexpected end of the document");
    }
    const char c = peek();
    const Shape* s = shape;
    while (s != nullptr && s->kind == Shape::Kind::nullable) {
      if (c == 'n') {
        literal("null");
        return;
      }
      s = s->elem;
    }
    if (s != nullptr && s->kind == Shape::Kind::variant) {
      const auto it = std::ranges::find_if(
          s->alts, [c](const Shape* a) { return fits(*a, c); });
      if (it == s->alts.end()) {
        mismatch(*s, c);
      }
      value(*it);
      return;
    }
    if (s != nullptr && s->kind != Shape::Kind::any && !fits(*s, c)) {
      mismatch(*s, c);
    }
    const Shape* elem = s == nullptr ? nullptr : s->elem;
    switch (c) {
      case '{':
        object(s);
        break;
      case '[':
        array(elem);
        break;
      case '"': {
        const auto start = m_pos_;
        const auto raw = string();
        if (s != nullptr && s->valid_name != nullptr && !s->valid_name(raw)) {
          fail(start,
               std::format("unknown value \"{}\" (expected one of: {})",
                           raw,
                           s->enum_names));
        }
        break;
      }
      case 't':
        literal("true");
        break;
      case 'f':
        literal("false");
        break;
      case 'n':
        literal("null");
        break;
      default:
        number(s);
        break;
    }
  }

  void mismatch(const Shape& s, char c)
  {
    const auto start = m_pos_;
    std::string expected {expected_name(s)};
    if (s.kind == Shape::Kind::variant) {
      expected.clear();
      for (const auto* alt : s.alts) {
        expected += expected.empty() ? "" : " or ";
        expected += expected_name(*alt);
      }
    }
    fail(start,
         std::format("expected {}, got {} ({})",
                     expected,
                     json_type_name(c),
                     excerpt(start)));
  }

  /// The offending value as written (at most 40 chars).
  [[nodiscard]] std::string excerpt(std::size_t start) const
  {
    std::size_t end = start;
    int depth = 0;
    bool in_string = false;
    while (end < m_text_.size() && end - start < 40) {
      const char ch = m_text_[end];
      if (in_string) {
        if (ch == '\\') {
          ++end;
        } else if (ch == '"') {
          in_string = false;
          if (depth == 0) {
            ++end;
            break;
          }
        }
      } else if (ch == '"') {
        in_string = true;
      } else if (ch == '{' || ch == '[') {
        ++depth;
      } else if (ch == '}' || ch == ']') {
        if (depth == 0) {
          break;
        }
        if (--depth == 0) {
          ++end;
          break;
        }
      } else if (depth == 0 && (ch == ',' || ch == '\n')) {
        break;
      }
      ++end;
    }
    auto out = std::string {m_text_.substr(start, end - start)};
    if (end - start >= 40) {
      out += "...";
    }
    return out;
  }

  void literal(std::string_view word)
  {
    const auto start = m_pos_;
    if (m_text_.substr(m_pos_, word.size()) != word) {
      fail(start, std::format("invalid literal '{}'", excerpt(start)));
    }
    m_pos_ += word.size();
    if (!at_delimiter()) {
      fail(start, std::format("invalid literal '{}'", excerpt(start)));
    }
  }

  void number(const Shape* s)
  {
    const auto start = m_pos_;
    const auto bad = [&]
    { fail(start, std::format("invalid number '{}'", excerpt(start))); };
    bool negative = false;
    if (peek() == '-') {
      negative = true;
      ++m_pos_;
    }
    if (!is_digit(peek())) {
      bad();
    }
    std::uint64_t magnitude = 0;
    bool overflow = false;
    const auto int_start = m_pos_;
    while (is_digit(peek())) {
      const auto d = static_cast<std::uint64_t>(m_text_[m_pos_] - '0');
      if (magnitude > (std::numeric_limits<std::uint64_t>::max() - d) / 10) {
        overflow = true;
      } else {
        magnitude = (magnitude * 10) + d;
      }
      ++m_pos_;
    }
    if (m_text_[int_start] == '0' && m_pos_ - int_start > 1) {
      bad();  // leading zero
    }
    bool integral = true;
    if (peek() == '.') {
      integral = false;
      ++m_pos_;
      if (!is_digit(peek())) {
        bad();
      }
      while (is_digit(peek())) {
        ++m_pos_;
      }
    }
    bool has_exponent = false;
    if (peek() == 'e' || peek() == 'E') {
      integral = false;
      has_exponent = true;
      ++m_pos_;
      if (peek() == '+' || peek() == '-') {
        ++m_pos_;
      }
      if (!is_digit(peek())) {
        bad();
      }
      while (is_digit(peek())) {
        ++m_pos_;
      }
    }
    if (!at_delimiter()) {
      bad();
    }
    if (s == nullptr || s->kind != Shape::Kind::integer) {
      // An exponent, or more digits than any finite double has, may leave
      // the double range; daw turns such values into +-inf (audit D-07).
      if (may_leave_double_range(has_exponent, m_pos_ - start)
          && !in_double_range(m_text_.substr(start, m_pos_ - start)))
      {
        fail(start, out_of_double_range_message(excerpt(start)));
      }
      return;
    }
    if (!integral) {
      fail(start, std::format("expected an integer, got '{}'", excerpt(start)));
    }
    const bool in_range = !overflow
        && (negative
                ? (magnitude == 0
                   || (s->imin < 0
                       && magnitude
                           <= static_cast<std::uint64_t>(-(s->imin + 1)) + 1))
                : magnitude <= s->imax);
    if (!in_range) {
      fail(start,
           std::format("value {} is out of range for a {} [{}, {}]",
                       excerpt(start),
                       s->type_label,
                       s->imin,
                       s->imax));
    }
  }

  /// Scan a string; return its raw content (escapes not decoded).
  std::string_view string()
  {
    const auto start = m_pos_;
    ++m_pos_;  // opening quote
    const auto content = m_pos_;
    while (true) {
      if (at_end()) {
        fail(start, "unterminated string");
      }
      const char c = m_text_[m_pos_];
      if (c == '"') {
        break;
      }
      if (static_cast<unsigned char>(c) < 0x20) {
        fail(m_pos_,
             std::format("control character 0x{:02x} in a string (write it "
                         "as an escape)",
                         static_cast<unsigned>(static_cast<unsigned char>(c))));
      }
      if (c == '\\') {
        escape();
        continue;
      }
      ++m_pos_;
    }
    const auto raw = m_text_.substr(content, m_pos_ - content);
    ++m_pos_;  // closing quote
    return raw;
  }

  [[nodiscard]] unsigned hex4(std::size_t at)
  {
    if (at + 4 > m_text_.size() || !is_hex(m_text_[at])
        || !is_hex(m_text_[at + 1]) || !is_hex(m_text_[at + 2])
        || !is_hex(m_text_[at + 3]))
    {
      fail(at - 2,
           std::format(
               "invalid \\u escape '{}'",
               m_text_.substr(
                   at - 2, std::min<std::size_t>(6, m_text_.size() - at + 2))));
    }
    return (hex_value(m_text_[at]) << 12U) | (hex_value(m_text_[at + 1]) << 8U)
        | (hex_value(m_text_[at + 2]) << 4U) | hex_value(m_text_[at + 3]);
  }

  void escape()
  {
    const auto at = m_pos_;
    if (at + 1 >= m_text_.size()) {
      fail(at, "unterminated string");
    }
    const char e = m_text_[at + 1];
    switch (e) {
      case '"':
      case '\\':
      case '/':
      case 'b':
      case 'f':
      case 'n':
      case 'r':
      case 't':
        m_pos_ += 2;
        return;
      case 'u':
        break;
      default:
        fail(at, std::format("invalid escape '\\{}' in a string", e));
    }
    const auto cp = hex4(at + 2);
    m_pos_ = at + 6;
    if (cp == 0) {
      fail(at, "NUL character (\\u0000) in a string");
    }
    if (cp >= 0xDC00 && cp <= 0xDFFF) {
      fail(at, "unpaired UTF-16 low surrogate in a string");
    }
    if (cp >= 0xD800 && cp <= 0xDBFF) {
      if (m_text_.substr(m_pos_, 2) != "\\u") {
        fail(at, "unpaired UTF-16 high surrogate in a string");
      }
      const auto lo = hex4(m_pos_ + 2);
      if (lo < 0xDC00 || lo > 0xDFFF) {
        fail(at, "unpaired UTF-16 high surrogate in a string");
      }
      m_pos_ += 6;
    }
  }

  void enter()
  {
    if (m_path_.size() >= max_depth) {
      fail(m_pos_, std::format("nesting deeper than {} levels", max_depth));
    }
  }

  void object(const Shape* s)
  {
    enter();
    ++m_pos_;  // {
    skip_ws();
    if (peek() == '}') {
      ++m_pos_;
      return;
    }
    std::vector<std::string_view> seen;
    std::unordered_set<std::string_view> seen_set;
    while (true) {
      if (peek() != '"') {
        fail(m_pos_, "expected a member name");
      }
      const auto key_pos = m_pos_;
      const auto key = string();
      const bool dup = seen.size() < 16
          ? std::ranges::find(seen, key) != seen.end()
          : seen_set.contains(key);
      if (dup) {
        m_path_.push_back({.key = key});
        fail(key_pos, std::format("duplicate member \"{}\"", key));
      }
      if (seen.size() < 16) {
        seen.push_back(key);
        if (seen.size() == 16) {
          seen_set.insert(seen.begin(), seen.end());
        }
      } else {
        seen_set.insert(key);
      }
      skip_ws();
      if (peek() != ':') {
        fail(m_pos_, "expected ':' after a member name");
      }
      ++m_pos_;
      skip_ws();
      const Shape* member = nullptr;
      if (s != nullptr && s->kind == Shape::Kind::object) {
        const auto it = std::ranges::lower_bound(
            s->members, key, {}, &decltype(s->members)::value_type::first);
        if (it != s->members.end() && it->first == key) {
          member = it->second;
        }
        // Unknown names are left to the daw parse, which reports them.
      }
      m_path_.push_back({.key = key});
      value(member);
      m_path_.pop_back();
      skip_ws();
      if (peek() == ',') {
        ++m_pos_;
        skip_ws();
        if (peek() == '}') {  // trailing comma: daw accepts it
          ++m_pos_;
          return;
        }
        continue;
      }
      if (peek() == '}') {
        ++m_pos_;
        return;
      }
      fail(m_pos_, "expected ',' or '}' in an object");
    }
  }

  void array(const Shape* elem)
  {
    enter();
    ++m_pos_;  // [
    skip_ws();
    if (peek() == ']') {
      ++m_pos_;
      return;
    }
    for (std::size_t i = 0;; ++i) {
      m_path_.push_back({.index = i});
      value(elem);
      m_path_.pop_back();
      skip_ws();
      if (peek() == ',') {
        ++m_pos_;
        skip_ws();
        if (peek() == ']') {  // trailing comma: daw accepts it
          ++m_pos_;
          return;
        }
        continue;
      }
      if (peek() == ']') {
        ++m_pos_;
        return;
      }
      fail(m_pos_, "expected ',' or ']' in an array");
    }
  }

  std::string_view m_text_;
  bool m_comments_;
  std::size_t m_pos_ {0};
  std::vector<Segment> m_path_ {};
};

[[nodiscard]] std::pair<std::size_t, std::size_t> line_col(
    std::string_view text, std::size_t offset) noexcept
{
  offset = std::min(offset, text.size());
  const auto before = text.substr(0, offset);
  const auto line =
      static_cast<std::size_t>(std::ranges::count(before, '\n')) + 1;
  const auto nl = before.rfind('\n');
  const auto col = nl == std::string_view::npos ? offset + 1 : offset - nl;
  return {line, col};
}

/// The number range check alone (audit D-07), for `--json-lenient`: a
/// lexical pass that skips strings and `#` comments and checks each
/// number token that `may_leave_double_range`.  Offset of the first
/// offending token and the token, or nullopt.  Malformed tokens are left
/// to daw.
[[nodiscard]] std::optional<std::pair<std::size_t, std::string_view>>
find_out_of_range_number(std::string_view text) noexcept
{
  const auto n = text.size();
  std::size_t i = 0;
  while (i < n) {
    const char c = text[i];
    if (c == '"') {
      for (++i; i < n && text[i] != '"'; ++i) {
        if (text[i] == '\\') {
          ++i;
        }
      }
      ++i;
    } else if (c == '#') {
      const auto nl = text.find('\n', i);
      i = nl == std::string_view::npos ? n : nl + 1;
    } else if (c == '-' || is_digit(c)) {
      const auto start = i;
      bool has_exponent = false;
      for (; i < n; ++i) {
        const char d = text[i];
        if (d == 'e' || d == 'E') {
          has_exponent = true;
        } else if (!is_digit(d) && d != '.' && d != '+' && d != '-') {
          break;
        }
      }
      const auto token = text.substr(start, i - start);
      if (may_leave_double_range(has_exponent, token.size())
          && !in_double_range(token))
      {
        return std::pair {start, token};
      }
    } else {
      ++i;
    }
  }
  return std::nullopt;
}

}  // namespace

bool json_lenient() noexcept
{
  // NOLINTNEXTLINE(concurrency-mt-unsafe): read-only, set before threads
  const char* v = std::getenv(std::string {k_json_lenient_env}.c_str());
  if (v == nullptr) {
    return false;
  }
  const std::string_view s {v};
  return s == "1" || s == "true" || s == "yes" || s == "on" || s == "TRUE"
      || s == "YES" || s == "ON";
}

std::optional<std::string> validate_json_strict(std::string_view text,
                                                JsonStrictRoot root,
                                                bool redact)
{
  Validator validator {text, root == JsonStrictRoot::planning};
  try {
    validator.run(root_shape(root));
  } catch (const Failure& f) {
    const auto [line, col] = line_col(text, f.offset);
    if (redact) {
      // Under a path sandbox the file may belong to another tenant:
      // position only, no member names or values (as format_json_error).
      return std::format(
          "at line {}, column {}: invalid or wrongly typed value", line, col);
    }
    return std::format("at {} (line {}, column {}): {}",
                       validator.path(),
                       line,
                       col,
                       f.message);
  }
  return std::nullopt;
}

std::optional<std::string> validate_json_numbers(std::string_view text,
                                                 bool redact)
{
  const auto bad = find_out_of_range_number(text);
  if (!bad) {
    return std::nullopt;
  }
  const auto [line, col] = line_col(text, bad->first);
  if (redact) {
    return std::format(
        "at line {}, column {}: number outside the range of a double",
        line,
        col);
  }
  constexpr std::size_t max_shown = 40;  // as the strict check's excerpt
  const auto token = bad->second;
  const auto shown = token.size() < max_shown
      ? std::string {token}
      : std::format("{}...", token.substr(0, max_shown));
  return std::format("at line {}, column {}: {}",
                     line,
                     col,
                     out_of_double_range_message(shown));
}

std::optional<std::string> validate_json_input(std::string_view text,
                                               JsonStrictRoot root,
                                               bool redact)
{
  if (json_lenient()) {
    if (auto err = validate_json_numbers(text, redact)) {
      return std::format(
          "{} [number range check; it stays on under --json-lenient]", *err);
    }
    return std::nullopt;
  }
  if (auto err = validate_json_strict(text, root, redact)) {
    return std::format(
        "{} [strict JSON check; --json-lenient or {}=1 restores the old, "
        "lenient parse]",
        *err,
        k_json_lenient_env);
  }
  return std::nullopt;
}

void check_json_strict(std::string_view text,
                       JsonStrictRoot root,
                       std::string_view source)
{
  if (auto err = validate_json_input(text, root, path_sandbox_active())) {
    throw std::invalid_argument(
        std::format("{}: invalid JSON input {}", source, *err));
  }
}

}  // namespace gtopt
