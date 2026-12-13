// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_write_failure_csv.cpp
 * @brief / #878: CSV tables and text outputs are never
 *            left truncated under their final name
 * @copyright Copyright (c) 2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>

#include <doctest/doctest.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/solution_csv.hpp>

#include "fault_injection.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;
namespace afd = gtopt::atomic_file_detail;

struct CsvFaultGuard
{
  CsvFaultGuard(int nth, int err)
  {
    fio::fio_detail::set_stream_fault(nth, err);
  }
  CsvFaultGuard(const CsvFaultGuard&) = delete;
  CsvFaultGuard& operator=(const CsvFaultGuard&) = delete;
  CsvFaultGuard(CsvFaultGuard&&) = delete;
  CsvFaultGuard& operator=(CsvFaultGuard&&) = delete;
  ~CsvFaultGuard() { fio::fio_detail::set_stream_fault(-1, 0); }
};

ssize_t csvt_write_enospc(int /*fd*/, const void* /*b*/, std::size_t /*n*/)
{
  errno = ENOSPC;
  return -1;
}

struct CsvSeamGuard
{
  afd::Seams saved;
  explicit CsvSeamGuard(const afd::Seams& s)
      : saved(afd::set_seams(s))
  {
  }
  CsvSeamGuard(const CsvSeamGuard&) = delete;
  CsvSeamGuard& operator=(const CsvSeamGuard&) = delete;
  CsvSeamGuard(CsvSeamGuard&&) = delete;
  CsvSeamGuard& operator=(CsvSeamGuard&&) = delete;
  ~CsvSeamGuard() { std::ignore = afd::set_seams(saved); }
};

/// A solution.csv-shaped table of @p rows rows.
[[nodiscard]] CsvTable csvt_table(std::size_t rows)
{
  CsvTable t {{
      {.name = "scene", .kind = CsvKind::number},
      {.name = "phase", .kind = CsvKind::number},
      {.name = "status", .kind = CsvKind::text},
  }};
  for (std::size_t i = 0; i < rows; ++i) {
    t.add_row({std::to_string(i), std::to_string(i % 7), "optimal"});
  }
  return t;
}

constexpr const char* csvt_env = "GTOPT_TEST_CSVT_FSIZE_DIR";
constexpr const char* csvt_body = "CSV tables under a file-size cap (spawned)";

}  // namespace

TEST_CASE(
    "CSV table: a failed rewrite keeps the previous solution.csv")  // NOLINT
{
  const auto dir = test::unique_test_dir("csvt_keep");
  const auto f = dir / "solution.csv";
  REQUIRE(csvt_table(2).write(f, false, fio::FileClass::critical));
  const auto before = test::fi_slurp(f);
  REQUIRE_FALSE(before.empty());

  SUBCASE("ENOSPC on the first write: nothing new, old file intact")
  {
    const CsvFaultGuard fault {1, ENOSPC};
    const auto w = csvt_table(100).write(f);
    REQUIRE_FALSE(w.has_value());
    CHECK(w.error().contains("solution.csv"));
    CHECK(w.error().contains("No space left"));
  }
  SUBCASE("EDQUOT at close (NFS): old file intact")
  {
    const CsvFaultGuard fault {0, EDQUOT};
    CHECK_FALSE(csvt_table(100).write(f).has_value());
  }
  SUBCASE("write_csv_sections: the second section fails")
  {
    const CsvFaultGuard fault {2, ENOSPC};
    const auto a = csvt_table(3);
    const auto b = csvt_table(4);
    CHECK_FALSE(write_csv_sections(f, {&a, &b}).has_value());
  }
  CHECK(test::fi_slurp(f) == before);
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  fs::remove_all(dir);
}

TEST_CASE("CSV table: a new file is never created on failure")  // NOLINT
{
  const auto dir = test::unique_test_dir("csvt_new");
  const auto f = dir / "sub" / "block_time.csv";
  {
    const CsvFaultGuard fault {1, ENOSPC};
    CHECK_FALSE(csvt_table(10).write(f).has_value());
  }
  CHECK_FALSE(fs::exists(f)); // no 0-byte final file 
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  // the output directory removed mid-run is created again
  REQUIRE(csvt_table(1).write(f));
  CHECK(fs::exists(f));
  fs::remove_all(dir);
}

TEST_CASE("write_output_text: ENOSPC keeps the previous file")  // NOLINT
{
  const auto dir = test::unique_test_dir("csvt_text");
  const auto f = dir / "planning.json";
  REQUIRE(write_output_text(f, "{\"old\": 1}"));
  {
    const CsvSeamGuard seam {afd::Seams {.write_fn = csvt_write_enospc}};
    const auto w = write_output_text(f, "{\"new\": 2}");
    REQUIRE_FALSE(w.has_value());
    CHECK(w.error().contains("planning.json"));
    CHECK(w.error().contains("ENOSPC"));
  }
  CHECK(test::fi_slurp(f) == "{\"old\": 1}");
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  fs::remove_all(dir);
}

TEST_CASE("CSV tables under a file-size cap (spawned)")  // NOLINT
{
  const char* const where = std::getenv(csvt_env);
  if (where == nullptr || *where == '\0') {
    return;
  }
  const fs::path dir {where};
  REQUIRE(test::fi_limit_file_size(4096));
  unsigned code = 0U;
  if (auto w = csvt_table(5000).write(dir / "solution.csv"); w) {
    code |= 1U;
  } else if (!w.error().contains("File too large")) {
    code |= 2U;
  }
  if (write_output_text(dir / "planning.json", std::string(20000, ' '))) {
    code |= 4U;
  }
  std::ofstream(dir / "result") << code;
}

TEST_CASE("CSV tables: real EFBIG keeps the previous files")  // NOLINT
{
  const auto dir = test::unique_test_dir("csvt_fsize");
  REQUIRE(csvt_table(2).write(dir / "solution.csv"));
  REQUIRE(write_output_text(dir / "planning.json", "{}"));
  const auto before = test::fi_slurp(dir / "solution.csv");
  const auto status =
      test::spawn_test_body(csvt_body, csvt_env, dir.string(), dir / "log");
  CAPTURE(test::fi_slurp(dir / "log"));
  REQUIRE(test::fi_exited_ok(status));
  CHECK(test::fi_slurp(dir / "result") == "0");
  CHECK(test::fi_slurp(dir / "solution.csv") == before);
  CHECK(test::fi_slurp(dir / "planning.json") == "{}");
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  fs::remove_all(dir);
}
