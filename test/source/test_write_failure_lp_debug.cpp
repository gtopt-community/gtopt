// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_write_failure_lp_debug.cpp
 * @brief: a failed LP compression never deletes the source
 * @copyright Copyright (c) 2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>

#include <doctest/doctest.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/lp_debug_writer.hpp>

#include "fault_injection.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;
namespace afd = gtopt::atomic_file_detail;

/// 64 KiB of incompressible bytes: the compressed file is as large as the
/// source, so a small file-size cap cuts it short.
[[nodiscard]] std::string lpdbg_random_bytes()
{
  // xorshift32: deterministic, incompressible enough for zstd / zlib
  std::uint32_t x = 2463534242U;
  std::string bytes(64UZ * 1024UZ, '\0');
  for (auto& c : bytes) {
    x ^= x << 13U;
    x ^= x >> 17U;
    x ^= x << 5U;
    c = static_cast<char>(x & 0xFFU);
  }
  return bytes;
}

void lpdbg_write(const fs::path& p, const std::string& bytes)
{
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << bytes;
}

ssize_t lpdbg_write_enospc(int /*fd*/, const void* /*buf*/, std::size_t /*n*/)
{
  errno = ENOSPC;
  return -1;
}

int lpdbg_fsync_eio(int /*fd*/)
{
  errno = EIO;
  return -1;
}

struct LpdbgSeamGuard
{
  afd::Seams saved;
  explicit LpdbgSeamGuard(const afd::Seams& s)
      : saved(afd::set_seams(s))
  {
  }
  LpdbgSeamGuard(const LpdbgSeamGuard&) = delete;
  LpdbgSeamGuard& operator=(const LpdbgSeamGuard&) = delete;
  LpdbgSeamGuard(LpdbgSeamGuard&&) = delete;
  LpdbgSeamGuard& operator=(LpdbgSeamGuard&&) = delete;
  ~LpdbgSeamGuard() { std::ignore = afd::set_seams(saved); }
};

constexpr const char* lpdbg_env = "GTOPT_TEST_LPDBG_FSIZE_DIR";
constexpr const char* lpdbg_body =
    "lp_debug compression under a file-size cap (spawned)";

}  // namespace

TEST_CASE("lp_debug zstd: ENOSPC at write keeps the source LP")  // NOLINT
{
  const auto dir = test::unique_test_dir("lpdbg_zstd_enospc");
  const auto src = dir / "m.lp";
  const auto bytes = lpdbg_random_bytes();
  lpdbg_write(src, bytes);
  {
    const LpdbgSeamGuard seam {afd::Seams {.write_fn = lpdbg_write_enospc}};
    CHECK(zstd_lp_file_inline(src.string()).empty());
  }
  CHECK(test::fi_slurp(src) == bytes);
  CHECK_FALSE(fs::exists(dir / "m.lp.zst"));
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  fs::remove_all(dir);
}

TEST_CASE("lp_debug zstd/gzip: fsync EIO keeps the source LP")  // NOLINT
{
  const auto dir = test::unique_test_dir("lpdbg_fsync_eio");
  const auto src = dir / "m.lp";
  const auto bytes = lpdbg_random_bytes();
  lpdbg_write(src, bytes);
  // LP files are `bulk` (fio): fsync'ed only under `output_fsync = all`.
  const auto saved_policy = fio::fsync_policy();
  fio::set_fsync_policy(OutputFsync::all);
  {
    const LpdbgSeamGuard seam {afd::Seams {.fsync_fn = lpdbg_fsync_eio}};
    CHECK(zstd_lp_file_inline(src.string()).empty());
    CHECK(gzip_lp_file_inline(src.string()).empty());
  }
  fio::set_fsync_policy(saved_policy);
  CHECK(test::fi_slurp(src) == bytes);
  CHECK_FALSE(fs::exists(dir / "m.lp.zst"));
  CHECK_FALSE(fs::exists(dir / "m.lp.gz"));
  CHECK(test::fi_tmp_leftovers(dir) == 0);

  // without the fault both still work and remove the source
  CHECK(gzip_lp_file_inline(src.string()) == (dir / "m.lp.gz").string());
  CHECK_FALSE(fs::exists(src));
  fs::remove_all(dir);
}

TEST_CASE("lp_debug compression under a file-size cap (spawned)")  // NOLINT
{
  const char* const where = std::getenv(lpdbg_env);
  if (where == nullptr || *where == '\0') {
    return;
  }
  const fs::path dir {where};
  REQUIRE(test::fi_limit_file_size(4096));
  unsigned code = 0U;
  if (!zstd_lp_file_inline((dir / "z.lp").string()).empty()) {
    code |= 1U;
  }
  if (!gzip_lp_file_inline((dir / "g.lp").string()).empty()) {
    code |= 2U;
  }
  std::ofstream(dir / "result") << code;
}

TEST_CASE("lp_debug compression: real EFBIG keeps the source LP")  // NOLINT
{
  const auto dir = test::unique_test_dir("lpdbg_fsize");
  const auto bytes = lpdbg_random_bytes();
  lpdbg_write(dir / "z.lp", bytes);
  lpdbg_write(dir / "g.lp", bytes);
  const auto status =
      test::spawn_test_body(lpdbg_body, lpdbg_env, dir.string(), dir / "log");
  CAPTURE(test::fi_slurp(dir / "log"));
  REQUIRE(test::fi_exited_ok(status));
  CHECK(test::fi_slurp(dir / "result") == "0");
  CHECK(test::fi_slurp(dir / "z.lp") == bytes);
  CHECK(test::fi_slurp(dir / "g.lp") == bytes);
  CHECK_FALSE(fs::exists(dir / "z.lp.zst"));
  CHECK_FALSE(fs::exists(dir / "g.lp.gz"));
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  fs::remove_all(dir);
}
