// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_text_input_fds.cpp
 * @brief     `read_text_file` closes the file it read
 * @date      2026-12-24
 *
 * The reader of a build without Arrow kept every input file open: a
 * process that loads many cases failed with "Too many open files".
 */

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <system_error>

#include <doctest/doctest.h>
#include <gtopt/compressed_text_file.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

#ifdef __linux__
namespace
{

/// Descriptors of this process that point at @p file.
[[nodiscard]] auto tifds_open_on(const std::filesystem::path& file) -> int
{
  int n = 0;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator("/proc/self/fd")) {
    if (std::filesystem::read_symlink(e.path(), ec) == file) {
      ++n;
    }
  }
  return n;
}

}  // namespace

TEST_CASE("read_text_file leaves no file open")  // NOLINT
{
  const auto dir = std::filesystem::canonical(
      gtopt::test::unique_test_dir("text_input_fds"));
  constexpr std::uint64_t cap = 4;

  SUBCASE("plain file")
  {
    const auto file = dir / "in.json";
    std::ofstream(file) << "{}";
    const auto text = read_text_file(file, cap);
    REQUIRE(text.has_value());
    CHECK(*text == "{}");
    CHECK(tifds_open_on(file) == 0);
  }
  SUBCASE("file over the size limit")
  {
    const auto file = dir / "big.json";
    std::ofstream(file) << "{\"a\": 1}";
    CHECK_FALSE(read_text_file(file, cap).has_value());
    CHECK(tifds_open_on(file) == 0);
  }
  SUBCASE("broken compressed file")
  {
    const auto file = dir / "bad.json.gz";
    std::ofstream(file) << "nope";
    CHECK_FALSE(read_text_file(file, cap).has_value());
    CHECK(tifds_open_on(file) == 0);
  }
}
#endif  // __linux__
