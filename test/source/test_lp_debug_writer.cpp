/**
 * @file      test_lp_debug_writer.hpp
 * @brief     Unit tests for LpDebugWriter
 * @date      2026-03-12
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Tests:
 *  1. Default-constructed writer is inactive
 *  2. Empty-directory writer is inactive
 *  3. Non-empty-directory writer is active
 *  4. Inline gzip / zstd compression through the file layer
 *  5. Unknown codec names fall back to zstd (no external program)
 *  6. Nonexistent file handled gracefully
 *  7. write() publishes a compressed model and leaves no raw temporary
 */

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_debug_writer.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/temp_registry.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// Write a small text file to tmp and return its path.
std::filesystem::path make_tmp_lp(const std::string& name)
{
  auto p = std::filesystem::temp_directory_path() / name;
  std::ofstream f(p);
  f << "\\Problem name: test\nMinimize\nobj: x\nBounds\n 0 <= x <= 1\nEnd\n";
  // Pad to make compression meaningful
  for (int i = 0; i < 50; ++i) {
    f << "\\ padding line " << i << " with some text to compress\n";
  }
  return p;
}

/// RAII helper for temporary files
struct TmpFile
{
  std::filesystem::path path;
  explicit TmpFile(const std::string& name)
      : path(make_tmp_lp(name))
  {
  }
  ~TmpFile()
  {
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(path.string() + ".gz", ec);
    std::filesystem::remove(path.string() + ".zst", ec);
    std::filesystem::remove(path.string() + ".lz4", ec);
    std::filesystem::remove(path.string() + ".bz2", ec);
    std::filesystem::remove(path.string() + ".xz", ec);
  }
  TmpFile(const TmpFile&) = delete;
  TmpFile& operator=(const TmpFile&) = delete;
  TmpFile(TmpFile&&) = delete;
  TmpFile& operator=(TmpFile&&) = delete;
};

}  // namespace

TEST_CASE("LpDebugWriter default-constructed is inactive")  // NOLINT
{
  using namespace gtopt;

  const LpDebugWriter writer;
  CHECK_FALSE(writer.is_active());
}

TEST_CASE("LpDebugWriter with empty directory is inactive")  // NOLINT
{
  using namespace gtopt;

  const LpDebugWriter writer("", "gzip");
  CHECK_FALSE(writer.is_active());
}

TEST_CASE("LpDebugWriter with non-empty directory is active")  // NOLINT
{
  using namespace gtopt;

  const LpDebugWriter writer(
      (std::filesystem::temp_directory_path() / "gtopt_lp_dbg_active_test")
          .string());
  CHECK(writer.is_active());
}

TEST_CASE("gzip_lp_file_inline compresses and removes original")  // NOLINT
{
  using namespace gtopt;

  const TmpFile tmp("test_gzip_inline.lp");
  const auto result = gzip_lp_file_inline(tmp.path.string());

  REQUIRE_FALSE(result.empty());
  CHECK(result == tmp.path.string() + ".gz");
  CHECK(std::filesystem::exists(result));
  CHECK(std::filesystem::file_size(result) > 0);
  CHECK_FALSE(std::filesystem::exists(tmp.path));
}

TEST_CASE("gzip_lp_file_inline with nonexistent file returns empty")  // NOLINT
{
  using namespace gtopt;

  const auto result = gzip_lp_file_inline("/tmp/nonexistent_gzip_inline.lp");
  CHECK(result.empty());
}

TEST_CASE("zstd_lp_file_inline compresses and removes original")  // NOLINT
{
  using namespace gtopt;

  const TmpFile tmp("test_zstd_inline.lp");
  const auto result = zstd_lp_file_inline(tmp.path.string());

  REQUIRE_FALSE(result.empty());
  CHECK(result == tmp.path.string() + ".zst");
  CHECK(std::filesystem::exists(result));
  CHECK(std::filesystem::file_size(result) > 0);
  CHECK_FALSE(std::filesystem::exists(tmp.path));
}

TEST_CASE("zstd_lp_file_inline with nonexistent file returns empty")  // NOLINT
{
  using namespace gtopt;

  const auto result = zstd_lp_file_inline("/tmp/nonexistent_zstd_inline.lp");
  CHECK(result.empty());
}

TEST_CASE("compress_lp_file with none returns src_path")  // NOLINT
{
  using namespace gtopt;

  const TmpFile tmp("test_compress_none.lp");
  const auto result = compress_lp_file(tmp.path.string(), "none");
  CHECK(result == tmp.path.string());
  CHECK(std::filesystem::exists(tmp.path));
}

TEST_CASE("compress_lp_file with auto cascade")  // NOLINT
{
  using namespace gtopt;

  const TmpFile tmp("test_compress_auto.lp");
  // Empty string triggers auto-cascade
  const auto result = compress_lp_file(tmp.path.string(), "");

  // The default codec is zstd (inline libzstd, never an external tool).
  CHECK(result == tmp.path.string() + ".zst");
  CHECK(std::filesystem::exists(result));
  CHECK_FALSE(std::filesystem::exists(tmp.path));
}

TEST_CASE("compress_lp_file with explicit gzip")  // NOLINT
{
  using namespace gtopt;

  const TmpFile tmp("test_compress_gzip_direct.lp");
  const auto result = compress_lp_file(tmp.path.string(), "gzip");

  CHECK_FALSE(result.empty());
  CHECK(std::filesystem::exists(result));
  // Should end with .gz
  CHECK(result.ends_with(".gz"));
}

TEST_CASE("compress_lp_file with explicit zstd")  // NOLINT
{
  using namespace gtopt;

  const TmpFile tmp("test_compress_zstd_direct.lp");
  const auto result = compress_lp_file(tmp.path.string(), "zstd");

  CHECK_FALSE(result.empty());
  CHECK(std::filesystem::exists(result));
  // Should end with .zst
  CHECK(result.ends_with(".zst"));
}

TEST_CASE("compress_lp_file with unknown codec falls back")  // NOLINT
{
  using namespace gtopt;

  const TmpFile tmp("test_compress_unknown.lp");
  const auto result = compress_lp_file(tmp.path.string(), "brotli");

  // Codecs other than zstd / gzip fall back to inline zstd.
  CHECK(result == tmp.path.string() + ".zst");
  CHECK(std::filesystem::exists(result));
}

TEST_CASE("compress_lp_file with nonexistent file")  // NOLINT
{
  using namespace gtopt;

  // compress_lp_file should handle gracefully
  const auto result =
      compress_lp_file("/tmp/nonexistent_compress_test.lp", "zstd");
  // Falls through entire cascade; returns the original path
  CHECK_FALSE(result.empty());
}

// ─── LpDebugWriter class tests ──────────────────────────────────────────────

TEST_CASE("LpDebugWriter inactive when directory empty")  // NOLINT
{
  using namespace gtopt;

  LpDebugWriter writer("", "");
  CHECK_FALSE(writer.is_active());
}

TEST_CASE("LpDebugWriter active when directory set")  // NOLINT
{
  using namespace gtopt;

  const auto tmp = gtopt::test::unique_test_path("lp_debug_test");
  LpDebugWriter writer(tmp.string(), "none");
  CHECK(writer.is_active());
  std::filesystem::remove_all(tmp);
}

TEST_CASE("compress_lp_file with codec none returns path")  // NOLINT
{
  using namespace gtopt;

  const TmpFile tmp("test_codec_none.lp");
  const auto result = compress_lp_file(tmp.path.string(), "none");
  CHECK(result == tmp.path.string());
}

TEST_CASE("gzip_lp_file_inline compresses and removes source")  // NOLINT
{
  using namespace gtopt;

  const TmpFile tmp("test_gzip_inline.lp");
  const auto result = gzip_lp_file_inline(tmp.path.string());
  CHECK_FALSE(result.empty());
  CHECK(result.ends_with(".gz"));
  CHECK(std::filesystem::exists(result));
  CHECK_FALSE(std::filesystem::exists(tmp.path));
  std::filesystem::remove(result);
}

TEST_CASE("zstd_lp_file_inline compresses and removes source")  // NOLINT
{
  using namespace gtopt;

  const TmpFile tmp("test_zstd_inline.lp");
  const auto result = zstd_lp_file_inline(tmp.path.string());
  CHECK_FALSE(result.empty());
  CHECK(result.ends_with(".zst"));
  CHECK(std::filesystem::exists(result));
  CHECK_FALSE(std::filesystem::exists(tmp.path));
  std::filesystem::remove(result);
}

TEST_CASE("lp_debug_passes_includes — pass-list selector")  // NOLINT
{
  using namespace gtopt;

  SUBCASE("empty string → legacy default forward+aperture, NOT backward")
  {
    CHECK(lp_debug_passes_includes("", LpDebugPass::forward));
    CHECK(lp_debug_passes_includes("", LpDebugPass::aperture));
    CHECK_FALSE(lp_debug_passes_includes("", LpDebugPass::backward));
    // Whitespace-only counts as empty.
    CHECK(lp_debug_passes_includes(" \t ", LpDebugPass::forward));
    CHECK_FALSE(lp_debug_passes_includes(" \t ", LpDebugPass::backward));
  }

  SUBCASE("single token matches only itself")
  {
    CHECK(lp_debug_passes_includes("backward", LpDebugPass::backward));
    CHECK_FALSE(lp_debug_passes_includes("backward", LpDebugPass::forward));
    CHECK_FALSE(lp_debug_passes_includes("backward", LpDebugPass::aperture));
  }

  SUBCASE("comma-separated list with spaces")
  {
    CHECK(lp_debug_passes_includes("forward, backward", LpDebugPass::forward));
    CHECK(lp_debug_passes_includes("forward, backward", LpDebugPass::backward));
    CHECK_FALSE(
        lp_debug_passes_includes("forward, backward", LpDebugPass::aperture));
  }

  SUBCASE("'all' matches every pass")
  {
    CHECK(lp_debug_passes_includes("all", LpDebugPass::forward));
    CHECK(lp_debug_passes_includes("all", LpDebugPass::backward));
    CHECK(lp_debug_passes_includes("all", LpDebugPass::aperture));
    // Mixed case
    CHECK(lp_debug_passes_includes("ALL", LpDebugPass::backward));
    CHECK(lp_debug_passes_includes("All", LpDebugPass::backward));
  }

  SUBCASE("unknown tokens are silently skipped")
  {
    CHECK_FALSE(lp_debug_passes_includes("nonsense", LpDebugPass::forward));
    CHECK(
        lp_debug_passes_includes("nonsense, backward", LpDebugPass::backward));
  }

  SUBCASE("case-insensitive token match")
  {
    CHECK(lp_debug_passes_includes("BACKWARD", LpDebugPass::backward));
    CHECK(lp_debug_passes_includes("Backward", LpDebugPass::backward));
    CHECK(lp_debug_passes_includes("APERTURE", LpDebugPass::aperture));
  }
}

TEST_CASE("compress_lp_file compresses an .mps file like an .lp")  // NOLINT
{
  using namespace gtopt;

  for (const auto* codec : {"gzip", "zstd"}) {
    CAPTURE(codec);
    const TmpFile tmp("test_compress_model.mps");
    const auto result = compress_lp_file(tmp.path.string(), codec);
    CHECK(result.starts_with(tmp.path.string()));
    CHECK((result.ends_with(".mps.gz") || result.ends_with(".mps.zst")));
    CHECK(std::filesystem::exists(result));
    CHECK_FALSE(std::filesystem::exists(tmp.path));
  }
}

TEST_CASE("LpDebugWriter never throws on an uncreatable directory")  // NOLINT
{
  using namespace gtopt;

  // A directory below a regular file can never be created.
  const TmpFile blocker("lp_debug_blocker.lp");
  LpDebugWriter writer((blocker.path / "sub").string(), "gzip");
  REQUIRE(writer.is_active());

  SUBCASE("labelled model")
  {
    LinearProblem lp("tiny");
    const auto c = lp.add_col(SparseCol {
        .cost = 1.0,
        .class_name = "Generator",
        .variable_name = "gen",
        .variable_uid = Uid {1},
    });
    const auto r = lp.add_row(SparseRow {
        .lowb = 1.0,
        .class_name = "Bus",
        .constraint_name = "balance",
        .variable_uid = Uid {1},
    });
    lp.set_coeff(r, c, 1.0);
    LpMatrixOptions opts;
    opts.col_with_names = true;
    opts.row_with_names = true;
    LinearInterface li;
    li.load_flat(lp.flatten(opts));
    CHECK_NOTHROW(std::ignore =
                      writer.write(li, (blocker.path / "sub" / "x").string()));
    CHECK_FALSE(writer.write(li, (blocker.path / "sub" / "x").string()));
  }
  SUBCASE("unlabelable model: names cannot be generated")
  {
    LinearProblem lp("tiny");
    const auto c = lp.add_col(SparseCol {
        .cost = 1.0,
    });
    const auto r = lp.add_row(SparseRow {
        .lowb = 1.0,
    });
    lp.set_coeff(r, c, 1.0);
    LinearInterface li;
    li.load_flat(lp.flatten(LpMatrixOptions {}));
    const auto dir = std::filesystem::temp_directory_path();
    CHECK_NOTHROW(std::ignore = writer.write(
                      li, (dir / "lp_debug_unlabelable").string()));
    CHECK_FALSE(
        li.write_lp((dir / "lp_debug_unlabelable").string()).has_value());
  }
}

// ─── Every model file through the file layer ─────────────
namespace
{

/// A tiny labelled LP.
[[nodiscard]] LinearInterface lpdw_tiny_li()
{
  LinearProblem lp("tiny");
  const auto c = lp.add_col(SparseCol {
      .uppb = 10.0,
      .cost = 1.0,
      .class_name = "Generator",
      .variable_name = "gen",
      .variable_uid = Uid {1},
  });
  const auto r = lp.add_row(SparseRow {
      .lowb = 1.0,
      .class_name = "Bus",
      .constraint_name = "balance",
      .variable_uid = Uid {1},
  });
  lp.set_coeff(r, c, 1.0);
  LpMatrixOptions opts;
  opts.col_with_names = true;
  opts.row_with_names = true;
  LinearInterface li;
  li.load_flat(lp.flatten(opts));
  return li;
}

[[nodiscard]] std::string lpdw_head(const std::filesystem::path& p,
                                    std::size_t n)
{
  std::ifstream in(p, std::ios::binary);
  std::string bytes(n, '\0');
  in.read(bytes.data(), static_cast<std::streamsize>(n));
  bytes.resize(static_cast<std::size_t>(in.gcount()));
  return bytes;
}

/// Every entry of @p dir (names), sorted.
[[nodiscard]] std::vector<std::string> lpdw_entries(
    const std::filesystem::path& dir)
{
  std::vector<std::string> names;
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    names.push_back(e.path().filename().string());
  }
  std::ranges::sort(names);
  return names;
}

constexpr std::string_view lpdw_zstd_magic {"\x28\xB5\x2F\xFD", 4};
constexpr std::string_view lpdw_gzip_magic {"\x1F\x8B", 2};

}  // namespace

TEST_CASE("LpDebugWriter write: compressed model, no raw left")  // NOLINT
{
  const auto dir = test::unique_test_dir("lpdw_write");
  const auto li = lpdw_tiny_li();

  SUBCASE("default codec zstd")
  {
    const LpDebugWriter writer(dir.string());
    const auto r = writer.write(li, (dir / "m").string());
    REQUIRE(r.has_value());
    CHECK(r.value_or("") == (dir / "m.lp.zst").string());
    CHECK(lpdw_head(dir / "m.lp.zst", 4) == lpdw_zstd_magic);
    CHECK(lpdw_entries(dir) == std::vector<std::string> {"m.lp.zst"});
  }
  SUBCASE("gzip")
  {
    const LpDebugWriter writer(dir.string(), "gzip");
    const auto r = writer.write(li, (dir / "m").string());
    REQUIRE(r.has_value());
    CHECK(lpdw_head(dir / "m.lp.gz", 2) == lpdw_gzip_magic);
    CHECK(lpdw_entries(dir) == std::vector<std::string> {"m.lp.gz"});
  }
  SUBCASE("none writes a plain .lp atomically")
  {
    const LpDebugWriter writer(dir.string(), "none");
    const auto r = writer.write(li, (dir / "m").string());
    REQUIRE(r.has_value());
    CHECK(lpdw_head(dir / "m.lp", 1) != "");
    CHECK(lpdw_entries(dir) == std::vector<std::string> {"m.lp"});
  }
  SUBCASE("creates a missing directory")
  {
    const LpDebugWriter writer((dir / "sub").string());
    CHECK(writer.write(li, (dir / "sub" / "m").string()).has_value());
    CHECK(std::filesystem::exists(dir / "sub" / "m.lp.zst"));
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("write_lp: a compression failure leaves nothing")  // NOLINT
{
  const auto dir = test::unique_test_dir("lpdw_fault");
  const auto li = lpdw_tiny_li();
  fio::fio_detail::set_compress_fault(ENOSPC);
  const auto r = li.write_lp((dir / "m").string());
  fio::fio_detail::set_compress_fault(0);
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().code == ErrorCode::FileIOError);
  // No raw model, no partial final file, no temporary.
  CHECK(lpdw_entries(dir).empty());
  // Without the fault the same call succeeds.
  CHECK(li.write_lp((dir / "m").string()).value_or("")
        == (dir / "m.lp.zst").string());
  std::filesystem::remove_all(dir);
}

TEST_CASE("write_lp: explicit codecs and the process-wide default")  // NOLINT
{
  const auto dir = test::unique_test_dir("lpdw_codec");
  const auto li = lpdw_tiny_li();
  CHECK(li.write_lp((dir / "a").string(),
                    LpFileFormat::lp,
                    LpFormatFallback::other_format,
                    fio::FileCodec::none)
            .value_or("")
        == (dir / "a.lp").string());
  const auto saved = fio::lp_file_codec();
  fio::set_lp_file_codec(fio::FileCodec::gzip);
  CHECK(li.write_lp((dir / "b").string()).value_or("")
        == (dir / "b.lp.gz").string());
  fio::set_lp_file_codec(saved);
  CHECK(lpdw_entries(dir) == std::vector<std::string> {"a.lp", "b.lp.gz"});
  std::filesystem::remove_all(dir);
}

TEST_CASE("LpDebugWriter write: concurrent dumps are safe")  // NOLINT
{
  const auto dir = test::unique_test_dir("lpdw_threads");
  const LpDebugWriter writer((dir / "out").string());
  constexpr int kThreads = 8;
  std::vector<int> ok(kThreads, 0);
  {
    std::vector<std::jthread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back(
          [&, t]
          {
            const auto li = lpdw_tiny_li();
            ok[static_cast<std::size_t>(t)] =
                writer.write(li, (dir / "out" / std::format("m{}", t)).string())
                    .has_value()
                ? 1
                : 0;
          });
    }
  }
  CHECK(std::ranges::count(ok, 1) == kThreads);
  CHECK(lpdw_entries(dir / "out").size() == std::size_t {kThreads});
  std::filesystem::remove_all(dir);
}

TEST_CASE("StagedNativeFile: the raw file never survives")  // NOLINT
{
  const auto dir = test::unique_test_dir("lpdw_staged");
  SUBCASE("destroyed without commit")
  {
    {
      fio::StagedNativeFile staged(dir / "x.lp");
      CHECK(staged.raw_path().parent_path() == dir);
      CHECK(staged.raw_path().filename().string().starts_with(".x.lp."));
      CHECK(staged.raw_path().extension() == ".lp");
      CHECK(temp_registry::is_tracked(staged.raw_path()));
      std::ofstream(staged.raw_path()) << "raw";
    }
    CHECK(lpdw_entries(dir).empty());
  }
  SUBCASE("commit renames with codec none")
  {
    fio::StagedNativeFile staged(dir / "x.lp");
    std::ofstream(staged.raw_path()) << "raw";
    const auto r = staged.commit(fio::FileCodec::none);
    CHECK(r.value_or("") == dir / "x.lp");
    CHECK(lpdw_entries(dir) == std::vector<std::string> {"x.lp"});
    CHECK_FALSE(temp_registry::is_tracked(staged.raw_path()));
  }
  SUBCASE("commit of a missing raw file fails cleanly")
  {
    fio::StagedNativeFile staged(dir / "x.lp");
    CHECK_FALSE(staged.commit(fio::FileCodec::zstd).has_value());
    CHECK(lpdw_entries(dir).empty());
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("fio codec names")  // NOLINT
{
  CHECK(fio::codec_from_name("") == fio::FileCodec::zstd);
  CHECK(fio::codec_from_name("auto") == fio::FileCodec::zstd);
  CHECK(fio::codec_from_name("zstd") == fio::FileCodec::zstd);
  CHECK(fio::codec_from_name("lz4") == fio::FileCodec::zstd);
  CHECK(fio::codec_from_name("gzip") == fio::FileCodec::gzip);
  CHECK(fio::codec_from_name("none") == fio::FileCodec::none);
  CHECK(fio::codec_from_name("uncompressed") == fio::FileCodec::none);
  CHECK(fio::codec_extension(fio::FileCodec::zstd) == ".zst");
  CHECK(fio::codec_extension(fio::FileCodec::gzip) == ".gz");
  CHECK(fio::codec_extension(fio::FileCodec::none).empty());
}
