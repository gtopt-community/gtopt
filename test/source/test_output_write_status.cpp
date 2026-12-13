// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_output_write_status.cpp
 * @brief     Sidecar output writes: atomic, never truncated, failures
 * recorded 
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/output_write_status.hpp>
#include <gtopt/planning.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string ows_slurp(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char> {in}, {}};
}

ssize_t ows_write_enospc(int /*fd*/, const void* /*buf*/, std::size_t /*n*/)
{
  errno = ENOSPC;
  return -1;
}

}  // namespace

TEST_CASE("output write status: record, count, reset")  // NOLINT
{
  reset_output_write_failures();
  CHECK(output_write_failure_count() == 0);
  record_output_write_failure("planning.json", "disk full");
  record_output_write_failure("README.md", "EACCES");
  CHECK(output_write_failure_count() == 2);
  const auto msgs = output_write_failures();
  REQUIRE(msgs.size() == 2);
  CHECK(msgs[0] == "planning.json: disk full");
  CHECK(msgs[1] == "README.md: EACCES");
  reset_output_write_failures();
  CHECK(output_write_failure_count() == 0);
  CHECK(output_write_failures().empty());
}

TEST_CASE("write_json_output: a full disk never truncates the file")  // NOLINT
{
  const auto dir = test::unique_test_dir("ows_json");
  const auto file = dir / "planning.json";
  const Planning planning {.system = {.name = "OWS"}};
  REQUIRE(write_json_output(planning, file.string()).has_value());
  const auto good = ows_slurp(file);
  REQUIRE(good.contains("OWS"));

  // ENOSPC on every write(2): the error is returned and the previous,
  // complete document stays (the old ofstream path truncated it).
  const auto saved = atomic_file_detail::set_seams(atomic_file_detail::Seams {
      .write_fn = ows_write_enospc,
  });
  const Planning other {.system = {.name = "OTHER"}};
  const auto r = write_json_output(other, file.string());
  std::ignore = atomic_file_detail::set_seams(saved);
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().contains("ENOSPC"));
  CHECK(ows_slurp(file) == good);

  std::size_t tmp_left = 0;
  for (const auto& e : fs::directory_iterator(dir)) {
    tmp_left += e.path().extension() == ".tmp" ? 1U : 0U;
  }
  CHECK(tmp_left == 0);
  fs::remove_all(dir);
}

TEST_CASE("record_output_write_failure from many threads")  // NOLINT
{
  // Every writer may fail on its own worker thread: no record is lost and
  // the count matches the messages.
  reset_output_write_failures();
  constexpr std::size_t n_threads = 8;
  constexpr std::size_t n_each = 50;
  {
    std::vector<std::jthread> workers;
    workers.reserve(n_threads);
    for (std::size_t t = 0; t < n_threads; ++t) {
      workers.emplace_back(
          [t]
          {
            for (std::size_t i = 0; i < n_each; ++i) {
              record_output_write_failure(std::format("f{}_{}.json", t, i),
                                          "ENOSPC");
            }
          });
    }
  }
  const auto messages = output_write_failures();
  CHECK(output_write_failure_count() == n_threads * n_each);
  CHECK(messages.size() == n_threads * n_each);
  for (const auto& m : messages) {
    CHECK(m.contains("ENOSPC"));
  }
  reset_output_write_failures();
  CHECK(output_write_failure_count() == 0);
}
