/**
 * @file      memory_compress.cpp
 * @brief     In-memory compression/decompression for low_memory mode
 * @date      2026-04-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#ifndef SPDLOG_ACTIVE_LEVEL
#  define SPDLOG_ACTIVE_LEVEL SPDLOG_LEVEL_TRACE
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtopt/low_memory_snapshot.hpp>
#include <gtopt/memory_compress.hpp>
#include <spdlog/spdlog.h>

// zstd and zlib are always available (REQUIRED in CMakeLists.txt)
#include <zlib.h>
#include <zstd.h>

#ifdef GTOPT_HAS_LZ4
#  include <lz4.h>
#endif

#ifdef GTOPT_HAS_SNAPPY
#  include <snappy.h>
#endif

// xxHash 0.8.3, header-only (pinned via CPM, BSD-2-Clause): XXH3-64 for
// the in-memory snapshot integrity checksum.  XXH_INLINE_ALL keeps every
// symbol static to this TU (no link dependency, no clash with the copies
// zstd / Arrow bundle).
#define XXH_INLINE_ALL
#include <xxhash.h>

#ifdef GTOPT_XXHASH_DISPATCH
// Runtime CPU dispatch (CMake `GTOPT_XXHASH_DISPATCH`, x86-64 only):
// xxHash's xxh_x86dispatch.c, compiled once in
// source/xxhash_x86dispatch.cpp, picks the AVX512 / AVX2 / SSE2 kernel by
// CPUID at load time (target attributes, no global -march, so the binary
// still runs on baseline x86-64).  Its header cannot be included after
// XXH_INLINE_ALL (that makes XXH_PUBLIC_API `static`), so the two entry
// points are declared here; they have C linkage in that TU.
extern "C"
{
std::uint64_t XXH3_64bits_dispatch(const void* input, std::size_t len);
int XXH_featureTest();
}
#endif

namespace gtopt
{

namespace
{
/// Byte-wise XOR on unsigned operands (`char` may be signed).
[[nodiscard]] constexpr char xor_byte(char a, char b) noexcept
{
  return static_cast<char>(static_cast<unsigned char>(a)
                           ^ static_cast<unsigned char>(b));
}
}  // namespace

bool is_codec_available(CompressionCodec codec) noexcept
{
  // The lz4/snappy case bodies collapse to `return true;` (matching the
  // always-available codecs) only when GTOPT_HAS_LZ4/GTOPT_HAS_SNAPPY are
  // defined; without them they return false.  The per-codec cases are kept
  // separate so the availability map stays readable across build configs.
  switch (codec) {
    // NOLINTNEXTLINE(bugprone-branch-clone)
    case CompressionCodec::auto_select:
    case CompressionCodec::uncompressed:
    case CompressionCodec::zstd:
    case CompressionCodec::gzip:
      return true;  // always available
    case CompressionCodec::lz4:
#ifdef GTOPT_HAS_LZ4
      return true;
#else
      return false;
#endif
    case CompressionCodec::snappy:
#ifdef GTOPT_HAS_SNAPPY
      return true;
#else
      return false;
#endif
    case CompressionCodec::bzip2:
    case CompressionCodec::xz:
    case CompressionCodec::brotli:
    case CompressionCodec::lzo:
      return false;  // file-only codecs, not for in-memory use
  }
  return false;
}

std::string_view codec_name(CompressionCodec codec) noexcept
{
  switch (codec) {
    case CompressionCodec::auto_select:
      return "auto";
    case CompressionCodec::uncompressed:
      return "none";
    case CompressionCodec::lz4:
      return "lz4";
    case CompressionCodec::snappy:
      return "snappy";
    case CompressionCodec::zstd:
      return "zstd";
    case CompressionCodec::gzip:
      return "gzip";
    case CompressionCodec::bzip2:
      return "bzip2";
    case CompressionCodec::xz:
      return "xz";
    case CompressionCodec::brotli:
      return "brotli";
    case CompressionCodec::lzo:
      return "lzo";
  }
  return "unknown";
}

CompressionCodec select_codec(CompressionCodec preferred) noexcept
{
  // auto_select: zstd (level 1, always available).  Measured on 104 real
  // CEN-2y flat-LP snapshots: zstd1 7.09x vs lz4 4.96x (30% smaller) at
  // 3.5 vs 1.4 ms compress and 1.26 vs 0.34 ms decompress per 1.47 MB
  // cell; snapshot decompression is ~0.1% of SDDP CPU, so the ratio
  // wins.  `memory_codec = lz4` keeps the faster codec selectable.
  if (preferred == CompressionCodec::auto_select) {
    return CompressionCodec::zstd;
  }

  // Explicit codec: use it if available, else fall back
  if (is_codec_available(preferred)) {
    return preferred;
  }
  // Fallback: zstd (always available)
  return CompressionCodec::zstd;
}

namespace
{

// Every codec must produce exactly `original_size` bytes.  A short or
// long result means the stream is corrupt, truncated, or paired with the
// wrong metadata; returning the zero-padded output buffer would hand a
// silently garbage LP to `load_flat`.
void require_exact_size(std::string_view codec,
                        std::size_t produced,
                        std::size_t original_size)
{
  if (produced != original_size) {
    throw std::runtime_error(std::format(
        "{} decompress size mismatch: produced {} bytes, expected {}",
        codec,
        produced,
        original_size));
  }
}

// ── zstd (always available) ─────────────────────────────────────────────

namespace
{

/// Worst-case output buffer for one compress call.  Allocated without
/// value-initialisation (`make_unique_for_overwrite`), so the pages past the
/// bytes the codec actually writes are never touched, and freed when the
/// call returns.  The caller then copies the `rc` produced bytes into an
/// exact-size vector: a `std::vector<char>(bound)` + `resize(rc)` used to
/// keep the full bound as capacity (≈ the raw size), so every "compressed"
/// snapshot stayed as large in memory as the uncompressed one.
struct CompressScratch
{
  std::unique_ptr<char[]> buf;  // NOLINT(*-avoid-c-arrays)
  std::size_t size {0};

  explicit CompressScratch(std::size_t bound)
      : buf(std::make_unique_for_overwrite<char[]>(  // NOLINT(*-avoid-c-arrays)
            bound))
      , size(bound)
  {
  }

  [[nodiscard]] char* data() const noexcept { return buf.get(); }

  /// Exact-size copy of the first @p n produced bytes (capacity == size).
  [[nodiscard]] std::vector<char> take(std::size_t n) const
  {
    return {buf.get(), std::next(buf.get(), static_cast<std::ptrdiff_t>(n))};
  }
};

}  // namespace

std::vector<char> compress_zstd(std::span<const char> data)
{
  const CompressScratch out {ZSTD_compressBound(data.size())};
  // Native codec checksum OFF by design: the simple API writes frames with
  // `ZSTD_c_checksumFlag = 0` (its default).  The XXH3-64 over the ORIGINAL
  // bytes (`sddp_options.memory_checksum`) is the integrity check; it also
  // covers the cross-scene XOR-delta base, which a frame checksum of the
  // delta could not.  A future `ZSTD_CCtx` path must set
  // `ZSTD_c_checksumFlag = 0` explicitly (pinned by a unit test).
  const auto rc = ZSTD_compress(
      out.data(), out.size, data.data(), data.size(), /*level=*/1);
  if (ZSTD_isError(rc) != 0) {
    throw std::runtime_error(std::string("zstd compress failed: ")
                             + ZSTD_getErrorName(rc));
  }
  return out.take(rc);
}

std::vector<char> decompress_zstd(std::span<const char> compressed,
                                  size_t original_size)
{
  std::vector<char> out(original_size);
  const auto rc = ZSTD_decompress(
      out.data(), out.size(), compressed.data(), compressed.size());
  if (ZSTD_isError(rc) != 0) {
    throw std::runtime_error(std::string("zstd decompress failed: ")
                             + ZSTD_getErrorName(rc));
  }
  require_exact_size("zstd", rc, original_size);
  return out;
}

// ── gzip/zlib (always available) ────────────────────────────────────────

std::vector<char> compress_gzip(std::span<const char> data)
{
  const auto bound = compressBound(static_cast<uLong>(data.size()));
  const CompressScratch out {static_cast<std::size_t>(bound)};
  auto out_len = static_cast<uLongf>(bound);
  // zlib's C API works in `Bytef` (unsigned char); casting our char
  // buffers to it is the standard, unavoidable interop pattern.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  auto* const out_ptr = reinterpret_cast<Bytef*>(out.data());
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto* const in_ptr = reinterpret_cast<const Bytef*>(data.data());
  // The zlib format always carries an Adler-32 trailer (no switch in
  // compress2 / uncompress); dropping it would mean raw deflate, a format
  // change.  gzip is never the default codec; the XXH3-64 over the
  // ORIGINAL bytes stays the integrity check.
  const auto rc = ::compress2(
      out_ptr, &out_len, in_ptr, static_cast<uLong>(data.size()), /*level=*/1);
  if (rc != Z_OK) {
    throw std::runtime_error("gzip compress failed (zlib error "
                             + std::to_string(rc) + ")");
  }
  return out.take(static_cast<std::size_t>(out_len));
}

std::vector<char> decompress_gzip(std::span<const char> compressed,
                                  size_t original_size)
{
  std::vector<char> out(original_size);
  auto out_len = static_cast<uLongf>(original_size);
  // zlib's C API works in `Bytef` (unsigned char); casting our char
  // buffers to it is the standard, unavoidable interop pattern.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  auto* const out_ptr = reinterpret_cast<Bytef*>(out.data());
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto* const in_ptr = reinterpret_cast<const Bytef*>(compressed.data());
  const auto rc = ::uncompress(
      out_ptr, &out_len, in_ptr, static_cast<uLong>(compressed.size()));
  if (rc != Z_OK) {
    throw std::runtime_error("gzip decompress failed (zlib error "
                             + std::to_string(rc) + ")");
  }
  require_exact_size("gzip", static_cast<std::size_t>(out_len), original_size);
  return out;
}

// ── lz4 (optional) ─────────────────────────────────────────────────────

#ifdef GTOPT_HAS_LZ4

std::vector<char> compress_lz4(std::span<const char> data)
{
  if (data.size() > static_cast<size_t>(LZ4_MAX_INPUT_SIZE)) {
    throw std::runtime_error("lz4 compress: input exceeds LZ4_MAX_INPUT_SIZE");
  }
  const auto bound = LZ4_compressBound(static_cast<int>(data.size()));
  const CompressScratch out {static_cast<std::size_t>(bound)};
  // Native codec checksum OFF by design: the LZ4 BLOCK format has no
  // checksum at all (only the LZ4F frame format has one, not used here).
  // The XXH3-64 over the ORIGINAL bytes is the integrity check and also
  // covers the cross-scene XOR-delta base.
  const auto rc = LZ4_compress_default(
      data.data(), out.data(), static_cast<int>(data.size()), bound);
  if (rc <= 0) {
    throw std::runtime_error("lz4 compress failed");
  }
  return out.take(static_cast<std::size_t>(rc));
}

std::vector<char> decompress_lz4(std::span<const char> compressed,
                                 size_t original_size)
{
  // LZ4's C API takes `int` sizes; reject anything that would narrow.
  constexpr auto kIntMax = static_cast<size_t>(std::numeric_limits<int>::max());
  if (original_size > kIntMax || compressed.size() > kIntMax) {
    throw std::runtime_error("lz4 decompress: size exceeds LZ4 limits");
  }
  std::vector<char> out(original_size);
  const auto rc = LZ4_decompress_safe(compressed.data(),
                                      out.data(),
                                      static_cast<int>(compressed.size()),
                                      static_cast<int>(original_size));
  if (rc < 0) {
    throw std::runtime_error("lz4 decompress failed");
  }
  require_exact_size("lz4", static_cast<std::size_t>(rc), original_size);
  return out;
}

#endif  // GTOPT_HAS_LZ4

// ── snappy (optional) ──────────────────────────────────────────────────

#ifdef GTOPT_HAS_SNAPPY

std::vector<char> compress_snappy(std::span<const char> data)
{
  size_t out_len = snappy::MaxCompressedLength(data.size());
  const CompressScratch out {out_len};
  // Raw snappy has no checksum (the framing format's CRC is not used);
  // the XXH3-64 over the ORIGINAL bytes is the integrity check.
  snappy::RawCompress(data.data(), data.size(), out.data(), &out_len);
  return out.take(out_len);
}

std::vector<char> decompress_snappy(std::span<const char> compressed,
                                    size_t original_size)
{
  // RawUncompress trusts the length varint embedded in the stream and
  // writes that many bytes: validate it against `original_size` FIRST,
  // otherwise a corrupt header overruns the output buffer.
  size_t embedded_len = 0;
  if (!snappy::GetUncompressedLength(
          compressed.data(), compressed.size(), &embedded_len))
  {
    throw std::runtime_error("snappy decompress failed (bad length header)");
  }
  require_exact_size("snappy", embedded_len, original_size);
  std::vector<char> out(original_size);
  if (!snappy::RawUncompress(compressed.data(), compressed.size(), out.data()))
  {
    throw std::runtime_error("snappy decompress failed");
  }
  return out;
}

#endif  // GTOPT_HAS_SNAPPY

}  // namespace

// ── Per-codec aggregate statistics ──────────────────────────────────────────
//
// Process-global atomic counters per codec.  Updated silently on every
// `compress()` / `decompress()` call — no per-op logging.  Read out at
// end-of-run via `log_compression_stats()` (one INFO line per used codec).
namespace
{
struct CodecAccum
{
  std::atomic<std::uint64_t> n_compress {0};
  std::atomic<std::uint64_t> compress_us {0};
  std::atomic<std::uint64_t> compress_in_bytes {0};
  std::atomic<std::uint64_t> compress_out_bytes {0};
  std::atomic<std::uint64_t> n_decompress {0};
  std::atomic<std::uint64_t> decompress_us {0};
  std::atomic<std::uint64_t> decompress_in_bytes {0};
  std::atomic<std::uint64_t> decompress_out_bytes {0};
};

// One slot per CompressionCodec value.  10 slots covers all currently
// defined codec values; out-of-range falls into the last slot harmlessly.
constexpr std::size_t kCodecSlots = 10;

// Static-local so the array's destructor never runs during a static-dtor
// race with late stats reads.
CodecAccum& accum_for(CompressionCodec c) noexcept
{
  static std::array<CodecAccum, kCodecSlots> slots;
  const auto idx = std::min(static_cast<std::size_t>(c), kCodecSlots - 1);
  return slots.at(idx);
}

// Iterate every codec slot.  Used by get/log/reset.
template<typename F>
void for_each_codec(F f) noexcept
{
  // Codec values are sparse-ish — iterate the named values explicitly.
  static constexpr std::array all_codecs {
      CompressionCodec::uncompressed,
      CompressionCodec::lz4,
      CompressionCodec::snappy,
      CompressionCodec::zstd,
      CompressionCodec::gzip,
      CompressionCodec::bzip2,
      CompressionCodec::xz,
      CompressionCodec::brotli,
      CompressionCodec::lzo,
  };
  for (const auto c : all_codecs) {
    f(c, accum_for(c));
  }
}

// Time + record one compression.  Single point of measurement so
// every backend codec gets timed identically.
template<typename Fn>
std::vector<char> timed_compress(CompressionCodec codec,
                                 std::span<const char> data,
                                 Fn&& fn)
{
  const auto t0 = std::chrono::steady_clock::now();
  auto result = std::forward<Fn>(fn)();
  const auto us = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());
  auto& acc = accum_for(codec);
  acc.n_compress.fetch_add(1, std::memory_order_relaxed);
  acc.compress_us.fetch_add(us, std::memory_order_relaxed);
  acc.compress_in_bytes.fetch_add(data.size(), std::memory_order_relaxed);
  acc.compress_out_bytes.fetch_add(result.size(), std::memory_order_relaxed);
  return result;
}

template<typename Fn>
std::vector<char> timed_decompress(CompressionCodec codec,
                                   std::span<const char> compressed,
                                   std::size_t original_size,
                                   Fn&& fn)
{
  const auto t0 = std::chrono::steady_clock::now();
  auto result = std::forward<Fn>(fn)();
  const auto us = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());
  auto& acc = accum_for(codec);
  acc.n_decompress.fetch_add(1, std::memory_order_relaxed);
  acc.decompress_us.fetch_add(us, std::memory_order_relaxed);
  acc.decompress_in_bytes.fetch_add(compressed.size(),
                                    std::memory_order_relaxed);
  acc.decompress_out_bytes.fetch_add(original_size, std::memory_order_relaxed);
  return result;
}
}  // namespace

std::vector<char> compress(std::span<const char> data, CompressionCodec codec)
{
  // Resolve auto_select before dispatching (avoids recursion).
  if (codec == CompressionCodec::auto_select) {
    codec = select_codec(codec);
  }
  switch (codec) {
    case CompressionCodec::auto_select:
      break;  // already resolved above
    case CompressionCodec::uncompressed:
      return timed_compress(
          codec,
          data,
          [&] { return std::vector<char> {data.begin(), data.end()}; });
    case CompressionCodec::zstd:
      return timed_compress(codec, data, [&] { return compress_zstd(data); });
    case CompressionCodec::gzip:
      return timed_compress(codec, data, [&] { return compress_gzip(data); });
    case CompressionCodec::lz4:
#ifdef GTOPT_HAS_LZ4
      return timed_compress(codec, data, [&] { return compress_lz4(data); });
#else
      throw std::runtime_error("lz4 codec not available (liblz4 not found)");
#endif
    case CompressionCodec::snappy:
#ifdef GTOPT_HAS_SNAPPY
      return timed_compress(codec, data, [&] { return compress_snappy(data); });
#else
      throw std::runtime_error(
          "snappy codec not available (libsnappy not found)");
#endif
    case CompressionCodec::bzip2:
    case CompressionCodec::xz:
    case CompressionCodec::brotli:
    case CompressionCodec::lzo:
      throw std::runtime_error(
          std::string("codec '") + std::string(codec_name(codec))
          + "' is not available for in-memory compression");
  }
  throw std::runtime_error("unknown codec");
}

std::vector<char> decompress(std::span<const char> compressed,
                             size_t original_size,
                             CompressionCodec codec)
{
  // Resolve auto_select before dispatching (avoids recursion).
  if (codec == CompressionCodec::auto_select) {
    codec = select_codec(codec);
  }
  switch (codec) {
    case CompressionCodec::auto_select:
      break;  // already resolved above
    case CompressionCodec::uncompressed:
      return timed_decompress(
          codec,
          compressed,
          original_size,
          [&]
          {
            require_exact_size(
                "uncompressed", compressed.size(), original_size);
            return std::vector<char> {compressed.begin(), compressed.end()};
          });
    case CompressionCodec::zstd:
      return timed_decompress(
          codec,
          compressed,
          original_size,
          [&] { return decompress_zstd(compressed, original_size); });
    case CompressionCodec::gzip:
      return timed_decompress(
          codec,
          compressed,
          original_size,
          [&] { return decompress_gzip(compressed, original_size); });
    case CompressionCodec::lz4:
#ifdef GTOPT_HAS_LZ4
      return timed_decompress(
          codec,
          compressed,
          original_size,
          [&] { return decompress_lz4(compressed, original_size); });
#else
      throw std::runtime_error("lz4 codec not available (liblz4 not found)");
#endif
    case CompressionCodec::snappy:
#ifdef GTOPT_HAS_SNAPPY
      return timed_decompress(
          codec,
          compressed,
          original_size,
          [&] { return decompress_snappy(compressed, original_size); });
#else
      throw std::runtime_error(
          "snappy codec not available (libsnappy not found)");
#endif
    case CompressionCodec::bzip2:
    case CompressionCodec::xz:
    case CompressionCodec::brotli:
    case CompressionCodec::lzo:
      throw std::runtime_error(
          std::string("codec '") + std::string(codec_name(codec))
          + "' is not available for in-memory decompression");
  }
  throw std::runtime_error("unknown codec");
}

// ── Integrity checksum ─────────────────────────────────────────────────────

std::uint64_t memory_checksum(std::span<const char> data) noexcept
{
#ifdef GTOPT_XXHASH_DISPATCH
  return XXH3_64bits_dispatch(data.data(), data.size());
#else
  return XXH3_64bits(data.data(), data.size());
#endif
}

std::uint64_t memory_checksum_reference(std::span<const char> data) noexcept
{
  return XXH3_64bits(data.data(), data.size());
}

namespace
{

/// "<prefix>:<level>" for an xxHash `XXH_VECTOR` level.
constexpr std::string_view xxh_impl_name(bool dispatch, int level) noexcept
{
  switch (level) {
    case XXH_SCALAR:
      return dispatch ? "dispatch:scalar" : "static:scalar";
    case XXH_SSE2:
      return dispatch ? "dispatch:sse2" : "static:sse2";
    case XXH_AVX2:
      return dispatch ? "dispatch:avx2" : "static:avx2";
    case XXH_AVX512:
      return dispatch ? "dispatch:avx512" : "static:avx512";
    case XXH_NEON:
      return "static:neon";
    case XXH_VSX:
      return "static:vsx";
    case XXH_SVE:
      return "static:sve";
    default:
      return dispatch ? "dispatch:other" : "static:other";
  }
}

}  // namespace

std::string_view memory_checksum_impl() noexcept
{
#ifdef GTOPT_XXHASH_DISPATCH
  // Same CPUID probe the dispatcher's load-time constructor ran.
  static const int level = XXH_featureTest();
  return xxh_impl_name(/*dispatch=*/true, level);
#else
  return xxh_impl_name(/*dispatch=*/false, XXH_VECTOR);
#endif
}

namespace
{

struct ChecksumAccum
{
  std::atomic<std::uint64_t> n_hash {0};
  std::atomic<std::uint64_t> hash_us {0};
  std::atomic<std::uint64_t> hash_bytes {0};
  std::atomic<std::uint64_t> n_verify {0};
  std::atomic<std::uint64_t> verify_us {0};
  std::atomic<std::uint64_t> verify_bytes {0};
  std::atomic<std::uint64_t> n_mismatch {0};
};

ChecksumAccum& checksum_accum() noexcept
{
  static ChecksumAccum acc;
  return acc;
}

/// XXH3-64 of @p data, timed into the checksum accumulators.
std::uint64_t timed_checksum(std::span<const char> data, bool verify) noexcept
{
  const auto t0 = std::chrono::steady_clock::now();
  const auto h = memory_checksum(data);
  const auto us = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());
  auto& acc = checksum_accum();
  auto& n = verify ? acc.n_verify : acc.n_hash;
  auto& t = verify ? acc.verify_us : acc.hash_us;
  auto& b = verify ? acc.verify_bytes : acc.hash_bytes;
  n.fetch_add(1, std::memory_order_relaxed);
  t.fetch_add(us, std::memory_order_relaxed);
  b.fetch_add(data.size(), std::memory_order_relaxed);
  return h;
}

#ifdef GTOPT_TEST_HOOKS
/// Process-wide switch of the test hook (function-local static: no
/// mutable namespace-scope global).
std::atomic<bool>& test_corrupt_flag() noexcept
{
  static std::atomic<bool> flag {false};
  return flag;
}

bool test_corrupt_decompressed() noexcept
{
  static const bool from_env = []
  {
    const char* const v = std::getenv("GTOPT_TEST_CORRUPT_SNAPSHOT");
    return v != nullptr && v[0] == '1';
  }();
  return from_env || test_corrupt_flag().load(std::memory_order_relaxed);
}
#endif

/// TEST-ONLY: flip one low mantissa bit of the last 8-byte word.
void maybe_test_corrupt([[maybe_unused]] std::vector<char>& raw) noexcept
{
#ifdef GTOPT_TEST_HOOKS
  if (raw.size() >= 8 && test_corrupt_decompressed()) {
    auto& byte = raw[raw.size() - 8];
    byte = static_cast<char>(static_cast<unsigned char>(byte) ^ 1U);
  }
#endif
}

/// Verify a v2 buffer's checksum over its reconstructed bytes.
void verify_checksum(const CompressedBuffer& buf, std::span<const char> raw)
{
  if (!buf.checksum.has_value()) {
    return;  // header v1: nothing to verify
  }
  const auto actual = timed_checksum(raw, /*verify=*/true);
  if (actual == *buf.checksum) {
    return;
  }
  checksum_accum().n_mismatch.fetch_add(1, std::memory_order_relaxed);
  throw MemoryChecksumError(std::format(
      "in-memory snapshot checksum mismatch (XXH3-64): codec {}, {} "
      "compressed -> {} bytes{}, expected {:016x}, got {:016x}; the "
      "decompressed LP is corrupt (memory error or a snapshot / dedup bug) "
      "and is not used",
      codec_name(buf.codec),
      buf.data.size(),
      buf.original_size,
      buf.xor_base != nullptr ? " (XOR delta against a shared base)" : "",
      *buf.checksum,
      actual));
}

std::vector<char> restore(const CompressedBuffer& buf, bool verify, bool hook);

/// Codec + XOR-delta reconstruction of @p buf, before its own checksum.
/// The base is verified only when @p buf carries no checksum itself:
/// with one, the final hash already covers base ^ delta (a corrupt base
/// fails it), so a second full-size hash per restore would be redundant.
std::vector<char> reconstruct(const CompressedBuffer& buf)
{
  if (buf.xor_base == nullptr) {
    return gtopt::decompress(buf.data, buf.original_size, buf.codec);
  }
  auto raw = restore(*buf.xor_base,
                     /*verify=*/!buf.checksum.has_value(),
                     /*hook=*/false);
  // The XOR delta is only defined against a same-size base; `decompress`
  // already pins the delta to `original_size`, so a base of any other
  // size would read past `diff` (or leave a tail un-XORed).
  if (raw.size() != buf.original_size) {
    throw std::runtime_error(
        std::format("xor-delta decompress: base holds {} bytes, expected {}",
                    raw.size(),
                    buf.original_size));
  }
  if (!buf.data.empty()) {
    const auto diff = gtopt::decompress(buf.data, buf.original_size, buf.codec);
    for (std::size_t i = 0; i < raw.size(); ++i) {
      raw[i] = xor_byte(raw[i], diff[i]);
    }
  }
  return raw;
}

/// Reconstruct @p buf; @p hook applies the test corruption (outermost
/// buffer only, so a base and its delta never flip the same bit twice);
/// @p verify checks a v2 buffer's checksum.
std::vector<char> restore(const CompressedBuffer& buf, bool verify, bool hook)
{
  auto raw = reconstruct(buf);
  if (hook) {
    maybe_test_corrupt(raw);
  }
  if (verify) {
    verify_checksum(buf, raw);
  }
  return raw;
}

}  // namespace

void set_test_corrupt_decompressed([[maybe_unused]] bool enable) noexcept
{
#ifdef GTOPT_TEST_HOOKS
  test_corrupt_flag().store(enable, std::memory_order_relaxed);
#endif
}

ChecksumStatsSample get_checksum_stats() noexcept
{
  const auto& acc = checksum_accum();
  return ChecksumStatsSample {
      .n_hash = acc.n_hash.load(std::memory_order_relaxed),
      .hash_us = acc.hash_us.load(std::memory_order_relaxed),
      .hash_bytes = acc.hash_bytes.load(std::memory_order_relaxed),
      .n_verify = acc.n_verify.load(std::memory_order_relaxed),
      .verify_us = acc.verify_us.load(std::memory_order_relaxed),
      .verify_bytes = acc.verify_bytes.load(std::memory_order_relaxed),
      .n_mismatch = acc.n_mismatch.load(std::memory_order_relaxed),
  };
}

CompressedBuffer compress_buffer(std::span<const char> data,
                                 CompressionCodec codec,
                                 bool checksum)
{
  return CompressedBuffer {
      .data = compress(data, codec),
      .original_size = data.size(),
      .codec = codec,
      .checksum = checksum
          ? std::optional {timed_checksum(data, /*verify=*/false)}
          : std::nullopt,
  };
}

// ── Cross-cell dedup ───────────────────────────────────────────────────────

std::vector<char> CompressedBuffer::decompress_data() const
{
  return restore(*this, /*verify=*/true, /*hook=*/true);
}

CompressedBuffer FlatLpDedupRegistry::compress(const std::string& key,
                                               std::span<const char> raw,
                                               CompressionCodec codec,
                                               bool checksum)
{
  std::shared_ptr<const CompressedBuffer> base;
  {
    const std::scoped_lock lock(m_mutex_);
    if (const auto it = m_bases_.find(key); it != m_bases_.end()) {
      base = it->second.lock();
    }
  }
  if (base == nullptr) {
    // Compress outside the lock; on a lost race adopt the winner's base.
    auto fresh = std::make_shared<const CompressedBuffer>(
        compress_buffer(raw, codec, checksum));
    const std::scoped_lock lock(m_mutex_);
    auto& slot = m_bases_[key];
    base = slot.lock();
    if (base == nullptr) {
      slot = fresh;
      base = std::move(fresh);
    }
  }
  // The delta may use a different codec than the base: each buffer
  // carries its own `codec` tag and is decompressed with it.
  if (base->original_size != raw.size() || base->xor_base != nullptr) {
    return compress_buffer(raw, codec, checksum);
  }
  // Hash the ORIGINAL bytes of this cell (before the XOR): verification
  // after base ^ delta then covers the codec AND the dedup reconstruction
  // (a wrong or corrupt base fails it).
  const auto own_checksum = checksum
      ? std::optional {timed_checksum(raw, /*verify=*/false)}
      : std::nullopt;
  auto diff = base->decompress_data();
  bool identical = true;
  for (std::size_t i = 0; i < diff.size(); ++i) {
    diff[i] = xor_byte(diff[i], raw[i]);
    identical = identical && diff[i] == 0;
  }
  CompressedBuffer out {
      .data = {},
      .original_size = raw.size(),
      .codec = codec,
      .checksum = own_checksum,
      .xor_base = std::move(base),
  };
  if (!identical) {
    out.data = gtopt::compress(diff, codec);
  }
  return out;
}

std::size_t FlatLpDedupRegistry::live_bases() const
{
  const std::scoped_lock lock(m_mutex_);
  std::size_t n = 0;
  for (const auto& [key, weak] : m_bases_) {
    n += weak.expired() ? 0U : 1U;
  }
  return n;
}

// ── FlatLinearProblem compression ──────────────────────────────────────────

CompressedBuffer compress_flat_lp(FlatLinearProblem& flp,
                                  CompressionCodec codec,
                                  FlatLpDedupRegistry* registry,
                                  const std::string& dedup_key,
                                  bool checksum)
{
  const auto effective = select_codec(codec);
  if (effective == CompressionCodec::uncompressed) {
    return {};
  }

  const auto bytes_of = [](const auto& vec) -> size_t
  {
    return vec.size()
        * sizeof(typename std::decay_t<decltype(vec)>::value_type);
  };

  const size_t total_bytes = bytes_of(flp.matbeg) + bytes_of(flp.matind)
      + bytes_of(flp.colint) + bytes_of(flp.matval) + bytes_of(flp.collb)
      + bytes_of(flp.colub) + bytes_of(flp.objval) + bytes_of(flp.rowlb)
      + bytes_of(flp.rowub) + bytes_of(flp.col_scales)
      + bytes_of(flp.row_scales);

  if (total_bytes == 0) {
    return {};
  }

  // Capture per-vector sizes now so decompress can pre-reserve upfront
  // without byte-arithmetic inference.  matval.size() == matbeg[ncols].
  const size_t nnz = flp.matval.size();
  const size_t colint_count = flp.colint.size();

  std::vector<char> buf(total_bytes);
  auto* dst = buf.data();

  const auto append = [&dst](const auto& vec)
  {
    const auto sz =
        vec.size() * sizeof(typename std::decay_t<decltype(vec)>::value_type);
    // An empty vector's data() may be nullptr; memcpy with a null
    // pointer is UB even for zero bytes (UBSan flags it).
    if (sz == 0) {
      return;
    }
    std::memcpy(dst, vec.data(), sz);
    dst += sz;
  };

  append(flp.matbeg);
  append(flp.matind);
  append(flp.colint);
  append(flp.matval);
  append(flp.collb);
  append(flp.colub);
  append(flp.objval);
  append(flp.rowlb);
  append(flp.rowub);
  append(flp.col_scales);
  append(flp.row_scales);

  auto result = registry != nullptr
      ? registry->compress(dedup_key, buf, effective, checksum)
      : compress_buffer(buf, effective, checksum);
  result.flp_nnz = nnz;
  result.flp_colint_count = colint_count;
  // Preserve col_scales / row_scales sizes so decompress reads
  // exactly the bytes that were written.  These can be 0 when
  // ``--no-scale`` leaves the scaling vectors empty.
  result.flp_col_scales_size = flp.col_scales.size();
  result.flp_row_scales_size = flp.row_scales.size();

  // Free the large numeric vectors (metadata is preserved).  NB: `v = {}`
  // assigns an empty initializer_list and KEEPS the vector's capacity — the
  // buffer is NOT returned to the allocator.  This silently leaked ~half the
  // compress-mode flat-LP resident: each cell held BOTH the lz4 buffer AND its
  // still-allocated source arrays (~1.28 GiB on the 2y case).  swap-with-empty
  // actually releases the memory; `decompress_flat_lp` re-`resize`s on demand.
  const auto release = [](auto& v) noexcept
  { std::remove_cvref_t<decltype(v)> {}.swap(v); };
  release(flp.matbeg);
  release(flp.matind);
  release(flp.colint);
  release(flp.matval);
  release(flp.collb);
  release(flp.colub);
  release(flp.objval);
  release(flp.rowlb);
  release(flp.rowub);
  release(flp.col_scales);
  release(flp.row_scales);

  return result;
}

void decompress_flat_lp(FlatLinearProblem& flp, const CompressedBuffer& buf)
{
  if (buf.empty()) {
    return;
  }

  // Already decompressed — matbeg is populated
  if (!flp.matbeg.empty()) {
    return;
  }

  // Validate the signed / size metadata before any allocation and narrow
  // once: a negative ncols / nrows would otherwise become a ~2^64
  // `resize`, and the non-zero / integer counts must fit the int32
  // `index_t` of `matbeg` / `matind` / `colint`.
  if (flp.ncols < 0 || flp.nrows < 0
      || !std::in_range<FlatLinearProblem::index_t>(buf.flp_nnz)
      || !std::in_range<FlatLinearProblem::index_t>(buf.flp_colint_count)
      || std::cmp_greater(buf.flp_colint_count, flp.ncols))
  {
    throw std::runtime_error(
        std::format("decompress_flat_lp: invalid flat-LP metadata (ncols {}, "
                    "nrows {}, nnz {}, integer columns {}): counts must be "
                    "non-negative int32 and integer columns <= ncols",
                    flp.ncols,
                    flp.nrows,
                    buf.flp_nnz,
                    buf.flp_colint_count));
  }
  const auto ncols = static_cast<size_t>(flp.ncols);
  const auto nrows = static_cast<size_t>(flp.nrows);
  const auto nnz = buf.flp_nnz;
  const auto colint_count = buf.flp_colint_count;

  // Pre-reserve all 11 numeric vectors to their exact sizes before the
  // decompress/memcpy loop runs.  Sizes come from `buf.flp_nnz` and
  // `buf.flp_colint_count` (captured at compress time) plus the static
  // metadata fields `ncols`/`nrows` — no byte-arithmetic inference.
  flp.matbeg.resize(ncols + 1);
  flp.matind.resize(nnz);
  flp.colint.resize(colint_count);
  flp.matval.resize(nnz);
  flp.collb.resize(ncols);
  flp.colub.resize(ncols);
  flp.objval.resize(ncols);
  flp.rowlb.resize(nrows);
  flp.rowub.resize(nrows);
  // col_scales / row_scales may have been EMPTY at compress time
  // (``--no-scale`` with equilibration=none).  Resize to the actual
  // compress-time size — NOT to ``ncols`` / ``nrows`` unconditionally.
  // The previous code resized to ncols/nrows and read that many bytes
  // from the buffer, overreading by ``ncols × 8`` past the end and
  // segfaulting in the next backend reconstruction step.
  flp.col_scales.resize(buf.flp_col_scales_size);
  flp.row_scales.resize(buf.flp_row_scales_size);

  // The restore below memcpy's exactly `expected` bytes out of `raw`;
  // a metadata/buffer mismatch or a corrupt stream must fail loudly
  // (and leave `flp` empty so a retry is not mistaken for "already
  // decompressed") instead of over-reading or loading garbage.
  std::vector<char> raw;
  try {
    const auto bytes_of = []<typename T>(const std::vector<T>& vec)
    { return vec.size() * sizeof(T); };
    const size_t expected = bytes_of(flp.matbeg) + bytes_of(flp.matind)
        + bytes_of(flp.colint) + bytes_of(flp.matval) + bytes_of(flp.collb)
        + bytes_of(flp.colub) + bytes_of(flp.objval) + bytes_of(flp.rowlb)
        + bytes_of(flp.rowub) + bytes_of(flp.col_scales)
        + bytes_of(flp.row_scales);
    if (buf.original_size != expected) {
      throw std::runtime_error(
          std::format("decompress_flat_lp: compressed buffer holds {} bytes "
                      "but the flat-LP metadata expects {}",
                      buf.original_size,
                      expected));
    }
    raw = buf.decompress_data();
  } catch (...) {
    clear_flat_lp_vectors(flp);
    throw;
  }
  const auto* src = raw.data();

  const auto restore = [&src]<typename T>(std::vector<T>& vec)
  {
    const auto sz = vec.size() * sizeof(T);
    if (sz == 0) {
      return;  // empty vector: data() may be nullptr (see append above)
    }
    std::memcpy(vec.data(), src, sz);
    src += sz;
  };

  restore(flp.matbeg);
  restore(flp.matind);
  restore(flp.colint);
  restore(flp.matval);
  restore(flp.collb);
  restore(flp.colub);
  restore(flp.objval);
  restore(flp.rowlb);
  restore(flp.rowub);
  restore(flp.col_scales);
  restore(flp.row_scales);
}

// ── Clear flat LP numeric vectors ─────────────────────────────────────────

void clear_flat_lp_vectors(FlatLinearProblem& flp)
{
  // swap-with-empty to actually RELEASE capacity — `v = {}` keeps the buffer
  // allocated (see the note in `compress_flat_lp`).
  const auto release = [](auto& v) noexcept
  { std::remove_cvref_t<decltype(v)> {}.swap(v); };
  release(flp.matbeg);
  release(flp.matind);
  release(flp.colint);
  release(flp.matval);
  release(flp.collb);
  release(flp.colub);
  release(flp.objval);
  release(flp.rowlb);
  release(flp.rowub);
  release(flp.col_scales);
  release(flp.row_scales);
  // NOTE: name vectors (colnm, rownm, colmp, rowmp) are NOT cleared here
  // because they are not part of the compressed buffer and cannot be
  // restored during decompression.  They must survive across
  // release/reconstruct cycles so that load_flat() can rebuild name maps.
}

// ── LowMemorySnapshot ─────────────────────────────────────────────────────

void LowMemorySnapshot::compress(CompressionCodec codec,
                                 FlatLpDedupRegistry* registry,
                                 const std::string& dedup_key,
                                 bool checksum)
{
  // Flat LP: compress only on first call (immutable after save_snapshot).
  // Solution vectors are NOT compressed here — they are cached directly
  // on LinearInterface (m_cached_col_sol_ etc.) and never need snapshot
  // compression/decompression.
  if (compressed_lp.empty() && !flat_lp.matbeg.empty()) {
    compressed_lp =
        compress_flat_lp(flat_lp, codec, registry, dedup_key, checksum);
    // compress_flat_lp already clears the numeric vectors
  } else if (!compressed_lp.empty()) {
    // Already have compressed form — just free expanded vectors
    clear_flat_lp_vectors(flat_lp);
  }
}

void LowMemorySnapshot::decompress()
{
  // Expand flat LP vectors (keep compressed buffer as persistent cache).
  // Solution vectors are NOT decompressed — they are cached directly
  // on LinearInterface and passed to reconstruct_backend() explicitly.
  if (flat_lp.matbeg.empty() && !compressed_lp.empty()) {
    decompress_flat_lp(flat_lp, compressed_lp);
    // Keep compressed_lp intact
  }
}

// ── Public stats API ────────────────────────────────────────────────────────

std::vector<CompressionStatsSample> get_compression_stats() noexcept
{
  std::vector<CompressionStatsSample> out;
  for_each_codec(
      [&](CompressionCodec c, CodecAccum& acc)
      {
        const auto nc = acc.n_compress.load(std::memory_order_relaxed);
        const auto nd = acc.n_decompress.load(std::memory_order_relaxed);
        if (nc == 0 && nd == 0) {
          return;  // skip codecs that were never used
        }
        out.push_back(CompressionStatsSample {
            .codec = c,
            .n_compress = nc,
            .compress_us = acc.compress_us.load(std::memory_order_relaxed),
            .compress_in_bytes =
                acc.compress_in_bytes.load(std::memory_order_relaxed),
            .compress_out_bytes =
                acc.compress_out_bytes.load(std::memory_order_relaxed),
            .n_decompress = nd,
            .decompress_us = acc.decompress_us.load(std::memory_order_relaxed),
            .decompress_in_bytes =
                acc.decompress_in_bytes.load(std::memory_order_relaxed),
            .decompress_out_bytes =
                acc.decompress_out_bytes.load(std::memory_order_relaxed),
        });
      });
  return out;
}

void reset_compression_stats() noexcept
{
  for_each_codec(
      [](CompressionCodec /*c*/, CodecAccum& acc)
      {
        acc.n_compress.store(0, std::memory_order_relaxed);
        acc.compress_us.store(0, std::memory_order_relaxed);
        acc.compress_in_bytes.store(0, std::memory_order_relaxed);
        acc.compress_out_bytes.store(0, std::memory_order_relaxed);
        acc.n_decompress.store(0, std::memory_order_relaxed);
        acc.decompress_us.store(0, std::memory_order_relaxed);
        acc.decompress_in_bytes.store(0, std::memory_order_relaxed);
        acc.decompress_out_bytes.store(0, std::memory_order_relaxed);
      });
  auto& ck = checksum_accum();
  ck.n_hash.store(0, std::memory_order_relaxed);
  ck.hash_us.store(0, std::memory_order_relaxed);
  ck.hash_bytes.store(0, std::memory_order_relaxed);
  ck.n_verify.store(0, std::memory_order_relaxed);
  ck.verify_us.store(0, std::memory_order_relaxed);
  ck.verify_bytes.store(0, std::memory_order_relaxed);
  ck.n_mismatch.store(0, std::memory_order_relaxed);
}

namespace
{
// Pretty-print a byte count: "1.23 GB", "421 MB", "5 KB", "789 B".
// Not noexcept: std::format may throw on allocation failure.
std::string human_bytes(std::uint64_t bytes)
{
  static constexpr std::array<std::string_view, 5> units {
      "B",
      "KB",
      "MB",
      "GB",
      "TB",
  };
  auto v = static_cast<double>(bytes);
  std::size_t u = 0;
  while (v >= 1024.0 && u + 1 < units.size()) {
    v /= 1024.0;
    ++u;
  }
  // Fewer decimals at the higher end for readability.
  if (u == 0) {
    return std::format("{} {}", bytes, units.front());
  }
  return std::format("{:.1f} {}", v, units.at(u));
}

// Throughput in MB/s for a (bytes, microseconds) pair.  Returns 0 when
// either is zero (avoids div-by-zero and meaningless infinity).
double throughput_mb_per_s(std::uint64_t bytes, std::uint64_t us) noexcept
{
  if (bytes == 0 || us == 0) {
    return 0.0;
  }
  // bytes / s = (bytes / (us * 1e-6)).  In MB/s: divide by 1024^2.
  return static_cast<double>(bytes)
      / (static_cast<double>(us) * 1.048576);  // == 1e-6 * 1024 * 1024
}
}  // namespace

void log_compression_stats() noexcept
{
  try {
    const auto samples = get_compression_stats();
    if (const auto ck = get_checksum_stats(); ck.n_hash + ck.n_verify > 0) {
      spdlog::info(
          "memory checksum[xxh3 {}]: {} ops hashed {} in {:.3f}s ({:.0f} "
          "MB/s); {} ops verified {} in {:.3f}s ({:.0f} MB/s); {} mismatches",
          memory_checksum_impl(),
          ck.n_hash,
          human_bytes(ck.hash_bytes),
          static_cast<double>(ck.hash_us) / 1e6,
          throughput_mb_per_s(ck.hash_bytes, ck.hash_us),
          ck.n_verify,
          human_bytes(ck.verify_bytes),
          static_cast<double>(ck.verify_us) / 1e6,
          throughput_mb_per_s(ck.verify_bytes, ck.verify_us),
          ck.n_mismatch);
    }
    if (samples.empty()) {
      return;  // nothing to report — silent
    }
    for (const auto& s : samples) {
      const double ratio = (s.compress_out_bytes > 0)
          ? static_cast<double>(s.compress_in_bytes)
              / static_cast<double>(s.compress_out_bytes)
          : 0.0;
      const double comp_s = static_cast<double>(s.compress_us) / 1e6;
      const double decomp_s = static_cast<double>(s.decompress_us) / 1e6;
      const double comp_mbs =
          throughput_mb_per_s(s.compress_in_bytes, s.compress_us);
      const double decomp_mbs =
          throughput_mb_per_s(s.decompress_out_bytes, s.decompress_us);

      // One line per codec.  Trade-off readout: ratio + compress speed
      // (`comp_mbs`) for sustained-write workloads, decompress speed
      // (`decomp_mbs`) for sustained-read workloads (SDDP reconstruct).
      spdlog::info(
          "compression[{}]: {} ops compressed {} -> {} (ratio {:.2f}x) "
          "in {:.2f}s ({:.0f} MB/s); {} ops decompressed {} -> {} in "
          "{:.2f}s ({:.0f} MB/s)",
          codec_name(s.codec),
          s.n_compress,
          human_bytes(s.compress_in_bytes),
          human_bytes(s.compress_out_bytes),
          ratio,
          comp_s,
          comp_mbs,
          s.n_decompress,
          human_bytes(s.decompress_in_bytes),
          human_bytes(s.decompress_out_bytes),
          decomp_s,
          decomp_mbs);
    }
  } catch (...) {
    // noexcept contract — best effort, swallow formatting / logger errors.
  }
}

}  // namespace gtopt
