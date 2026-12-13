/**
 * @file      trusted_key_file.hpp
 * @brief     Reading protected trust-key files (run policy, cut and release
 *            signature keys)
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Moved out of run_policy.cpp / cut_audit.cpp (unchanged) so that the
 * install-manifest check (gtopt_core) does not pull the cut-audit and
 * run-policy code (libgtopt) in.
 */

#pragma once

#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <gtopt/minisign.hpp>

namespace gtopt
{

/// Size cap of a trusted key file.
inline constexpr std::size_t trusted_key_file_max_bytes = 64UZ * 1024;

/// Read a protected key file.  The file must be a regular file (lstat: a
/// symlink is refused), it and its directory owned by @p owner_uid (root =
/// 0 in production) and neither group- nor world-writable; it is opened
/// with O_NOFOLLOW and fstat must match the lstat (same inode).
/// @return nullopt when the file or its directory does not exist, the
///         content otherwise; an error when it exists but is not safe.
[[nodiscard]] std::expected<std::optional<std::string>, std::string>
read_protected_key_file(const std::filesystem::path& path, unsigned owner_uid);

namespace cuts
{
/// Load every minisign public key (`*.pub`) of a trust directory.  Each
/// file must be a regular file owned by the current user or root and not
/// group/world-writable (`read_protected_key_file`).
[[nodiscard]] std::expected<std::vector<MinisignPublicKey>, std::string>
load_trusted_cut_keys(const std::filesystem::path& trust_dir);
}  // namespace cuts

}  // namespace gtopt
