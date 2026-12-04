// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_memory_checksum.cpp
 * @brief     Integrity checksum (XXH3-64) of the in-memory LP snapshots
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Invariants of `sddp_options.memory_checksum`:
 *
 *   I1  on:  a buffer carries the XXH3-64 of its ORIGINAL bytes (header
 *            v2) and round-trips bit-exactly, for every codec and size;
 *   I2  off: the buffer is the legacy v1 one, its compressed bytes are
 *            identical to `compress()` (and to the "on" payload);
 *   I3  on:  every same-size corruption of the payload, of the restored
 *            bytes, of the XOR base or of the stored hash throws (never a
 *            silent success with different bytes);
 *   I4  off: the same corruption that a codec cannot see passes silently
 *            (the documented trade-off of turning the option off);
 *   I5  v1 buffers (no hash) still decode with the option on, and v1/v2
 *            bases and deltas mix freely;
 *   I6  concurrent compress / decompress through one dedup registry is
 *            safe and exact;
 *   I7  the checksum statistics count every hash / verify / mismatch;
 *   I8  every stored buffer (cell deltas and the shared base) carries
 *            its format tag while alive;
 *   I9  the codecs' native checksums are off (zstd frame checksumFlag
 *            0, lz4 block format): XXH3-64 is the only integrity check.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
// ZSTD_getFrameHeader() is in zstd's static-linking-only section.
#ifndef ZSTD_STATIC_LINKING_ONLY
#  define ZSTD_STATIC_LINKING_ONLY  // NOLINT(cppcoreguidelines-macro-usage)
#endif
#include <gtopt/linear_problem.hpp>
#include <gtopt/low_memory_snapshot.hpp>
#include <gtopt/lp_snapshot_holder.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/process_util.hpp>
#include <zstd.h>

using namespace gtopt;

namespace
{

/// `c` with the bits of `mask` toggled (unsigned operands: `char` may be
/// signed).
[[nodiscard]] constexpr char flip(char c, unsigned mask) noexcept
{
  return static_cast<char>(static_cast<unsigned char>(c) ^ mask);
}

/// Every in-memory codec available in this build (none always is).
[[nodiscard]] std::vector<CompressionCodec> memck_codecs()
{
  std::vector<CompressionCodec> out;
  for (const auto c :
       {
           CompressionCodec::uncompressed,
           CompressionCodec::zstd,
           CompressionCodec::gzip,
           CompressionCodec::lz4,
           CompressionCodec::snappy,
       })
  {
    if (is_codec_available(c)) {
      out.push_back(c);
    }
  }
  return out;
}

/// Compressible payload: a repeating ramp with a few varying bytes.
[[nodiscard]] std::vector<char> memck_ramp(std::size_t n, unsigned salt = 0)
{
  std::vector<char> v(n);
  for (std::size_t i = 0; i < n; ++i) {
    v[i] = static_cast<char>(((i * 7U) + salt + (i % 1031 == 0 ? 13U : 0U))
                             & 0xFFU);
  }
  return v;
}

/// Incompressible payload: codecs store it as literals / raw blocks, so a
/// flip in the middle of the payload stays a VALID stream.
[[nodiscard]] std::vector<char> memck_noise(std::size_t n, std::uint32_t seed)
{
  std::mt19937 rng {seed};
  std::uniform_int_distribution<int> byte {0, 255};
  std::vector<char> v(n);
  for (auto& c : v) {
    c = static_cast<char>(byte(rng));
  }
  return v;
}

/// Decompress @p buf; true when it returned exactly @p expected, false
/// when it threw.  FAILs when it returned DIFFERENT bytes (silent
/// corruption) — the one outcome the checksum must exclude.
[[nodiscard]] bool memck_restores_or_throws(const CompressedBuffer& buf,
                                            const std::vector<char>& expected)
{
  try {
    const auto got = buf.decompress_data();
    CHECK(got == expected);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

/// Scoped enable of the GTOPT_TEST_HOOKS corruption hook.
struct MemckCorruptHook
{
  MemckCorruptHook() { set_test_corrupt_decompressed(/*enable=*/true); }
  ~MemckCorruptHook() { set_test_corrupt_decompressed(/*enable=*/false); }
  MemckCorruptHook(const MemckCorruptHook&) = delete;
  MemckCorruptHook& operator=(const MemckCorruptHook&) = delete;
  MemckCorruptHook(MemckCorruptHook&&) = delete;
  MemckCorruptHook& operator=(MemckCorruptHook&&) = delete;
};

/// Small but non-trivial flat LP (4 cols, 3 rows, 6 nnz, 1 integer).
[[nodiscard]] FlatLinearProblem memck_flp(double bound_shift = 0.0)
{
  FlatLinearProblem flp {};
  flp.ncols = 4;
  flp.nrows = 3;
  flp.matbeg = {0, 2, 3, 5, 6};
  flp.matind = {0, 1, 2, 0, 1, 2};
  flp.matval = {1.0, -2.0, 3.5, 4.0, 0.25, -1.0};
  flp.colint = {2};
  flp.collb = {0.0, 0.0, 0.0, -1.0};
  flp.colub = {10.0 + bound_shift, 1e30, 1.0, 5.0};
  flp.objval = {1.0, 2.0, 3.0, 4.0};
  flp.rowlb = {-1e30, 0.0, 1.0};
  flp.rowub = {7.0, 0.0, 1e30};
  flp.col_scales = {1.0, 2.0, 1.0, 0.5};
  flp.row_scales = {1.0, 1.0, 4.0};
  return flp;
}

[[nodiscard]] bool memck_same_numeric(const FlatLinearProblem& a,
                                      const FlatLinearProblem& b)
{
  return a.matbeg == b.matbeg && a.matind == b.matind && a.colint == b.colint
      && a.matval == b.matval && a.collb == b.collb && a.colub == b.colub
      && a.objval == b.objval && a.rowlb == b.rowlb && a.rowub == b.rowub
      && a.col_scales == b.col_scales && a.row_scales == b.row_scales;
}

}  // namespace

TEST_CASE("memory_checksum - XXH3-64 reference values")  // NOLINT
{
  // XXH3_64bits("", 0) with seed 0, from the xxHash reference.
  CHECK(memory_checksum({}) == 0x2D06800538D394C2ULL);
  const auto a = memck_ramp(1000);
  CHECK(memory_checksum(a) == memory_checksum(a));
  auto b = a;
  b[500] = flip(b[500], 0x10U);
  CHECK(memory_checksum(a) != memory_checksum(b));
  // Length is part of the hash (trailing zero byte).
  std::vector<char> z1(16, 0);
  std::vector<char> z2(17, 0);
  CHECK(memory_checksum(z1) != memory_checksum(z2));
}

TEST_CASE("memory checksum - dispatch path hashes like XXH3_64bits")  // NOLINT
{
  // The XXH3-64 value never depends on the SIMD kernel: the runtime
  // dispatch (GTOPT_XXHASH_DISPATCH, AVX512 / AVX2 / SSE2) must agree
  // with the compile-time XXH3_64bits reference for short inputs (no
  // SIMD), every stripe / block boundary, and odd tails.
  const auto impl = memory_checksum_impl();
  MESSAGE("memory checksum implementation: " << impl);
  CHECK((impl.starts_with("dispatch:") || impl.starts_with("static:")));
  CHECK(memory_checksum({}) == memory_checksum_reference({}));
  for (const std::size_t n : {std::size_t {1},
                              std::size_t {16},
                              std::size_t {129},
                              std::size_t {240},
                              std::size_t {241},
                              std::size_t {1'024},
                              std::size_t {1'025},
                              std::size_t {4'096},
                              std::size_t {65'537},
                              std::size_t {1'000'003}})
  {
    CAPTURE(n);
    const auto noise = memck_noise(n, static_cast<std::uint32_t>(n));
    CHECK(memory_checksum(noise) == memory_checksum_reference(noise));
    // Unaligned start (the kernels use unaligned loads).
    if (n > 1) {
      const std::span<const char> tail {std::next(noise.begin()), noise.end()};
      CHECK(memory_checksum(tail) == memory_checksum_reference(tail));
    }
  }
}

TEST_CASE(
    "memory checksum - round trip, every codec x on/off x size")  // NOLINT
{
  // 16 MiB + odd stands in for "large": the hash and the codecs are
  // size_t-clean; > 4 GiB is not feasible in a unit test.
  const std::vector<std::size_t> sizes {
      0,
      1,
      2,
      7,
      8,
      63,
      64,
      65,
      4097,
      65'537,
      1'000'003,
      (1U << 20U),
      (16U << 20U) + 5U,
  };
  for (const auto codec : memck_codecs()) {
    for (const bool on : {true, false}) {
      for (const auto n : sizes) {
        const auto cname = codec_name(codec);
        CAPTURE(cname);
        CAPTURE(on);
        CAPTURE(n);
        const auto raw = memck_ramp(n, static_cast<unsigned>(n));
        const auto buf = compress_buffer(raw, codec, on);
        CHECK(buf.original_size == n);
        CHECK(buf.codec == codec);
        if (on) {
          CHECK(buf.format_version() == CompressedBuffer::kFormatChecksum);
          CHECK(buf.checksum.value_or(0) == memory_checksum(raw));
        } else {
          CHECK(buf.format_version() == CompressedBuffer::kFormatPlain);
          CHECK_FALSE(buf.checksum.has_value());
        }
        CHECK(buf.decompress_data() == raw);
      }
    }
  }
}

TEST_CASE(
    "memory checksum - off is byte-identical to the legacy format")  // NOLINT
{
  for (const auto codec : memck_codecs()) {
    const auto cname = codec_name(codec);
    CAPTURE(cname);
    const auto raw = memck_ramp(200'003, 3);
    const auto off = compress_buffer(raw, codec, /*checksum=*/false);
    const auto on = compress_buffer(raw, codec, /*checksum=*/true);
    // Legacy layout: the payload is exactly `compress()`, no hash.
    CHECK(off.data == compress(raw, codec));
    CHECK_FALSE(off.checksum.has_value());
    // The hash lives beside the payload, never inside it.
    CHECK(on.data == off.data);
    CHECK(on.original_size == off.original_size);
    CHECK(on.codec == off.codec);
  }
}

TEST_CASE(
    "memory checksum - payload bit flips never decode silently")  // NOLINT
{
  for (const auto codec : memck_codecs()) {
    for (const bool compressible : {true, false}) {
      const auto cname = codec_name(codec);
      CAPTURE(cname);
      CAPTURE(compressible);
      const auto raw =
          compressible ? memck_ramp(50'000, 1) : memck_noise(50'000, 11);
      const auto buf = compress_buffer(raw, codec, /*checksum=*/true);
      REQUIRE(buf.data.size() > 16);
      const auto last = buf.data.size() - 1;
      for (const auto pos :
           {
               std::size_t {0},
               std::size_t {1},
               std::size_t {5},
               buf.data.size() / 3,
               buf.data.size() / 2,
               (buf.data.size() * 7) / 8,
               last,
           })
      {
        for (const int bit : {0, 3, 7}) {
          CAPTURE(pos);
          CAPTURE(bit);
          auto bad = buf;
          bad.data[pos] = flip(bad.data[pos], 1U << static_cast<unsigned>(bit));
          // Either the codec / the hash rejects it, or (a flip in a field
          // the decoder ignores) the bytes are still exact.
          (void)memck_restores_or_throws(bad, raw);
        }
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "memory checksum - codec-valid corruption is caught by the hash only")
{
  // Incompressible data: zstd stores raw blocks, lz4 / snappy literals,
  // `none` the bytes themselves — a flip in the middle keeps the stream
  // valid and changes one output byte.  gzip (adler32) catches it itself.
  for (const auto codec : memck_codecs()) {
    const auto cname = codec_name(codec);
    CAPTURE(cname);
    const auto raw = memck_noise(100'000, 7);
    auto on = compress_buffer(raw, codec, /*checksum=*/true);
    auto off = compress_buffer(raw, codec, /*checksum=*/false);
    const auto mid = on.data.size() / 2;
    on.data[mid] = flip(on.data[mid], 0x04U);
    off.data[mid] = flip(off.data[mid], 0x04U);

    if (codec == CompressionCodec::gzip) {
      CHECK_THROWS_AS((void)on.decompress_data(), std::runtime_error);
      CHECK_THROWS_AS((void)off.decompress_data(), std::runtime_error);
      continue;
    }
    // I3: on -> the hash catches what the codec cannot.
    CHECK_THROWS_AS((void)on.decompress_data(), MemoryChecksumError);
    // I4: off -> silently different bytes (the documented trade-off).
    std::vector<char> got;
    CHECK_NOTHROW(got = off.decompress_data());
    CHECK(got.size() == raw.size());
    CHECK(got != raw);
  }
}

TEST_CASE("memory checksum - test hook corrupts restored bytes")  // NOLINT
{
  if (!test_hooks_enabled()) {
    MESSAGE("GTOPT_TEST_HOOKS compiled out: skipped");
    return;
  }
  for (const auto codec : memck_codecs()) {
    const auto cname = codec_name(codec);
    CAPTURE(cname);
    const auto raw = memck_ramp(4096 + 3, 9);
    const auto on = compress_buffer(raw, codec, /*checksum=*/true);
    const auto off = compress_buffer(raw, codec, /*checksum=*/false);
    {
      const MemckCorruptHook hook;
      CHECK_THROWS_AS((void)on.decompress_data(), MemoryChecksumError);
      const auto got = off.decompress_data();
      REQUIRE(got.size() == raw.size());
      std::size_t diff = 0;
      for (std::size_t i = 0; i < got.size(); ++i) {
        diff += got[i] != raw[i] ? 1U : 0U;
      }
      CHECK(diff == 1);  // exactly one flipped bit, unnoticed when off
      CHECK(got[raw.size() - 8] == flip(raw[raw.size() - 8], 1U));
    }
    // Hook released: clean again.
    CHECK(on.decompress_data() == raw);
  }
}

TEST_CASE("memory checksum - corrupted stored hash is detected")  // NOLINT
{
  for (const auto codec : memck_codecs()) {
    const auto cname = codec_name(codec);
    CAPTURE(cname);
    const auto raw = memck_ramp(10'000, 5);
    auto buf = compress_buffer(raw, codec, /*checksum=*/true);
    for (const int bit : {0, 31, 63}) {
      auto bad = buf;
      bad.checksum = buf.checksum.value_or(0)
          ^ (std::uint64_t {1} << static_cast<unsigned>(bit));
      CHECK_THROWS_AS((void)bad.decompress_data(), MemoryChecksumError);
    }
    CHECK(buf.decompress_data() == raw);
  }
}

TEST_CASE(
    "memory checksum - mismatch message names codec, sizes, hashes")  // NOLINT
{
  const auto raw = memck_ramp(1234, 2);
  auto buf = compress_buffer(raw, CompressionCodec::zstd, /*checksum=*/true);
  buf.checksum = 0x0123456789ABCDEFULL;
  try {
    (void)buf.decompress_data();
    FAIL("expected MemoryChecksumError");
  } catch (const MemoryChecksumError& e) {
    const std::string msg = e.what();
    CHECK(msg.find("zstd") != std::string::npos);
    CHECK(msg.find("1234 bytes") != std::string::npos);
    CHECK(msg.find("0123456789abcdef") != std::string::npos);
    CHECK(msg.find(std::format("{:016x}", memory_checksum(raw)))
          != std::string::npos);
  }
}

TEST_CASE(
    "memory checksum - XOR delta against a wrong base is detected")  // NOLINT
{
  for (const auto codec : memck_codecs()) {
    for (const bool identical_cell : {false, true}) {
      const auto cname = codec_name(codec);
      CAPTURE(cname);
      CAPTURE(identical_cell);
      FlatLpDedupRegistry reg;
      const auto base_a = memck_ramp(30'000, 1);
      auto cell = base_a;
      if (!identical_cell) {
        cell[100] = flip(cell[100], 0x55U);
        cell[29'000] = flip(cell[29'000], 0x01U);
      }
      // The registry holds its bases WEAKLY: the buffer that published
      // base A must stay alive, or the next call republishes `cell` itself
      // as the base and the delta is (wrongly, for this test) empty.
      const auto first = reg.compress("A", base_a, codec, /*checksum=*/true);
      REQUIRE(first.xor_base != nullptr);
      CHECK(first.data.empty());  // the publisher is a delta against itself
      const auto delta = reg.compress("A", cell, codec, /*checksum=*/true);
      REQUIRE(delta.xor_base != nullptr);
      CHECK(delta.xor_base == first.xor_base);
      CHECK(delta.data.empty() == identical_cell);
      CHECK(delta.checksum.value_or(0) == memory_checksum(cell));
      CHECK(delta.decompress_data() == cell);  // correct base passes

      // A different, same-size base (another key's phase base).
      const auto other =
          reg.compress("B", memck_ramp(30'000, 77), codec, /*checksum=*/true);
      REQUIRE(other.xor_base != nullptr);
      auto wrong = delta;
      wrong.xor_base = other.xor_base;
      CHECK_THROWS_AS((void)wrong.decompress_data(), MemoryChecksumError);

      // Same wrong base, checksum off: silently a different LP.
      const auto delta_off = reg.compress("A", cell, codec, /*checksum=*/false);
      auto wrong_off = delta_off;
      wrong_off.xor_base = other.xor_base;
      std::vector<char> got;
      CHECK_NOTHROW(got = wrong_off.decompress_data());
      CHECK(got != cell);
    }
  }
}

TEST_CASE("memory checksum - corrupted shared base is detected")  // NOLINT
{
  FlatLpDedupRegistry reg;
  const auto base = memck_ramp(20'000, 4);
  // Keep the publisher alive: the registry holds bases weakly.
  const auto first = reg.compress(
      "k", base, CompressionCodec::uncompressed, /*checksum=*/true);
  auto cell = base;
  cell[10] = 'x';
  const auto delta = reg.compress(
      "k", cell, CompressionCodec::uncompressed, /*checksum=*/true);
  REQUIRE(delta.xor_base != nullptr);
  CHECK(delta.xor_base == first.xor_base);
  CHECK_FALSE(delta.data.empty());
  // Corrupt the base's payload (same size, codec-valid for `none`).
  auto bad_base = std::make_shared<CompressedBuffer>(*delta.xor_base);
  bad_base->data[5000] = flip(bad_base->data[5000], 0x02U);
  auto bad = delta;
  bad.xor_base = bad_base;
  CHECK_THROWS_AS((void)bad.decompress_data(), MemoryChecksumError);
  // A v1 delta (no hash of its own) over the same corrupt v2 base: the
  // base's hash catches it.
  auto bad_v1 = bad;
  bad_v1.checksum.reset();
  CHECK_THROWS_AS((void)bad_v1.decompress_data(), MemoryChecksumError);
  // Base without its own hash (v1): the delta's hash still catches it.
  bad_base->checksum.reset();
  CHECK_THROWS_AS((void)bad.decompress_data(), MemoryChecksumError);
}

TEST_CASE("memory checksum - one hash per deduplicated restore")  // NOLINT
{
  FlatLpDedupRegistry reg;
  const auto base = memck_ramp(50'000, 3);
  auto cell = base;
  cell[123] = 'z';
  const auto first =
      reg.compress("k", base, CompressionCodec::zstd, /*checksum=*/true);
  const auto delta =
      reg.compress("k", cell, CompressionCodec::zstd, /*checksum=*/true);
  REQUIRE(delta.xor_base != nullptr);
  CHECK(delta.xor_base == first.xor_base);
  CHECK_FALSE(delta.data.empty());
  reset_compression_stats();
  CHECK(delta.decompress_data() == cell);
  // The v2 delta's hash covers base ^ delta: the base is not re-hashed.
  CHECK(get_checksum_stats().n_verify == 1);
  reset_compression_stats();
}

TEST_CASE("memory checksum - v1 buffers decode, v1/v2 mix in dedup")  // NOLINT
{
  for (const auto codec : memck_codecs()) {
    const auto cname = codec_name(codec);
    CAPTURE(cname);
    const auto raw = memck_ramp(9'999, 6);
    // A legacy v1 buffer, decoded while the option is on everywhere else.
    const auto v1 = compress_buffer(raw, codec, /*checksum=*/false);
    CHECK(v1.format_version() == CompressedBuffer::kFormatPlain);
    CHECK(v1.decompress_data() == raw);

    // v1 base + v2 delta.
    FlatLpDedupRegistry reg;
    const auto first_v1 = reg.compress("p", raw, codec, /*checksum=*/false);
    auto cell = raw;
    cell[17] = 'q';
    const auto d2 = reg.compress("p", cell, codec, /*checksum=*/true);
    REQUIRE(d2.xor_base != nullptr);
    CHECK(d2.xor_base == first_v1.xor_base);
    CHECK_FALSE(d2.xor_base->checksum.has_value());
    CHECK(d2.checksum.has_value());
    CHECK(d2.decompress_data() == cell);

    // v2 base + v1 delta.
    FlatLpDedupRegistry reg2;
    const auto first_v2 = reg2.compress("p", raw, codec, /*checksum=*/true);
    const auto d1 = reg2.compress("p", cell, codec, /*checksum=*/false);
    REQUIRE(d1.xor_base != nullptr);
    CHECK(d1.xor_base == first_v2.xor_base);
    CHECK(d1.xor_base->checksum.has_value());
    CHECK_FALSE(d1.checksum.has_value());
    CHECK(d1.decompress_data() == cell);
  }
}

TEST_CASE(
    "memory checksum - flat LP round trip and failure clears it")  // NOLINT
{
  for (const auto codec : memck_codecs()) {
    if (codec == CompressionCodec::uncompressed) {
      continue;  // compress_flat_lp keeps no buffer for `none`
    }
    for (const bool on : {true, false}) {
      const auto cname = codec_name(codec);
      CAPTURE(cname);
      CAPTURE(on);
      const auto ref = memck_flp();
      auto flp = ref;
      const auto buf = compress_flat_lp(flp, codec, nullptr, {}, on);
      CHECK(buf.checksum.has_value() == on);
      CHECK(flp.matbeg.empty());
      decompress_flat_lp(flp, buf);
      CHECK(memck_same_numeric(flp, ref));

      // A wrong stored hash: throws (on) and leaves the vectors empty.
      if (on) {
        auto bad = buf;
        bad.checksum = bad.checksum.value_or(0) + 1;
        auto flp2 = ref;
        clear_flat_lp_vectors(flp2);
        CHECK_THROWS_AS(decompress_flat_lp(flp2, bad), MemoryChecksumError);
        CHECK(flp2.matbeg.empty());
        CHECK(flp2.matval.empty());
      }
    }
  }
}

TEST_CASE("memory checksum - flat LP dedup across scenes")  // NOLINT
{
  FlatLpDedupRegistry reg;
  const auto s0 = memck_flp(0.0);
  const auto s1 = memck_flp(2.5);  // differs in one column bound
  auto a = s0;
  auto b = s1;
  const auto ba = compress_flat_lp(a, CompressionCodec::zstd, &reg, "k0_p1");
  const auto bb = compress_flat_lp(b, CompressionCodec::zstd, &reg, "k0_p1");
  CHECK(ba.checksum.has_value());
  CHECK(bb.checksum.has_value());
  CHECK(bb.xor_base != nullptr);
  CHECK(ba.checksum != bb.checksum);
  decompress_flat_lp(a, ba);
  decompress_flat_lp(b, bb);
  CHECK(memck_same_numeric(a, s0));
  CHECK(memck_same_numeric(b, s1));
  // Swapping the two cells' hashes (a "wrong cell" restore) is caught.
  auto swapped = bb;
  swapped.checksum = ba.checksum;
  clear_flat_lp_vectors(b);
  CHECK_THROWS_AS(decompress_flat_lp(b, swapped), MemoryChecksumError);
}

TEST_CASE("memory checksum - corrupt byte of a non-empty XOR delta")  // NOLINT
{
  // Uncompressed codec: a byte flip in the stored delta stays a valid
  // stream, so only the hash can see it.
  FlatLpDedupRegistry reg;
  const auto base = memck_ramp(40'000, 9);
  auto cell = base;
  cell[1'000] = flip(cell[1'000], 0x10U);
  cell[39'000] = flip(cell[39'000], 0x80U);
  const auto first = reg.compress(
      "k", base, CompressionCodec::uncompressed, /*checksum=*/true);
  for (const bool on : {true, false}) {
    CAPTURE(on);
    const auto delta =
        reg.compress("k", cell, CompressionCodec::uncompressed, on);
    REQUIRE(delta.xor_base != nullptr);
    CHECK(delta.xor_base == first.xor_base);
    REQUIRE_FALSE(delta.data.empty());
    CHECK(delta.format_version()
          == (on ? CompressedBuffer::kFormatChecksum
                 : CompressedBuffer::kFormatPlain));
    CHECK(delta.decompress_data() == cell);
    for (const std::size_t pos :
         {std::size_t {0}, std::size_t {1'000}, delta.data.size() - 1})
    {
      CAPTURE(pos);
      auto bad = delta;
      bad.data[pos] = flip(bad.data[pos], 0x04U);
      if (on) {
        CHECK_THROWS_AS((void)bad.decompress_data(), MemoryChecksumError);
      } else {
        std::vector<char> got;
        CHECK_NOTHROW(got = bad.decompress_data());
        CHECK(got != cell);  // off: silently a different LP (I4)
      }
    }
  }
}

TEST_CASE(
    "memory checksum - every stored buffer carries the format tag")  // NOLINT
{
  // Three "scenes" of one phase through LpSnapshotHolder + a shared
  // registry, as SystemLP wires them: every cell's buffer AND the shared
  // base carry v2 (on) or v1 (off) while alive, and each restores exactly.
  for (const auto codec : memck_codecs()) {
    if (codec == CompressionCodec::uncompressed) {
      continue;  // compress_flat_lp keeps no buffer for `none`
    }
    for (const bool on : {true, false}) {
      const auto cname = codec_name(codec);
      CAPTURE(cname);
      CAPTURE(on);
      const auto expect = on ? CompressedBuffer::kFormatChecksum
                             : CompressedBuffer::kFormatPlain;
      auto reg = std::make_shared<FlatLpDedupRegistry>();
      std::array<LpSnapshotHolder, 3> cells;
      for (std::size_t s = 0; s < cells.size(); ++s) {
        auto& h = cells.at(s);
        h.set_codec(codec);
        h.set_checksum(on);
        h.set_dedup(reg, "k0_p1");
        h.set_flat_lp(memck_flp(static_cast<double>(s)));
        CHECK(h.compress_if_uncompressed());
      }
      CHECK(reg->live_bases() == 1);
      const auto& base0 = cells.front().snapshot().compressed_lp.xor_base;
      REQUIRE(base0 != nullptr);
      for (std::size_t s = 0; s < cells.size(); ++s) {
        CAPTURE(s);
        auto& h = cells.at(s);
        const auto& buf = h.snapshot().compressed_lp;
        CHECK(buf.format_version() == expect);
        REQUIRE(buf.xor_base != nullptr);
        CHECK(buf.xor_base == base0);
        CHECK(buf.xor_base->format_version() == expect);
        CHECK(buf.data.empty() == (s == 0));  // cell 0 published the base
        h.decompress_if_compressed();
        CHECK(memck_same_numeric(h.snapshot().flat_lp,
                                 memck_flp(static_cast<double>(s))));
        // The compressed buffer is a persistent cache: still tagged.
        CHECK(h.snapshot().compressed_lp.format_version() == expect);
      }
      for (auto& h : cells) {
        h.clear();
      }
      CHECK(reg->live_bases() == 0);  // weak bases die with the cells
    }
  }
}

TEST_CASE("memory checksum - codec native checksums are off")  // NOLINT
{
  // XXH3-64 over the original bytes is the only integrity check: the
  // codecs must not add their own (cost, and it could not cover the XOR
  // base anyway).
  for (const std::size_t n :
       {std::size_t {1}, std::size_t {4'096}, std::size_t {300'000}})
  {
    CAPTURE(n);
    const auto raw = memck_ramp(n, 3);
    for (const bool on : {true, false}) {
      CAPTURE(on);
      const auto buf = compress_buffer(raw, CompressionCodec::zstd, on);
      ZSTD_frameHeader fh {};
      REQUIRE(ZSTD_getFrameHeader(&fh, buf.data.data(), buf.data.size()) == 0);
      CHECK(fh.frameType == ZSTD_frame);
      CHECK(fh.checksumFlag == 0U);
      // Same bit, read from the descriptor byte (RFC 8878 3.1.1.1.1:
      // Content_Checksum_flag = bit 2), independent of the zstd API.
      REQUIRE(buf.data.size() > 4);
      CHECK((static_cast<unsigned char>(buf.data[4]) & 0x04U) == 0U);
    }
  }
  // lz4: the BLOCK format has no checksum.  Guard against a switch to
  // the LZ4F frame format (which has optional content / block
  // checksums): the stored bytes must not start with its magic number.
  if (is_codec_available(CompressionCodec::lz4)) {
    const auto raw = memck_ramp(100'000, 5);
    const auto buf =
        compress_buffer(raw, CompressionCodec::lz4, /*checksum=*/true);
    REQUIRE(buf.data.size() >= 4);
    const std::array<unsigned char, 4> lz4f_magic {0x04, 0x22, 0x4D, 0x18};
    CHECK_FALSE(std::equal(lz4f_magic.begin(),
                           lz4f_magic.end(),
                           buf.data.begin(),
                           [](unsigned char m, char c)
                           { return m == static_cast<unsigned char>(c); }));
  }
}

TEST_CASE("memory checksum - LpSnapshotHolder option and cell label")  // NOLINT
{
  SUBCASE("default on, off gives a v1 snapshot")
  {
    LpSnapshotHolder on;
    CHECK(on.checksum());
    on.set_flat_lp(memck_flp());
    CHECK(on.compress_if_uncompressed());
    CHECK(on.snapshot().compressed_lp.checksum.has_value());

    LpSnapshotHolder off;
    off.set_checksum(/*enable=*/false);
    off.set_flat_lp(memck_flp());
    CHECK(off.compress_if_uncompressed());
    CHECK_FALSE(off.snapshot().compressed_lp.checksum.has_value());
    off.decompress_if_compressed();
    CHECK(memck_same_numeric(off.snapshot().flat_lp, memck_flp()));
  }

  SUBCASE("set_checksum after the first compression changes nothing")
  {
    LpSnapshotHolder h;
    h.set_flat_lp(memck_flp());
    (void)h.compress_if_uncompressed();
    h.set_checksum(/*enable=*/false);
    (void)h.compress_if_uncompressed();
    CHECK(h.snapshot().compressed_lp.checksum.has_value());
  }

  SUBCASE("a mismatch names the cell")
  {
    LpSnapshotHolder h;
    h.set_label("scene 2 phase 5 (kind 0)");
    h.set_flat_lp(memck_flp());
    (void)h.compress_if_uncompressed();
    auto& cbuf = h.snapshot_mut().compressed_lp;
    cbuf.checksum = cbuf.checksum.value_or(0) ^ 0xFFULL;
    try {
      h.decompress_if_compressed();
      FAIL("expected MemoryChecksumError");
    } catch (const MemoryChecksumError& e) {
      const std::string msg = e.what();
      CHECK(msg.find("scene 2 phase 5") != std::string::npos);
      CHECK(msg.find("checksum mismatch") != std::string::npos);
    }
    CHECK(h.snapshot().flat_lp.matbeg.empty());
  }
}

TEST_CASE(
    "memory checksum - concurrent compress/decompress is exact")  // NOLINT
{
  // Mirrors the SDDP work pools: many threads compress cells of a few
  // phases through ONE dedup registry and restore them concurrently.
  FlatLpDedupRegistry reg;
  constexpr int kThreads = 8;
  constexpr int kCells = 40;
  const auto codecs = memck_codecs();
  std::atomic<int> failures {0};
  std::atomic<int> restored {0};
  {
    std::vector<std::jthread> pool;
    pool.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      pool.emplace_back(
          [&, t]
          {
            std::vector<std::pair<CompressedBuffer, std::vector<char>>> mine;
            for (int c = 0; c < kCells; ++c) {
              const int phase = c % 4;
              auto raw =
                  memck_ramp(20'000 + (static_cast<std::size_t>(phase) * 8),
                             static_cast<unsigned>(phase));
              raw[(static_cast<std::size_t>(t) * 13U)
                  + static_cast<std::size_t>(c)] = static_cast<char>(t + c);
              const auto codec =
                  codecs[static_cast<std::size_t>(t + c) % codecs.size()];
              mine.emplace_back(
                  reg.compress(
                      std::format("p{}", phase), raw, codec, /*checksum=*/true),
                  std::move(raw));
            }
            for (const auto& [buf, raw] : mine) {
              try {
                if (buf.decompress_data() == raw
                    && buf.checksum.value_or(0) == memory_checksum(raw))
                {
                  restored.fetch_add(1);
                } else {
                  failures.fetch_add(1);
                }
              } catch (...) {
                failures.fetch_add(1);
              }
            }
          });
    }
  }
  CHECK(failures.load() == 0);
  CHECK(restored.load() == kThreads * kCells);
}

TEST_CASE("memory checksum - randomized round trips (fixed seed)")  // NOLINT
{
  std::seed_seq seed {20261202U};  // fixed: reproducible
  std::mt19937 rng {seed};
  const auto codecs = memck_codecs();
  std::uniform_int_distribution<std::size_t> size_dist {0, 70'000};
  std::uniform_int_distribution<std::size_t> codec_dist {0, codecs.size() - 1};
  std::bernoulli_distribution coin {0.5};
  FlatLpDedupRegistry reg;
  for (int iter = 0; iter < 300; ++iter) {
    CAPTURE(iter);
    const auto n = size_dist(rng);
    const auto codec = codecs[codec_dist(rng)];
    const bool on = coin(rng);
    auto raw = coin(rng) ? memck_noise(n, rng()) : memck_ramp(n, rng() & 0xFFU);
    const bool dedup = coin(rng);
    const auto buf = dedup
        ? reg.compress(std::format("n{}", n % 5), raw, codec, on)
        : compress_buffer(raw, codec, on);
    CHECK(buf.checksum.has_value() == on);
    if (on) {
      CHECK(buf.checksum.value_or(0) == memory_checksum(raw));
    }
    CHECK(buf.decompress_data() == raw);
    // A flip anywhere in the hash itself is always caught.
    if (on) {
      auto bad = buf;
      bad.checksum =
          bad.checksum.value_or(0) ^ (std::uint64_t {1} << (rng() % 64));
      CHECK_THROWS_AS((void)bad.decompress_data(), MemoryChecksumError);
    }
  }
}

TEST_CASE(
    "memory checksum - statistics count hash, verify, mismatch")  // NOLINT
{
  reset_compression_stats();
  const auto raw = memck_ramp(100'000, 8);
  const auto buf =
      compress_buffer(raw, CompressionCodec::zstd, /*checksum=*/true);
  (void)buf.decompress_data();
  (void)buf.decompress_data();
  auto bad = buf;
  bad.checksum = bad.checksum.value_or(0) ^ 1U;
  CHECK_THROWS_AS((void)bad.decompress_data(), MemoryChecksumError);
  (void)compress_buffer(
      raw, CompressionCodec::zstd, /*checksum=*/false);  // no hash

  const auto s = get_checksum_stats();
  CHECK(s.n_hash == 1);
  CHECK(s.hash_bytes == raw.size());
  CHECK(s.n_verify == 3);
  CHECK(s.verify_bytes == 3 * raw.size());
  CHECK(s.n_mismatch == 1);
  log_compression_stats();  // exercises the checksum line

  reset_compression_stats();
  const auto z = get_checksum_stats();
  CHECK(z.n_hash == 0);
  CHECK(z.n_verify == 0);
  CHECK(z.n_mismatch == 0);
}

namespace
{

/// Synthetic flat LP with the shape of a CEN 2-year SDDP cell snapshot
/// (~1.5 MB raw: ~25k columns, ~20k rows, ~60k non-zeros; few distinct
/// coefficients and bounds, as in the real cells).
[[nodiscard]] FlatLinearProblem memck_bench_flp()
{
  constexpr int kCols = 25'000;
  constexpr int kRows = 20'000;
  std::seed_seq seed {7U};  // fixed: reproducible
  std::mt19937 rng {seed};
  std::uniform_int_distribution<int> row {0, kRows - 1};
  std::uniform_int_distribution<int> pick {0, 7};
  constexpr std::array<double, 8> kCoef {
      1.0,
      -1.0,
      0.5,
      2.0,
      -0.25,
      3.6,
      1.0,
      -1.0,
  };
  FlatLinearProblem flp {};
  flp.ncols = kCols;
  flp.nrows = kRows;
  flp.matbeg.reserve(static_cast<std::size_t>(kCols) + 1U);
  flp.matbeg.push_back(0);
  for (int c = 0; c < kCols; ++c) {
    const int nnz_c = 1 + (c % 4);
    for (int k = 0; k < nnz_c; ++k) {
      flp.matind.push_back(row(rng));
      flp.matval.push_back(kCoef.at(static_cast<std::size_t>(pick(rng))));
    }
    flp.matbeg.push_back(static_cast<int>(flp.matind.size()));
    flp.collb.push_back(0.0);
    flp.colub.push_back(c % 3 == 0 ? 1e30 : 100.0 + (c % 17));
    flp.objval.push_back(c % 5 == 0 ? 0.0 : 10.0 + (c % 50));
    flp.col_scales.push_back(c % 7 == 0 ? 0.5 : 1.0);
  }
  for (int r = 0; r < kRows; ++r) {
    flp.rowlb.push_back(r % 2 == 0 ? 0.0 : -1e30);
    flp.rowub.push_back(r % 2 == 0 ? 0.0 : 50.0 + (r % 11));
    flp.row_scales.push_back(1.0);
  }
  return flp;
}

}  // namespace

// Benchmark, skipped by default.  Run:
//   gtoptTests -tc="memory checksum - bench*" --no-skip
// Prints, per codec: XXH3 hash time vs decompress time of one snapshot,
// and the restore time with the checksum on vs off.
TEST_CASE("memory checksum - bench hash vs decompress"  // NOLINT
          * doctest::skip())
{
  using clock = std::chrono::steady_clock;
  constexpr int kReps = 200;
  for (const auto codec : memck_codecs()) {
    if (codec == CompressionCodec::uncompressed) {
      continue;
    }
    std::array<double, 2> t_restore {0.0, 0.0};
    double t_hash = 0.0;
    std::size_t raw_bytes = 0;
    std::size_t comp_bytes = 0;
    for (const bool on : {false, true}) {
      auto flp = memck_bench_flp();
      const auto buf = compress_flat_lp(flp, codec, nullptr, {}, on);
      raw_bytes = buf.original_size;
      comp_bytes = buf.data.size();
      const auto t0 = clock::now();
      for (int i = 0; i < kReps; ++i) {
        decompress_flat_lp(flp, buf);
        clear_flat_lp_vectors(flp);
      }
      t_restore.at(on ? 1U : 0U) =
          std::chrono::duration<double, std::micro>(clock::now() - t0).count()
          / kReps;
      if (on) {
        const auto raw = buf.decompress_data();
        std::uint64_t sink = 0;
        const auto h0 = clock::now();
        for (int i = 0; i < kReps; ++i) {
          sink ^= memory_checksum(raw);
        }
        t_hash =
            std::chrono::duration<double, std::micro>(clock::now() - h0).count()
            / kReps;
        CHECK(sink != 1);  // keep the loop
      }
    }
    MESSAGE(std::format(
        "bench[{}]: raw {} B -> {} B; hash {:.1f} us ({:.1f} GB/s); "
        "restore off {:.1f} us, on {:.1f} us (+{:.1f}%); hash = {:.1f}% "
        "of restore",
        codec_name(codec),
        raw_bytes,
        comp_bytes,
        t_hash,
        static_cast<double>(raw_bytes) / (t_hash * 1e3),
        t_restore.at(0),
        t_restore.at(1),
        100.0 * ((t_restore.at(1) / t_restore.at(0)) - 1.0),
        100.0 * t_hash / t_restore.at(0)));
  }
}
