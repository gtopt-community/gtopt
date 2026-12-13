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

#include <gtopt/atomic_file.hpp>
#include <gtopt/attestation.hpp>
#include <gtopt/json_canonical.hpp>

namespace gtopt::attestation
{

namespace fs = std::filesystem;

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

std::expected<std::string, std::string> jcs_canonicalize(std::string_view json)
{
  return jcs_canonicalize_without(json, {});
}

std::expected<std::string, std::string> jcs_canonicalize_without(
    std::string_view json, std::span<const std::string_view> excluded)
{
  // Every number in ECMAScript form (the byte layout pinned by the
  // certification vectors); the tree checks every member, excluded or
  // not, so a signer and a verifier with different exclusions agree on
  // whether a document is valid.
  auto doc = jcs::parse(json, jcs::ParseOptions {.integer_digits = false});
  if (!doc) {
    return std::unexpected(std::move(doc.error()));
  }
  if (!doc->is_object() && !excluded.empty()) {
    return std::unexpected("excluded members need a JSON object");
  }
  jcs::erase_member_paths(*doc, excluded);
  return jcs::write(*doc);
}

std::expected<void, std::string> write_file_atomic(const fs::path& path,
                                                   std::string_view text)
{
  // The shared helper (unique temporary, fsync, rename); the directory
  // must already exist, as before.
  return gtopt::write_file_atomic(path,
                                  text,
                                  AtomicFileOptions {
                                      .create_parents = false,
                                  });
}

}  // namespace gtopt::attestation
