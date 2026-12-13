/**
 * @file      run_control.hpp
 * @brief     File-based run-control API: who may stop a run, and the mode
 *            of the status file
 * @date      2026-12-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt stops cooperatively when `<output>/sddp_stop_request.json` (the
 * API stop file) or `sddp_options.sentinel_file` exists, and it publishes
 * `<output>/solver_status.json`.  On a shared host (several users or
 * agents, a home on NFS) both files are an interface other principals can
 * reach, so:
 *
 *  - `check_stop_file()` decides whether a stop file is trusted
 *    (`ApiStopAuth`): under `owner` (the default) only a regular file,
 *    not a symlink (lstat), owned by the euid, not world-writable, and
 *    group-writable only when its group is the euid's PRIMARY group
 *    (user private groups: `touch` under umask 002 gives 0664) stops the
 *    run; `any` keeps the legacy existence test.  The content is never
 *    read.  Group membership is not enumerated (getgrgid is neither cheap
 *    nor reliable under NSS/LDAP): the rule trusts the primary group as
 *    the user's own.
 *  - `StopFileWatch` wraps one path + policy and logs ONE warning the
 *    first time it ignores a file (the checks run on every poll).
 *  - `api_status_file_mode()` / `set_api_status_mode()` give the mode of
 *    the status file (`ApiStatusMode`, default 0600), applied by every
 *    status writer (`write_file_atomic` + fchmod, independent of the
 *    umask; the rename never follows a symlink at the target).
 */

#pragma once

#include <atomic>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <gtopt/sddp_enums.hpp>
#include <sys/types.h>

namespace gtopt
{

/// The outcome of one stop-file check.
struct StopFileCheck
{
  /// A directory entry of that name exists (lstat).
  bool present {false};
  /// It stops the run under the policy.
  bool honoured {false};
  /// Why a present file is ignored ("" when honoured or absent).
  std::string reason {};
};

/// Check @p path under @p auth.  Never throws; an unreadable entry
/// counts as absent.
[[nodiscard]] StopFileCheck check_stop_file(const std::filesystem::path& path,
                                            ApiStopAuth auth) noexcept;

/// `check_stop_file()` that logs ONE warning per @p warned flag the first
/// time a present file is ignored (@p what names it in the message).
[[nodiscard]] bool stop_file_requested(const std::filesystem::path& path,
                                       ApiStopAuth auth,
                                       std::atomic<bool>& warned,
                                       std::string_view what) noexcept;

namespace run_control_detail
{
/// Why a regular file with these attributes is NOT trusted under
/// `ApiStopAuth::owner` ("" = trusted): owner != @p euid, world-writable,
/// or group-writable with a group other than @p primary_gid.
[[nodiscard]] std::string owner_policy_problem(unsigned file_uid,
                                               unsigned file_gid,
                                               unsigned mode,
                                               unsigned euid,
                                               unsigned primary_gid);
}  // namespace run_control_detail

/// One stop file + its policy, with a warn-once flag.  Cheap to poll.
class StopFileWatch
{
public:
  StopFileWatch() = default;
  StopFileWatch(std::filesystem::path path,
                ApiStopAuth auth,
                std::string_view what = "stop file");

  StopFileWatch(const StopFileWatch& other);
  StopFileWatch& operator=(const StopFileWatch& other);
  ~StopFileWatch() = default;

  /// True when the file is present and trusted.  An ignored file logs a
  /// warning the first time only.
  [[nodiscard]] bool requested() const noexcept;

  [[nodiscard]] const std::filesystem::path& path() const noexcept
  {
    return m_path_;
  }
  [[nodiscard]] bool empty() const noexcept { return m_path_.empty(); }
  [[nodiscard]] ApiStopAuth auth() const noexcept { return m_auth_; }

private:
  std::filesystem::path m_path_ {};
  ApiStopAuth m_auth_ {ApiStopAuth::owner};
  std::string m_what_ {"stop file"};
  mutable std::atomic<bool> m_warned_ {false};
};

/// The file mode of @p mode (nullopt = the umask / sandbox default).
[[nodiscard]] std::optional<mode_t> api_status_file_mode(
    ApiStatusMode mode) noexcept;

/// Process-wide status-file mode, set once from the planning options
/// before the solve (default `owner`).
void set_api_status_mode(ApiStatusMode mode) noexcept;
[[nodiscard]] ApiStatusMode api_status_mode() noexcept;

/// `api_status_file_mode(api_status_mode())`.
[[nodiscard]] std::optional<mode_t> current_api_status_file_mode() noexcept;

}  // namespace gtopt
