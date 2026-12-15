/**
 * @file      file_ops.hpp
 * @brief     Portable atomic replace of a file by another
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * POSIX `rename(2)` replaces an existing target atomically.  On Windows
 * `std::rename` / `std::filesystem::rename` over an existing file is not
 * atomic (and fails while a reader has the target open without
 * FILE_SHARE_DELETE); replace_file() uses
 * `MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)`, the
 * closest Windows equivalent.  The shared atomic writer
 * (fix/atomic-write-unify) is meant to call this for its final step.
 */

#pragma once

#include <filesystem>
#include <system_error>

#include <gtopt/platform/platform.hpp>

namespace gtopt::platform
{

/// Move @p from over @p to, replacing @p to when it exists.  Both must be
/// on the same file system.  Returns an empty error_code on success.
[[nodiscard]] std::error_code replace_file(
    const std::filesystem::path& from,
    const std::filesystem::path& to) noexcept;

}  // namespace gtopt::platform
