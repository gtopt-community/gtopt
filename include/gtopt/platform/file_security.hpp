/**
 * @file      file_security.hpp
 * @brief     Who may modify a file that gtopt loads as code (Windows)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The POSIX rule of the plugin checks (owner root or the user gtopt runs
 * as, not writable by group or others) translated to Windows ACLs:
 *
 *  - the owner must be the user gtopt runs as, BUILTIN\Administrators,
 *    LocalSystem or TrustedInstaller;
 *  - no allow-ACE may give write, append, delete, WRITE_DAC,
 *    WRITE_OWNER, GENERIC_WRITE or GENERIC_ALL to a broad group:
 *    Everyone, Authenticated Users, BUILTIN\Users, BUILTIN\Guests,
 *    INTERACTIVE;
 *  - a NULL DACL (everyone has full access) is refused.
 *
 * `others_can_write` is the portable form of the "writable by others"
 * test: the `others_write` permission bit on POSIX, the rule above on
 * Windows (where `std::filesystem::perms` reports every file as 0666 /
 * 0777 and the bit means nothing).
 */

#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include <gtopt/platform/platform.hpp>

namespace gtopt::platform
{

#if GTOPT_PLATFORM_WINDOWS
/// Why @p path (described as @p what: "file", "directory") cannot be
/// trusted as code; empty when its owner and DACL pass the rule above.
[[nodiscard]] std::string windows_write_access_problem(
    const std::filesystem::path& path, std::string_view what);
#endif

/// Whether users other than the owner may modify @p path: POSIX the
/// `others_write` bit; Windows a non-empty `windows_write_access_problem`.
/// False when @p path cannot be inspected (the caller's open reports it).
[[nodiscard]] bool others_can_write(const std::filesystem::path& path) noexcept;

}  // namespace gtopt::platform
