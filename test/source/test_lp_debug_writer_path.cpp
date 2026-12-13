/**
 * @file      test_lp_debug_writer_path.cpp
 * @brief     compress_lp_file never runs an external program
 * @date      2026-11-22
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `compress_lp_file` used to spawn whatever compressors were on PATH
 * (`gtopt_compress_lp`, `zstd`, `gzip`, `lz4`, ...).  Since every model
 * file goes through the file layer it compresses with the
 * inline libzstd / zlib only.  These tests put fake tools on PATH that
 * would leave a marker file, and check that none of them ever runs.
 * Helpers are prefixed `ldwp_` for unity builds.
 */

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <random>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/lp_debug_writer.hpp>

#include "config_test_helpers.hpp"

using namespace gtopt;

namespace
{

/// Temp dir with a `bin/` subdir that replaces PATH for the guard's
/// lifetime; the original PATH is restored on destruction.
class LdwpPathSandbox
{
public:
  LdwpPathSandbox()
      : m_root_(std::filesystem::temp_directory_path()
                / ("gtopt_ldwp_"
                   + std::to_string(
                       static_cast<std::uint64_t>(std::random_device {}()))))
  {
    std::filesystem::create_directories(bin());
    m_path_.emplace("PATH", bin().string());
  }

  ~LdwpPathSandbox()
  {
    m_path_.reset();  // restore PATH before removing the sandbox
    std::error_code ec;
    std::filesystem::remove_all(m_root_, ec);
  }

  LdwpPathSandbox(const LdwpPathSandbox&) = delete;
  LdwpPathSandbox(LdwpPathSandbox&&) = delete;
  auto operator=(const LdwpPathSandbox&) -> LdwpPathSandbox& = delete;
  auto operator=(LdwpPathSandbox&&) -> LdwpPathSandbox& = delete;

  [[nodiscard]] auto bin() const -> std::filesystem::path
  {
    return m_root_ / "bin";
  }

  /// Install an executable `/bin/sh` script named @p name.
  void tool(const std::string& name, const std::string& body) const
  {
    const auto p = bin() / name;
    {
      std::ofstream out(p);
      out << "#!/bin/sh\n" << body << "\n";
    }
    std::filesystem::permissions(p,
                                 std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace);
  }

  /// Write a small LP file and return its path.
  [[nodiscard]] auto lp_file(const std::string& name = "m.lp") const
      -> std::string
  {
    const auto p = m_root_ / name;
    std::ofstream out(p);
    out << "Minimize\n obj: x\nSubject To\n c1: x >= 1\nEnd\n";
    return p.string();
  }

private:
  std::filesystem::path m_root_;
  std::optional<test::config::ScopedEnv> m_path_;
};

}  // namespace

TEST_CASE("compress_lp_file - tools on PATH are never run")  // NOLINT
{
  LdwpPathSandbox sb;
  const auto marker = sb.bin().parent_path() / "ran";
  for (const auto* name : {"gtopt_compress_lp", "zstd", "gzip", "lz4", "xz"}) {
    sb.tool(name,
            std::string {"/bin/touch '"} + marker.string()
                + R"('; for f; do :; done; /bin/rm -f "$f")");
  }

  SUBCASE("default codec: inline libzstd")
  {
    const auto lp = sb.lp_file();
    CHECK(compress_lp_file(lp, "") == lp + ".zst");
    CHECK_FALSE(std::filesystem::exists(lp));
  }
  SUBCASE("gzip: inline zlib")
  {
    const auto lp = sb.lp_file();
    CHECK(compress_lp_file(lp, "gzip") == lp + ".gz");
  }
  SUBCASE("a codec gtopt does not write falls back to inline zstd")
  {
    const auto lp = sb.lp_file();
    CHECK(compress_lp_file(lp, "lz4") == lp + ".zst");
    CHECK(compress_lp_file(sb.lp_file("n.lp"), "xz")
          == (sb.bin().parent_path() / "n.lp.zst").string());
  }
  SUBCASE("unreadable source: kept path returned, nothing run")
  {
    const auto missing = (sb.bin().parent_path() / "missing.lp").string();
    CHECK(compress_lp_file(missing, "") == missing);
  }
  CHECK_FALSE(std::filesystem::exists(marker));
}

TEST_CASE(  // NOLINT
    "compress_lp_file - shell metacharacters in the path are inert")
{
  LdwpPathSandbox sb;
  const auto lp = sb.lp_file("a;b $(x) `y`.lp");
  CHECK(compress_lp_file(lp, "zstd") == lp + ".zst");
  CHECK(std::filesystem::exists(lp + ".zst"));
}
