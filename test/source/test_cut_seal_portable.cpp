// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_seal_portable.cpp
 * @brief     atomic_private_write / sealed_private_write checks that run on
 *            every platform (test_cut_seal.cpp reads POSIX modes and is
 *            POSIX-only on Windows)
 * @date      2026-12-10
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cstddef>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/cut_seal.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] std::string seal_portable_slurp(const std::filesystem::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST_CASE("cut seal: atomic private write, every platform")  // NOLINT
{
  // The temporary is flushed (fsync / Windows _commit) through a reopened
  // descriptor before the rename.  On Windows that reopen once asked for
  // read-only access, _commit failed with EBADF and every cascade cut save
  // was lost ("fsync ...: Bad file descriptor").
  const auto dir = gtopt::test::unique_test_dir("cut_seal_portable");
  const auto final_path = dir / "cascade_cuts_1.parquet";

  SUBCASE("the write succeeds and leaves only the final file")
  {
    const auto r = atomic_private_write(
        final_path,
        [](const std::filesystem::path& tmp) -> std::expected<void, std::string>
        {
          std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
          out << "payload";
          return {};
        });
    REQUIRE(r.has_value());  // the Windows bug failed here
    CHECK(seal_portable_slurp(final_path) == "payload");
    std::size_t n = 0;
    for ([[maybe_unused]] const auto& e :
         std::filesystem::directory_iterator(dir))
    {
      ++n;
    }
    CHECK(n == 1);
  }

  SUBCASE("the flush reopen does not truncate the data")
  {
    const std::string big(std::size_t {1} << 20U, 'x');
    const auto r = atomic_private_write(
        final_path,
        [&](const std::filesystem::path& tmp)
            -> std::expected<void, std::string>
        {
          std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
          out << big;
          return {};
        });
    REQUIRE(r.has_value());
    CHECK(std::filesystem::file_size(final_path) == big.size());
  }

  SUBCASE("sealed write with a file key")
  {
    const auto key = CutSealKey::generate(CutSealDigest::file);
    const auto r = sealed_private_write(
        final_path,
        key,
        [](const std::filesystem::path& tmp) -> std::expected<void, std::string>
        {
          std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
          out << "sealed payload";
          return {};
        });
    REQUIRE(r.has_value());
    CHECK(seal_portable_slurp(final_path) == "sealed payload");
    CHECK(verify_file_seal(final_path, key).has_value());
  }

  std::filesystem::remove_all(dir);
}
