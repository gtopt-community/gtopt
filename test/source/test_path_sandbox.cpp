// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_path_sandbox.cpp
 * @brief     Unit tests for the opt-in path sandbox (path_sandbox.hpp)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include <arrow/io/compressed.h>
#include <arrow/io/file.h>
#include <arrow/util/compression.h>
#include <doctest/doctest.h>
#include <fcntl.h>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/cut_audit.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/path_sandbox_arrow.hpp>
#include <sys/stat.h>
#include <unistd.h>

#include "config_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

/// Clears the process-wide sandbox on scope exit.
struct SandboxGuard
{
  SandboxGuard() = default;
  SandboxGuard(const SandboxGuard&) = delete;
  SandboxGuard& operator=(const SandboxGuard&) = delete;
  SandboxGuard(SandboxGuard&&) = delete;
  SandboxGuard& operator=(SandboxGuard&&) = delete;
  ~SandboxGuard() { clear_path_sandbox(); }
};

/// Restores the umask on scope exit.
struct UmaskGuard
{
  mode_t saved;
  explicit UmaskGuard(mode_t m)
      : saved(::umask(m))
  {
  }
  UmaskGuard(const UmaskGuard&) = delete;
  UmaskGuard& operator=(const UmaskGuard&) = delete;
  UmaskGuard(UmaskGuard&&) = delete;
  UmaskGuard& operator=(UmaskGuard&&) = delete;
  ~UmaskGuard() { ::umask(saved); }
};

void touch(const fs::path& p, const std::string& text = "x")
{
  fs::create_directories(p.parent_path());
  std::ofstream(p) << text;
}

/// Write @p text zstd-compressed to @p p (no sandbox involved).
void sbx_write_packed(const fs::path& p, std::string_view text)
{
  fs::create_directories(p.parent_path());
  auto file = arrow::io::FileOutputStream::Open(p.string());
  REQUIRE(file.ok());
  auto codec = arrow::util::Codec::Create(arrow::Compression::ZSTD);
  REQUIRE(codec.ok());
  auto out = arrow::io::CompressedOutputStream::Make(codec->get(), *file);
  REQUIRE(out.ok());
  REQUIRE((*out)->Write(text.data(), static_cast<int64_t>(text.size())).ok());
  REQUIRE((*out)->Close().ok());
}

unsigned mode_of(const fs::path& p)
{
  struct stat st {};
  REQUIRE(::stat(p.c_str(), &st) == 0);
  return static_cast<unsigned>(st.st_mode) & 0777U;
}

/// Layout: <base>/root/{data/a.txt, link_in -> data, link_out -> ../outside}
///         <base>/outside/secret.txt, <base>/ref/r.txt
struct Layout
{
  fs::path base {gtopt::test::unique_test_dir("sandbox")};
  fs::path root {base / "root"};
  fs::path outside {base / "outside"};
  fs::path ref {base / "ref"};

  Layout()
  {
    touch(root / "data" / "a.txt");
    touch(outside / "secret.txt", "secret");
    touch(ref / "r.txt");
    fs::create_directory_symlink("data", root / "link_in");
    fs::create_directory_symlink("../outside", root / "link_out");
    fs::create_symlink("data/a.txt", root / "file_link");
  }
  Layout(const Layout&) = delete;
  Layout& operator=(const Layout&) = delete;
  Layout(Layout&&) = delete;
  Layout& operator=(Layout&&) = delete;
  ~Layout()
  {
    std::error_code ec;
    fs::remove_all(base, ec);
  }

  [[nodiscard]] PathSandbox make(bool no_symlinks = false) const
  {
    auto sb = PathSandbox::create(PathSandboxConfig {
        .root = root,
        .read_roots = {ref},
        .no_symlinks = no_symlinks,
    });
    REQUIRE(sb.has_value());
    return *sb;
  }
};

}  // namespace

TEST_CASE("path_is_beneath compares components lexically")  // NOLINT
{
  CHECK(path_is_beneath("/a/b/c", "/a/b"));
  CHECK(path_is_beneath("/a/b", "/a/b"));
  CHECK(path_is_beneath("/a/b/", "/a/b"));
  CHECK(path_is_beneath("/a/b/c", "/a/b/"));
  CHECK_FALSE(path_is_beneath("/a/bc", "/a/b"));
  CHECK_FALSE(path_is_beneath("/a", "/a/b"));
  CHECK_FALSE(path_is_beneath("/a/b/../c", "/a/b"));
  CHECK(path_is_beneath("/a/x/../b/c", "/a/b"));
  // An empty root contains nothing (it used to contain every path).
  CHECK_FALSE(path_is_beneath("/a/b", ""));
  CHECK_FALSE(path_is_beneath("a", ""));
}

TEST_CASE("unsafe_relative_path and unsafe_path_component")  // NOLINT
{
  CHECK_FALSE(unsafe_relative_path("a.parquet").has_value());
  CHECK_FALSE(unsafe_relative_path("dir/a.parquet").has_value());
  CHECK_FALSE(unsafe_relative_path("./a").has_value());
  CHECK_FALSE(unsafe_relative_path("a..b").has_value());
  CHECK(unsafe_relative_path("").has_value());
  CHECK(unsafe_relative_path("/etc/passwd").has_value());
  CHECK(unsafe_relative_path("..").has_value());
  CHECK(unsafe_relative_path("../x").has_value());
  CHECK(unsafe_relative_path("a/../../x").has_value());
  CHECK(unsafe_relative_path("a/..").has_value());
  CHECK(unsafe_relative_path(std::string_view {"a\0b", 3}).has_value());
  CHECK(unsafe_relative_path("/etc/passwd").value_or("").contains("absolute"));
  CHECK(unsafe_relative_path("a/../../x").value_or("").contains(".."));

  CHECK_FALSE(unsafe_path_component("level_0").has_value());
  CHECK_FALSE(unsafe_path_component("L1 lossless").has_value());
  CHECK(unsafe_path_component("").has_value());
  CHECK(unsafe_path_component(".").has_value());
  CHECK(unsafe_path_component("..").has_value());
  CHECK(unsafe_path_component("/abs").has_value());
  CHECK(unsafe_path_component("a/b").has_value());
  CHECK(unsafe_path_component("a\\b").has_value());
}

TEST_CASE("PathSandbox::create validates the roots")  // NOLINT
{
  const Layout l;
  CHECK_FALSE(PathSandbox::create(PathSandboxConfig {}).has_value());
  CHECK_FALSE(PathSandbox::create(PathSandboxConfig {.root = l.base / "nope"})
                  .has_value());
  CHECK_FALSE(PathSandbox::create(PathSandboxConfig {
                                      .root = l.root,
                                      .read_roots = {l.base / "nope"},
                                  })
                  .has_value());
  CHECK_FALSE(
      PathSandbox::create(PathSandboxConfig {.root = l.root / "data" / "a.txt"})
          .has_value());
  const auto sb = l.make();
  CHECK(sb.root() == l.root);
  REQUIRE(sb.read_roots().size() == 1);
  CHECK(sb.describe().contains("read-only"));
}

TEST_CASE("PathSandbox::check confines reads")  // NOLINT
{
  const Layout l;
  const auto sb = l.make();
  using enum SandboxAccess;

  SUBCASE("inside the root")
  {
    CHECK(sb.check(l.root / "data" / "a.txt", read).has_value());
    CHECK(sb.check(l.root / "data" / "missing.csv", read).has_value());
    CHECK(sb.check(l.root, read).has_value());
  }
  SUBCASE("absolute path outside")
  {
    const auto r = sb.check(l.outside / "secret.txt", read);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("outside the sandbox root"));
    CHECK_FALSE(sb.check("/etc/passwd", read).has_value());
  }
  SUBCASE("dot-dot traversal")
  {
    CHECK_FALSE(
        sb.check(l.root / "data" / ".." / ".." / "outside" / "secret.txt", read)
            .has_value());
    CHECK(
        sb.check(l.root / "data" / ".." / "data" / "a.txt", read).has_value());
  }
  SUBCASE("symlink inside the root is followed")
  {
    CHECK(sb.check(l.root / "link_in" / "a.txt", read).has_value());
    CHECK(sb.check(l.root / "file_link", read).has_value());
  }
  SUBCASE("symlink escaping the root is refused")
  {
    const auto r = sb.check(l.root / "link_out" / "secret.txt", read);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("symlink escape"));
  }
  SUBCASE("read-only root may be read")
  {
    CHECK(sb.check(l.ref / "r.txt", read).has_value());
  }
  SUBCASE("relative paths resolve against the current directory")
  {
    const auto saved = fs::current_path();
    fs::current_path(l.root);
    CHECK(sb.check("data/a.txt", read).has_value());
    CHECK_FALSE(sb.check("../outside/secret.txt", read).has_value());
    fs::current_path(saved);
  }
  SUBCASE("empty path")
  {
    CHECK_FALSE(sb.check("", read).has_value());
  }
}

TEST_CASE("PathSandbox::check confines writes")  // NOLINT
{
  const Layout l;
  const auto sb = l.make();
  using enum SandboxAccess;

  CHECK(sb.check(l.root / "out" / "new.parquet", write).has_value());
  {
    const auto r = sb.check(l.ref / "r.txt", write);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("read-only root"));
  }
  {
    const auto r = sb.check(l.root / "file_link", write);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("is a symlink"));
  }
  CHECK_FALSE(sb.check(l.root / "link_out" / "new.txt", write).has_value());
  CHECK_FALSE(sb.check(l.outside / "new.txt", write).has_value());
}

TEST_CASE("PathSandbox no_symlinks refuses every symlink")  // NOLINT
{
  const Layout l;
  const auto sb = l.make(/*no_symlinks=*/true);
  CHECK(sb.no_symlinks());
  const auto r = sb.check(l.root / "link_in" / "a.txt", SandboxAccess::read);
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().contains("symlinks are refused"));
  CHECK(sb.check(l.root / "data" / "a.txt", SandboxAccess::read).has_value());
}

TEST_CASE("PathSandbox::open_fd opens beneath the root")  // NOLINT
{
  const Layout l;
  const auto sb = l.make();
  using enum SandboxAccess;

  SUBCASE("read inside")
  {
    auto fd = sb.open_fd(l.root / "link_in" / "a.txt", O_RDONLY, read);
    REQUIRE(fd.has_value());
    char c = 0;
    CHECK(::read(*fd, &c, 1) == 1);
    CHECK(c == 'x');
    ::close(*fd);
  }
  SUBCASE("read escaping")
  {
    CHECK_FALSE(sb.open_fd(l.root / "link_out" / "secret.txt", O_RDONLY, read)
                    .has_value());
  }
  SUBCASE("created file gets mode 0640 regardless of the umask")
  {
    const UmaskGuard um {0};
    const auto p = l.root / "data" / "new.bin";
    auto fd = sb.open_fd(p, O_WRONLY | O_CREAT | O_TRUNC, write);
    REQUIRE(fd.has_value());
    ::close(*fd);
    CHECK(mode_of(p) == k_sandbox_file_mode);
    // Re-opening an existing file keeps working (no O_EXCL failure).
    auto fd2 = sb.open_fd(p, O_WRONLY | O_CREAT | O_TRUNC, write);
    REQUIRE(fd2.has_value());
    ::close(*fd2);
  }
  SUBCASE("write through a final symlink is refused")
  {
    CHECK_FALSE(sb.open_fd(l.root / "file_link", O_WRONLY | O_TRUNC, write)
                    .has_value());
  }
}

TEST_CASE("PathSandbox::create_directories")  // NOLINT
{
  const Layout l;
  const auto sb = l.make();
  const UmaskGuard um {0};

  const auto d = l.root / "out" / "logs" / "deep";
  REQUIRE(sb.create_directories(d).has_value());
  CHECK(fs::is_directory(d));
  CHECK(mode_of(l.root / "out") == k_sandbox_dir_mode);
  CHECK(mode_of(d) == k_sandbox_dir_mode);
  CHECK(sb.create_directories(d).has_value());  // idempotent

  CHECK_FALSE(sb.create_directories(l.root / "link_out" / "x").has_value());
  CHECK_FALSE(fs::exists(l.outside / "x"));
  CHECK_FALSE(sb.create_directories(l.base / "elsewhere").has_value());
}

TEST_CASE("process-wide sandbox gates")  // NOLINT
{
  const Layout l;
  using enum SandboxAccess;

  SUBCASE("no sandbox: gates are no-ops")
  {
    clear_path_sandbox();
    CHECK_FALSE(path_sandbox_active());
    CHECK(sandbox_check(l.outside / "secret.txt", read).has_value());
    CHECK_NOTHROW(sandbox_require(l.outside / "secret.txt", read, "x"));
    auto in = sandbox_ifstream(l.outside / "secret.txt");
    CHECK(in.is_open());
  }

  SUBCASE("installed sandbox")
  {
    const SandboxGuard guard;
    REQUIRE(
        install_path_sandbox(PathSandboxConfig {.root = l.root}).has_value());
    REQUIRE(path_sandbox_active());

    CHECK_FALSE(sandbox_check(l.outside / "secret.txt", read).has_value());
    CHECK_THROWS_AS(sandbox_require(l.outside / "secret.txt", read, "what"),
                    SandboxViolation);
    CHECK_FALSE(sandbox_ifstream(l.outside / "secret.txt").is_open());
    CHECK(sandbox_ifstream(l.root / "data" / "a.txt").is_open());

    // ofstream drop-in: refused path gives a closed stream, no file.
    CHECK_FALSE(sandbox_ofstream(l.outside / "w.txt").is_open());
    CHECK_FALSE(fs::exists(l.outside / "w.txt"));
    {
      auto out = sandbox_ofstream(l.root / "w.txt");
      CHECK(out.is_open());
      out << "ok";
    }
    CHECK(fs::exists(l.root / "w.txt"));

    std::error_code ec;
    CHECK_FALSE(sandbox_create_directories(l.outside / "d", ec));
    CHECK(ec == std::errc::permission_denied);
    CHECK_FALSE(fs::exists(l.outside / "d"));
    CHECK(sandbox_create_directories(l.root / "d", ec));
    CHECK_FALSE(ec);
    CHECK_THROWS_AS((void)sandbox_create_directories_or_throw(l.outside / "d2"),
                    SandboxViolation);

    // Arrow helpers.
    CHECK_FALSE(
        sandbox_open_readable((l.outside / "secret.txt").string()).ok());
    CHECK(sandbox_open_readable((l.root / "data" / "a.txt").string()).ok());
    CHECK_FALSE(sandbox_open_output((l.outside / "o.bin").string()).ok());
    {
      auto out = sandbox_open_output((l.root / "o.bin").string());
      REQUIRE(out.ok());
      CHECK((*out)->Write("abc", 3).ok());
      CHECK((*out)->Close().ok());
    }
    CHECK(fs::file_size(l.root / "o.bin") == 3);

    // Table reader: an escaping stem fails loudly.
    const auto t = csv_read_table(l.outside / "secret");
    REQUIRE_FALSE(t.has_value());
    CHECK(t.error().contains("path sandbox"));

    // Sandbox errors are input errors.
    CHECK(classify_error_exit_code(t.error()) == 2);
  }

  SUBCASE("parse errors do not echo file content under a sandbox")
  {
    const auto bad = l.root / "bad.json";
    touch(bad, R"({"options": {"use_single_bus": SECRET_TOKEN}})");
    const std::vector<std::string> files {bad.string()};
    const auto plain = parse_planning_files(files, std::nullopt, "");
    REQUIRE_FALSE(plain.has_value());
    // The context window ends at the error position: the bytes before it
    // (here the member name) are echoed without a sandbox.
    CHECK(plain.error().contains("use_single_bus"));
    {
      const SandboxGuard guard;
      REQUIRE(
          install_path_sandbox(PathSandboxConfig {.root = l.root}).has_value());
      const auto boxed = parse_planning_files(files, std::nullopt, "");
      REQUIRE_FALSE(boxed.has_value());
      CHECK(boxed.error().contains("line"));
      CHECK_FALSE(boxed.error().contains("use_single_bus"));
      CHECK_FALSE(boxed.error().contains("SECRET"));

      // A planning file outside the sandbox is refused before it is read.
      const auto out_json = l.outside / "case.json";
      touch(out_json, "{}");
      const auto refused = parse_planning_files(
          std::vector<std::string> {out_json.string()}, std::nullopt, "");
      REQUIRE_FALSE(refused.has_value());
      CHECK(refused.error().contains("path sandbox"));

      // The same for a compressed planning file (#857): refused
      // outside the sandbox (also through a symlink), and its parse errors
      // are not echoed inside.
      sbx_write_packed(l.outside / "packed.json.zst", "{}");
      const auto refused_zst = parse_planning_files(
          std::vector<std::string> {(l.outside / "packed").string()},
          std::nullopt,
          "");
      REQUIRE_FALSE(refused_zst.has_value());
      CHECK(refused_zst.error().contains("path sandbox"));
      CHECK_FALSE(parse_planning_files(
                      std::vector<std::string> {
                          (l.root / "link_out" / "packed.json.zst").string()},
                      std::nullopt,
                      "")
                      .has_value());
      sbx_write_packed(l.root / "badz.json.zst",
                       R"({"options": {"use_single_bus": SECRET_TOKEN}})");
      const auto boxed_zst = parse_planning_files(
          std::vector<std::string> {(l.root / "badz").string()},
          std::nullopt,
          "");
      REQUIRE_FALSE(boxed_zst.has_value());
      CHECK(boxed_zst.error().contains("line"));
      CHECK_FALSE(boxed_zst.error().contains("SECRET"));
    }
  }
}

TEST_CASE("cut-file sidecars are read through the sandbox")  // NOLINT
{
  // #859: the manifest / signature sidecars of a cut file were
  // read with a plain std::ifstream, so a sidecar symlink leading outside
  // the sandbox was followed.
  const Layout l;
  const auto cuts = l.root / "cuts.csv";
  touch(cuts,
        "phase,iteration,scene,rhs,Reservoir:rsv1\n"
        "1,3,1,-5000.5,0.25\n");
  const auto manifest = cuts::manifest_path_for(cuts);
  const auto signature = cuts::signature_path_for(cuts);
  touch(l.outside / "manifest.json", "{\"outside\": true}");
  fs::create_symlink(l.outside / "manifest.json", manifest);
  touch(signature, "inside signature");

  // Without a sandbox the symlink is an ordinary file.
  {
    const auto c = cuts::read_cut_file(cuts);
    REQUIRE_MESSAGE(c.has_value(), c.error_or(""));
    CHECK(c->manifest_text.value_or("").contains("outside"));
  }

  const SandboxGuard guard;
  REQUIRE(install_path_sandbox(PathSandboxConfig {.root = l.root}).has_value());
  const auto c = cuts::read_cut_file(cuts);
  REQUIRE_MESSAGE(c.has_value(), c.error_or(""));
  CHECK(c->table.rows.size() == 1);
  CHECK_FALSE(c->manifest_text.has_value());
  // A sidecar inside the sandbox is still read.
  CHECK(c->signature_text.value_or("") == "inside signature");
}

TEST_CASE("refused sandbox streams test false")  // NOLINT
{
  // #859 follow-up: a refused sandbox_ifstream / sandbox_ofstream
  // was a default-constructed stream, which is good(): a caller testing
  // `if (!in)` (as the header documents) took the refusal for an empty,
  // readable file.  A refused or missing stream must be falsy and closed.
  const Layout l;
  fs::create_symlink(l.outside / "secret.txt", l.root / "escape.txt");
  const SandboxGuard guard;
  REQUIRE(install_path_sandbox(PathSandboxConfig {.root = l.root}).has_value());

  SUBCASE("read outside the sandbox (by path)")
  {
    const auto in = sandbox_ifstream(l.outside / "secret.txt");
    CHECK_FALSE(in.is_open());
    CHECK(!in);
    CHECK(in.fail());
  }
  SUBCASE("read through a symlink that escapes")
  {
    const auto in = sandbox_ifstream(l.root / "escape.txt");
    CHECK_FALSE(in.is_open());
    CHECK(!in);
  }
  SUBCASE("missing file inside the sandbox")
  {
    const auto in = sandbox_ifstream(l.root / "no_such.txt");
    CHECK_FALSE(in.is_open());
    CHECK(!in);
  }
  SUBCASE("write outside the sandbox")
  {
    const auto out = sandbox_ofstream(l.outside / "new.txt");
    CHECK_FALSE(out.is_open());
    CHECK(!out);
    CHECK_FALSE(fs::exists(l.outside / "new.txt"));
  }
  SUBCASE("allowed read stays good")
  {
    const auto in = sandbox_ifstream(l.root / "data" / "a.txt");
    CHECK(in.is_open());
    CHECK(static_cast<bool>(in));
  }
}

TEST_CASE("path_sandbox_config_from_env")  // NOLINT
{
  using gtopt::test::config::ScopedEnv;
  const ScopedEnv root {std::string {k_sandbox_root_env}.c_str(), std::nullopt};
  CHECK_FALSE(path_sandbox_config_from_env().has_value());

  const auto cfg = [&root]
  {
    const ScopedEnv reads {std::string {k_sandbox_read_roots_env}.c_str(),
                           "/srv/ref::/srv/ref2"};
    const ScopedEnv links {std::string {k_sandbox_no_symlinks_env}.c_str(),
                           "yes"};
    root.set("/srv/case");
    return path_sandbox_config_from_env();
  }();

  REQUIRE(cfg.has_value());
  const auto c = cfg.value_or(PathSandboxConfig {});
  CHECK(c.root == "/srv/case");
  REQUIRE(c.read_roots.size() == 2);
  CHECK(c.read_roots[1] == "/srv/ref2");
  CHECK(c.no_symlinks);
}

TEST_CASE("active_path_sandbox keeps a replaced sandbox alive")  // NOLINT
{
  // Regression: install / clear used to destroy the active sandbox (and
  // close its root fds) while a reader still held the raw pointer.
  const Layout l;
  const SandboxGuard guard;
  REQUIRE(install_path_sandbox(PathSandboxConfig {.root = l.root}).has_value());
  const auto held = active_path_sandbox();
  REQUIRE(held != nullptr);

  clear_path_sandbox();
  CHECK_FALSE(path_sandbox_active());
  CHECK(active_path_sandbox() == nullptr);
  REQUIRE(install_path_sandbox(PathSandboxConfig {.root = l.ref}).has_value());
  CHECK(active_path_sandbox() != held);

  // The old sandbox is intact: same root, root fd still open.
  CHECK(held->root() == l.root);
  CHECK(
      held->check(l.root / "data" / "a.txt", SandboxAccess::read).has_value());
  const auto fd =
      held->open_fd(l.root / "data" / "a.txt", O_RDONLY, SandboxAccess::read);
  REQUIRE(fd.has_value());
  CHECK(::close(fd.value_or(-1)) == 0);
}

TEST_CASE("sandbox streams open the checked file through its fd")  // NOLINT
{
  // sandbox_ofstream / sandbox_ifstream no longer re-open by name after the
  // check: the stream is attached to the fd that open_fd resolved
  // (openat2 RESOLVE_BENEATH / O_NOFOLLOW).  The open modes keep their
  // std::fstream meaning.
  const Layout l;
  const SandboxGuard guard;
  REQUIRE(install_path_sandbox(PathSandboxConfig {.root = l.root}).has_value());
  const auto f = l.root / "data" / "s.txt";
  const auto slurp = [&]
  {
    auto in = sandbox_ifstream(f);
    REQUIRE(in.is_open());
    return std::string {std::istreambuf_iterator<char> {in}, {}};
  };

  {
    auto out = sandbox_ofstream(f);
    REQUIRE(out.is_open());
    out << "first line";
  }
  CHECK(slurp() == "first line");
  CHECK(mode_of(f) == k_sandbox_file_mode);
  {
    auto out = sandbox_ofstream(f);  // trunc
    REQUIRE(out.is_open());
    out << "2";
  }
  CHECK(slurp() == "2");
  {
    auto out = sandbox_ofstream(f, std::ios::out | std::ios::app);
    REQUIRE(out.is_open());
    out << "3";
  }
  CHECK(slurp() == "23");

  // A missing input is a silently closed stream, as with std::ifstream.
  CHECK_FALSE(sandbox_ifstream(l.root / "data" / "missing.txt").is_open());
  // Writing through a symlink is refused (the last component is opened
  // O_NOFOLLOW), reading one inside the root is allowed.
  CHECK_FALSE(sandbox_ofstream(l.root / "file_link").is_open());
  CHECK(sandbox_ifstream(l.root / "file_link").is_open());
  CHECK_FALSE(sandbox_ifstream(l.root / "link_out" / "secret.txt").is_open());
}

TEST_CASE(  // NOLINT
    "PathSandbox open without openat2 never follows a symlink [regression]")
{
  // #1214: without openat2 (ENOSYS: old kernel, seccomp) open_fd
  // re-opened the checked canonical path with ::open and followed a
  // component swapped for a symlink after the check.  The fallback walks
  // the path from the root's fd with O_NOFOLLOW at every step.
  const auto base = gtopt::test::unique_test_dir("sandbox_nofollow");
  const auto root = base / "root";
  const auto outside = base / "outside";
  std::filesystem::create_directories(root / "sub");
  std::filesystem::create_directories(outside);
  std::ofstream(root / "sub" / "file.txt") << "inside";
  std::ofstream(outside / "secret.txt") << "secret";
  std::filesystem::create_directory_symlink(outside, root / "link");
  std::filesystem::create_symlink(outside / "secret.txt", root / "flink");

  const int root_fd = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  REQUIRE(root_fd >= 0);
  const auto walk = [&](const std::filesystem::path& rel) -> int
  { return detail::sandbox_openat_nofollow(root_fd, rel, O_RDONLY, 0600U); };

  SUBCASE("a plain path opens")
  {
    const int fd = walk("sub/file.txt");
    CHECK(fd >= 0);
    if (fd >= 0) {
      ::close(fd);
    }
    const int dot = walk(".");
    CHECK(dot >= 0);
    if (dot >= 0) {
      ::close(dot);
    }
  }
  SUBCASE("a symlinked directory component is refused")
  {
    errno = 0;
    CHECK(walk("link/secret.txt") == -1);
    CHECK(errno == ELOOP);
  }
  SUBCASE("a symlinked final component is refused")
  {
    errno = 0;
    CHECK(walk("flink") == -1);
    CHECK(errno == ELOOP);
  }
  SUBCASE("a .. component is refused")
  {
    errno = 0;
    CHECK(walk("../outside/secret.txt") == -1);
    CHECK(errno == EXDEV);
  }
  SUBCASE("open_fd through the fallback still reads a checked file")
  {
    auto sb = PathSandbox::create(PathSandboxConfig {.root = root});
    REQUIRE(sb.has_value());
    detail::set_sandbox_force_no_openat2(true);
    const auto fd =
        sb->open_fd(root / "sub" / "file.txt", O_RDONLY, SandboxAccess::read);
    detail::set_sandbox_force_no_openat2(false);
    REQUIRE(fd.has_value());
    ::close(*fd);
  }
  ::close(root_fd);
  std::filesystem::remove_all(base);
}
