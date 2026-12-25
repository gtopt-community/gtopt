/**
 * @file      path_sandbox_arrow.hpp
 * @brief     Arrow file open helpers that honour the path sandbox
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Without a sandbox these are exactly `arrow::io::ReadableFile::Open(path)`
 * and `arrow::io::FileOutputStream::Open(path, append)`.  With one, the
 * file is opened through `PathSandbox::open_fd` (openat2 beneath the root)
 * and the fd is handed to Arrow, which owns and closes it.
 */

#pragma once

#if GTOPT_USE_ARROW

#  include <memory>
#  include <string>

#  include <arrow/io/file.h>
#  include <arrow/result.h>
#  include <arrow/status.h>
#  include <fcntl.h>
#  include <gtopt/path_sandbox.hpp>

namespace gtopt
{

[[nodiscard]] inline arrow::Result<std::shared_ptr<arrow::io::ReadableFile>>
sandbox_open_readable(const std::string& path)
{
  if (!path_sandbox_active()) {
    return arrow::io::ReadableFile::Open(path);
  }
  auto fd = sandbox_open_fd(path, O_RDONLY, SandboxAccess::read);
  if (!fd) {
    return arrow::Status::IOError(fd.error());
  }
  return arrow::io::ReadableFile::Open(*fd);
}

[[nodiscard]] inline arrow::Result<std::shared_ptr<arrow::io::FileOutputStream>>
sandbox_open_output(const std::string& path, bool append = false)
{
  if (!path_sandbox_active()) {
    return arrow::io::FileOutputStream::Open(path, append);
  }
  const int flags = O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC);
  auto fd = sandbox_open_fd(path, flags, SandboxAccess::write);
  if (!fd) {
    return arrow::Status::IOError(fd.error());
  }
  return arrow::io::FileOutputStream::Open(*fd);
}

}  // namespace gtopt

#endif  // GTOPT_USE_ARROW
