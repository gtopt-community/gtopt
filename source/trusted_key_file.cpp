/**
 * @file      trusted_key_file.cpp
 * @brief     Protected trust-key files (see trusted_key_file.hpp)
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Moved unchanged from run_policy.cpp (read_protected_key_file) and
 * cut_audit.cpp (load_trusted_cut_keys).
 */

#include <algorithm>
#include <expected>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include <gtopt/minisign.hpp>
#include <gtopt/secure_file.hpp>
#include <gtopt/trusted_key_file.hpp>

#ifndef _WIN32
#  include <unistd.h>
#endif

namespace gtopt
{

namespace
{

namespace fs = std::filesystem;

constexpr std::size_t max_key_file_bytes = trusted_key_file_max_bytes;

/// A symlink_status result that means "does not exist" (ENOENT only: a
/// non-directory in the middle of the path stays an error).
[[nodiscard]] bool missing(const fs::file_status& st,
                           const std::error_code& ec) noexcept
{
  return st.type() == fs::file_type::not_found
      && (!ec || ec == std::errc::no_such_file_or_directory);
}

}  // namespace

std::expected<std::optional<std::string>, std::string> read_protected_key_file(
    const fs::path& path, unsigned owner_uid)
{
  const auto dir =
      path.parent_path().empty() ? fs::path {"."} : path.parent_path();

  // Type checks: std::filesystem::symlink_status (portable lstat).  A
  // missing file or directory is not an error (no key there).
  std::error_code ec;
  const auto dst = fs::symlink_status(dir, ec);
  if (missing(dst, ec)) {
    return std::nullopt;
  }
  if (ec) {
    return std::unexpected(
        std::format("cannot stat {}: {}", dir.string(), ec.message()));
  }
  if (fs::is_symlink(dst)) {
    return std::unexpected(
        std::format("{} is a symlink (refused)", dir.string()));
  }
  if (!fs::is_directory(dst)) {
    return std::unexpected(std::format("{} is not a directory", dir.string()));
  }

  // Owner / permission checks: POSIX only; Windows has ACLs instead (the
  // skip is logged once).
  if (!owner_checks_supported()) {
    warn_owner_check_skipped("Trusted key files");
  }
  const auto dinfo = path_info_nofollow(dir);
  if (!dinfo) {
    return std::unexpected(dinfo.error());
  }
  if (dinfo->owner) {
    if (const auto why = owner_problem(*dinfo->owner, owner_uid); !why.empty())
    {
      return std::unexpected(
          std::format("directory {}: {}", dir.string(), why));
    }
  }

  const auto lst = fs::symlink_status(path, ec);
  if (missing(lst, ec)) {
    return std::nullopt;
  }
  if (ec) {
    return std::unexpected(
        std::format("cannot stat {}: {}", path.string(), ec.message()));
  }
  if (fs::is_symlink(lst)) {
    return std::unexpected(
        std::format("{} is a symlink (refused)", path.string()));
  }
  if (!fs::is_regular_file(lst)) {
    return std::unexpected(
        std::format("{} is not a regular file", path.string()));
  }

  const auto finfo = path_info_nofollow(path);
  if (!finfo) {
    return std::unexpected(finfo.error());
  }
  if (finfo->owner) {
    if (const auto why = owner_problem(*finfo->owner, owner_uid); !why.empty())
    {
      return std::unexpected(std::format("{}: {}", path.string(), why));
    }
  }

  // Open without following a symlink (O_NOFOLLOW / reparse points refused);
  // the opened file must be the one checked above (same identity) and is
  // re-checked through the handle.
  auto read = read_file_nofollow(path, max_key_file_bytes);
  if (!read) {
    return std::unexpected(read.error());
  }
  if (finfo->identity && *finfo->identity != read->identity) {
    return std::unexpected(
        std::format("{} changed while it was opened (refused)", path.string()));
  }
  if (read->owner) {
    if (const auto why = owner_problem(*read->owner, owner_uid); !why.empty()) {
      return std::unexpected(std::format("{}: {}", path.string(), why));
    }
  }
  return std::optional<std::string> {std::move(read->content)};
}

namespace cuts
{

std::expected<std::vector<MinisignPublicKey>, std::string>
load_trusted_cut_keys(const std::filesystem::path& trust_dir)
{
  // One trusted key file, read with `read_protected_key_file` (symlinks
  // and reparse points refused).  POSIX: owned by the current user or root
  // and not group/world-writable.  Windows has no POSIX uid: the owner
  // check is skipped there (logged once); protect the trust directory with
  // ACLs.
  const auto read_key_file = [](const std::filesystem::path& f)
      -> std::expected<std::optional<std::string>, std::string>
  {
#ifdef _WIN32
    return read_protected_key_file(f, 0);
#else
    auto text = read_protected_key_file(f, ::getuid());
    if (!text && ::getuid() != 0) {
      // a root-owned key is fine too; when that fails as well, report why
      // the user-owned reading failed (the usual layout), not "must be
      // owned by uid 0"
      if (auto as_root = read_protected_key_file(f, 0); as_root) {
        return as_root;
      }
    }
    return text;
#endif
  };

  std::vector<MinisignPublicKey> keys;
  std::error_code ec;
  if (!std::filesystem::is_directory(trust_dir, ec)) {
    return keys;
  }
  std::vector<std::filesystem::path> files;
  for (const auto& e : std::filesystem::directory_iterator(trust_dir, ec)) {
    if (e.path().extension() == ".pub") {
      files.push_back(e.path());
    }
  }
  std::ranges::sort(files);
  for (const auto& f : files) {
    auto text = read_key_file(f);
    if (!text) {
      return std::unexpected(
          std::format("trusted cut key {}: {}", f.string(), text.error()));
    }
    if (!*text) {
      continue;
    }
    auto parsed = parse_minisign_public_keys(**text);
    if (!parsed) {
      return std::unexpected(
          std::format("trusted cut key {}: {}", f.string(), parsed.error()));
    }
    keys.insert(keys.end(), parsed->begin(), parsed->end());
  }
  return keys;
}

}  // namespace cuts

}  // namespace gtopt
