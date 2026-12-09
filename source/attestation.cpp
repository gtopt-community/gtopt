/**
 * @file      attestation.cpp
 * @brief     SHA256SUMS text and RFC 8785 (JCS) canonical JSON
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/attestation.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/platform/posix_io.hpp>
#include <gtopt/platform/process.hpp>

namespace gtopt::attestation
{

namespace
{

namespace fs = std::filesystem;
using JsonValue = daw::json::json_value;

/// UTF-8 -> UTF-16 code units (RFC 8785 sorts member names by them).
/// Malformed UTF-8 bytes map to themselves; JSON text from the parser is
/// valid UTF-8, so this never matters for well-formed input.
[[nodiscard]] std::u16string to_utf16(std::string_view s)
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

void put_string(std::string& out, std::string_view s)
{
  out += '"';
  for (const char ch : s) {
    const auto c = static_cast<unsigned char>(ch);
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
        if (c < 0x20U) {
          out += std::format("\\u{:04x}", c);
        } else {
          out += ch;
        }
    }
  }
  out += '"';
}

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

// NOLINTNEXTLINE(misc-no-recursion)
/// Members of @p v whose dotted path (from the root object) is in
/// @p excluded are left out; arrays are never entered by a path.
void emit(std::string& out,
          const JsonValue& v,
          int depth,
          std::string_view path = {},
          std::span<const std::string_view> excluded = {})
{
  if (depth > 256) {
    throw std::runtime_error("JSON nested too deeply");
  }
  if (v.is_class()) {
    std::vector<std::pair<std::u16string, std::pair<std::string, JsonValue>>>
        mem;
    for (const auto& jp : v) {
      if (!jp.name) {
        continue;
      }
      auto name =
          member_name(std::string_view {jp.name->data(), jp.name->size()});
      auto key = to_utf16(name);
      mem.emplace_back(std::move(key), std::pair {std::move(name), jp.value});
    }
    std::ranges::sort(
        mem, [](const auto& a, const auto& b) { return a.first < b.first; });
    // Validity does not depend on the exclusion list: duplicates are
    // detected over ALL members, and an excluded member's value is still
    // checked (emitted into a scratch buffer), so a signer and a verifier
    // with different exclusions agree on whether a document is valid.
    for (std::size_t i = 1; i < mem.size(); ++i) {
      if (mem[i].first == mem[i - 1].first) {
        throw std::runtime_error(
            std::format("duplicate member '{}'", mem[i].second.first));
      }
    }
    if (!excluded.empty()) {
      std::erase_if(mem,
                    [&](const auto& m)
                    {
                      const auto& name = m.second.first;
                      const auto full = path.empty()
                          ? name
                          : std::format("{}.{}", path, name);
                      if (std::ranges::find(excluded, std::string_view {full})
                          == excluded.end())
                      {
                        return false;
                      }
                      std::string scratch;
                      emit(scratch, m.second.second, depth + 1);
                      return true;
                    });
    }
    out += '{';
    for (bool first = true; const auto& m : mem) {
      if (!first) {
        out += ',';
      }
      first = false;
      put_string(out, m.second.first);
      out += ':';
      if (excluded.empty()) {
        emit(out, m.second.second, depth + 1);
      } else {
        const auto sub = path.empty()
            ? m.second.first
            : std::format("{}.{}", path, m.second.first);
        emit(out, m.second.second, depth + 1, sub, excluded);
      }
    }
    out += '}';
  } else if (v.is_array()) {
    out += '[';
    for (bool first = true; const auto& jp : v) {
      if (!first) {
        out += ',';
      }
      first = false;
      emit(out, jp.value, depth + 1);
    }
    out += ']';
  } else if (v.is_string()) {
    put_string(out, v.as<std::string>());
  } else if (v.is_number()) {
    const auto d = v.as<double>();
    if (!std::isfinite(d)) {
      throw std::runtime_error("number out of the IEEE-754 double range");
    }
    out += es_number(d);
  } else if (v.is_bool()) {
    out += v.as<bool>() ? "true" : "false";
  } else if (v.is_null()) {
    out += "null";
  } else {
    throw std::runtime_error("unrecognised JSON value");
  }
}

}  // namespace

std::string sha256sums_text(
    std::vector<std::pair<std::string, std::string>> path_sha)
{
  std::ranges::sort(path_sha);
  std::string out;
  for (const auto& [path, sha] : path_sha) {
    out += sha;
    out += "  ";
    out += path;
    out += '\n';
  }
  return out;
}

bool sums_safe_path(std::string_view path) noexcept
{
  if (path.empty() || path.front() == '/' || path.contains('\\')
      || path.contains('\n') || path.contains('\r'))
  {
    return false;
  }
  return std::ranges::all_of(std::views::split(path, '/'),
                             [](const auto& part)
                             {
                               const std::string_view p {part.begin(),
                                                         part.end()};
                               return !p.empty() && p != "..";
                             });
}

std::string es_number(double v)
{
  if (!std::isfinite(v)) {
    return {};
  }
  if (v == 0.0) {
    return "0";  // also -0
  }
  // Shortest round-trip digits in scientific form: d[.ddd]e[+-]x.
  std::array<char, 64> buf {};
  const auto res = std::to_chars(
      buf.data(), buf.data() + buf.size(), v, std::chars_format::scientific);
  std::string_view sci {buf.data(), res.ptr};
  std::string out;
  if (sci.front() == '-') {
    out += '-';
    sci.remove_prefix(1);
  }
  const auto epos = sci.find('e');
  const auto mant = sci.substr(0, epos);
  int exp10 = 0;
  const auto exp_text = sci.substr(epos + 1);
  std::from_chars(exp_text.data() + (exp_text.front() == '+' ? 1 : 0),
                  exp_text.data() + exp_text.size(),
                  exp10);
  std::string digits;
  for (const char c : mant) {
    if (c != '.') {
      digits += c;
    }
  }
  while (digits.size() > 1 && digits.back() == '0') {
    digits.pop_back();
  }
  const auto k = static_cast<int>(digits.size());
  const int n = exp10 + 1;  // value = 0.digits * 10^n
  if (k <= n && n <= 21) {
    out += digits;
    out.append(static_cast<std::size_t>(n - k), '0');
  } else if (0 < n && n <= 21) {
    out += digits.substr(0, static_cast<std::size_t>(n));
    out += '.';
    out += digits.substr(static_cast<std::size_t>(n));
  } else if (-6 < n && n <= 0) {
    out += "0.";
    out.append(static_cast<std::size_t>(-n), '0');
    out += digits;
  } else {
    out += digits.front();
    if (k > 1) {
      out += '.';
      out += digits.substr(1);
    }
    out += std::format("e{}{}", n - 1 >= 0 ? "+" : "-", std::abs(n - 1));
  }
  return out;
}

std::expected<std::string, std::string> jcs_canonicalize(std::string_view json)
{
  return jcs_canonicalize_without(json, {});
}

std::expected<std::string, std::string> jcs_canonicalize_without(
    std::string_view json, std::span<const std::string_view> excluded)
{
  try {
    const auto first = json.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
      return std::unexpected("empty JSON text");
    }
    json.remove_prefix(first);
    // Own, NUL-backed copy ending in '\n' (json_document): daw may look
    // one byte past a bare view (audit D-02, D-13).
    std::string text {json};
    const auto view = json_document(text);
    const JsonValue doc {daw::string_view {view.data(), view.size()}};
    std::string out;
    out.reserve(json.size());
    if (!doc.is_class() && !excluded.empty()) {
      return std::unexpected("excluded members need a JSON object");
    }
    emit(out, doc, 0, {}, excluded);
    return out;
  } catch (const daw::json::json_exception& e) {
    return std::unexpected(std::format("malformed JSON ({})", e.reason()));
  } catch (const std::exception& e) {
    return std::unexpected(std::format("cannot canonicalize: {}", e.what()));
  }
}

std::expected<void, std::string> write_file_atomic(const fs::path& path,
                                                   std::string_view text)
{
  // Unique temp name (pid + counter, created O_EXCL): two writers of the
  // same path never share a temp file.  The ".tmp" suffix is kept: the
  // output-directory walk of the certificate skips it.
  static std::atomic<std::uint64_t> counter {0};
  const auto tmp = fs::path {std::format(
      "{}.{}.{}.tmp", path.string(), platform::current_pid(), ++counter)};
  // o_nofollow: a symlink planted at the temp name is refused (POSIX
  // O_NOFOLLOW; Windows: open_fd refuses a reparse point with ELOOP).
  const int fd = platform::open_fd(tmp,
                                   platform::o_wronly | platform::o_creat
                                       | platform::o_excl | platform::o_nofollow
                                       | platform::o_cloexec,
                                   0666);
  if (fd < 0) {
    return std::unexpected(std::format(
        "cannot write {}: {}",
        tmp.string(),
        std::error_code {errno, std::generic_category()}.message()));
  }
  const auto fail = [&](std::string_view what, int err)
  {
    std::error_code ec;
    fs::remove(tmp, ec);
    return std::unexpected(
        std::format("cannot {} {}: {}",
                    what,
                    tmp.string(),
                    std::error_code {err, std::generic_category()}.message()));
  };
  for (std::string_view rest = text; !rest.empty();) {
    const auto n = platform::write_fd(fd, rest.data(), rest.size());
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      const int err = n < 0 ? errno : EIO;
      platform::close_fd(fd);
      return fail("write", err);
    }
    rest.remove_prefix(static_cast<std::size_t>(n));
  }
  // A failed flush / close (ENOSPC, EIO, quota) must never be renamed
  // over the target as if the data were complete.
  if (platform::fsync_fd(fd) != 0) {
    const int err = errno;
    platform::close_fd(fd);
    return fail("flush", err);
  }
  if (platform::close_fd(fd) != 0) {
    return fail("close", errno);
  }
  std::error_code ec;
  fs::rename(tmp, path, ec);
  if (ec) {
    fs::remove(tmp, ec);
    return std::unexpected(
        std::format("cannot rename {} to {}", tmp.string(), path.string()));
  }
  return {};
}

}  // namespace gtopt::attestation
