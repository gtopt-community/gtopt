/**
 * @file      spawn.cpp
 * @brief     Run an external program and wait for it (see spawn.hpp)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/platform/spawn.hpp>

#if GTOPT_PLATFORM_WINDOWS
#  include <array>
#  include <filesystem>
#  include <format>
#  include <memory>
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace gtopt::platform
{

std::string windows_quote_arg(std::string_view arg)
{
  if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string_view::npos)
  {
    return std::string {arg};
  }
  std::string out;
  out.reserve(arg.size() + 2);
  out.push_back('"');
  std::size_t backslashes = 0;
  for (const char c : arg) {
    if (c == '\\') {
      ++backslashes;
      continue;
    }
    if (c == '"') {
      // 2n+1 backslashes: n literal ones plus the escape of the quote.
      out.append((2 * backslashes) + 1, '\\');
    } else {
      out.append(backslashes, '\\');
    }
    backslashes = 0;
    out.push_back(c);
  }
  // Before the closing quote every backslash is doubled.
  out.append(2 * backslashes, '\\');
  out.push_back('"');
  return out;
}

std::string windows_command_line(const std::vector<std::string>& argv)
{
  std::string line;
  for (const auto& a : argv) {
    if (!line.empty()) {
      line.push_back(' ');
    }
    line += windows_quote_arg(a);
  }
  return line;
}

#if GTOPT_PLATFORM_WINDOWS

namespace
{

[[nodiscard]] std::wstring utf8_to_wide(std::string_view s)
{
  if (s.empty()) {
    return {};
  }
  const int n = ::MultiByteToWideChar(
      CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<std::size_t>(n), L'\0');
  ::MultiByteToWideChar(
      CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

/// Owns a Win32 HANDLE (CloseHandle on scope exit).
struct HandleCloser
{
  void operator()(void* h) const noexcept
  {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) {
      ::CloseHandle(h);
    }
  }
};
using UniqueHandle = std::unique_ptr<void, HandleCloser>;

[[nodiscard]] std::string last_error_text(std::string_view what)
{
  return std::format("{} failed (Win32 error {})", what, ::GetLastError());
}

/// Owns an initialised PROC_THREAD_ATTRIBUTE_LIST.
class AttributeList
{
public:
  explicit AttributeList(DWORD count)
  {
    SIZE_T size = 0;
    ::InitializeProcThreadAttributeList(nullptr, count, 0, &size);
    m_buffer_.resize(size);
    m_list_ =
        // The buffer is the opaque attribute list (Win32 API contract).
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(m_buffer_.data());
    if (::InitializeProcThreadAttributeList(m_list_, count, 0, &size) == 0) {
      m_list_ = nullptr;
    }
  }
  ~AttributeList()
  {
    if (m_list_ != nullptr) {
      ::DeleteProcThreadAttributeList(m_list_);
    }
  }
  AttributeList(const AttributeList&) = delete;
  AttributeList(AttributeList&&) = delete;
  AttributeList& operator=(const AttributeList&) = delete;
  AttributeList& operator=(AttributeList&&) = delete;

  [[nodiscard]] LPPROC_THREAD_ATTRIBUTE_LIST get() const noexcept
  {
    return m_list_;
  }

private:
  std::vector<std::byte> m_buffer_;
  LPPROC_THREAD_ATTRIBUTE_LIST m_list_ {nullptr};
};

[[nodiscard]] SpawnOutcome spawn_and_wait_impl(
    const std::filesystem::path& program,
    const std::vector<std::string>& args,
    SpawnStdio stdio,
    std::size_t max_output)
{
  SpawnOutcome outcome;
  if (!program.is_absolute()) {
    outcome.error = "program path is not absolute";
    return outcome;
  }

  std::vector<std::string> argv;
  argv.reserve(args.size() + 1);
  argv.push_back(program.string());
  argv.insert(argv.end(), args.begin(), args.end());
  // CreateProcessW may write into the command line buffer: keep it mutable.
  std::wstring cmdline = utf8_to_wide(windows_command_line(argv));

  SECURITY_ATTRIBUTES inheritable {
      .nLength = sizeof(SECURITY_ATTRIBUTES),
      .lpSecurityDescriptor = nullptr,
      .bInheritHandle = TRUE,
  };

  UniqueHandle null_in;
  UniqueHandle null_out;
  UniqueHandle pipe_read;
  UniqueHandle pipe_write;
  std::vector<HANDLE> inherit;

  STARTUPINFOEXW si {};
  si.StartupInfo.cb = sizeof(si);

  if (stdio != SpawnStdio::inherit) {
    null_in.reset(::CreateFileW(L"NUL",
                                GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &inheritable,
                                OPEN_EXISTING,
                                0,
                                nullptr));
    if (null_in.get() == INVALID_HANDLE_VALUE) {
      null_in.release();
      outcome.error = last_error_text("open NUL");
      return outcome;
    }
    si.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = null_in.get();
    inherit.push_back(null_in.get());
    if (stdio == SpawnStdio::null) {
      null_out.reset(::CreateFileW(L"NUL",
                                   GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   &inheritable,
                                   OPEN_EXISTING,
                                   0,
                                   nullptr));
      if (null_out.get() == INVALID_HANDLE_VALUE) {
        null_out.release();
        outcome.error = last_error_text("open NUL");
        return outcome;
      }
      si.StartupInfo.hStdOutput = null_out.get();
      si.StartupInfo.hStdError = null_out.get();
      inherit.push_back(null_out.get());
    } else {
      HANDLE r = nullptr;
      HANDLE w = nullptr;
      if (::CreatePipe(&r, &w, &inheritable, 0) == 0) {
        outcome.error = last_error_text("CreatePipe");
        return outcome;
      }
      pipe_read.reset(r);
      pipe_write.reset(w);
      // Only the write end goes to the child.
      ::SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
      si.StartupInfo.hStdOutput = w;
      si.StartupInfo.hStdError = w;
      inherit.push_back(w);
    }
  }

  // Inherit exactly the handles above, nothing else of gtopt's.
  const AttributeList attrs {1};
  DWORD flags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT;
  if (!inherit.empty() && attrs.get() != nullptr
      && ::UpdateProcThreadAttribute(attrs.get(),
                                     0,
                                     PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                     inherit.data(),
                                     inherit.size() * sizeof(HANDLE),
                                     nullptr,
                                     nullptr)
          != 0)
  {
    si.lpAttributeList = attrs.get();
    flags |= EXTENDED_STARTUPINFO_PRESENT;
  }

  PROCESS_INFORMATION pi {};
  const std::wstring app = program.wstring();
  if (::CreateProcessW(app.c_str(),
                       cmdline.data(),
                       nullptr,
                       nullptr,
                       inherit.empty() ? FALSE : TRUE,
                       flags,
                       nullptr,
                       nullptr,
                       &si.StartupInfo,
                       &pi)
      == 0)
  {
    outcome.error = last_error_text("CreateProcessW");
    return outcome;
  }
  const UniqueHandle process {pi.hProcess};
  const UniqueHandle thread {pi.hThread};

  // The child dies with gtopt (KILL_ON_JOB_CLOSE): the job handle is
  // closed when this process exits, however it exits.  Best effort: a
  // child that cannot be assigned still runs.
  static const UniqueHandle job = []
  {
    UniqueHandle j {::CreateJobObjectW(nullptr, nullptr)};
    if (j) {
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION info {};
      info.BasicLimitInformation.LimitFlags =
          JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      ::SetInformationJobObject(
          j.get(), JobObjectExtendedLimitInformation, &info, sizeof(info));
    }
    return j;
  }();
  if (job) {
    ::AssignProcessToJobObject(job.get(), process.get());
  }
  ::ResumeThread(thread.get());
  outcome.started = true;

  if (stdio == SpawnStdio::capture) {
    pipe_write.reset();  // EOF once the child exits
    std::array<char, 4096> buffer {};
    bool truncated = false;
    while (true) {
      DWORD n = 0;
      if (::ReadFile(pipe_read.get(),
                     buffer.data(),
                     static_cast<DWORD>(buffer.size()),
                     &n,
                     nullptr)
              == 0
          || n == 0)
      {
        break;
      }
      if (!truncated) {
        outcome.output.append(buffer.data(), n);
        if (outcome.output.size() > max_output) {
          outcome.output.resize(max_output);
          outcome.output += "\n... (output truncated) ...\n";
          truncated = true;  // keep draining so the child never blocks
        }
      }
    }
  }

  // No timeout: an external tool runs to completion.
  ::WaitForSingleObject(process.get(), INFINITE);
  DWORD code = 0;
  if (::GetExitCodeProcess(process.get(), &code) != 0) {
    outcome.exit_code = static_cast<int>(code);
  }
  return outcome;
}

}  // namespace

SpawnOutcome spawn_and_wait(const std::filesystem::path& program,
                            const std::vector<std::string>& args,
                            SpawnStdio stdio,
                            std::size_t max_output) noexcept
{
  try {
    return spawn_and_wait_impl(program, args, stdio, max_output);
  } catch (const std::exception& e) {
    SpawnOutcome failed;
    try {
      failed.error = e.what();
    } catch (...) {  // NOLINT(bugprone-empty-catch) best effort
    }
    return failed;
  }
}

#endif  // GTOPT_PLATFORM_WINDOWS

}  // namespace gtopt::platform
