/**
 * @file      path_sandbox.cpp
 * @brief     Opt-in path sandbox (see path_sandbox.hpp)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <gtopt/closed_runtime.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/platform/posix_io.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/std_compat.hpp>

#if GTOPT_PLATFORM_POSIX
#  include <sys/stat.h>
#  include <sys/syscall.h>
#  include <unistd.h>
#endif

#if defined(__linux__) && __has_include(<linux/openat2.h>) \
    && defined(SYS_openat2)
#  include <linux/openat2.h>
#  define GTOPT_HAVE_OPENAT2 1
#else
#  define GTOPT_HAVE_OPENAT2 0
#endif

namespace gtopt
{

namespace fs = std::filesystem;

namespace
{

/// Absolute, lexically normal, without a trailing empty filename.
[[nodiscard]] fs::path normal_absolute(const fs::path& p)
{
  std::error_code ec;
  auto abs = fs::absolute(p, ec);
  if (ec) {
    abs = p;
  }
  abs = abs.lexically_normal();
  if (!abs.has_filename() && abs.has_parent_path() && abs != abs.root_path()) {
    abs = abs.parent_path();
  }
  return abs;
}

[[nodiscard]] std::string sandbox_errno_text(int err)
{
  return std::error_code(err, std::generic_category()).message();
}

/// Closes the fd on scope exit.
struct FdGuard
{
  int fd {-1};
  FdGuard() = default;
  explicit FdGuard(int f) noexcept
      : fd(f)
  {
  }
  FdGuard(const FdGuard&) = delete;
  FdGuard& operator=(const FdGuard&) = delete;
  FdGuard(FdGuard&&) = delete;
  FdGuard& operator=(FdGuard&&) = delete;
  ~FdGuard()
  {
    if (fd >= 0) {
      platform::close_fd(fd);
    }
  }
  [[nodiscard]] int release() noexcept { return std::exchange(fd, -1); }
};

/// TEST-ONLY switch: behave as if the kernel had no openat2.
[[maybe_unused]] std::atomic<bool>& sandbox_force_no_openat2() noexcept
{
  static std::atomic<bool> flag {false};
  return flag;
}

[[maybe_unused]] [[nodiscard]] bool sandbox_no_openat2() noexcept
{
#ifdef GTOPT_TEST_HOOKS
  return sandbox_force_no_openat2().load(std::memory_order_relaxed);
#else
  return false;
#endif
}

#if GTOPT_PLATFORM_POSIX
/// `openat2(dirfd, rel, RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS)`.
/// Returns -1 with errno set; errno ENOSYS when the kernel (or the build)
/// lacks openat2.
[[nodiscard]] int openat2_beneath(int dirfd,
                                  const char* rel,
                                  int flags,
                                  unsigned mode) noexcept
{
#  if GTOPT_HAVE_OPENAT2
  open_how how {};
  how.flags = static_cast<std::uint64_t>(flags);
  // open(2) flags are a signed int by POSIX; O_* are int constants.
  // NOLINTNEXTLINE(bugprone-signed-bitwise)
  how.mode = (flags & O_CREAT) != 0 ? mode : 0U;
  how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
  // syscall/open/openat are variadic C APIs by POSIX; there is no
  // non-variadic equivalent, hence the pro-type-vararg NOLINTs below.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  const auto rc = ::syscall(SYS_openat2, dirfd, rel, &how, sizeof(how));
  return static_cast<int>(rc);
#  else
  (void)dirfd;
  (void)rel;
  (void)flags;
  (void)mode;
  errno = ENOSYS;
  return -1;
#  endif
}
#endif

}  // namespace

bool path_is_beneath(const fs::path& path, const fs::path& root)
{
  if (root.empty()) {
    return false;
  }
  const auto p = path.lexically_normal();
  const auto r = root.lexically_normal();
  auto pit = p.begin();
  for (const auto& rc : r) {
    if (rc.empty()) {
      continue;  // trailing separator
    }
    if (pit == p.end() || *pit != rc) {
      return false;
    }
    ++pit;
  }
  return true;
}

std::optional<std::string> unsafe_relative_path(std::string_view rel)
{
  if (rel.empty()) {
    return std::string {"is empty"};
  }
  if (rel.contains('\0')) {
    return std::string {"contains a NUL byte"};
  }
  const fs::path p {rel};
  if (p.is_absolute() || p.has_root_name() || p.has_root_directory()) {
    return std::string {"is absolute (must be relative)"};
  }
  if (std::ranges::any_of(p, [](const fs::path& c) { return c == ".."; })) {
    return std::string {"has a '..' component"};
  }
  return std::nullopt;
}

namespace
{
/// Why @p name cannot be a Windows file name (Win32 naming rules): one of
/// `< > : " | ? *` or a control character, a trailing dot or space, or a
/// reserved device name (CON, PRN, AUX, NUL, COM1-9, LPT1-9, with or
/// without an extension).  Checked on Windows only, where creating such a
/// directory fails late ("Invalid argument") or names a device
/// (`[[maybe_unused]]`: the call sits under `if constexpr`).
[[maybe_unused]] std::optional<std::string> windows_unsafe_file_name(
    std::string_view name)
{
  constexpr std::string_view reserved_chars = R"(<>:"|?*)";
  if (std::ranges::any_of(name,
                          [&](char c)
                          {
                            return static_cast<unsigned char>(c) < 0x20
                                || reserved_chars.contains(c);
                          }))
  {
    return std::string {
        R"(contains a character Windows forbids in a file name (< > : " | ? * or a control character))"};
  }
  if (!name.empty() && (name.back() == '.' || name.back() == ' ')) {
    return std::string {"ends with a dot or a space (not kept by Windows)"};
  }
  std::string stem {name.substr(0, name.find('.'))};
  std::ranges::transform(stem,
                         stem.begin(),
                         [](unsigned char c)
                         { return static_cast<char>(std::toupper(c)); });
  constexpr std::array<std::string_view, 4> devices {
      "CON", "PRN", "AUX", "NUL"};
  const bool numbered = stem.size() == 4
      && (stem.starts_with("COM") || stem.starts_with("LPT")) && stem[3] >= '1'
      && stem[3] <= '9';
  if (numbered || std::ranges::contains(devices, std::string_view {stem})) {
    return std::format("is the reserved Windows device name '{}'", stem);
  }
  return std::nullopt;
}
}  // namespace

std::optional<std::string> unsafe_path_component(std::string_view name)
{
  if (auto why = unsafe_relative_path(name)) {
    return why;
  }
  if (name.find_first_of("/\\") != std::string_view::npos) {
    return std::string {"contains a path separator"};
  }
  if (name == ".") {
    return std::string {"is '.'"};
  }
  if constexpr (platform::is_windows) {
    if (auto why = windows_unsafe_file_name(name)) {
      return why;
    }
  }
  return std::nullopt;
}

// ── Impl ────────────────────────────────────────────────────────────────

struct PathSandbox::Impl
{
  struct Root
  {
    fs::path lexical {};
    fs::path canonical {};
    int fd {-1};
    bool writable {false};
  };

  std::vector<Root> roots {};  ///< [0] is the read-write root
  bool no_symlinks {false};

  Impl() = default;
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;
  ~Impl()
  {
    for (const auto& r : roots) {
      if (r.fd >= 0) {
        platform::close_fd(r.fd);
      }
    }
  }

  struct Resolved
  {
    fs::path abs {};
    fs::path canonical {};
    std::size_t root {0};  ///< index of the root holding `canonical`
  };

  [[nodiscard]] static bool allowed(const Root& r, SandboxAccess access)
  {
    return access == SandboxAccess::read || r.writable;
  }

  [[nodiscard]] std::expected<Resolved, std::string> resolve(
      const fs::path& path, SandboxAccess access) const
  {
    if (path.empty()) {
      return std::unexpected(std::string {"path sandbox: empty path"});
    }
    const auto abs = normal_absolute(path);
    const auto* const verb = access == SandboxAccess::write ? "write" : "read";

    // 1. Lexically beneath a root allowed for this access?
    const Root* base = nullptr;
    fs::path base_dir;
    for (const auto& r : roots) {
      if (!allowed(r, access)) {
        continue;
      }
      for (const auto* cand : {&r.lexical, &r.canonical}) {
        if (path_is_beneath(abs, *cand)) {
          base = &r;
          base_dir = *cand;
          break;
        }
      }
      if (base != nullptr) {
        break;
      }
    }
    if (base == nullptr) {
      const bool in_read_only =
          std::ranges::any_of(roots,
                              [&](const Root& r)
                              {
                                return !r.writable
                                    && (path_is_beneath(abs, r.lexical)
                                        || path_is_beneath(abs, r.canonical));
                              });
      if (access == SandboxAccess::write && in_read_only) {
        return std::unexpected(std::format(
            "path sandbox: refusing to write '{}': it is below a read-only "
            "root (writes must stay beneath '{}')",
            abs.string(),
            roots.front().lexical.string()));
      }
      return std::unexpected(std::format(
          "path sandbox: refusing to {} '{}': outside the sandbox root '{}'",
          verb,
          abs.string(),
          roots.front().lexical.string()));
    }

    std::error_code ec;
    // 2. No symlink at all below the root when asked so.
    if (no_symlinks) {
      auto cur = base_dir;
      for (const auto& comp : abs.lexically_relative(base_dir)) {
        if (comp.empty() || comp == ".") {
          continue;
        }
        cur /= comp;
        const auto st = fs::symlink_status(cur, ec);
        if (ec || !fs::exists(st)) {
          break;
        }
        if (fs::is_symlink(st)) {
          return std::unexpected(std::format(
              "path sandbox: refusing to {} '{}': '{}' is a symlink and "
              "symlinks are refused (--sandbox-no-symlinks)",
              verb,
              abs.string(),
              cur.string()));
        }
      }
    }

    // 3. A written file is never followed through a symlink.
    if (access == SandboxAccess::write) {
      const auto st = fs::symlink_status(abs, ec);
      if (!ec && fs::is_symlink(st)) {
        return std::unexpected(
            std::format("path sandbox: refusing to write '{}': it is a symlink",
                        abs.string()));
      }
    }

    // 4. Where does it really point?  Must stay beneath an allowed root.
    auto canonical = fs::weakly_canonical(abs, ec);
    if (ec) {
      return std::unexpected(std::format(
          "path sandbox: cannot resolve '{}': {}", abs.string(), ec.message()));
    }
    for (std::size_t i = 0; i < roots.size(); ++i) {
      if (allowed(roots[i], access)
          // cppcheck-suppress accessMoved ; moved only on the return path
          && path_is_beneath(canonical, roots[i].canonical))
      {
        return Resolved {
            .abs = abs,
            .canonical = std::move(canonical),
            .root = i,
        };
      }
    }
    return std::unexpected(std::format(
        "path sandbox: refusing to {} '{}': it resolves to '{}', outside the "
        "sandbox (symlink escape)",
        verb,
        abs.string(),
        canonical.string()));
  }
};

PathSandbox::PathSandbox(std::shared_ptr<const Impl> impl) noexcept
    : m_impl_(std::move(impl))
{
}

std::expected<PathSandbox, std::string> PathSandbox::create(
    const PathSandboxConfig& config)
{
  if (config.root.empty()) {
    return std::unexpected(std::string {"path sandbox: empty root"});
  }
#if GTOPT_PLATFORM_WINDOWS
  // Not ported (docs/design/windows-port.md, sections 3.4 and M6): no
  // openat2 / O_NOFOLLOW-by-handle equivalent yet, so refuse rather than
  // confine with a weaker, racy check.
  return std::unexpected(std::string {
      "path sandbox (--sandbox-root / GTOPT_SANDBOX_ROOT) is not available "
      "on Windows yet (docs/design/windows-port.md, milestone M6)"});
#else
  auto impl = std::make_shared<Impl>();
  impl->no_symlinks = config.no_symlinks;

  const auto add_root = [&](const fs::path& p,
                            bool writable) -> std::expected<void, std::string>
  {
    std::error_code ec;
    const auto lexical = normal_absolute(p);
    if (!fs::is_directory(lexical, ec)) {
      return std::unexpected(
          std::format("path sandbox: root '{}' is not an existing directory",
                      lexical.string()));
    }
    auto canonical = fs::canonical(lexical, ec);
    if (ec) {
      return std::unexpected(
          std::format("path sandbox: cannot resolve '{}': {}",
                      lexical.string(),
                      ec.message()));
    }
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg)
    const int fd =
        ::open(canonical.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    if (fd < 0) {
      return std::unexpected(std::format("path sandbox: cannot open '{}': {}",
                                         canonical.string(),
                                         sandbox_errno_text(errno)));
    }
    impl->roots.push_back(Impl::Root {
        .lexical = lexical,
        .canonical = std::move(canonical),
        .fd = fd,
        .writable = writable,
    });
    return {};
  };

  if (auto r = add_root(config.root, /*writable=*/true); !r) {
    return std::unexpected(r.error());
  }
  for (const auto& rr : config.read_roots) {
    if (rr.empty()) {
      continue;
    }
    if (auto r = add_root(rr, /*writable=*/false); !r) {
      return std::unexpected(r.error());
    }
  }
  return PathSandbox {std::move(impl)};
#endif
}

std::expected<fs::path, std::string> PathSandbox::check(
    const fs::path& path, SandboxAccess access) const
{
  auto r = m_impl_->resolve(path, access);
  if (!r) {
    return std::unexpected(std::move(r.error()));
  }
  return std::move(r->abs);
}

std::expected<int, std::string> PathSandbox::open_fd(const fs::path& path,
                                                     int flags,
                                                     SandboxAccess access) const
{
#if GTOPT_PLATFORM_WINDOWS
  // Unreachable: PathSandbox::create refuses on Windows.
  std::ignore = path;
  std::ignore = flags;
  std::ignore = access;
  return std::unexpected(
      std::string {"path sandbox is not available on Windows yet"});
#else
  auto res = m_impl_->resolve(path, access);
  if (!res) {
    return std::unexpected(std::move(res.error()));
  }
  const auto& root = m_impl_->roots[res->root];
  auto rel = res->canonical.lexically_relative(root.canonical);
  if (rel.empty()) {
    rel = ".";
  }

  // open(2) flags are a signed int by POSIX and the O_* constants are
  // int: the flag arithmetic below cannot use unsigned operands.
  // NOLINTBEGIN(bugprone-signed-bitwise)
  flags |= O_CLOEXEC;
  if (access == SandboxAccess::write) {
    flags |= O_NOFOLLOW;
  }

  const auto try_open = [&](int f) -> int
  {
    if (!sandbox_no_openat2()) {
      const int fd =
          openat2_beneath(root.fd, rel.c_str(), f, k_sandbox_file_mode);
      if (fd >= 0 || errno != ENOSYS) {
        return fd;
      }
    }
    // No openat2: walk the checked canonical path from the root's fd
    // without following any symlink, so a component swapped for a symlink
    // after the check cannot redirect the open (#1214; the old
    // `::open(canonical)` followed it).
    return detail::sandbox_openat_nofollow(
        root.fd, rel, f, k_sandbox_file_mode);
  };

  // Create exclusively first so a new file is known to be ours and gets
  // the sandbox mode regardless of the umask.
  bool created = false;
  int fd = -1;
  if ((flags & O_CREAT) != 0 && (flags & O_EXCL) == 0) {
    fd = try_open(flags | O_EXCL);
    if (fd >= 0) {
      created = true;
    } else if (errno == EEXIST) {
      fd = try_open(flags & ~O_CREAT);
    }
  } else {
    fd = try_open(flags);
    created = fd >= 0 && (flags & O_CREAT) != 0;
  }
  // NOLINTEND(bugprone-signed-bitwise)
  if (fd < 0) {
    const int err = errno;
    if (err == ELOOP || err == EXDEV) {
      return std::unexpected(std::format(
          "path sandbox: refusing to open '{}': a symlink appeared in the "
          "path after it was checked",
          res->abs.string()));
    }
    return std::unexpected(std::format(
        "cannot open '{}': {}", res->abs.string(), sandbox_errno_text(err)));
  }
  if (created) {
    (void)::fchmod(fd, k_sandbox_file_mode);
  }
  return fd;
#endif
}

std::expected<void, std::string> PathSandbox::create_directories(
    const fs::path& path) const
{
#if GTOPT_PLATFORM_WINDOWS
  // Unreachable: PathSandbox::create refuses on Windows.
  std::ignore = path;
  return std::unexpected(
      std::string {"path sandbox is not available on Windows yet"});
#else
  auto res = m_impl_->resolve(path, SandboxAccess::write);
  if (!res) {
    return std::unexpected(std::move(res.error()));
  }
  const auto& root = m_impl_->roots[res->root];
  const auto rel = res->canonical.lexically_relative(root.canonical);

  FdGuard dir {::dup(root.fd)};
  if (dir.fd < 0) {
    return std::unexpected(
        std::format("path sandbox: dup: {}", sandbox_errno_text(errno)));
  }
  fs::path walked = root.canonical;
  for (const auto& comp : rel) {
    if (comp.empty() || comp == ".") {
      continue;
    }
    walked /= comp;
    constexpr int dflags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    int next = ::openat(dir.fd, comp.c_str(), dflags);
    if (next < 0 && errno == ENOENT) {
      const bool made =
          ::mkdirat(dir.fd, comp.c_str(), k_sandbox_dir_mode) == 0;
      if (!made && errno != EEXIST) {
        return std::unexpected(std::format("cannot create directory '{}': {}",
                                           walked.string(),
                                           sandbox_errno_text(errno)));
      }
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
      next = ::openat(dir.fd, comp.c_str(), dflags);
      // Only a directory made here gets the sandbox mode: one that a
      // concurrent writer created first (EEXIST) keeps its own.
      if (next >= 0 && made) {
        (void)::fchmod(next, k_sandbox_dir_mode);
      }
    }
    if (next < 0) {
      const int err = errno;
      if (err == ELOOP) {
        return std::unexpected(std::format(
            "path sandbox: refusing to create '{}': '{}' is a symlink",
            res->abs.string(),
            walked.string()));
      }
      return std::unexpected(std::format("cannot open directory '{}': {}",
                                         walked.string(),
                                         sandbox_errno_text(err)));
    }
    ::close(dir.fd);
    dir.fd = next;
  }
  return {};
#endif
}

const fs::path& PathSandbox::root() const noexcept
{
  return m_impl_->roots.front().lexical;
}

std::vector<fs::path> PathSandbox::read_roots() const
{
  std::vector<fs::path> out;
  for (const auto& r : m_impl_->roots | std::views::drop(1)) {
    out.push_back(r.lexical);
  }
  return out;
}

bool PathSandbox::no_symlinks() const noexcept
{
  return m_impl_->no_symlinks;
}

std::string PathSandbox::describe() const
{
  std::string extra;
  for (const auto& r : m_impl_->roots | std::views::drop(1)) {
    extra += extra.empty() ? "; read-only: " : ", ";
    extra += r.lexical.string();
  }
  return std::format(
      "path sandbox: {}{}{}{}",
      root().string(),
      root() != m_impl_->roots.front().canonical
          ? std::format(" (= {})", m_impl_->roots.front().canonical.string())
          : std::string {},
      extra,
      no_symlinks() ? "; symlinks refused" : "");
}

// ── Process-wide state ──────────────────────────────────────────────────

namespace
{

// Process-wide active sandbox, shared ownership: install / clear swap the
// pointer, and a reader that loaded the previous one keeps it (and its
// root fds) alive until it is done, so a replacement never frees a
// sandbox under a worker thread.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
compat::atomic_shared_ptr<const PathSandbox> g_active_sandbox {};

// Lock-free "is there a sandbox" for the hot no-sandbox path.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<bool> g_sandbox_installed {false};

}  // namespace

std::expected<void, std::string> install_path_sandbox(
    const PathSandboxConfig& config)
{
  auto sb = PathSandbox::create(config);
  if (!sb) {
    return std::unexpected(std::move(sb.error()));
  }
  g_active_sandbox.store(std::make_shared<const PathSandbox>(std::move(*sb)),
                         std::memory_order_release);
  g_sandbox_installed.store(true, std::memory_order_release);
  return {};
}

void clear_path_sandbox() noexcept
{
  g_sandbox_installed.store(false, std::memory_order_release);
  g_active_sandbox.store(nullptr, std::memory_order_release);
}

std::shared_ptr<const PathSandbox> active_path_sandbox() noexcept
{
  if (!g_sandbox_installed.load(std::memory_order_acquire)) {
    return nullptr;
  }
  return g_active_sandbox.load(std::memory_order_acquire);
}

bool path_sandbox_active() noexcept
{
  return g_sandbox_installed.load(std::memory_order_acquire);
}

std::optional<PathSandboxConfig> path_sandbox_config_from_env()
{
  const auto* root = std::getenv(std::string {k_sandbox_root_env}.c_str());
  if (root == nullptr || *root == '\0') {
    return std::nullopt;
  }
  PathSandboxConfig cfg {.root = root};
  if (const auto* rr =
          std::getenv(std::string {k_sandbox_read_roots_env}.c_str());
      rr != nullptr)
  {
    for (const auto part : std::string_view {rr} | std::views::split(':')) {
      const std::string_view s {part.begin(), part.end()};
      if (!s.empty()) {
        cfg.read_roots.emplace_back(s);
      }
    }
  }
  if (const auto* ns =
          std::getenv(std::string {k_sandbox_no_symlinks_env}.c_str());
      ns != nullptr)
  {
    const auto flag = parse_env_flag(ns);
    if (!flag) {
      SPDLOG_WARN("${}='{}' is not a boolean; symlinks stay allowed",
                  k_sandbox_no_symlinks_env,
                  ns);
    }
    cfg.no_symlinks = flag.value_or(false);
  }
  return cfg;
}

// ── Gates ───────────────────────────────────────────────────────────────

std::expected<void, std::string> sandbox_check(const fs::path& path,
                                               SandboxAccess access)
{
  const auto sb = active_path_sandbox();
  if (sb == nullptr) {
    return {};
  }
  if (auto r = sb->check(path, access); !r) {
    return std::unexpected(std::move(r.error()));
  }
  return {};
}

void sandbox_require(const fs::path& path,
                     SandboxAccess access,
                     std::string_view what)
{
  if (auto r = sandbox_check(path, access); !r) {
    throw SandboxViolation(
        what.empty() ? r.error() : std::format("{}: {}", what, r.error()));
  }
}

void sandbox_require_write(const fs::path& path, std::string_view what)
{
  const auto sb = active_path_sandbox();
  if (sb == nullptr) {
    return;
  }
  const auto fail = [&](const std::string& msg)
  {
    throw SandboxViolation(what.empty() ? msg
                                        : std::format("{}: {}", what, msg));
  };
  if (auto r = sb->check(path, SandboxAccess::write); !r) {
    fail(r.error());
  }
  std::error_code ec;
  if (fs::exists(fs::symlink_status(path, ec))) {
    return;
  }
  auto fd = sb->open_fd(path, O_WRONLY | O_CREAT, SandboxAccess::write);
  if (!fd) {
    fail(fd.error());
  }
  platform::close_fd(*fd);
}

std::expected<int, std::string> sandbox_open_fd(const fs::path& path,
                                                int flags,
                                                SandboxAccess access)
{
  if (const auto sb = active_path_sandbox(); sb != nullptr) {
    return sb->open_fd(path, flags, access);
  }
  constexpr unsigned default_mode = 0666;
  const int fd = platform::open_fd(
      path,
      static_cast<platform::open_flags>(flags) | platform::o_cloexec,
      default_mode);
  if (fd < 0) {
    return std::unexpected(std::format(
        "cannot open '{}': {}", path.string(), sandbox_errno_text(errno)));
  }
  return fd;
}

std::expected<void, std::string> sandbox_create_directories(
    const fs::path& path)
{
  if (path.empty()) {
    return {};
  }
  if (const auto sb = active_path_sandbox(); sb != nullptr) {
    return sb->create_directories(path);
  }
  std::error_code ec;
  fs::create_directories(path, ec);
  if (std::error_code probe; ec && !fs::is_directory(path, probe)) {
    return std::unexpected(std::format(
        "cannot create directory '{}': {}", path.string(), ec.message()));
  }
  return {};
}

bool sandbox_create_directories(const fs::path& path, std::error_code& ec)
{
  if (!path_sandbox_active()) {
    return fs::create_directories(path, ec);
  }
  ec.clear();
  std::error_code probe;
  const bool existed = fs::is_directory(path, probe);
  if (auto r = sandbox_create_directories(path); !r) {
    SPDLOG_ERROR("{}", r.error());
    ec = std::make_error_code(std::errc::permission_denied);
    return false;
  }
  return !existed;
}

bool sandbox_create_directories_or_throw(const fs::path& path)
{
  if (!path_sandbox_active()) {
    return fs::create_directories(path);
  }
  std::error_code probe;
  const bool existed = fs::is_directory(path, probe);
  if (auto r = sandbox_create_directories(path); !r) {
    throw SandboxViolation(r.error());
  }
  return !existed;
}

namespace
{

/// `/proc/self/fd/<fd>`: re-opening it opens the very file @p fd refers
/// to (the magic link is not resolved by name), so a stream opened on it
/// cannot be redirected by a path swapped after the sandboxed open.
/// Empty when procfs is not mounted.
[[nodiscard]] fs::path fd_reopen_path(int fd)
{
  auto p = fs::path {std::format("/proc/self/fd/{}", fd)};
  std::error_code ec;
  if (!fs::exists(fs::symlink_status(p, ec))) {
    return {};
  }
  return p;
}

/// A stream for a refused / failed sandboxed open: not open AND in the
/// failed state, so `if (!in)` sees the failure exactly as with a plain
/// `std::ifstream` on a missing file.  A default-constructed stream is
/// `good()`: callers testing `!in` would read it as an empty file
/// (#859: a refused cut-file sidecar became an empty manifest).
template<typename Stream>
[[nodiscard]] Stream failed_stream()
{
  Stream s;
  s.setstate(std::ios::failbit);
  return s;
}

/// Open @p path through the sandbox (openat2 / O_NOFOLLOW checks), then
/// attach a stream of type @p Stream to that same file through its fd.
template<typename Stream>
[[nodiscard]] Stream open_sandboxed_stream(const PathSandbox& sb,
                                           const fs::path& path,
                                           int flags,
                                           SandboxAccess access,
                                           std::ios::openmode mode)
{
  auto fd = sb.open_fd(path, flags, access);
  if (!fd) {
    // A missing input is the caller's (silent) "not open" case, as with a
    // plain std::ifstream; anything else is a refusal worth logging.
    std::error_code ec;
    if (access == SandboxAccess::write
        || fs::exists(fs::symlink_status(path, ec)))
    {
      SPDLOG_ERROR("{}", fd.error());
    }
    return failed_stream<Stream>();
  }
  const auto via = fd_reopen_path(*fd);
  Stream out;
  if (!via.empty()) {
    out.open(via, mode);
  } else {
    // No procfs: the checked open above is the only guard (documented).
    out.open(path, mode);
  }
  platform::close_fd(*fd);
  return out;
}

}  // namespace

std::ofstream sandbox_ofstream(const fs::path& path, std::ios::openmode mode)
{
  const auto sb = active_path_sandbox();
  if (sb == nullptr) {
    return std::ofstream {path, mode};
  }
  // Check-by-path first (same messages as before), then open the checked
  // file itself: the stream is bound to the inode `open_fd` resolved, not
  // to whatever the name points at by the time std::ofstream opens it.
  if (auto r = sb->check(path, SandboxAccess::write); !r) {
    SPDLOG_ERROR("{}", r.error());
    return failed_stream<std::ofstream>();
  }
  return open_sandboxed_stream<std::ofstream>(
      *sb, path, O_WRONLY | O_CREAT, SandboxAccess::write, mode);
}

std::ifstream sandbox_ifstream(const fs::path& path, std::ios::openmode mode)
{
  const auto sb = active_path_sandbox();
  if (sb == nullptr) {
    return std::ifstream {path, mode};
  }
  if (auto r = sb->check(path, SandboxAccess::read); !r) {
    SPDLOG_ERROR("{}", r.error());
    return failed_stream<std::ifstream>();
  }
  return open_sandboxed_stream<std::ifstream>(
      *sb, path, O_RDONLY, SandboxAccess::read, mode);
}

namespace detail
{

int sandbox_openat_nofollow(int root_fd,
                            const fs::path& rel,
                            int flags,
                            unsigned mode) noexcept
{
#if GTOPT_PLATFORM_POSIX
  try {
    std::vector<std::string> comps;
    for (const auto& comp : rel) {
      if (comp.empty() || comp == ".") {
        continue;
      }
      if (comp == "..") {
        errno = EXDEV;
        return -1;
      }
      comps.push_back(comp.string());
    }
    // open(2) flags are a signed int by POSIX; O_* are int constants.
    // NOLINTBEGIN(bugprone-signed-bitwise,cppcoreguidelines-pro-type-vararg)
    const int last_flags = flags | O_NOFOLLOW | O_CLOEXEC;
    if (comps.empty()) {
      return ::openat(root_fd, ".", last_flags, mode);
    }
    FdGuard dir {::dup(root_fd)};
    if (dir.fd < 0) {
      return -1;
    }
    // Linux reports a symlink opened with O_DIRECTORY | O_NOFOLLOW as
    // ENOTDIR, not ELOOP (the O_DIRECTORY test comes first).  Either way
    // the open is refused; the errno is normalised to ELOOP so the caller
    // reports "a symlink appeared in the path" instead of "Not a
    // directory".
    const auto symlink_errno = [](int at_fd, const std::string& name, int err)
    {
      struct stat st {};
      if (err == ENOTDIR
          && ::fstatat(at_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0
          && S_ISLNK(st.st_mode))
      {
        return ELOOP;
      }
      return err;
    };
    constexpr int dflags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    for (std::size_t i = 0; i + 1 < comps.size(); ++i) {
      const int next = ::openat(dir.fd, comps[i].c_str(), dflags);
      if (next < 0) {
        const int err = symlink_errno(dir.fd, comps[i], errno);
        platform::close_fd(dir.release());
        errno = err;
        return -1;
      }
      platform::close_fd(std::exchange(dir.fd, next));
    }
    const int fd = ::openat(dir.fd, comps.back().c_str(), last_flags, mode);
    const int err = fd < 0 ? symlink_errno(dir.fd, comps.back(), errno) : 0;
    platform::close_fd(dir.release());
    errno = err;
    return fd;
    // NOLINTEND(bugprone-signed-bitwise,cppcoreguidelines-pro-type-vararg)
  } catch (...) {
    errno = ENOMEM;
    return -1;
  }
#else
  std::ignore = root_fd;
  std::ignore = rel;
  std::ignore = flags;
  std::ignore = mode;
  errno = ENOSYS;
  return -1;
#endif
}

void set_sandbox_force_no_openat2([[maybe_unused]] bool enable) noexcept
{
#ifdef GTOPT_TEST_HOOKS
  sandbox_force_no_openat2().store(enable, std::memory_order_relaxed);
#endif
}

}  // namespace detail

}  // namespace gtopt
