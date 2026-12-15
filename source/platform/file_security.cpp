/**
 * @file      file_security.cpp
 * @brief     Windows owner / DACL check of loaded code (file_security.hpp)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <filesystem>
#include <system_error>

#include <gtopt/platform/file_security.hpp>

#if GTOPT_PLATFORM_WINDOWS

#  include <array>
#  include <format>
#  include <memory>
#  include <vector>

#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
// windows.h first: aclapi.h needs its types.
#  include <aclapi.h>
#  include <sddl.h>

namespace gtopt::platform
{

namespace
{

struct LocalFreer
{
  void operator()(void* p) const noexcept { ::LocalFree(p); }
};

/// The SID of a well-known account (CreateWellKnownSid).
[[nodiscard]] std::vector<std::byte> well_known_sid(WELL_KNOWN_SID_TYPE type)
{
  std::vector<std::byte> sid(SECURITY_MAX_SID_SIZE);
  DWORD size = static_cast<DWORD>(sid.size());
  if (::CreateWellKnownSid(type, nullptr, sid.data(), &size) == 0) {
    return {};
  }
  sid.resize(size);
  return sid;
}

/// The SID of the user this process runs as.
[[nodiscard]] std::vector<std::byte> current_user_sid()
{
  HANDLE token = nullptr;
  if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == 0) {
    return {};
  }
  DWORD size = 0;
  ::GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  std::vector<std::byte> buf(size);
  std::vector<std::byte> sid;
  if (size > 0
      && ::GetTokenInformation(token, TokenUser, buf.data(), size, &size) != 0)
  {
    // The buffer holds a TOKEN_USER followed by its SID (Win32 contract).
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buf.data());
    const DWORD len = ::GetLengthSid(user->User.Sid);
    const auto* first = static_cast<const std::byte*>(user->User.Sid);
    sid.assign(first, first + len);
  }
  ::CloseHandle(token);
  return sid;
}

[[nodiscard]] bool same_sid(PSID a, std::vector<std::byte>& b) noexcept
{
  return !b.empty() && ::EqualSid(a, b.data()) != 0;
}

[[nodiscard]] std::string sid_text(PSID sid)
{
  LPSTR text = nullptr;
  if (::ConvertSidToStringSidA(sid, &text) == 0 || text == nullptr) {
    return "?";
  }
  const std::unique_ptr<char, LocalFreer> guard {text};
  return std::string {text};
}

}  // namespace

std::string windows_write_access_problem(const std::filesystem::path& path,
                                         std::string_view what)
{
  PSID owner = nullptr;
  PACL dacl = nullptr;
  PSECURITY_DESCRIPTOR sd = nullptr;
  const DWORD rc = ::GetNamedSecurityInfoW(
      path.c_str(),
      SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
      &owner,
      nullptr,
      &dacl,
      nullptr,
      &sd);
  if (rc != ERROR_SUCCESS) {
    return std::format(
        "cannot read the security of its {} '{}' (Win32 error {})",
        what,
        path.string(),
        rc);
  }
  const std::unique_ptr<void, LocalFreer> sd_guard {sd};

  auto user = current_user_sid();
  auto admins = well_known_sid(WinBuiltinAdministratorsSid);
  auto system = well_known_sid(WinLocalSystemSid);
  // NT SERVICE\TrustedInstaller (owner of the Windows directories).
  std::vector<std::byte> installer;
  {
    PSID ti = nullptr;
    if (::ConvertStringSidToSidA(
            "S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464",
            &ti)
        != 0)
    {
      const std::unique_ptr<void, LocalFreer> ti_guard {ti};
      const auto* first = static_cast<const std::byte*>(ti);
      installer.assign(first, first + ::GetLengthSid(ti));
    }
  }
  if (owner == nullptr
      || !(same_sid(owner, user) || same_sid(owner, admins)
           || same_sid(owner, system) || same_sid(owner, installer)))
  {
    return std::format(
        "its {} '{}' is owned by {}, not by the user gtopt runs as, "
        "Administrators, SYSTEM or TrustedInstaller",
        what,
        path.string(),
        owner != nullptr ? sid_text(owner) : std::string {"nobody"});
  }
  if (dacl == nullptr) {
    return std::format("its {} '{}' has no DACL (everyone may modify it)",
                       what,
                       path.string());
  }

  std::array broad {
      well_known_sid(WinWorldSid),
      well_known_sid(WinAuthenticatedUserSid),
      well_known_sid(WinBuiltinUsersSid),
      well_known_sid(WinBuiltinGuestsSid),
      well_known_sid(WinInteractiveSid),
  };
  constexpr ACCESS_MASK write_mask = FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE
      | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;
  for (DWORD i = 0; i < dacl->AceCount; ++i) {
    void* ace = nullptr;
    if (::GetAce(dacl, i, &ace) == 0) {
      continue;
    }
    const auto* header = static_cast<const ACE_HEADER*>(ace);
    if (header->AceType != ACCESS_ALLOWED_ACE_TYPE
        || (header->AceFlags & INHERIT_ONLY_ACE) != 0)
    {
      continue;
    }
    auto* allowed = static_cast<ACCESS_ALLOWED_ACE*>(ace);
    if ((allowed->Mask & write_mask) == 0) {
      continue;
    }
    // SidStart is the first DWORD of the ACE's SID (Win32 ACE layout).
    PSID sid = &allowed->SidStart;
    for (auto& b : broad) {
      if (same_sid(sid, b)) {
        return std::format("its {} '{}' is writable by {}",
                           what,
                           path.string(),
                           sid_text(sid));
      }
    }
  }
  return {};
}

}  // namespace gtopt::platform

#endif  // GTOPT_PLATFORM_WINDOWS

namespace gtopt::platform
{

bool others_can_write(const std::filesystem::path& path) noexcept
{
#if GTOPT_PLATFORM_WINDOWS
  try {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
      return false;
    }
    const bool dir = std::filesystem::is_directory(path, ec);
    return !windows_write_access_problem(path, dir ? "directory" : "file")
                .empty();
  } catch (...) {
    return true;  // could not decide: treat it as unsafe
  }
#else
  std::error_code ec;
  const auto st = std::filesystem::status(path, ec);
  if (ec) {
    return false;
  }
  return (st.permissions() & std::filesystem::perms::others_write)
      != std::filesystem::perms::none;
#endif
}

}  // namespace gtopt::platform
