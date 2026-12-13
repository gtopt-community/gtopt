/**
 * @file      run_control.cpp
 * @brief     File-based run-control API: stop-file trust and status mode
 * @date      2026-12-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <array>
#include <atomic>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <gtopt/logging.hpp>
#include <gtopt/platform/file_security.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/run_control.hpp>

#if !GTOPT_PLATFORM_WINDOWS
#  include <pwd.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace gtopt
{

namespace
{

namespace fs = std::filesystem;

/// Mode bits that let a principal other than the owner modify a file.
constexpr unsigned k_group_write = 0020;
constexpr unsigned k_other_write = 0002;

#if !GTOPT_PLATFORM_WINDOWS
/// The primary gid of the effective user (passwd entry, looked up once);
/// the effective gid when the lookup fails.
[[nodiscard]] gid_t effective_primary_gid() noexcept
{
  static const gid_t gid = [] noexcept
  {
    passwd pw {};
    passwd* found = nullptr;
    std::array<char, 4096> buf {};
    if (::getpwuid_r(::geteuid(), &pw, buf.data(), buf.size(), &found) == 0
        && found != nullptr)
    {
      return found->pw_gid;
    }
    return ::getegid();
  }();
  return gid;
}
#endif

[[nodiscard]] StopFileCheck check_owner_policy(const fs::path& path)
{
  StopFileCheck out;
#if GTOPT_PLATFORM_WINDOWS
  std::error_code ec;
  const auto st = fs::symlink_status(path, ec);
  if (ec || !fs::exists(st)) {
    return out;
  }
  out.present = true;
  if (fs::is_symlink(st)) {
    out.reason = "it is a symbolic link";
    return out;
  }
  if (!fs::is_regular_file(st)) {
    out.reason = "it is not a regular file";
    return out;
  }
  if (platform::others_can_write(path)) {
    out.reason = "other users may modify it";
    return out;
  }
#else
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0) {
    return out;  // absent (or unreadable directory): no stop
  }
  out.present = true;
  if (S_ISLNK(st.st_mode)) {
    out.reason = "it is a symbolic link";
    return out;
  }
  if (!S_ISREG(st.st_mode)) {
    out.reason = "it is not a regular file";
    return out;
  }
  out.reason = run_control_detail::owner_policy_problem(
      static_cast<unsigned>(st.st_uid),
      static_cast<unsigned>(st.st_gid),
      static_cast<unsigned>(st.st_mode),
      static_cast<unsigned>(::geteuid()),
      static_cast<unsigned>(effective_primary_gid()));
  if (!out.reason.empty()) {
    return out;
  }
#endif
  out.honoured = true;
  return out;
}

}  // namespace

std::string run_control_detail::owner_policy_problem(unsigned file_uid,
                                                     unsigned file_gid,
                                                     unsigned mode,
                                                     unsigned euid,
                                                     unsigned primary_gid)
{
  if (file_uid != euid) {
    return std::format(
        "it is owned by uid {}, not by the user running gtopt (uid {})",
        file_uid,
        euid);
  }
  const unsigned perms = mode & 07777U;
  if ((perms & k_other_write) != 0) {
    return std::format("it is writable by others (mode {:04o}; use chmod 600)",
                       perms);
  }
  if ((perms & k_group_write) != 0 && file_gid != primary_gid) {
    return std::format(
        "it is writable by group {}, which is not the user's own group (gid "
        "{}) (mode {:04o}; use chmod 600)",
        file_gid,
        primary_gid,
        perms);
  }
  return {};
}

namespace
{

std::atomic<ApiStatusMode>& status_mode_slot() noexcept
{
  static std::atomic<ApiStatusMode> slot {ApiStatusMode::owner};
  return slot;
}

}  // namespace

StopFileCheck check_stop_file(const fs::path& path, ApiStopAuth auth) noexcept
{
  if (path.empty()) {
    return {};
  }
  try {
    if (auth == ApiStopAuth::any) {
      // Legacy: existence, following symlinks.
      std::error_code ec;
      const bool exists = fs::exists(path, ec);
      return StopFileCheck {
          .present = exists,
          .honoured = exists,
      };
    }
    return check_owner_policy(path);
  } catch (...) {
    return {};
  }
}

StopFileWatch::StopFileWatch(fs::path path,
                             ApiStopAuth auth,
                             std::string_view what)
    : m_path_(std::move(path))
    , m_auth_(auth)
    , m_what_(what)
{
}

StopFileWatch::StopFileWatch(const StopFileWatch& other)
    : m_path_(other.m_path_)
    , m_auth_(other.m_auth_)
    , m_what_(other.m_what_)
    , m_warned_(other.m_warned_.load(std::memory_order_relaxed))
{
}

StopFileWatch& StopFileWatch::operator=(const StopFileWatch& other)
{
  if (this != &other) {
    m_path_ = other.m_path_;
    m_auth_ = other.m_auth_;
    m_what_ = other.m_what_;
    m_warned_.store(other.m_warned_.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
  }
  return *this;
}

bool StopFileWatch::requested() const noexcept
{
  return stop_file_requested(m_path_, m_auth_, m_warned_, m_what_);
}

bool stop_file_requested(const fs::path& path,
                         ApiStopAuth auth,
                         std::atomic<bool>& warned,
                         std::string_view what) noexcept
{
  if (path.empty()) {
    return false;
  }
  const auto check = check_stop_file(path, auth);
  if (check.present && !check.honoured
      && !warned.exchange(true, std::memory_order_acq_rel))
  {
    try {
      SPDLOG_WARN(
          "run control: {} {} ignored: {} (sddp_options.api_stop_auth = "
          "owner trusts only your own regular file, not writable by others "
          "nor by a group other than your own primary group; e.g. "
          "`run_gtopt --stop <output_dir>` writes it 0600)",
          what,
          path.string(),
          check.reason);
    } catch (...) {  // NOLINT(bugprone-empty-catch)
      // logging failed: the file is ignored all the same
    }
  }
  return check.honoured;
}

std::optional<mode_t> api_status_file_mode(ApiStatusMode mode) noexcept
{
  switch (mode) {
    case ApiStatusMode::owner:
      return mode_t {0600};
    case ApiStatusMode::group:
      return mode_t {0640};
    case ApiStatusMode::umask:
      return std::nullopt;
  }
  return mode_t {0600};
}

void set_api_status_mode(ApiStatusMode mode) noexcept
{
  status_mode_slot().store(mode, std::memory_order_release);
}

ApiStatusMode api_status_mode() noexcept
{
  return status_mode_slot().load(std::memory_order_acquire);
}

std::optional<mode_t> current_api_status_file_mode() noexcept
{
  return api_status_file_mode(api_status_mode());
}

}  // namespace gtopt
