// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      basis_slot.hpp
 * @brief     Per-cell holder of a saved simplex basis, raw or packed
 * @date      2026-12-22
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * SDDP keeps up to three warm-start bases per (scene, phase) cell
 * (`PhaseStateInfo::aperture_warm_basis`, `forward_basis`,
 * `backward_basis`): one byte per column and row each, ~175 KB per cell
 * on CEN, 1.4 GB on a 23-year run.  `BasisSlot` holds one of them either
 * as the plain `Basis` (`memory`, the previous behaviour) or packed
 * (`basis_storage = compressed`, the default under `low_memory =
 * compress`): two bits per status (`BasisStatus` has four values), then
 * the low_memory snapshot codec (`memory_codec`) with its XXH3-64
 * checksum (`memory_checksum`).  The unpacked basis is the stored one bit
 * for bit, so warm starts are unchanged.
 *
 * The payload is shared (`std::shared_ptr<const ...>`): `store` with a
 * `dedup_with` slot holding the same basis shares that slot's payload
 * instead of keeping a second copy (the first-aperture basis is often the
 * forward basis itself).  Replacing one slot never touches the other.
 */

#pragma once

#include <cstddef>
#include <memory>
#include <span>
#include <vector>

#include <gtopt/basis.hpp>
#include <gtopt/memory_compress.hpp>

namespace gtopt
{

/// How `BasisSlot::store` keeps a basis.
struct BasisPackOptions
{
  /// Pack it (2-bit statuses + `codec` + checksum); false = plain `Basis`.
  bool pack {false};
  /// Snapshot codec (`memory_codec`; `uncompressed` / `auto_select` are
  /// resolved by `resident_storage_codec`).
  CompressionCodec codec {CompressionCodec::zstd};
  /// XXH3-64 of the 2-bit stream, verified on every unpack.
  bool checksum {true};
};

/// Bytes of the 2-bit encoding of @p n statuses (four per byte).
[[nodiscard]] constexpr std::size_t basis_2bit_bytes(std::size_t n) noexcept
{
  return (n + 3) / 4;
}

/// 2-bit encoding of a basis: the column statuses, then the row statuses,
/// four per byte, lowest bits first.  The dimensions are not stored.
[[nodiscard]] std::vector<char> encode_basis_2bit(const Basis& basis);

/// Inverse of `encode_basis_2bit`.
/// @throws std::runtime_error when @p bytes is not
///         `basis_2bit_bytes(ncols + nrows)` long.
[[nodiscard]] Basis decode_basis_2bit(std::span<const char> bytes,
                                      std::size_t ncols,
                                      std::size_t nrows);

/// One saved basis of an SDDP cell (see the file comment).
class BasisSlot
{
public:
  /// Packed form: the compressed 2-bit stream and the dimensions.
  struct Packed
  {
    CompressedBuffer buffer {};
    std::size_t ncols {0};
    std::size_t nrows {0};
  };

  /// Keep @p basis as @p opts says (an empty basis clears the slot).
  /// With @p dedup_with holding the same basis (same storage form, equal
  /// statuses / packed bytes), share its payload instead of a copy.
  void store(Basis basis,
             const BasisPackOptions& opts,
             const BasisSlot* dedup_with = nullptr);

  /// Forget the basis (the cold-start sentinel).
  void clear() noexcept
  {
    m_raw_.reset();
    m_packed_.reset();
  }

  [[nodiscard]] bool empty() const noexcept
  {
    return m_raw_ == nullptr && m_packed_ == nullptr;
  }
  [[nodiscard]] bool packed() const noexcept { return m_packed_ != nullptr; }
  [[nodiscard]] std::size_t num_cols() const noexcept;
  [[nodiscard]] std::size_t num_rows() const noexcept;

  /// The basis: the resident one (no copy) or freshly unpacked; nullptr
  /// when empty.  Thread-safe for concurrent readers.
  /// @throws MemoryChecksumError when the packed bytes are corrupt.
  [[nodiscard]] std::shared_ptr<const Basis> view() const;

  /// True when both slots hold the same payload object (dedup).
  [[nodiscard]] bool shares_payload_with(const BasisSlot& other) const noexcept
  {
    return (m_raw_ != nullptr && m_raw_ == other.m_raw_)
        || (m_packed_ != nullptr && m_packed_ == other.m_packed_);
  }

  /// Bytes this slot keeps resident; a payload shared by k slots counts
  /// 1/k in each, so the sum over all slots is the real footprint.
  [[nodiscard]] std::size_t resident_bytes() const noexcept;

  /// Bytes the same basis takes as a plain `Basis` (the `memory` form).
  [[nodiscard]] std::size_t raw_bytes() const noexcept
  {
    return num_cols() + num_rows();
  }

private:
  std::shared_ptr<const Basis> m_raw_ {};
  std::shared_ptr<const Packed> m_packed_ {};
};

}  // namespace gtopt
