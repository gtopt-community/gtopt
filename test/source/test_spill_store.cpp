// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_spill_store.cpp
 * @brief     Invariants of the shared spill-file manager (`SpillStore`)
 * @date      2026-12-05
 *
 * Blob round trips (many small, one large, empty), checksum / truncation /
 * foreign-file detection, read-after-evict, erase, concurrent writers and
 * readers (TSan-friendly), directory cleanup on success, on an exception
 * and through `temp_registry` (forced exit), and unique directories for
 * two runs under one parent.  Helpers are prefixed `sps_` for unity builds.
 */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/lp_name_spill.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/spill_store.hpp>
#include <gtopt/temp_registry.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] auto sps_bytes(std::size_t n, std::uint32_t seed)
    -> std::vector<char>
{
  std::vector<char> out(n);
  std::uint32_t x = (seed * 2654435761U) + 1U;
  for (auto& c : out) {
    x = (x * 1664525U) + 1013904223U;
    // Compressible but not constant: a few distinct runs.
    c = static_cast<char>((x >> 28U) & 0x7U);
  }
  return out;
}

[[nodiscard]] auto sps_blob(const std::vector<char>& raw) -> CompressedBuffer
{
  return compress_buffer(raw, CompressionCodec::zstd, /*checksum=*/true);
}

[[nodiscard]] auto sps_count_files(const fs::path& dir) -> std::size_t
{
  std::size_t n = 0;
  if (fs::exists(dir)) {
    for (const auto& e : fs::directory_iterator(dir)) {
      n += e.is_regular_file() ? 1 : 0;
    }
  }
  return n;
}

}  // namespace

TEST_CASE("SpillStore - blob round trip, many small and one large")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("sps_rt");
  {
    SpillStore store(dir);
    CHECK(fs::exists(dir));
    constexpr int kSmall = 300;
    for (int i = 0; i < kSmall; ++i) {
      store.put_blob(std::format("small-{}", i),
                     sps_blob(sps_bytes(17 + static_cast<std::size_t>(i), i)));
    }
    const auto large = sps_bytes(std::size_t {24} << 20U, 99);
    store.put_blob("large", sps_blob(large));
    store.put_blob("empty", sps_blob({}));
    store.drain();
    CHECK(sps_count_files(dir) == kSmall + 2);

    for (int i = 0; i < kSmall; ++i) {
      const auto buf = store.get_blob(std::format("small-{}", i));
      CHECK(buf.checksum.has_value());
      CHECK(buf.decompress_data()
            == sps_bytes(17 + static_cast<std::size_t>(i), i));
    }
    CHECK(store.get_blob("large").decompress_data() == large);
    CHECK(store.get_blob("empty").decompress_data().empty());
    CHECK(store.blob_bytes_written() > 0);
  }
  // Destruction removes the directory with every file.
  CHECK_FALSE(fs::exists(dir));
}

TEST_CASE("SpillStore - read after evict, erase, unknown key")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("sps_evict");
  SpillStore store(dir);
  const auto raw = sps_bytes(4096, 7);
  store.put_blob("k", sps_blob(raw));

  // The caller drops its in-memory copy; the blob is read from disk, as
  // often as needed (no cache in between).
  for (int i = 0; i < 3; ++i) {
    CHECK(store.get_blob("k").decompress_data() == raw);
  }
  CHECK(store.known("k"));
  store.erase("k");
  CHECK_FALSE(store.known("k"));
  CHECK_FALSE(fs::exists(store.blob_path("k")));
  CHECK_THROWS_AS(std::ignore = store.get_blob("k"), std::runtime_error);
  CHECK_THROWS_AS(std::ignore = store.get_blob("never"), std::runtime_error);
  CHECK_FALSE(store.wait("never"));

  // Re-submitting a key overwrites it.
  store.put_blob("k", sps_blob(sps_bytes(10, 1)));
  store.put_blob("k", sps_blob(sps_bytes(20, 2)));
  CHECK(store.get_blob("k").decompress_data() == sps_bytes(20, 2));
}

TEST_CASE("SpillStore - corruption is detected")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("sps_corrupt");
  SpillStore store(dir);
  const auto raw = sps_bytes(std::size_t {1} << 16U, 3);

  SUBCASE("flipped payload byte: codec error or checksum mismatch")
  {
    store.put_blob("c", sps_blob(raw));
    store.drain();
    const auto path = store.blob_path("c");
    std::vector<char> bytes;
    {
      std::ifstream in(path, std::ios::binary);
      bytes.assign(std::istreambuf_iterator<char>(in),
                   std::istreambuf_iterator<char>());
    }
    REQUIRE(bytes.size() > 64);
    bytes.back() =
        static_cast<char>(static_cast<unsigned char>(bytes.back()) ^ 0x5AU);
    {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    const auto buf = store.get_blob("c");
    CHECK_THROWS_AS(std::ignore = buf.decompress_data(), std::runtime_error);
  }

  SUBCASE("bytes changed after decompression: MemoryChecksumError")
  {
    store.put_blob("c", sps_blob(raw));
    const auto buf = store.get_blob("c");
    if (test_hooks_enabled()) {
      set_test_corrupt_decompressed(/*enable=*/true);
      CHECK_THROWS_AS(std::ignore = buf.decompress_data(), MemoryChecksumError);
      set_test_corrupt_decompressed(/*enable=*/false);
    } else {
      MESSAGE("GTOPT_TEST_HOOKS compiled out (Release): hook skipped");
    }
    CHECK(buf.decompress_data() == raw);
  }

  SUBCASE("truncated and foreign files are errors naming the file")
  {
    store.put_blob("t", sps_blob(raw));
    store.drain();
    fs::resize_file(store.blob_path("t"), 12);
    CHECK_THROWS_WITH_AS(std::ignore = store.get_blob("t"),
                         doctest::Contains("truncated"),
                         std::runtime_error);
    {
      std::ofstream out(store.blob_path("t"),
                        std::ios::binary | std::ios::trunc);
      out << std::string(100, 'x');
    }
    CHECK_THROWS_WITH_AS(std::ignore = store.get_blob("t"),
                         doctest::Contains("not a gtopt spill blob"),
                         std::runtime_error);
  }

  SUBCASE("an XOR-delta buffer is refused")
  {
    auto buf = sps_blob(raw);
    buf.xor_base = std::make_shared<const CompressedBuffer>(sps_blob(raw));
    CHECK_THROWS_AS(store.put_blob("x", std::move(buf)), std::invalid_argument);
  }
}

TEST_CASE("SpillStore - a failed write is reported on read")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("sps_fail");
  SpillStore store(dir);
  store.submit("bad",
               [](const fs::path& /*stem*/)
               { throw std::runtime_error("disk full (test)"); });
  CHECK(store.wait("bad"));
  CHECK_THROWS_WITH_AS(std::ignore = store.get_blob("bad"),
                       doctest::Contains("failed"),
                       std::runtime_error);
  // The store keeps working.
  store.put_blob("good", sps_blob(sps_bytes(100, 5)));
  CHECK(store.get_blob("good").decompress_data() == sps_bytes(100, 5));
}

TEST_CASE("SpillStore - concurrent writers and readers")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("sps_conc");
  {
    SpillStore store(dir);
    constexpr int kThreads = 8;
    constexpr int kPerThread = 40;
    std::atomic<int> mismatches {0};
    {
      std::vector<std::jthread> threads;
      threads.reserve(kThreads);
      for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back(
            [&store, &mismatches, t]
            {
              for (int i = 0; i < kPerThread; ++i) {
                const auto seed = static_cast<std::uint32_t>((t * 1000) + i);
                const auto raw =
                    sps_bytes(64 + (static_cast<std::size_t>(i) * 37), seed);
                const auto key = std::format("t{}-{}", t, i);
                store.put_blob(key, sps_blob(raw));
                if (store.get_blob(key).decompress_data() != raw) {
                  mismatches.fetch_add(1);
                }
                if (i % 3 == 0) {
                  store.erase(key);
                }
              }
            });
      }
    }
    CHECK(mismatches.load() == 0);
    store.drain();
    CHECK(sps_count_files(dir)
          == static_cast<std::size_t>(kThreads * (kPerThread - 14)));
  }
  CHECK_FALSE(fs::exists(dir));
}

TEST_CASE("SpillStore - cleanup on error and on forced exit")  // NOLINT
{
  SUBCASE("an exception unwinding the run removes the directory")
  {
    const auto dir = gtopt::test::unique_test_dir("sps_throw");
    CHECK_THROWS_AS(
        [&]
        {
          SpillStore store(dir);
          store.put_blob("a", sps_blob(sps_bytes(1000, 1)));
          store.drain();
          REQUIRE(sps_count_files(dir) == 1);
          throw std::runtime_error("solver failed (test)");
        }(),
        std::runtime_error);
    CHECK_FALSE(fs::exists(dir));
  }

  SUBCASE("the directory is tracked by temp_registry while alive")
  {
    const auto dir = gtopt::test::unique_test_dir("sps_track");
    {
      SpillStore store(dir);
      CHECK(temp_registry::is_tracked(dir));
      store.put_blob("a", sps_blob(sps_bytes(1000, 1)));
      store.drain();
      // A forced exit / terminate runs `cleanup_all`: the spill files go.
      temp_registry::cleanup_all();
      CHECK_FALSE(fs::exists(dir));
    }
    CHECK_FALSE(temp_registry::is_tracked(dir));
  }

  SUBCASE("the label-metadata store shares the lifecycle")
  {
    const auto dir = gtopt::test::unique_test_dir("sps_names");
    {
      LpNameSpillStore names(dir);
      CHECK(temp_registry::is_tracked(dir));
      names.spill("cell", LpLabelMeta {});
      names.drain();
      // One file per key: Parquet, or compressed CSV without Arrow.
#if GTOPT_USE_ARROW
      CHECK(fs::exists(dir / "cell.parquet"));
#else
      CHECK(fs::exists(dir / "cell.csv.zst"));
#endif
    }
    CHECK_FALSE(fs::exists(dir));
    CHECK_FALSE(temp_registry::is_tracked(dir));
  }
}

TEST_CASE("SpillStore - two runs under one parent never collide")  // NOLINT
{
  const auto parent = gtopt::test::unique_test_dir("sps_parent");
  const auto a_dir = SpillStore::unique_dir(parent, ".gtopt-spill");
  const auto b_dir = SpillStore::unique_dir(parent, ".gtopt-spill");
  CHECK(a_dir != b_dir);
  CHECK(a_dir.parent_path() == parent);
  {
    SpillStore a(a_dir);
    {
      SpillStore b(b_dir);
      a.put_blob("same-key", sps_blob(sps_bytes(500, 1)));
      b.put_blob("same-key", sps_blob(sps_bytes(500, 2)));
      CHECK(a.get_blob("same-key").decompress_data() == sps_bytes(500, 1));
      CHECK(b.get_blob("same-key").decompress_data() == sps_bytes(500, 2));
    }
    // Removing one run's directory leaves the other's files alone.
    CHECK_FALSE(fs::exists(b_dir));
    CHECK(a.get_blob("same-key").decompress_data() == sps_bytes(500, 1));
  }
  CHECK_FALSE(fs::exists(a_dir));
  fs::remove_all(parent);
}
