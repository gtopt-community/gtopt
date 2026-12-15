/**
 * @file      lp_snapshot_holder.hpp
 * @brief     LpSnapshotHolder — snapshot + codec + compression facade
 * @date      2026-05-04
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Phase 2b of the LinearInterface split.
 *
 * `LpSnapshotHolder` owns the 2 fields that previously lived directly
 * on `LinearInterface`:
 *
 *   * `m_snapshot_`     — `LowMemorySnapshot` carrying the flat LP
 *                         (uncompressed or compressed buffer) used by
 *                         the `compress`/`snapshot` reconstruct path.
 *   * `m_memory_codec_` — `CompressionCodec` selected at
 *                         `set_low_memory()` time (default `zstd`).
 *
 * Plus the two compression helpers that gate purely on the snapshot's
 * own state (without consulting `m_low_memory_mode_`):
 *
 *   * `compress_if_uncompressed()` — first-time compress + log via
 *                                    a caller-supplied logger.
 *   * `decompress_if_compressed()` — re-hydrate the flat LP buffer.
 *
 * `LinearInterface::enable_compression` /
 * `LinearInterface::disable_compression` retain their public surface
 * but become thin facades that gate on `m_low_memory_mode_` then
 * call into this holder.
 *
 * Invariants (asserted in debug, see `validate_consistency()`):
 *   * **S1.**  Default-constructed `LpSnapshotHolder{}` reports
 *              `has_data() == false`, `is_compressed() == false`,
 *              `codec() == CompressionCodec::zstd`.
 *   * **S2.**  `clear()` resets the snapshot to an empty
 *              `LowMemorySnapshot` and leaves the codec untouched.
 *   * **S3.**  `decompress_if_compressed()` is idempotent — calling
 *              it on a non-compressed snapshot is a no-op.
 *   * **S4.**  `compress_if_uncompressed()` returns ``true`` iff this
 *              call performed the first compression (i.e. the
 *              snapshot transitioned from uncompressed to
 *              compressed); subsequent calls return ``false``.
 *   * **S5.**  `set_codec(c)` only changes the codec used by future
 *              `compress_if_uncompressed()` calls.  An already-
 *              compressed snapshot keeps its original codec.
 *   * **S6.**  `set_checksum(b)` likewise only affects future first
 *              compressions (default on: XXH3-64 header v2).  A
 *              compressed snapshot is verified iff it carries a
 *              checksum, whatever the current setting.
 */

#pragma once

#include <format>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#include <gtopt/low_memory_snapshot.hpp>
#include <gtopt/memory_compress.hpp>  // CompressionCodec

namespace gtopt
{

/**
 * @brief Snapshot + codec holder for `LinearInterface` low-memory paths.
 *
 * Pure encapsulation — no reference to `m_low_memory_mode_` or the
 * solver backend.  The `LinearInterface` facade gates on the mode
 * before calling into the holder.
 */
class LpSnapshotHolder
{
public:
  // ── Read accessors ──────────────────────────────────────────────────────

  [[nodiscard]] auto snapshot() const noexcept -> const LowMemorySnapshot&
  {
    return m_snapshot_;
  }
  [[nodiscard]] auto snapshot_mut() noexcept -> LowMemorySnapshot&
  {
    return m_snapshot_;
  }
  [[nodiscard]] auto codec() const noexcept -> CompressionCodec
  {
    return m_codec_;
  }
  [[nodiscard]] auto has_data() const noexcept -> bool
  {
    return m_snapshot_.has_data();
  }
  [[nodiscard]] auto is_compressed() const noexcept -> bool
  {
    return m_snapshot_.is_compressed();
  }

  // ── Write helpers ───────────────────────────────────────────────────────

  void set_codec(CompressionCodec c) noexcept { m_codec_ = c; }

  /// **S6** — store an integrity checksum in future first compressions
  /// (`sddp_options.memory_checksum`).
  void set_checksum(bool enable) noexcept { m_checksum_ = enable; }
  [[nodiscard]] auto checksum() const noexcept -> bool { return m_checksum_; }

  /// Human-readable cell label ("scene 1 phase 3 ...") prefixed to
  /// decompression errors so a corrupt snapshot names its cell.
  void set_label(std::string label) noexcept { m_label_ = std::move(label); }
  [[nodiscard]] auto label() const noexcept -> const std::string&
  {
    return m_label_;
  }

  /// Attach the cross-cell dedup registry and this cell's key (see
  /// `FlatLpDedupRegistry`).  Used by the next first-compress only.
  void set_dedup(std::shared_ptr<FlatLpDedupRegistry> registry,
                 std::string key) noexcept
  {
    m_dedup_registry_ = std::move(registry);
    m_dedup_key_ = std::move(key);
  }

  /// The cross-cell dedup registry and this cell's key (null / empty
  /// when dedup is off).  Also the scale-interning registry
  /// (`FlatLpDedupRegistry::intern`).
  [[nodiscard]] auto dedup_registry() const noexcept
      -> const std::shared_ptr<FlatLpDedupRegistry>&
  {
    return m_dedup_registry_;
  }
  [[nodiscard]] auto dedup_key() const noexcept -> const std::string&
  {
    return m_dedup_key_;
  }

  /// **S2** — drop the snapshot to its default-constructed state.
  /// Leaves the codec untouched (callers that want a full reset
  /// should also `set_codec(CompressionCodec::zstd)`).
  void clear() noexcept { m_snapshot_ = LowMemorySnapshot {}; }

  /// Replace the snapshot's flat LP wholesale.  Used by `load_flat`
  /// and `freeze_for_cuts` paths in `LinearInterface`.
  void set_flat_lp(FlatLinearProblem flat_lp) noexcept
  {
    m_snapshot_.flat_lp = std::move(flat_lp);
  }

  // ── Compression lifecycle ───────────────────────────────────────────────

  /// **S3** — re-hydrate the flat LP from the compressed buffer.
  /// No-op when the snapshot is not compressed.
  /// @throws MemoryChecksumError / std::runtime_error (prefixed with the
  ///         cell label when one is set) on a corrupt snapshot.
  void decompress_if_compressed()
  {
    try {
      m_snapshot_.decompress();
    } catch (const MemoryChecksumError& e) {
      if (m_label_.empty()) {
        throw;
      }
      throw MemoryChecksumError(
          std::format("LP snapshot of {}: {}", m_label_, e.what()));
    } catch (const std::runtime_error& e) {
      if (m_label_.empty()) {
        throw;
      }
      throw std::runtime_error(
          std::format("LP snapshot of {}: {}", m_label_, e.what()));
    }
  }

  /// **S4** — compress the flat LP buffer using `codec()`.
  /// @returns ``true`` iff this call performed the first compression
  ///          (the snapshot transitioned from uncompressed to
  ///          compressed); ``false`` for repeat calls.  Callers that
  ///          want to log the compression ratio inspect the return
  ///          value to fire only on first-compress.
  [[nodiscard]] auto compress_if_uncompressed() -> bool
  {
    const bool was_first_compress = !m_snapshot_.is_compressed();
    m_snapshot_.compress(
        m_codec_, m_dedup_registry_.get(), m_dedup_key_, m_checksum_);
    return was_first_compress && m_snapshot_.is_compressed();
  }

  // ── Diagnostic ──────────────────────────────────────────────────────────

  /// **S1** debug self-check.  Returns true iff the holder is in the
  /// default-constructed state.
  [[nodiscard]] auto is_empty() const noexcept -> bool
  {
    return !m_snapshot_.has_data() && m_codec_ == CompressionCodec::zstd;
  }

private:
  LowMemorySnapshot m_snapshot_ {};
  CompressionCodec m_codec_ {CompressionCodec::zstd};
  bool m_checksum_ {true};
  std::string m_label_ {};
  std::shared_ptr<FlatLpDedupRegistry> m_dedup_registry_ {};
  std::string m_dedup_key_ {};
};

}  // namespace gtopt
