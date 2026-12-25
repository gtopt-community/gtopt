/**
 * @file      staged_output.cpp
 * @brief     Result streams under a staging name (gtopt_core)
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Moved out of confidential_mode.cpp (libgtopt) so that file_io and the
 * Arrow/CSV writers can live in gtopt_core; the sealing policy comes in
 * through `OutputSealHook` (staged_output.hpp).
 */

#include <atomic>
#include <cerrno>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>

#if GTOPT_USE_ARROW
#  include <arrow/io/file.h>
#  include <arrow/io/interfaces.h>
#  include <arrow/io/memory.h>
#  include <arrow/result.h>
#  include <arrow/status.h>
#endif
#include <fcntl.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/output_hash_registry.hpp>
#include <gtopt/path_sandbox.hpp>
#if GTOPT_USE_ARROW
#  include <gtopt/path_sandbox_arrow.hpp>
#endif
#include <gtopt/platform/file_ops.hpp>
#include <gtopt/platform/posix_io.hpp>
#include <gtopt/staged_output.hpp>
#include <gtopt/temp_registry.hpp>
#if !GTOPT_USE_ARROW
#  include <cstring>
#endif
#include <unistd.h>

namespace gtopt
{

namespace fs = std::filesystem;

namespace
{

[[nodiscard]] std::atomic<const OutputSealHook*>& staged_hook_slot() noexcept
{
  constinit static std::atomic<const OutputSealHook*> hook {nullptr};
  return hook;
}

[[nodiscard]] std::atomic<bool>& staged_anonymous_slot() noexcept
{
  constinit static std::atomic<bool> on {false};
  return on;
}

/// O_TMPFILE in the directory of @p path (through the sandbox when one is
/// active); -1 when unsupported, with one WARNING per process.
[[nodiscard]] int staged_open_anonymous(const std::string& path) noexcept
{
  const auto dir = fs::path {path}.parent_path();
  int fd = -1;
  int err = 0;
  if (path_sandbox_active()) {
#ifdef O_TMPFILE
    auto r = sandbox_open_fd(dir.empty() ? fs::path {"."} : dir,
                             O_TMPFILE | O_WRONLY,
                             SandboxAccess::write);
    fd = r ? *r : -1;
    err = r ? 0 : EOPNOTSUPP;
#else
    err = EOPNOTSUPP;
#endif
  } else {
    fd = open_anonymous_temp(dir);
    err = fd < 0 ? errno : 0;
  }
  if (fd < 0) {
    static std::atomic<bool> warned {false};
    if (!warned.exchange(true)) {
      try {
        SPDLOG_WARN(
            "output_anonymous_staging: O_TMPFILE is not available in {} ({}); "
            "result files are staged under hidden .<name>.tmp names instead "
            "(removed on exit; a SIGKILL leaves them to the next run's sweep)",
            dir.string(),
            std::error_code {err, std::generic_category()}.message());
      } catch (...) {  // NOLINT(bugprone-empty-catch)
        // a log line is not worth a terminate
      }
    }
  }
  return fd;
}

#if GTOPT_USE_ARROW

/// The output stream of @p path, writing to @p disk_path (the final name,
/// or its staging name) while the policy, sealing role and certificate
/// entry follow @p path, updated to the final file name.
std::expected<OutputStreamPtr, std::string> staged_open_output_at(
    std::string& path,
    bool confidential,
    std::string& disk_path,
    std::shared_ptr<const StagedOutputStream::AnonymousFile>* anonymous)
{
  const auto* hook = output_seal_hook();
  const auto policy = hook != nullptr ? hook->policy(path, confidential)
                                      : StagedOutputPolicy::plain;
  if (policy == StagedOutputPolicy::omitted) {
    // A price-revealing output with `confidential_audit = omit`: the
    // bytes go nowhere.
    disk_path.clear();
    return std::make_shared<arrow::io::MockOutputStream>();
  }
  const bool sealed = policy == StagedOutputPolicy::sealed;
  const std::string plain_path = path;
  if (sealed) {
    path += hook->sealed_suffix;
  }
  disk_path = staging_path_of(path).string();
  arrow::Result<std::shared_ptr<arrow::io::FileOutputStream>> file =
      arrow::Status::UnknownError("not opened");
  if (anonymous != nullptr) {
    // Anonymous staging: an O_TMPFILE inode in the target directory,
    // named only at the commit.  Our descriptor is kept for the link;
    // Arrow owns a dup.
    if (const int fd = staged_open_anonymous(path); fd >= 0) {
      *anonymous =
          std::make_shared<const StagedOutputStream::AnonymousFile>(fd);
      const int dupfd = platform::dup_fd_cloexec(fd);
      if (dupfd < 0) {
        anonymous->reset();
      } else {
        file = arrow::io::FileOutputStream::Open(dupfd);
        if (!file.ok()) {
          anonymous->reset();
        }
      }
    }
  }
  if (!file.ok()) {
    file = sandbox_open_output(disk_path);
  }
  if (!file.ok()) {
    return std::unexpected(file.status().ToString());
  }
  auto hashed = output_cert::hashing_stream(*file, disk_path);
  if (!sealed) {
    return hashed;
  }
  return hook->seal(std::move(hashed), plain_path);
}

#else  // GTOPT_USE_ARROW — the native sinks (issue #1053)

namespace
{

/// A sink that writes to an owned fd (the no-Arrow stand-in for Arrow's
/// FileOutputStream over a descriptor).
class FdOutputSink final : public OutputSink
{
public:
  explicit FdOutputSink(int fd) noexcept
      : m_fd_(fd)
  {
  }
  FdOutputSink(const FdOutputSink&) = delete;
  FdOutputSink& operator=(const FdOutputSink&) = delete;
  FdOutputSink(FdOutputSink&&) = delete;
  FdOutputSink& operator=(FdOutputSink&&) = delete;
  ~FdOutputSink() override
  {
    if (m_fd_ >= 0) {
      std::ignore = ::close(m_fd_);
    }
  }

  auto write(std::string_view bytes)
      -> std::expected<void, std::string> override
  {
    if (m_fd_ < 0) {
      return std::unexpected(std::string {"write on a closed sink"});
    }
    std::size_t done = 0;
    while (done < bytes.size()) {
      const auto n = ::write(m_fd_, bytes.data() + done, bytes.size() - done);
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        return std::unexpected(
            std::format("write failed: {}", std::strerror(errno)));
      }
      done += static_cast<std::size_t>(n);
    }
    return {};
  }

  auto close() -> std::expected<void, std::string> override
  {
    if (m_fd_ >= 0) {
      if (::close(m_fd_) < 0) {
        m_fd_ = -1;
        return std::unexpected(
            std::format("close failed: {}", std::strerror(errno)));
      }
      m_fd_ = -1;
    }
    m_closed_ = true;
    return {};
  }

  void abort() noexcept override
  {
    if (m_fd_ >= 0) {
      std::ignore = ::close(m_fd_);
      m_fd_ = -1;
    }
    m_closed_ = true;
  }

  [[nodiscard]] auto closed() const noexcept -> bool override
  {
    return m_closed_;
  }

private:
  int m_fd_;
  bool m_closed_ {false};
};

/// A sink that accepts and discards bytes (an omitted output).
class DiscardSink final : public OutputSink
{
public:
  auto write(std::string_view /*bytes*/)
      -> std::expected<void, std::string> override
  {
    return {};
  }
  auto close() -> std::expected<void, std::string> override
  {
    m_closed_ = true;
    return {};
  }
  void abort() noexcept override { m_closed_ = true; }
  [[nodiscard]] auto closed() const noexcept -> bool override
  {
    return m_closed_;
  }

private:
  bool m_closed_ {false};
};

/// Open @p disk_path for writing through the sandbox; the sink owns the fd.
[[nodiscard]] auto sandbox_open_sink(const std::string& disk_path)
    -> std::expected<OutputStreamPtr, std::string>
{
  const int flags = O_WRONLY | O_CREAT | O_TRUNC;
  auto fd = sandbox_open_fd(disk_path, flags, SandboxAccess::write);
  if (!fd) {
    return std::unexpected(fd.error());
  }
  return std::make_shared<FdOutputSink>(*fd);
}

}  // namespace

std::expected<OutputStreamPtr, std::string> staged_open_output_at(
    std::string& path,
    bool confidential,
    std::string& disk_path,
    std::shared_ptr<const StagedOutputStream::AnonymousFile>* anonymous)
{
  const auto* hook = output_seal_hook();
  const auto policy = hook != nullptr ? hook->policy(path, confidential)
                                      : StagedOutputPolicy::plain;
  if (policy == StagedOutputPolicy::omitted) {
    // A price-revealing output with `confidential_audit = omit`: the
    // bytes go nowhere.
    disk_path.clear();
    return std::make_shared<DiscardSink>();
  }
  const bool sealed = policy == StagedOutputPolicy::sealed;
  const std::string plain_path = path;
  if (sealed) {
    path += hook->sealed_suffix;
  }
  disk_path = staging_path_of(path).string();
  std::expected<OutputStreamPtr, std::string> file {
      std::unexpected(std::string {"not opened"})};
  if (anonymous != nullptr) {
    // Anonymous staging: an O_TMPFILE inode in the target directory,
    // named only at the commit.  Our descriptor is kept for the link; the
    // sink owns a dup.
    if (const int fd = staged_open_anonymous(path); fd >= 0) {
      *anonymous =
          std::make_shared<const StagedOutputStream::AnonymousFile>(fd);
      const int dupfd = platform::dup_fd_cloexec(fd);
      if (dupfd < 0) {
        anonymous->reset();
      } else {
        file = std::make_shared<FdOutputSink>(dupfd);
      }
    }
  }
  if (!file) {
    file = sandbox_open_sink(disk_path);
  }
  if (!file) {
    return std::unexpected(std::move(file.error()));
  }
  auto hashed = output_cert::hashing_stream(std::move(*file), disk_path);
  if (!sealed) {
    return hashed;
  }
  return hook->seal(std::move(hashed), plain_path);
}

#endif  // GTOPT_USE_ARROW

}  // namespace

void set_output_seal_hook(const OutputSealHook* hook) noexcept
{
  staged_hook_slot().store(hook, std::memory_order_release);
}

const OutputSealHook* output_seal_hook() noexcept
{
  return staged_hook_slot().load(std::memory_order_acquire);
}

fs::path staging_path_of(const fs::path& final_path)
{
  return final_path.parent_path()
      / std::format(".{}.tmp", final_path.filename().string());
}

std::expected<StagedOutputStream, std::string> open_staged_output_stream(
    std::string_view path, bool confidential)
{
  StagedOutputStream out {
      .stream = {}, .path = std::string {path}, .staging = {}};
  auto stream = staged_open_output_at(
      out.path,
      confidential,
      out.staging,
      output_anonymous_staging_effective() ? &out.anonymous : nullptr);
  if (!stream) {
    if (!out.staging.empty()) {
      std::error_code ec;
      fs::remove(out.staging, ec);
    }
    return std::unexpected(std::move(stream.error()));
  }
  out.stream = std::move(*stream);
  if (!out.anonymous) {
    // removed on every exit path until committed or abandoned
    temp_registry::track(out.staging);
  }
  return out;
}

StagedOutputStream::AnonymousFile::~AnonymousFile()
{
  if (fd >= 0) {
    std::ignore = ::close(fd);
  }
}

void set_output_anonymous_staging(bool on) noexcept
{
  staged_anonymous_slot().store(on, std::memory_order_relaxed);
}

bool output_anonymous_staging_effective() noexcept
{
  if (staged_anonymous_slot().load(std::memory_order_relaxed)) {
    return true;
  }
  const auto* hook = output_seal_hook();
  return hook != nullptr && hook->force_anonymous();
}

std::expected<void, std::string> keep_staged_output(
    const StagedOutputStream& out)
{
  temp_registry::untrack(out.staging);
  if (!out.anonymous || out.staging.empty()) {
    return {};
  }
  return link_anonymous_temp(out.anonymous->fd, out.staging);
}

std::expected<void, std::string> commit_staged_output(
    const StagedOutputStream& out)
{
  if (out.staging.empty()) {
    return {};  // omitted output: nothing on disk
  }
  if (out.anonymous) {
    if (auto linked = link_anonymous_temp(out.anonymous->fd, out.path); !linked)
    {
      return std::unexpected(std::move(linked.error()));
    }
  } else if (const auto ec = platform::replace_file(out.staging, out.path); ec)
  {
    return std::unexpected(std::format(
        "cannot rename '{}' to '{}': {}", out.staging, out.path, ec.message()));
  }
  output_cert::OutputHashRegistry::instance().rename(out.staging, out.path);
  temp_registry::untrack(out.staging);
  return {};
}

void abandon_staged_output(const StagedOutputStream& out) noexcept
{
  if (out.stream && !out.stream->closed()) {
#if GTOPT_USE_ARROW
    std::ignore = out.stream->Close();
#else
    std::ignore = out.stream->close();
#endif
  }
  if (out.staging.empty()) {
    return;
  }
  try {
    std::error_code ec;
    fs::remove(out.staging, ec);
    output_cert::OutputHashRegistry::instance().forget(out.staging);
    temp_registry::untrack(out.staging);
  } catch (const std::exception& e) {
    SPDLOG_ERROR("cannot drop staged output '{}': {}", out.staging, e.what());
  }
}

}  // namespace gtopt
