// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_secure_file.cpp
 * @brief     Portable no-follow file reads
 * @date      2026-12-01
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/run_policy.hpp>
#include <gtopt/secure_file.hpp>

#include "tmp_dir_helpers.hpp"

#ifndef _WIN32
#  include <sys/stat.h>
#  include <unistd.h>
#endif

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

void sf_write(const fs::path& p, std::string_view text)
{
  std::ofstream out(p, std::ios::binary);
  out << text;
}

}  // namespace

TEST_CASE("secure_file: owner_problem")  // NOLINT
{
  CHECK(owner_problem({.uid = 5, .group_or_world_writable = false}, 5).empty());
  CHECK(owner_problem({.uid = 6, .group_or_world_writable = false}, 5)
            .contains("owned by uid 6, must be owned by uid 5"));
  CHECK(owner_problem({.uid = 5, .group_or_world_writable = true}, 5)
            .contains("group- or world-writable"));
}

TEST_CASE("secure_file: read_file_nofollow")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("secure_file");
  const auto file = dir / "key.pub";
  sf_write(file, "hello key\n");

  SUBCASE("regular file: content, identity and owner")
  {
    const auto r = read_file_nofollow(file, 1024);
    REQUIRE(r.has_value());
    CHECK(r->content == "hello key\n");
    const auto info = path_info_nofollow(file);
    REQUIRE(info.has_value());
    if constexpr (owner_checks_supported()) {
      CHECK((info->identity && *info->identity == r->identity));
      CHECK(r->owner.has_value());
      CHECK(info->owner.has_value());
    } else {
      CHECK_FALSE(r->owner.has_value());
      CHECK_FALSE(info->identity.has_value());
    }
  }

  SUBCASE("empty file")
  {
    const auto empty = dir / "empty.pub";
    sf_write(empty, "");
    const auto r = read_file_nofollow(empty, 1024);
    REQUIRE(r.has_value());
    CHECK(r->content.empty());
  }

  SUBCASE("size limit")
  {
    CHECK(read_file_nofollow(file, 10).has_value());
    const auto r = read_file_nofollow(file, 9);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("too large"));
  }

  SUBCASE("missing file")
  {
    const auto r = read_file_nofollow(dir / "nope.pub", 1024);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("cannot open"));
  }

  SUBCASE("a directory is not a regular file")
  {
    const auto r = read_file_nofollow(dir, 1024);
    REQUIRE_FALSE(r.has_value());
#ifndef _WIN32
    CHECK(r.error().contains("not a regular file"));
#endif
  }

#ifndef _WIN32
  SUBCASE("a symlink is refused, not followed")
  {
    const auto link = dir / "link.pub";
    fs::create_symlink(file, link);
    const auto r = read_file_nofollow(link, 1024);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("symlink (refused)"));

    // path_info_nofollow describes the link itself, not its target.
    const auto li = path_info_nofollow(link);
    const auto fi = path_info_nofollow(file);
    REQUIRE(li.has_value());
    REQUIRE(fi.has_value());
    CHECK(li->identity != fi->identity);
  }

  SUBCASE("a FIFO is refused without blocking")
  {
    const auto fifo = dir / "fifo.pub";
    REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
    const auto r = read_file_nofollow(fifo, 1024);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("not a regular file"));
  }

  SUBCASE("owner and write bits come from the opened file")
  {
    const auto me = static_cast<unsigned>(::getuid());
    ::chmod(file.c_str(), 0644);
    auto r = read_file_nofollow(file, 1024);
    REQUIRE(r.has_value());
    REQUIRE(r->owner.has_value());
    CHECK(r->owner.value_or(FileOwner {}).uid == me);
    CHECK_FALSE(r->owner.value_or(FileOwner {}).group_or_world_writable);

    ::chmod(file.c_str(), 0664);
    r = read_file_nofollow(file, 1024);
    REQUIRE(r.has_value());
    CHECK(r->owner.value_or(FileOwner {}).group_or_world_writable);
    ::chmod(file.c_str(), 0644);
  }

  SUBCASE("path_info_nofollow: missing path is an error")
  {
    const auto r = path_info_nofollow(dir / "nope");
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("cannot stat"));
  }
#endif

  SUBCASE("warn_owner_check_skipped is safe to call repeatedly")
  {
    CHECK_NOTHROW(warn_owner_check_skipped("test keys"));
    CHECK_NOTHROW(warn_owner_check_skipped("test keys"));
  }
}

#ifndef _WIN32
TEST_CASE("secure_file: read_protected_key_file keeps POSIX errors")  // NOLINT
{
  const auto base = gtopt::test::unique_test_dir("secure_file_keys");
  const auto me = static_cast<unsigned>(::getuid());

  // A non-directory in the middle of the path is an error, not "no key"
  // (std::filesystem maps ENOTDIR to not_found; we must not).
  const auto plain = base / "plain";
  sf_write(plain, "x");
  const auto r = read_protected_key_file(plain / "sub" / "policy.pub", me);
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().contains("cannot stat"));

  // Directory ownership is checked even when the file is absent.
  const auto dir = base / "d";
  fs::create_directories(dir);
  ::chmod(dir.c_str(), 0775);
  const auto r2 = read_protected_key_file(dir / "policy.pub", me);
  REQUIRE_FALSE(r2.has_value());
  CHECK(r2.error().contains("directory"));
  ::chmod(dir.c_str(), 0755);
  const auto r3 = read_protected_key_file(dir / "policy.pub", me);
  REQUIRE(r3.has_value());
  CHECK_FALSE(r3->has_value());
}
#endif
