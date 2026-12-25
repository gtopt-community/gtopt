// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      basis_slot.cpp
 * @brief     Per-cell holder of a saved simplex basis, raw or packed
 * @date      2026-12-22
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstdint>
#include <format>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include <gtopt/basis_slot.hpp>
#include <gtopt/output_plan.hpp>

namespace gtopt
{

static_assert(sizeof(BasisStatus) == 1);
static_assert(static_cast<unsigned>(BasisStatus::free) == 3U,
              "BasisStatus must fit in two bits");

namespace
{

constexpr unsigned kBasisSlotStatusMask = 3U;

/// Append the 2-bit codes of @p statuses at status position @p pos.
void basis_slot_put(std::span<const BasisStatus> statuses,
                    std::vector<char>& out,
                    std::size_t pos) noexcept
{
  for (const auto s : statuses) {
    const auto code = static_cast<unsigned>(s) & kBasisSlotStatusMask;
    const auto shift = static_cast<unsigned>(2 * (pos % 4));
    auto& byte = out[pos / 4];
    byte = static_cast<char>(
        static_cast<unsigned>(static_cast<unsigned char>(byte))
        | (code << shift));
    ++pos;
  }
}

void basis_slot_get(std::span<const char> bytes,
                    std::vector<BasisStatus>& statuses,
                    std::size_t pos) noexcept
{
  for (auto& s : statuses) {
    const auto byte =
        static_cast<unsigned>(static_cast<unsigned char>(bytes[pos / 4]));
    const auto shift = static_cast<unsigned>(2 * (pos % 4));
    s = static_cast<BasisStatus>((byte >> shift) & kBasisSlotStatusMask);
    ++pos;
  }
}

}  // namespace

std::vector<char> encode_basis_2bit(const Basis& basis)
{
  const auto ncols = basis.col_status.size();
  std::vector<char> out(basis_2bit_bytes(ncols + basis.row_status.size()),
                        char {0});
  basis_slot_put(basis.col_status, out, 0);
  basis_slot_put(basis.row_status, out, ncols);
  return out;
}

Basis decode_basis_2bit(std::span<const char> bytes,
                        std::size_t ncols,
                        std::size_t nrows)
{
  if (bytes.size() != basis_2bit_bytes(ncols + nrows)) {
    throw std::runtime_error(
        std::format("packed basis: {} bytes for {} cols + {} rows "
                    "(want {})",
                    bytes.size(),
                    ncols,
                    nrows,
                    basis_2bit_bytes(ncols + nrows)));
  }
  Basis basis;
  basis.col_status.resize(ncols);
  basis.row_status.resize(nrows);
  basis_slot_get(bytes, basis.col_status, 0);
  basis_slot_get(bytes, basis.row_status, ncols);
  return basis;
}

void BasisSlot::store(Basis basis,
                      const BasisPackOptions& opts,
                      const BasisSlot* dedup_with)
{
  if (basis.empty()) {
    clear();
    return;
  }
  if (!opts.pack) {
    if (dedup_with != nullptr && dedup_with->m_raw_ != nullptr
        && dedup_with->m_raw_->col_status == basis.col_status
        && dedup_with->m_raw_->row_status == basis.row_status)
    {
      m_raw_ = dedup_with->m_raw_;
    } else {
      m_raw_ = std::make_shared<const Basis>(std::move(basis));
    }
    m_packed_.reset();
    return;
  }
  const auto ncols = basis.col_status.size();
  const auto nrows = basis.row_status.size();
  const auto bits = encode_basis_2bit(basis);
  basis = {};  // free the plain statuses before compressing
  auto packed = std::make_shared<Packed>(Packed {
      .buffer = compress_buffer(
          bits, resident_storage_codec(opts.codec), opts.checksum),
      .ncols = ncols,
      .nrows = nrows,
  });
  packed->buffer.data.shrink_to_fit();
  m_raw_.reset();
  if (dedup_with != nullptr && dedup_with->m_packed_ != nullptr) {
    const auto& other = *dedup_with->m_packed_;
    // Same codec + same input = same bytes; the checksum (when both
    // carry one) guards the comparison further.  A miss only costs the
    // second copy, never correctness.
    if (other.ncols == ncols && other.nrows == nrows
        && other.buffer.codec == packed->buffer.codec
        && other.buffer.original_size == packed->buffer.original_size
        && other.buffer.checksum == packed->buffer.checksum
        && other.buffer.data == packed->buffer.data)
    {
      m_packed_ = dedup_with->m_packed_;
      return;
    }
  }
  m_packed_ = std::move(packed);
}

std::size_t BasisSlot::num_cols() const noexcept
{
  if (m_raw_ != nullptr) {
    return m_raw_->col_status.size();
  }
  return m_packed_ != nullptr ? m_packed_->ncols : 0;
}

std::size_t BasisSlot::num_rows() const noexcept
{
  if (m_raw_ != nullptr) {
    return m_raw_->row_status.size();
  }
  return m_packed_ != nullptr ? m_packed_->nrows : 0;
}

std::shared_ptr<const Basis> BasisSlot::view() const
{
  if (m_raw_ != nullptr) {
    return m_raw_;
  }
  if (m_packed_ == nullptr) {
    return nullptr;
  }
  const auto bits = m_packed_->buffer.decompress_data();
  return std::make_shared<const Basis>(
      decode_basis_2bit(bits, m_packed_->ncols, m_packed_->nrows));
}

std::size_t BasisSlot::resident_bytes() const noexcept
{
  if (m_raw_ != nullptr) {
    const auto bytes =
        m_raw_->col_status.capacity() + m_raw_->row_status.capacity();
    return bytes / static_cast<std::size_t>(std::max(m_raw_.use_count(), 1L));
  }
  if (m_packed_ != nullptr) {
    const auto bytes = m_packed_->buffer.data.capacity() + sizeof(Packed);
    return bytes
        / static_cast<std::size_t>(std::max(m_packed_.use_count(), 1L));
  }
  return 0;
}

}  // namespace gtopt
