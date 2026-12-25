// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_table_file_gzip.cpp
 * @brief     A short CSV table written with gzip, with and without Arrow
 * @date      2026-12-23
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * No Arrow header here: the file also runs with GTOPT_USE_ARROW=OFF, where
 * gtopt compresses the CSV itself with zlib.
 */

#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/table_file_writer.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

// A short text without repeats does not shrink: deflate needs about n + 2
// bytes and gzip adds 18 (header 10, trailer 8).  The buffer was
// compressBound(n) = n + 13, which counts the 6 bytes of a zlib stream, so
// a one-row table failed with "gzip: deflate failed" and had no file.
TEST_CASE("write_table_file: gzip of a one-row CSV")  // NOLINT
{
  const auto dir = test::unique_test_dir("table_gzip");
  constexpr std::string_view text = "scene,phase,obj\n1,2,3456.75\n";
  const auto parsed = read_csv_table(text);
  REQUIRE(parsed.has_value());
  const auto table = parsed.value_or(nullptr);
  REQUIRE(table != nullptr);

  const auto write = [&](std::string_view codec)
  {
    return write_table_file(*table,
                            dir / "short",
                            TableWriteOptions {
                                .format = TableFileFormat::csv,
                                .compression = std::string {codec},
                            });
  };
  const auto plain = write("uncompressed");
  REQUIRE(plain.has_value());
  const auto gzip = write("gzip");
  REQUIRE(gzip.has_value());
  CHECK(gzip->filename() == "short.csv.gz");

  const auto plain_text = read_csv_file_text(*plain);
  const auto gzip_text = read_csv_file_text(*gzip);
  REQUIRE(plain_text.has_value());
  REQUIRE(gzip_text.has_value());
  CHECK(plain_text->contains("3456.75"));
  CHECK(*gzip_text == *plain_text);

  test::remove_test_path(dir);
}

#if !GTOPT_USE_ARROW
TEST_CASE("compress_table_csv: a level above the codec's range")  // NOLINT
{
  const std::string text = "block,uid:1\n1,2.5\n";
  for (const auto codec : {TableCsvCodec::gzip, TableCsvCodec::zstd}) {
    const auto top = compress_table_csv(text, codec, 1000);
    REQUIRE(top.has_value());
    CHECK_FALSE(top.value_or("").empty());
  }
  CHECK(compress_table_csv(text, TableCsvCodec::gzip, 12)
        == compress_table_csv(text, TableCsvCodec::gzip, 9));
}
#endif
