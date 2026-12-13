/**
 * @file      memory_compress.hpp
 * @brief     In-memory compression/decompression for low_memory mode
 * @date      2026-04-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Provides a unified API for compressing/decompressing byte buffers
 * using zstd, lz4, or snappy — whichever are available at build time.
 * Used by the low_memory SDDP mode to compress saved FlatLinearProblem
 * data in memory.
 *
 * Integrity (`sddp_options.memory_checksum`, default on): every buffer
 * can carry an XXH3-64 hash of its ORIGINAL uncompressed bytes, taken
 * before the cross-cell XOR delta and before compression.  Decompression
 * recomputes it over the fully reconstructed bytes (codec + XOR delta)
 * and throws `MemoryChecksumError` on a mismatch, so a same-size
 * corruption (RAM bit flip, a wrong XOR base) can never silently load a
 * different LP.  With the option off the buffers are exactly the legacy
 * (header v1) ones: no hash, identical compressed bytes.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <gtopt/planning_enums.hpp>

namespace gtopt
{

/// Check whether a given codec is available at runtime.
[[nodiscard]] bool is_codec_available(CompressionCodec codec) noexcept;

/// Return the name of the codec as a string.
[[nodiscard]] std::string_view codec_name(CompressionCodec codec) noexcept;

/// Select the best available codec, preferring the requested one.
/// Falls back to zstd (always available), then none.
[[nodiscard]] CompressionCodec select_codec(
    CompressionCodec preferred) noexcept;

/// Compress a byte buffer using the specified codec.
/// @param data  Input data to compress.
/// @param codec Compression algorithm (must be available).
/// @return Compressed bytes.
/// @throws std::runtime_error if codec is unavailable or compression fails.
[[nodiscard]] std::vector<char> compress(std::span<const char> data,
                                         CompressionCodec codec);

/// Decompress a buffer previously compressed with the same codec.
/// @param compressed  Compressed data.
/// @param original_size  Original uncompressed size (must be known).
/// @param codec  Algorithm used for compression.
/// @return Decompressed bytes of exactly original_size.
/// @throws std::runtime_error if decompression fails or the codec does
///         not produce exactly `original_size` bytes (corrupt/truncated
///         stream or mismatched metadata — never zero-padded).
[[nodiscard]] std::vector<char> decompress(std::span<const char> compressed,
                                           size_t original_size,
                                           CompressionCodec codec);

// ── Integrity checksum ──────────────────────────────────────────────────────

/// XXH3-64 (xxHash 0.8.3, seed 0) of @p data: the integrity checksum of
/// in-memory snapshot buffers.  Non-cryptographic on purpose: the threat
/// is accidental corruption, not an adversary.
[[nodiscard]] std::uint64_t memory_checksum(
    std::span<const char> data) noexcept;

/// The same XXH3-64 through xxHash's compile-time-selected path
/// (`XXH3_64bits`, no runtime dispatch; SSE2 on baseline x86-64).  The
/// value is identical to `memory_checksum()` whatever SIMD path either
/// uses; kept as the reference of that invariant.
[[nodiscard]] std::uint64_t memory_checksum_reference(
    std::span<const char> data) noexcept;

/// Implementation `memory_checksum()` runs: "dispatch:<level>" with the
/// CMake option `GTOPT_XXHASH_DISPATCH` on x86-64 (level picked at run
/// time by CPUID: "avx512", "avx2", "sse2" or "scalar"), else
/// "static:<level>" (the compile-time `XXH_VECTOR`, e.g. "sse2",
/// "neon").
[[nodiscard]] std::string_view memory_checksum_impl() noexcept;

/// Thrown when a decompressed buffer does not hash to the checksum stored
/// at compress time.  The reconstructed bytes are discarded; the caller
/// must never continue with the LP.  Derives from `std::runtime_error`,
/// so it propagates like every other decompression failure.
class MemoryChecksumError : public std::runtime_error
{
public:
  using std::runtime_error::runtime_error;
};

/// TEST-ONLY hook (compiled in with `GTOPT_TEST_HOOKS`, a no-op
/// otherwise): while enabled, every `CompressedBuffer::decompress_data()`
/// flips the lowest bit of the first byte of the last 8-byte word of the
/// fully reconstructed bytes (a low mantissa bit of the last double of a
/// flat LP) BEFORE the checksum is verified — a corruption no codec can
/// see.  Also enabled by the environment variable
/// `GTOPT_TEST_CORRUPT_SNAPSHOT=1` (read once).
void set_test_corrupt_decompressed(bool enable) noexcept;

/// Compressed buffer with metadata for round-trip compression.
///
/// "Header" format versions (the metadata fields next to `data`; the
/// buffers live only in process memory and never persist across runs):
///   * v1 — legacy, and `memory_checksum = off`: no `checksum`.
///   * v2 — `checksum` holds the XXH3-64 of the original bytes.
/// `decompress_data()` verifies a v2 buffer and decodes a v1 buffer as
/// before, whatever the current option value.
struct CompressedBuffer
{
  static constexpr std::uint8_t kFormatPlain = 1;  ///< v1: no checksum
  static constexpr std::uint8_t kFormatChecksum = 2;  ///< v2: XXH3-64

  std::vector<char> data {};
  size_t original_size {0};
  CompressionCodec codec {CompressionCodec::uncompressed};

  /// XXH3-64 of the ORIGINAL uncompressed bytes (before the XOR delta and
  /// before compression).  `nullopt` = header v1 (no integrity check).
  std::optional<std::uint64_t> checksum {};

  [[nodiscard]] std::uint8_t format_version() const noexcept
  {
    return checksum.has_value() ? kFormatChecksum : kFormatPlain;
  }

  /// FLP-specific layout metadata, populated by `compress_flat_lp` so that
  /// `decompress_flat_lp` can pre-reserve all 11 numeric vectors upfront
  /// without byte-arithmetic inference.  Zero for non-FLP buffers.
  size_t flp_nnz {0};  ///< matbeg[ncols] — total non-zeros
  size_t flp_colint_count {0};  ///< colint.size() — integer variable count
  /// col_scales / row_scales actual sizes at compress time.  May be 0
  /// (empty) when ``--no-scale`` forces ``equilibration=none`` and no
  /// per-column/row scaling is in effect — under those conditions
  /// ``flatten()`` leaves the col_scales/row_scales vectors empty and
  /// ``compress_flat_lp`` appends 0 bytes for them.  Decompress must
  /// not unconditionally resize to ``ncols``/``nrows`` and ``memcpy``
  /// ``ncols``/``nrows × sizeof(double)`` bytes — that would overread
  /// (segfault).  Storing the actual compress-time sizes here keeps
  /// decompress byte-symmetric with compress.
  size_t flp_col_scales_size {0};
  size_t flp_row_scales_size {0};

  /// Cross-cell dedup (see `FlatLpDedupRegistry`).  When non-null, this
  /// buffer stores only the byte-wise XOR of its raw bytes against the
  /// raw bytes of `xor_base` (a plain, same-size buffer shared by every
  /// cell of the same phase): `data` is the compressed XOR, or EMPTY
  /// when the two are byte-identical.  Restoring XORs the decompressed
  /// base back in, so the round trip is bit-exact by construction.
  std::shared_ptr<const CompressedBuffer> xor_base {};

  [[nodiscard]] bool empty() const noexcept
  {
    return data.empty() && xor_base == nullptr;
  }

  /// Decompress and return the original data.  Under XOR dedup the base
  /// is restored first; a v2 buffer's checksum is then verified over the
  /// reconstructed bytes (base ^ delta), which also covers the base, so
  /// the base's own checksum is checked only under a v1 delta (one hash
  /// per restore, not two).
  /// @throws MemoryChecksumError on a checksum mismatch.
  /// @throws std::runtime_error on a codec error or a size mismatch.
  [[nodiscard]] std::vector<char> decompress_data() const;
};

/// Cross-cell base registry for flat-LP snapshot dedup.
///
/// The (scene, phase) cells of one phase share the constraint matrix,
/// costs and scales bit for bit and differ only in a few percent of the
/// bounds (inflows, initial volumes).  Measured on the CEN 2-year case:
/// matbeg/matind/matval/objval/scales identical across scenes, ~2.5% of
/// column and row bounds different; the compressed XOR against a sibling
/// is 1-8 KB vs ~200-300 KB for the full buffer.
///
/// `compress(key, raw, codec)`: the first caller per `key` publishes its
/// plain compressed buffer as the base; every caller (including the
/// first) gets back a buffer holding only the compressed XOR against the
/// base (empty when identical).  A size mismatch falls back to a plain
/// buffer.  Every buffer carries its own `codec` tag, so a delta and its
/// base may use different codecs and still restore.  The registry holds bases
/// weakly, so a base is freed once the last cell referencing it drops its
/// snapshot.  Thread-safe.
class FlatLpDedupRegistry
{
public:
  /// @p checksum: store the XXH3-64 of @p raw (header v2) in the
  /// returned buffer and in a freshly published base.
  [[nodiscard]] CompressedBuffer compress(const std::string& key,
                                          std::span<const char> raw,
                                          CompressionCodec codec,
                                          bool checksum = true);

  /// Number of keys currently holding a live base.
  [[nodiscard]] std::size_t live_bases() const;

  /// Cross-cell interning of per-cell scale metadata
  /// (`sddp_options.share_cell_scales`).
  ///
  /// The (scene, phase) cells of one (kind, phase) carry bit-identical
  /// column / row scale vectors and objective scale-type vectors (one
  /// matrix, one equilibration).  Each cell materialises its own copy in
  /// `load_flat`, and the copy survives `release_backend()` — `ncols +
  /// nrows` doubles plus bytes per cell, the dominant per-cell residue of
  /// a released low-memory cell.  `intern(key, slot, own)` returns the
  /// one canonical copy of @p slot under @p key when @p own holds the same
  /// bytes, else @p own unchanged.
  ///
  /// The registry holds every canonical copy strongly, so a cell holding
  /// it sees `use_count() > 1` and the copy-on-write `detach_for_write`
  /// copies before any in-place write: a canonical vector is never
  /// mutated.  Thread-safe.
  ///
  /// A (key, slot) keeps up to `kMaxInternVariants` canonical copies:
  ///  - the first caller publishes the **base**: the vector the cells
  ///    share after the setup.  It is never evicted, even while no cell
  ///    references it: a cell may hold a private copy equal to it for a
  ///    while (between the restore of a visit and its release).  Evicting
  /// it then (an async scene adding cuts while a sibling
  ///    scene was mid-visit) left the sibling unable to share again;
  ///  - a differing vector stays private (a miss) while some canonical is
  ///    in use.  When none is (every cell moved to other values, e.g.
  ///    identical boundary cuts on every scene), it becomes an extra
  ///    variant, replacing an unused non-base variant once the slot is
  ///    full.
  static constexpr std::size_t kMaxInternVariants = 4;

  template<class V>
  [[nodiscard]] std::shared_ptr<V> intern(const std::string& key,
                                          std::string_view slot,
                                          std::shared_ptr<V> own)
  {
    if (own == nullptr || own->size() == 0) {
      return own;
    }
    const auto full_key = std::format("{}#{}", key, slot);
    const auto same_bytes = [&own](const std::shared_ptr<V>& canon)
    {
      using value_type = V::value_type;
      return canon->size() == own->size()
          && std::memcmp(
                 canon->data(), own->data(), own->size() * sizeof(value_type))
          == 0;
    };
    std::size_t num_seen = 0;
    {
      std::vector<std::shared_ptr<V>> seen;
      {
        const std::scoped_lock lock(m_mutex_);
        auto& variants = m_interned_[full_key];
        if (variants.empty()) {
          variants.push_back(own);
          m_interned_published_.fetch_add(1, std::memory_order_relaxed);
          return own;
        }
        seen.reserve(variants.size());
        for (const auto& v : variants) {
          seen.push_back(std::static_pointer_cast<V>(v));
        }
      }
      num_seen = seen.size();
      // Already holding a canonical: nothing to do, no counter moves.
      for (const auto& canon : seen) {
        if (canon == own) {
          return own;
        }
      }
      // The canonicals are immutable (see above): compare outside the
      // lock.
      for (const auto& canon : seen) {
        if (same_bytes(canon)) {
          m_interned_hits_.fetch_add(1, std::memory_order_relaxed);
          return canon;
        }
      }
    }  // `seen` dropped: its references must not count as users below.
    const std::scoped_lock lock(m_mutex_);
    auto& variants = m_interned_[full_key];
    // Variants published since the snapshot above (rare): compare them
    // under the lock so two callers never publish the same bytes twice.
    for (std::size_t i = num_seen; i < variants.size(); ++i) {
      auto canon = std::static_pointer_cast<V>(variants[i]);
      if (canon == own) {
        return own;
      }
      if (same_bytes(canon)) {
        m_interned_hits_.fetch_add(1, std::memory_order_relaxed);
        return canon;
      }
    }
    // A canonical is unused when only this map holds it (cells take
    // references under this lock only).
    const bool any_in_use = std::ranges::any_of(
        variants, [](const auto& v) { return v.use_count() > 1; });
    if (!any_in_use) {
      if (variants.size() < kMaxInternVariants) {
        variants.push_back(own);
        m_interned_published_.fetch_add(1, std::memory_order_relaxed);
        return own;
      }
      // Full: replace the last non-base variant, never the base.
      variants.back() = own;
      m_interned_published_.fetch_add(1, std::memory_order_relaxed);
      return own;
    }
    m_interned_misses_.fetch_add(1, std::memory_order_relaxed);
    return own;
  }

  /// `intern` calls that returned the canonical copy (a private copy
  /// freed), published a new canonical, or kept a differing private copy.
  [[nodiscard]] std::size_t interned_hits() const noexcept
  {
    return m_interned_hits_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::size_t interned_published() const noexcept
  {
    return m_interned_published_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::size_t interned_misses() const noexcept
  {
    return m_interned_misses_.load(std::memory_order_relaxed);
  }

private:
  mutable std::mutex m_mutex_;
  std::unordered_map<std::string, std::weak_ptr<const CompressedBuffer>>
      m_bases_;
  /// Canonical scale vectors per (key, slot), type-erased; [0] is the
  /// base (see `intern`).
  std::unordered_map<std::string, std::vector<std::shared_ptr<void>>>
      m_interned_;
  std::atomic<std::size_t> m_interned_hits_ {0};
  std::atomic<std::size_t> m_interned_published_ {0};
  std::atomic<std::size_t> m_interned_misses_ {0};
};

/// Compress a byte span into a CompressedBuffer.  With @p checksum the
/// buffer carries the XXH3-64 of @p data (header v2); without it the
/// buffer is the legacy v1 one, byte for byte.
[[nodiscard]] CompressedBuffer compress_buffer(std::span<const char> data,
                                               CompressionCodec codec,
                                               bool checksum = true);

// Forward declaration — avoids pulling linear_problem.hpp into this header.
struct FlatLinearProblem;

/// Serialize the numeric vectors of a FlatLinearProblem into a contiguous
/// buffer, compress it, and clear the source vectors (keeping metadata
/// like ncols/nrows, names, stats, etc.).
/// No-op and returns an empty buffer when @p codec resolves to `none`.
/// When @p registry is non-null the buffer is deduplicated against the
/// registry's base for @p dedup_key (see `FlatLpDedupRegistry`).
/// @p checksum: store the XXH3-64 of the serialised bytes (header v2;
/// `sddp_options.memory_checksum`).
[[nodiscard]] CompressedBuffer compress_flat_lp(
    FlatLinearProblem& flp,
    CompressionCodec codec,
    FlatLpDedupRegistry* registry = nullptr,
    const std::string& dedup_key = {},
    bool checksum = true);

/// Decompress a buffer previously created by compress_flat_lp() and
/// restore the numeric vectors of @p flp.  No-op when @p buf is empty.
/// @throws MemoryChecksumError when the restored bytes fail the checksum.
/// @throws std::runtime_error on a corrupt buffer or when
///         `buf.original_size` disagrees with the flat-LP metadata; @p flp
///         numeric vectors are left empty in that case.
void decompress_flat_lp(FlatLinearProblem& flp, const CompressedBuffer& buf);

/// Clear only the large numeric vectors of a FlatLinearProblem,
/// preserving metadata (ncols, nrows, nnz, names, stats, etc.).
void clear_flat_lp_vectors(FlatLinearProblem& flp);

// ── Aggregate compression statistics ────────────────────────────────────────
//
// `compress()` and `decompress()` silently accumulate per-codec counters
// (number of operations, wall time, uncompressed and compressed bytes) into
// process-global atomics — no per-call logging.  Call
// `log_compression_stats()` once at end-of-run to emit a single INFO line per
// codec actually used, e.g.:
//
//   compression[zstd]: 1234 ops compressed 5.4 GB → 421 MB (12.8x ratio)
//                      in 18.2s  (304 MB/s); 567 ops decompressed 421 MB →
//                      5.4 GB in 1.1s (4.9 GB/s).
//
// Use this to compare lz4 vs. zstd trade-offs (decompress-throughput vs.
// compression-ratio) on a real workload by running the same case twice with
// different `memory_codec` settings and diffing the two summary lines.

/// Snapshot of per-codec compression / decompression accumulators.
/// Returned by `get_compression_stats()` for programmatic inspection.
struct CompressionStatsSample
{
  CompressionCodec codec {CompressionCodec::uncompressed};

  std::uint64_t n_compress {0};
  std::uint64_t compress_us {0};
  std::uint64_t compress_in_bytes {0};
  std::uint64_t compress_out_bytes {0};

  std::uint64_t n_decompress {0};
  std::uint64_t decompress_us {0};
  std::uint64_t decompress_in_bytes {0};
  std::uint64_t decompress_out_bytes {0};
};

/// Integrity-checksum accumulators (all codecs together).
struct ChecksumStatsSample
{
  std::uint64_t n_hash {0};  ///< checksums computed at compress time
  std::uint64_t hash_us {0};
  std::uint64_t hash_bytes {0};
  std::uint64_t n_verify {0};  ///< checksums verified at decompress time
  std::uint64_t verify_us {0};
  std::uint64_t verify_bytes {0};
  std::uint64_t n_mismatch {0};  ///< verifications that failed
};

/// Read out the checksum accumulators (snapshot, no clear).
[[nodiscard]] ChecksumStatsSample get_checksum_stats() noexcept;

/// Read out the per-codec accumulators (snapshot, no clear).  Codecs with
/// zero ops in both directions are omitted.
[[nodiscard]] std::vector<CompressionStatsSample>
get_compression_stats() noexcept;

/// Reset all per-codec and checksum accumulators to zero.  Useful between runs
/// in a long-lived process (e.g. cascade levels) to attribute stats per level.
void reset_compression_stats() noexcept;

/// Emit one INFO log line per codec that has been used since startup or
/// since the last `reset_compression_stats()`.  Idempotent and cheap when
/// no codec was used (no log lines emitted).
void log_compression_stats() noexcept;

}  // namespace gtopt
