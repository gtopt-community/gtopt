// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_atomic_file.cpp
 * @brief     Unit tests of the shared atomic file writer (atomic_file.hpp)
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every failure mode is checked for: no exception escapes, a meaningful
 * message, no leaked descriptor, no `*.tmp` left behind.  The anonymous
 * `O_TMPFILE` path and the named `mkostemps` fallback (the common one on
 * NFS homes) are both exercised.
 */

#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <fcntl.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/platform/process.hpp>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;
namespace afd = gtopt::atomic_file_detail;

[[nodiscard]] std::string af_slurp(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char> {in}, {}};
}

[[nodiscard]] std::size_t af_tmp_leftovers(const fs::path& dir)
{
  std::size_t n = 0;
  std::error_code ec;
  for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
    if (e.path().extension() == ".tmp") {
      ++n;
    }
  }
  return n;
}

[[nodiscard]] std::size_t af_open_fds()
{
  std::size_t n = 0;
  for ([[maybe_unused]] const auto& e : fs::directory_iterator("/proc/self/fd"))
  {
    ++n;
  }
  return n;
}

[[nodiscard]] unsigned af_mode(const fs::path& p)
{
  struct stat st {};
  REQUIRE(::stat(p.c_str(), &st) == 0);
  return st.st_mode & 0777U;
}

/// FNV-1a: a cheap checksum for the self-validating payloads.
[[nodiscard]] std::uint64_t af_fnv(std::string_view s)
{
  std::uint64_t h = 1469598103934665603ULL;
  for (const char c : s) {
    h ^= std::bit_cast<unsigned char>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

/// `<len>:<fnv>:<body>`, a body of varying length naming its writer: a
/// reader tells a complete document from an empty, truncated or mixed one.
[[nodiscard]] std::string af_payload(int writer, int seq)
{
  const auto len =
      static_cast<std::size_t>(64 + (((writer * 131) + seq) % 4000));
  std::string body = std::format("w{}s{}|", writer, seq);
  body.resize(len, static_cast<char>('a' + (writer % 26)));
  return std::format("{}:{}:{}", body.size(), af_fnv(body), body);
}

[[nodiscard]] bool af_valid(std::string_view doc)
{
  const auto c1 = doc.find(':');
  if (c1 == std::string_view::npos) {
    return false;
  }
  const auto c2 = doc.find(':', c1 + 1);
  if (c2 == std::string_view::npos) {
    return false;
  }
  const auto body = doc.substr(c2 + 1);
  return std::format("{}", body.size()) == doc.substr(0, c1)
      && std::format("{}", af_fnv(body)) == doc.substr(c1 + 1, c2 - c1 - 1);
}

struct AfSandboxGuard
{
  AfSandboxGuard() = default;
  AfSandboxGuard(const AfSandboxGuard&) = delete;
  AfSandboxGuard& operator=(const AfSandboxGuard&) = delete;
  AfSandboxGuard(AfSandboxGuard&&) = delete;
  AfSandboxGuard& operator=(AfSandboxGuard&&) = delete;
  ~AfSandboxGuard() { clear_path_sandbox(); }
};

/// Installs test seams for one scope.
struct AfSeamGuard
{
  afd::Seams saved;
  explicit AfSeamGuard(const afd::Seams& s)
      : saved(afd::set_seams(s))
  {
  }
  AfSeamGuard(const AfSeamGuard&) = delete;
  AfSeamGuard& operator=(const AfSeamGuard&) = delete;
  AfSeamGuard(AfSeamGuard&&) = delete;
  AfSeamGuard& operator=(AfSeamGuard&&) = delete;
  ~AfSeamGuard() { std::ignore = afd::set_seams(saved); }
};

ssize_t af_write_enospc(int /*fd*/, const void* /*buf*/, std::size_t /*n*/)
{
  errno = ENOSPC;
  return -1;
}

/// Seam state: namespace-scope thread_local (a seam is a plain function
/// pointer), reset by each test before use.  The writer calls the seams
/// on the calling thread.
struct AfSeamState
{
  int eio_calls {0};
  int eintr_left {0};
  int eintr_seen {0};
  int calls {0};
  int err {0};
};

[[nodiscard]] AfSeamState& af_state() noexcept
{
  static thread_local AfSeamState state;
  return state;
}

ssize_t af_write_eio_after_some(int fd, const void* buf, std::size_t n)
{
  // a short first write, then EIO: the loop must report, not spin
  if (af_state().eio_calls++ % 2 == 0) {
    return ::write(fd, buf, n < 3 ? n : 3);
  }
  errno = EIO;
  return -1;
}

/// EINTR `af_state().eintr_left` times in a row, interleaved with short writes.
ssize_t af_write_eintr_many(int fd, const void* buf, std::size_t n)
{
  if (af_state().eintr_left > 0) {
    --af_state().eintr_left;
    ++af_state().eintr_seen;
    errno = EINTR;
    return -1;
  }
  af_state().eintr_left =
      af_state().eintr_seen < 6 ? 1 : 0;  // interrupt again later
  return ::write(fd, buf, n < 5 ? n : 5);  // short writes
}

int af_unlink_eperm(const char* /*path*/)
{
  errno = EPERM;
  return -1;
}

int af_fsync_fail(int /*fd*/)
{
  ++af_state().calls;
  errno = af_state().err;
  return -1;
}

/// Releases the descriptor (as Linux close(2) does even on error), then
/// reports `af_state().err`.
int af_close_fail(int fd)
{
  ++af_state().calls;
  ::close(fd);
  errno = af_state().err;
  return -1;
}

int af_fchmod_fail(int /*fd*/, mode_t /*mode*/)
{
  ++af_state().calls;
  errno = af_state().err;
  return -1;
}

int af_rename_fail(const char* /*from*/, const char* /*to*/)
{
  ++af_state().calls;
  errno = af_state().err;
  return -1;
}

int af_linkat_fail(int /*olddirfd*/,
                   const char* /*from*/,
                   int /*newdirfd*/,
                   const char* /*to*/,
                   int /*flags*/)
{
  ++af_state().calls;
  errno = af_state().err;
  return -1;
}

int af_open_tmpfile_refused(const char* /*dir*/, int /*flags*/, mode_t /*m*/)
{
  ++af_state().calls;
  errno = af_state().err;
  return -1;
}

void af_reset_seam_state(int err)
{
  af_state() = AfSeamState {.err = err};
}

/// The kernel and file system of @p dir accept `O_TMPFILE` and the
/// commit through /proc/self/fd is possible (else the writer never takes
/// the anonymous path and the link seams are not reached).
[[nodiscard]] bool af_o_tmpfile_works(const fs::path& dir)
{
#ifdef O_TMPFILE
  if (::access("/proc/self/fd", X_OK) != 0) {
    return false;
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  const int fd = ::open(dir.c_str(), O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600);
  if (fd < 0) {
    return false;
  }
  ::close(fd);
  return true;
#else
  std::ignore = dir;
  return false;
#endif
}

/// Both temporary kinds: anonymous O_TMPFILE first, the named fallback.
constexpr std::array<bool, 2> af_tmpfile_modes {true, false};

}  // namespace

TEST_CASE("atomic_file: basic write, overwrite, parents")  // NOLINT
{
  for (const bool anon : af_tmpfile_modes) {
    CAPTURE(anon);
    const auto dir = test::unique_test_dir("atomic_file_basic");
    const AtomicFileOptions opt {.try_o_tmpfile = anon};
    const auto fds = af_open_fds();

    const auto f = dir / "a.json";
    REQUIRE(write_file_atomic(f, "a much longer first document", opt));
    CHECK(af_slurp(f) == "a much longer first document");
    REQUIRE(write_file_atomic(f, "short", opt));
    CHECK(af_slurp(f) == "short");

    REQUIRE(write_file_atomic(dir / "empty", "", opt));
    CHECK(fs::file_size(dir / "empty") == 0);

    const auto deep = dir / "x" / "y" / "z.txt";
    REQUIRE(write_file_atomic(deep, "deep", opt));
    CHECK(af_slurp(deep) == "deep");

    // default mode follows the umask, like a plain open(2)
    const mode_t um = ::umask(022);
    ::umask(um);
    CHECK(af_mode(f) == (0666U & ~um));

    const auto priv = dir / "private";
    REQUIRE(write_file_atomic(priv,
                              "p",
                              AtomicFileOptions {
                                  .confine = false,
                                  .mode = 0600U,
                                  .try_o_tmpfile = anon,
                                  .sync_directory = true,
                              }));
    CHECK(af_mode(priv) == 0600U);

    const auto r = write_file_atomic(
        dir / "nope" / "c.txt",
        "x",
        AtomicFileOptions {.create_parents = false, .try_o_tmpfile = anon});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("cannot write"));
    CHECK(r.error().contains("does not exist"));
    CHECK_FALSE(fs::exists(dir / "nope"));

    CHECK_FALSE(write_file_atomic(fs::path {}, "x", opt).has_value());
    CHECK(af_tmp_leftovers(dir) == 0);
    CHECK(af_open_fds() == fds);
    fs::remove_all(dir);
  }
}

TEST_CASE("atomic_file: producer interfaces")  // NOLINT
{
  const auto dir = test::unique_test_dir("atomic_file_producer");
  const auto f = dir / "p.bin";
  const auto fds = af_open_fds();

  SUBCASE("named temporary: hidden, same directory, target untouched")
  {
    REQUIRE(write_file_atomic(f, "old"));
    const auto r = with_atomic_file(
        f,
        [&](const AtomicTempFile& tmp) -> std::expected<void, std::string>
        {
          CHECK(af_slurp(f) == "old");
          CHECK(tmp.path.parent_path() == dir);
          CHECK(tmp.path.filename().string().starts_with(
              afd::temp_prefix(f, ::getpid())));
          CHECK(tmp.path.extension() == ".tmp");
          CHECK(fs::exists(tmp.path));
          return write_all_fd(tmp.fd, "new", tmp.path.string());
        });
    REQUIRE(r.has_value());
    CHECK(af_slurp(f) == "new");
  }
  SUBCASE("a producer that writes by name")
  {
    const auto r = with_atomic_file(
        f,
        [](const AtomicTempFile& tmp) -> std::expected<void, std::string>
        {
          std::ofstream o(tmp.path, std::ios::binary | std::ios::trunc);
          o << "by name";
          o.close();
          if (!o) {
            return std::unexpected("stream failed");
          }
          return {};
        });
    REQUIRE(r.has_value());
    CHECK(af_slurp(f) == "by name");
  }
  SUBCASE("descriptor producer (anonymous where available)")
  {
    const auto r = with_atomic_fd(f,
                                  [](int fd) -> std::expected<void, std::string>
                                  {
                                    // the dup() idiom of fd-owning APIs (Arrow)
                                    const int d = ::dup(fd);
                                    auto w = write_all_fd(d, "via dup", "dup");
                                    ::close(d);
                                    return w;
                                  });
    REQUIRE(r.has_value());
    CHECK(af_slurp(f) == "via dup");
  }
  SUBCASE("a failing producer leaves the target and no temporary")
  {
    REQUIRE(write_file_atomic(f, "keep"));
    for (const bool anon : af_tmpfile_modes) {
      const auto r = with_atomic_fd(
          f,
          [](int fd) -> std::expected<void, std::string>
          {
            std::ignore = write_all_fd(fd, "partial", "tmp");
            return std::unexpected("disk full");
          },
          AtomicFileOptions {.try_o_tmpfile = anon});
      REQUIRE_FALSE(r.has_value());
      CHECK(r.error() == "disk full");
    }
    CHECK(af_slurp(f) == "keep");
  }
  SUBCASE("a throwing producer is an error, not an escape")
  {
    std::expected<void, std::string> r;
    CHECK_NOTHROW(
        r = with_atomic_file(
            f,
            [](const AtomicTempFile&) -> std::expected<void, std::string>
            { throw std::runtime_error("boom"); }));
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("boom"));
    CHECK_NOTHROW(r = with_atomic_fd(f,
                                     [](int) -> std::expected<void, std::string>
                                     {
                                       // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
                                       throw 42;
                                     }));
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("unknown exception"));
  }
  CHECK(af_tmp_leftovers(dir) == 0);
  CHECK(af_open_fds() == fds);
  fs::remove_all(dir);
}

TEST_CASE("atomic_file: failure modes are reported, never leak")  // NOLINT
{
  for (const bool anon : af_tmpfile_modes) {
    CAPTURE(anon);
    const auto dir = test::unique_test_dir("atomic_file_fail");
    const AtomicFileOptions opt {.try_o_tmpfile = anon};
    const auto fds = af_open_fds();
    std::expected<void, std::string> r;

    // target is a directory: the rename fails
    const auto target = dir / "is_a_dir";
    fs::create_directories(target / "child");
    CHECK_NOTHROW(r = write_file_atomic(target, "x", opt));
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("cannot rename"));
    CHECK(r.error().contains("EISDIR"));
    CHECK(fs::is_directory(target / "child"));

    // parent path is a regular file
    REQUIRE(write_file_atomic(dir / "file", "x", opt));
    CHECK_NOTHROW(r = write_file_atomic(dir / "file" / "child", "y", opt));
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains((dir / "file").string()));

    // read-only directory
    if (::geteuid() != 0) {
      const auto ro = dir / "ro";
      fs::create_directories(ro);
      fs::permissions(ro,
                      fs::perms::owner_read | fs::perms::owner_exec
                          | fs::perms::group_read | fs::perms::group_exec
                          | fs::perms::others_read | fs::perms::others_exec);
      CHECK_NOTHROW(r = write_file_atomic(ro / "f.txt", "x", opt));
      fs::permissions(ro, fs::perms::owner_all);
      REQUIRE_FALSE(r.has_value());
      CHECK(r.error().contains("cannot create a temporary"));
      CHECK(r.error().contains("EACCES"));
      CHECK(fs::is_empty(ro));
    } else {
      MESSAGE("running as root: the read-only directory case is skipped");
    }

    // ENOSPC from write(2)
    {
      const AfSeamGuard seam {afd::Seams {.write_fn = af_write_enospc}};
      CHECK_NOTHROW(r = write_file_atomic(dir / "full.txt", "data", opt));
    }
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("ENOSPC"));
    CHECK(r.error().contains("0 of 4 bytes"));
    CHECK_FALSE(fs::exists(dir / "full.txt"));

    // EIO after a short write
    af_reset_seam_state(0);
    {
      const AfSeamGuard seam {afd::Seams {.write_fn = af_write_eio_after_some}};
      CHECK_NOTHROW(r = write_file_atomic(dir / "eio.txt", "0123456789", opt));
    }
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("EIO"));
    CHECK_FALSE(fs::exists(dir / "eio.txt"));

    // EINTR (several times, between short writes) is retried to
    // completion; the state is reset for each temporary mode.
    af_reset_seam_state(0);
    af_state().eintr_left = 3;
    {
      const AfSeamGuard seam {afd::Seams {.write_fn = af_write_eintr_many}};
      CHECK_NOTHROW(r = write_file_atomic(dir / "intr.txt", "0123456789", opt));
    }
    REQUIRE(r.has_value());
    CHECK(af_slurp(dir / "intr.txt") == "0123456789");
    CHECK(af_state().eintr_seen >= 4);

    CHECK(af_tmp_leftovers(dir) == 0);
    CHECK(af_open_fds() == fds);
    fs::remove_all(dir);
  }
}

TEST_CASE("atomic_file: ENOSPC on /dev/full is reported")  // NOLINT
{
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  const int fd = ::open("/dev/full", O_WRONLY | O_CLOEXEC);
  if (fd < 0) {
    MESSAGE("no /dev/full: skipped");
    return;
  }
  const auto r = write_all_fd(fd, "x", "/dev/full");
  ::close(fd);
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().contains("/dev/full"));
  CHECK(r.error().contains("ENOSPC"));
}

TEST_CASE("atomic_file: a failed unlink is a note, never a crash")  // NOLINT
{
  const auto dir = test::unique_test_dir("atomic_file_unlink");
  const auto fds = af_open_fds();
  std::expected<void, std::string> r;
  {
    const AfSeamGuard seam {afd::Seams {.unlink_fn = af_unlink_eperm}};
    CHECK_NOTHROW(
        r = with_atomic_file(
            dir / "u.txt",
            [](const AtomicTempFile&) -> std::expected<void, std::string>
            { return std::unexpected("producer failed"); }));
  }
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().starts_with("producer failed"));
  CHECK(r.error().contains("could not be removed"));
  CHECK(r.error().contains("EPERM"));
  CHECK(af_open_fds() == fds);
  // the seam kept the temporary: exactly one, removed here
  CHECK(af_tmp_leftovers(dir) == 1);
  fs::remove_all(dir);
}

TEST_CASE("atomic_file: O_TMPFILE link-name collision retries")  // NOLINT
{
  const auto dir = test::unique_test_dir("atomic_file_collide");
  const auto f = dir / "c.json";
  const auto prefix = afd::temp_prefix(f, ::getpid());
  // pre-create the next link names
  const auto next = afd::peek_next_link_counter();
  for (std::uint64_t i = 0; i < 3; ++i) {
    std::ofstream(dir / std::format("{}t{}.tmp", prefix, next + i)) << "other";
  }
  const auto r = write_file_atomic(f, "mine");
  REQUIRE(r.has_value());
  CHECK(af_slurp(f) == "mine");
  // the colliding files are someone else's: untouched
  CHECK(af_slurp(dir / std::format("{}t{}.tmp", prefix, next)) == "other");
  fs::remove_all(dir);
}

namespace
{

/// Environment variable that turns the EMFILE body test on in the
/// spawned child (a fresh, single-threaded gtoptTests process).
constexpr const char* af_emfile_env = "GTOPT_TEST_AF_EMFILE_DIR";
constexpr const char* af_emfile_body = "atomic_file: EMFILE body (spawned)";

}  // namespace

TEST_CASE("atomic_file: EMFILE body (spawned)")  // NOLINT
{
  // Runs only in the process spawned by the test below: lowering
  // RLIMIT_NOFILE in the multi-threaded test process itself would starve
  // its other threads, and a fork()ed child of it must not allocate.
  const char* const where = std::getenv(af_emfile_env);
  if (where == nullptr || *where == '\0') {
    return;
  }
  const fs::path dir {where};
  rlimit saved {};
  REQUIRE(::getrlimit(RLIMIT_NOFILE, &saved) == 0);
  // RLIMIT_NOFILE bounds the descriptor NUMBER: set the soft limit to the
  // lowest free one, so the next open(2) of any kind fails with EMFILE.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  const int lowest_free = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
  REQUIRE(lowest_free >= 0);
  ::close(lowest_free);
  const rlimit lim {
      .rlim_cur = static_cast<rlim_t>(lowest_free),
      .rlim_max = saved.rlim_max,
  };
  REQUIRE(::setrlimit(RLIMIT_NOFILE, &lim) == 0);
  unsigned code = 0U;
  for (const bool anon : af_tmpfile_modes) {
    const auto r = write_file_atomic(
        dir / "e.txt", "x", AtomicFileOptions {.try_o_tmpfile = anon});
    if (r.has_value()) {
      code |= 4U;
    } else if (!r.error().contains("EMFILE")) {
      code |= 8U;
    }
  }
  REQUIRE(::setrlimit(RLIMIT_NOFILE, &saved) == 0);
  CHECK(code == 0U);
  std::ofstream(dir / "emfile_result") << code;
}

TEST_CASE("atomic_file: EMFILE in a process with a tiny fd limit")  // NOLINT
{
  // The body runs in a fresh gtoptTests process (posix_spawn of
  // /proc/self/exe), never in a fork() of this multi-threaded one.
  const auto dir = test::unique_test_dir("atomic_file_emfile");
  const auto log = dir / "child.log";
  const auto self = platform::running_image_path().string();
  std::vector<std::string> args {
      self,
      std::format("-tc={}", af_emfile_body),
  };
  std::vector<std::string> env_store {
      std::format("{}={}", af_emfile_env, dir.string()),
  };
  for (auto* const* e = platform::process_environment();
       e != nullptr && *e != nullptr;
       ++e)
  {
    if (!std::string_view {*e}.starts_with(af_emfile_env)) {
      env_store.emplace_back(*e);
    }
  }
  std::vector<char*> argv;
  argv.reserve(args.size() + 1);
  for (auto& a : args) {
    argv.push_back(a.data());
  }
  argv.push_back(nullptr);
  std::vector<char*> envp;
  envp.reserve(env_store.size() + 1);
  for (auto& e : env_store) {
    envp.push_back(e.data());
  }
  envp.push_back(nullptr);

  posix_spawn_file_actions_t actions {};
  REQUIRE(::posix_spawn_file_actions_init(&actions) == 0);
  REQUIRE(::posix_spawn_file_actions_addopen(&actions,
                                             STDOUT_FILENO,
                                             log.c_str(),
                                             O_WRONLY | O_CREAT | O_TRUNC,
                                             0600)
          == 0);
  REQUIRE(
      ::posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO)
      == 0);
  pid_t child = -1;
  const int rc = ::posix_spawn(
      &child, self.c_str(), &actions, nullptr, argv.data(), envp.data());
  ::posix_spawn_file_actions_destroy(&actions);
  REQUIRE(rc == 0);
  int status = 0;
  REQUIRE(::waitpid(child, &status, 0) == child);
  const auto child_log = af_slurp(log);
  CAPTURE(child_log);
  REQUIRE(WIFEXITED(status));
  CHECK(WEXITSTATUS(status) == 0);
  // the body ran (a filter matching nothing also exits 0)
  CHECK(af_slurp(dir / "emfile_result") == "0");
  CHECK(af_tmp_leftovers(dir) == 0);
  CHECK_FALSE(fs::exists(dir / "e.txt"));
  fs::remove_all(dir);
}

namespace
{

/// One injected failure, for both temporary kinds: @p seams with errno
/// @p err; @p expect = the substrings of the error, or empty when the
/// write must succeed.  Every case: the target holds the old bytes (or
/// the new ones on success), no temporary, no leaked descriptor.
void af_inject(const afd::Seams& seams,
               int err,
               const std::vector<std::string_view>& expect,
               int expected_calls)
{
  for (const bool anon : af_tmpfile_modes) {
    CAPTURE(anon);
    CAPTURE(err);
    const auto dir = test::unique_test_dir("atomic_file_seams");
    const auto f = dir / "t.json";
    // an explicit mode: both temporary kinds go through fchmod
    const AtomicFileOptions opt {.mode = 0640U, .try_o_tmpfile = anon};
    REQUIRE(write_file_atomic(f, "old", opt));
    const auto fds = af_open_fds();
    af_reset_seam_state(err);
    std::expected<void, std::string> r;
    {
      const AfSeamGuard seam {seams};
      CHECK_NOTHROW(r = write_file_atomic(f, "new", opt));
    }
    if (expect.empty()) {
      CHECK(r.has_value());
      CHECK(af_slurp(f) == "new");
    } else {
      REQUIRE_FALSE(r.has_value());
      for (const auto part : expect) {
        CHECK(r.error().contains(part));
      }
      CHECK(af_slurp(f) == "old");
    }
    if (expected_calls >= 0) {
      CHECK(af_state().calls == expected_calls);
    }
    CHECK(af_tmp_leftovers(dir) == 0);
    CHECK(af_open_fds() == fds);
    fs::remove_all(dir);
  }
}

}  // namespace

TEST_CASE("atomic_file: injected fsync / close / chmod / rename failures")
{  // NOLINT
  SUBCASE("fsync EIO: nothing is renamed over the target")
  {
    af_inject(afd::Seams {.fsync_fn = af_fsync_fail},
              EIO,
              {"cannot flush", "EIO"},
              1);
  }
  SUBCASE("fsync ENOSPC")
  {
    af_inject(afd::Seams {.fsync_fn = af_fsync_fail},
              ENOSPC,
              {"cannot flush", "ENOSPC"},
              1);
  }
  SUBCASE("close EIO")
  {
    af_inject(afd::Seams {.close_fn = af_close_fail},
              EIO,
              {"cannot close", "EIO"},
              1);
  }
  SUBCASE("close EINTR: the descriptor is gone, the write stands")
  {
    af_inject(afd::Seams {.close_fn = af_close_fail}, EINTR, {}, 1);
  }
  SUBCASE("fchmod EPERM")
  {
    af_inject(afd::Seams {.fchmod_fn = af_fchmod_fail},
              EPERM,
              {"cannot chmod", "EPERM"},
              1);
  }
  SUBCASE("rename EBUSY")
  {
    af_inject(afd::Seams {.rename_fn = af_rename_fail},
              EBUSY,
              {"cannot rename", "EBUSY"},
              1);
  }
  SUBCASE("rename EROFS")
  {
    af_inject(afd::Seams {.rename_fn = af_rename_fail},
              EROFS,
              {"cannot rename", "EROFS"},
              1);
  }
}

TEST_CASE("atomic_file: O_TMPFILE refused falls back to the named path")
{  // NOLINT
  const auto dir = test::unique_test_dir("atomic_file_tmpfile_refused");
  const bool reachable = af_o_tmpfile_works(dir);
  const auto fds = af_open_fds();
  for (const int err : {EOPNOTSUPP, EINVAL, EISDIR}) {
    CAPTURE(err);
    af_reset_seam_state(err);
    const auto f = dir / std::format("r{}.json", err);
    std::expected<void, std::string> r;
    {
      const AfSeamGuard seam {
          afd::Seams {.open_tmpfile_fn = af_open_tmpfile_refused}};
      CHECK_NOTHROW(r = write_file_atomic(f, "fallback"));
    }
    REQUIRE(r.has_value());
    CHECK(af_slurp(f) == "fallback");
    if (reachable) {
      CHECK(af_state().calls == 1);  // the anonymous open was tried
    }
    // the named path chmods to 0666 & ~umask, like a plain open(2)
    const mode_t um = ::umask(022);
    ::umask(um);
    CHECK(af_mode(f) == (0666U & ~um));
  }
  CHECK(af_tmp_leftovers(dir) == 0);
  CHECK(af_open_fds() == fds);
  fs::remove_all(dir);
}

TEST_CASE("atomic_file: a failing O_TMPFILE link")  // NOLINT
{
  const auto dir = test::unique_test_dir("atomic_file_linkat");
  if (!af_o_tmpfile_works(dir)) {
    MESSAGE("no O_TMPFILE here: the link seams are never reached, skipped");
    fs::remove_all(dir);
    return;
  }
  const auto f = dir / "l.json";
  REQUIRE(write_file_atomic(f, "old"));
  const auto fds = af_open_fds();
  const auto fd_producer = [](int fd) -> std::expected<void, std::string>
  { return write_all_fd(fd, "streamed", "fd"); };

  SUBCASE("EPERM: write_file_atomic retries once on the named path")
  {
    af_reset_seam_state(EPERM);
    std::expected<void, std::string> r;
    {
      const AfSeamGuard seam {afd::Seams {.linkat_fn = af_linkat_fail}};
      CHECK_NOTHROW(r = write_file_atomic(f, "retried"));
    }
    REQUIRE(r.has_value());
    CHECK(af_state().calls == 1);  // not EEXIST: no second link name
    CHECK(af_slurp(f) == "retried");
  }
  SUBCASE("EPERM: a streaming producer is not replayed")
  {
    af_reset_seam_state(EPERM);
    std::expected<void, std::string> r;
    {
      const AfSeamGuard seam {afd::Seams {.linkat_fn = af_linkat_fail}};
      CHECK_NOTHROW(r = with_atomic_fd(f, fd_producer));
    }
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("cannot link"));
    CHECK(r.error().contains("EPERM"));
    CHECK(af_slurp(f) == "old");
  }
  SUBCASE("all link names collide (EEXIST)")
  {
    af_reset_seam_state(EEXIST);
    std::expected<void, std::string> r;
    {
      const AfSeamGuard seam {afd::Seams {.linkat_fn = af_linkat_fail}};
      CHECK_NOTHROW(r = with_atomic_fd(f, fd_producer));
    }
    REQUIRE_FALSE(r.has_value());
    CHECK(af_state().calls == afd::max_link_attempts);
    CHECK(r.error().contains("EEXIST"));
    CHECK(af_slurp(f) == "old");

    // write_file_atomic: the same collisions, then the named retry
    af_reset_seam_state(EEXIST);
    {
      const AfSeamGuard seam {afd::Seams {.linkat_fn = af_linkat_fail}};
      CHECK_NOTHROW(r = write_file_atomic(f, "named"));
    }
    REQUIRE(r.has_value());
    CHECK(af_state().calls == afd::max_link_attempts);
    CHECK(af_slurp(f) == "named");
  }
  CHECK(af_tmp_leftovers(dir) == 0);
  CHECK(af_open_fds() == fds);
  fs::remove_all(dir);
}

TEST_CASE("atomic_file: a write count beyond the request is an error")
{  // NOLINT
  const auto dir = test::unique_test_dir("atomic_file_overcount");
  std::expected<void, std::string> r;
  {
    const AfSeamGuard seam {afd::Seams {
        .write_fn = [](int /*fd*/, const void* /*buf*/, std::size_t n)
        { return static_cast<ssize_t>(n + 1); },
    }};
    CHECK_NOTHROW(r = write_file_atomic(dir / "o.txt", "abc"));
  }
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().contains("reported 4 bytes for a 3-byte request"));
  CHECK_FALSE(fs::exists(dir / "o.txt"));
  CHECK(af_tmp_leftovers(dir) == 0);
  fs::remove_all(dir);
}

TEST_CASE("atomic_file: concurrent writers of one path")  // NOLINT
{
  //: with a shared `<path>.tmp`, one writer truncated the
  // other's temporary before its rename and an empty or partial status
  // file was published.  Every observed state must be one complete
  // document of some writer.
  for (const bool anon : af_tmpfile_modes) {
    CAPTURE(anon);
    const AtomicFileOptions opt {.try_o_tmpfile = anon};
    const auto dir = test::unique_test_dir("atomic_file_race");
    const auto f = dir / "status.json";
    REQUIRE(write_file_atomic(f, af_payload(0, 0), opt));

    constexpr int n_writers = 16;
    constexpr int n_writes = 30;
    std::atomic<int> failures {0};
    std::atomic<int> bad_reads {0};
    std::atomic<int> reads {0};
    std::atomic<bool> done {false};

    std::jthread reader(
        [&]
        {
          while (!done.load(std::memory_order_acquire)) {
            const auto doc = af_slurp(f);
            reads.fetch_add(1, std::memory_order_relaxed);
            if (!af_valid(doc)) {
              bad_reads.fetch_add(1, std::memory_order_relaxed);
            }
          }
        });
    {
      std::vector<std::jthread> writers;
      writers.reserve(n_writers);
      for (int w = 1; w <= n_writers; ++w) {
        writers.emplace_back(
            [&, w]
            {
              for (int s = 0; s < n_writes; ++s) {
                if (!write_file_atomic(f, af_payload(w, s), opt)) {
                  failures.fetch_add(1, std::memory_order_relaxed);
                }
                if (!af_valid(af_slurp(f))) {
                  bad_reads.fetch_add(1, std::memory_order_relaxed);
                }
              }
            });
      }
    }
    done.store(true, std::memory_order_release);
    reader.join();

    CHECK(failures.load() == 0);
    CHECK(bad_reads.load() == 0);
    CHECK(reads.load() > 0);
    CHECK(af_valid(af_slurp(f)));
    CHECK(af_tmp_leftovers(dir) == 0);
    fs::remove_all(dir);
  }
}

TEST_CASE("atomic_file: two paths in parallel")  // NOLINT
{
  const auto dir = test::unique_test_dir("atomic_file_two");
  const auto a = dir / "a.txt";
  const auto b = dir / "sub" / "b.txt";
  std::atomic<int> failures {0};
  {
    std::jthread ta(
        [&]
        {
          for (int s = 0; s < 100; ++s) {
            if (!write_file_atomic(a, af_payload(1, s))) {
              ++failures;
            }
          }
        });
    std::jthread tb(
        [&]
        {
          for (int s = 0; s < 100; ++s) {
            if (!write_file_atomic(
                    b, af_payload(2, s), {.try_o_tmpfile = false})) {
              ++failures;
            }
          }
        });
  }
  CHECK(failures.load() == 0);
  CHECK(af_slurp(a) == af_payload(1, 99));
  CHECK(af_slurp(b) == af_payload(2, 99));
  CHECK(af_tmp_leftovers(dir) == 0);
  fs::remove_all(dir);
}

TEST_CASE("atomic_file: path sandbox")  // NOLINT
{
  const auto base = test::unique_test_dir("atomic_file_sandbox");
  const auto root = base / "root";
  const auto outside = base / "outside";
  fs::create_directories(root);
  fs::create_directories(outside);
  const auto fds = af_open_fds();
  {
    const AfSandboxGuard guard;
    REQUIRE(install_path_sandbox(PathSandboxConfig {.root = root}).has_value());

    for (const bool anon : af_tmpfile_modes) {
      CAPTURE(anon);
      const AtomicFileOptions opt {.try_o_tmpfile = anon};
      const auto f = root / "d" / "in.json";
      REQUIRE(write_file_atomic(f, "ok", opt));
      CHECK(af_slurp(f) == "ok");
      CHECK(af_mode(f) == k_sandbox_file_mode);

      std::expected<void, std::string> r;
      CHECK_NOTHROW(r = write_file_atomic(outside / "out.json", "no", opt));
      REQUIRE_FALSE(r.has_value());
      CHECK(r.error().contains("path sandbox refused"));
      CHECK(fs::is_empty(outside));

      CHECK_NOTHROW(
          r = write_file_atomic(outside / "new" / "out.json", "no", opt));
      REQUIRE_FALSE(r.has_value());
      CHECK_FALSE(fs::exists(outside / "new"));
    }
    CHECK(check_writable_dir(root / "probe_dir").has_value());
    CHECK_FALSE(check_writable_dir(outside).has_value());
  }
  CHECK(af_tmp_leftovers(base) == 0);
  CHECK(af_open_fds() == fds);
  fs::remove_all(base);
}

TEST_CASE("atomic_file: check_writable_dir")  // NOLINT
{
  const auto dir = test::unique_test_dir("atomic_file_probe");
  const auto fds = af_open_fds();
  CHECK(check_writable_dir(dir).has_value());
  CHECK(check_writable_dir(dir / "made" / "here").has_value());
  CHECK(fs::is_directory(dir / "made" / "here"));

  std::ofstream(dir / "plain") << "x";
  const auto r = check_writable_dir(dir / "plain");
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().contains("not writable"));

  if (::geteuid() != 0) {
    const auto ro = dir / "ro";
    fs::create_directories(ro);
    fs::permissions(ro, fs::perms::owner_read | fs::perms::owner_exec);
    const auto r2 = check_writable_dir(ro);
    fs::permissions(ro, fs::perms::owner_all);
    REQUIRE_FALSE(r2.has_value());
    CHECK(r2.error().contains("EACCES"));
  }
  CHECK(af_tmp_leftovers(dir) == 0);
  CHECK(af_open_fds() == fds);
  fs::remove_all(dir);
}

TEST_CASE(
    "atomic_file: remove_stale_temps removes dead writers only")  // NOLINT
{
  const auto dir = test::unique_test_dir("atomic_file_stale");
  // a pid that is certainly dead: a reaped child
  const pid_t child = ::fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    ::_exit(0);
  }
  int status = 0;
  REQUIRE(::waitpid(child, &status, 0) == child);

  const auto mk = [&](const std::string& n) { std::ofstream(dir / n) << "x"; };
  mk(std::format(".s.json.{}.AbC123.tmp", child));  // dead, named
  mk(std::format(".s.json.{}.t7.tmp", child));  // dead, O_TMPFILE link
  mk(std::format(".s.json.{}.AbC123.tmp", ::getpid()));  // this process
  mk(".s.json.1.AbC123.tmp");  // init: alive (or EPERM)
  mk(std::format(".other.json.{}.AbC123.tmp", child));  // another target
  mk("s.json");  // the target itself
  mk(".s.json.notapid.x.tmp");  // not ours

  const auto r = remove_stale_temps(dir, "s.json");
  REQUIRE(r.has_value());
  CHECK(r.value_or(0) == 2);
  CHECK_FALSE(fs::exists(dir / std::format(".s.json.{}.AbC123.tmp", child)));
  CHECK_FALSE(fs::exists(dir / std::format(".s.json.{}.t7.tmp", child)));
  CHECK(fs::exists(dir / std::format(".s.json.{}.AbC123.tmp", ::getpid())));
  CHECK(fs::exists(dir / ".s.json.1.AbC123.tmp"));
  CHECK(fs::exists(dir / std::format(".other.json.{}.AbC123.tmp", child)));
  CHECK(fs::exists(dir / "s.json"));
  CHECK(fs::exists(dir / ".s.json.notapid.x.tmp"));

  CHECK_FALSE(remove_stale_temps(dir / "missing", "s.json").has_value());
  fs::remove_all(dir);
}
