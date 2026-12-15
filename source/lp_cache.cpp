// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      lp_cache.cpp
 * @brief     Parking of the LpCache solution vectors
 *            (`lp_matrix_options.solution_cache_storage`)
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A released SDDP cell keeps its last solution (col_sol, col_cost,
 * row_dual and, when the clamp needs them, col_low / col_upp) for the
 * readers that run while the backend is gone.  Under
 * `solution_cache_storage = compressed | disk` the release points pack the
 * five vectors into one buffer (snapshot codec + XXH3-64, on disk through
 * the run's `SpillStore`) and free them; the first read restores them.
 */

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <format>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <gtopt/lp_cache.hpp>
#include <gtopt/output_plan.hpp>

namespace gtopt
{

struct LpCache::Packed
{
  std::mutex mtx;
  PackedState state {};
  /// The resident vectors equal `state` (a re-park only frees them).
  bool clean {false};
  /// Vectors dropped while parked (applied by the next restore).
  unsigned drop_mask {0};
};

namespace
{

[[nodiscard]] std::atomic<std::size_t>& lp_cache_restores() noexcept
{
  static std::atomic<std::size_t> n {0};
  return n;
}

[[nodiscard]] std::atomic<std::size_t>& lp_cache_parked_raw_reads() noexcept
{
  static std::atomic<std::size_t> n {0};
  return n;
}

[[nodiscard]] std::atomic<std::uint64_t>& lp_cache_key_seq() noexcept
{
  static std::atomic<std::uint64_t> n {0};
  return n;
}

constexpr std::size_t kLpCacheVectors = 5;

}  // namespace

LpCache::LpCache() = default;
LpCache::~LpCache() = default;

LpCache::LpCache(LpCache&& other) noexcept
    : m_storage_(std::move(other.m_storage_))
    , m_packed_(std::move(other.m_packed_))
    , m_parked_(other.m_parked_.load(std::memory_order_acquire))
    , m_parked_sizes_(other.m_parked_sizes_)
    , m_obj_value_(other.m_obj_value_)
    , m_kappa_(other.m_kappa_)
    , m_numrows_(other.m_numrows_)
    , m_numcols_(other.m_numcols_)
    , m_is_optimal_(other.m_is_optimal_)
    , m_backend_solution_fresh_(other.m_backend_solution_fresh_)
    , m_col_sol_(std::move(other.m_col_sol_))
    , m_col_cost_(std::move(other.m_col_cost_))
    , m_row_dual_(std::move(other.m_row_dual_))
    , m_col_low_(std::move(other.m_col_low_))
    , m_col_upp_(std::move(other.m_col_upp_))
{
  other.m_parked_.store(false, std::memory_order_release);
  other.m_parked_sizes_ = {};
}

LpCache& LpCache::operator=(LpCache&& other) noexcept
{
  if (this != &other) {
    m_storage_ = std::move(other.m_storage_);
    m_packed_ = std::move(other.m_packed_);
    m_parked_.store(other.m_parked_.load(std::memory_order_acquire),
                    std::memory_order_release);
    m_parked_sizes_ = other.m_parked_sizes_;
    m_obj_value_ = other.m_obj_value_;
    m_kappa_ = other.m_kappa_;
    m_numrows_ = other.m_numrows_;
    m_numcols_ = other.m_numcols_;
    m_is_optimal_ = other.m_is_optimal_;
    m_backend_solution_fresh_ = other.m_backend_solution_fresh_;
    m_col_sol_ = std::move(other.m_col_sol_);
    m_col_cost_ = std::move(other.m_col_cost_);
    m_row_dual_ = std::move(other.m_row_dual_);
    m_col_low_ = std::move(other.m_col_low_);
    m_col_upp_ = std::move(other.m_col_upp_);
    other.m_parked_.store(false, std::memory_order_release);
    other.m_parked_sizes_ = {};
  }
  return *this;
}

void LpCache::set_storage(SolutionCacheStorage storage)
{
  if (parked()) {
    restore();
  }
  m_storage_ = std::move(storage);
  if (m_packed_) {
    m_packed_->state = {};
    m_packed_->clean = false;
  }
}

auto LpCache::vector_size(std::size_t i) const noexcept -> std::size_t
{
  if (parked()) {
    return m_parked_sizes_.at(i);
  }
  switch (i) {
    case 0:
      return m_col_sol_.size();
    case 1:
      return m_col_cost_.size();
    case 2:
      return m_row_dual_.size();
    case 3:
      return m_col_low_.size();
    default:
      return m_col_upp_.size();
  }
}

void LpCache::park()
{
  if (m_storage_.storage == ResidentStorage::memory || parked()) {
    return;
  }
  const std::array<std::size_t, kLpCacheVectors> sizes {
      m_col_sol_.size(),
      m_col_cost_.size(),
      m_row_dual_.size(),
      m_col_low_.size(),
      m_col_upp_.size(),
  };
  std::size_t total = 0;
  for (const auto n : sizes) {
    total += n;
  }
  if (total == 0) {
    return;  // nothing to pack
  }
  if (!m_packed_) {
    m_packed_ = std::make_unique<Packed>();
  }
  const std::scoped_lock lock(m_packed_->mtx);
  if (!m_packed_->clean || m_packed_->state.empty()) {
    std::vector<char> raw(sizeof(sizes) + (total * sizeof(double)));
    std::memcpy(raw.data(), sizes.data(), sizeof(sizes));
    std::size_t at = sizeof(sizes);
    for (const auto* v :
         {&m_col_sol_, &m_col_cost_, &m_row_dual_, &m_col_low_, &m_col_upp_})
    {
      const auto bytes = v->size() * sizeof(double);
      if (bytes != 0) {
        std::memcpy(raw.data() + at, v->data(), bytes);
      }
      at += bytes;
    }
    // A fresh state first, then drop the old one (its blob is erased).
    auto state = pack_state(
        raw,
        m_storage_.storage,
        resident_storage_codec(m_storage_.codec),
        m_storage_.checksum,
        m_storage_.store,
        std::format(
            "{}-{}",
            m_storage_.key.empty() ? std::string {"lpcache"} : m_storage_.key,
            lp_cache_key_seq().fetch_add(1, std::memory_order_relaxed)));
    m_packed_->state = std::move(state);
  }
  m_parked_sizes_ = sizes;
  m_col_sol_ = decltype(m_col_sol_) {};
  m_col_cost_ = decltype(m_col_cost_) {};
  m_row_dual_ = decltype(m_row_dual_) {};
  m_col_low_ = decltype(m_col_low_) {};
  m_col_upp_ = decltype(m_col_upp_) {};
  m_packed_->clean = true;
  m_packed_->drop_mask = 0;
  m_parked_.store(true, std::memory_order_release);
}

void LpCache::restore() const
{
  assert(m_packed_ != nullptr);
  const std::scoped_lock lock(m_packed_->mtx);
  if (!parked()) {
    return;  // another reader restored it meanwhile
  }
  const auto raw = m_packed_->state.bytes();  // verifies the checksum
  std::array<std::size_t, kLpCacheVectors> sizes {};
  if (raw.size() < sizeof(sizes)) {
    throw std::runtime_error("LpCache: truncated packed solution cache");
  }
  std::memcpy(sizes.data(), raw.data(), sizeof(sizes));
  std::size_t total = 0;
  for (const auto n : sizes) {
    total += n;
  }
  if (raw.size() != sizeof(sizes) + (total * sizeof(double))) {
    throw std::runtime_error("LpCache: packed solution cache size mismatch");
  }
  std::size_t at = sizeof(sizes);
  std::size_t i = 0;
  const auto mask = m_packed_->drop_mask;
  for (auto* v :
       {&m_col_sol_, &m_col_cost_, &m_row_dual_, &m_col_low_, &m_col_upp_})
  {
    const auto n = sizes.at(i);
    const auto bytes = n * sizeof(double);
    if ((mask & (1U << i)) == 0U) {
      v->resize(n);
      if (bytes != 0) {
        std::memcpy(v->data(), raw.data() + at, bytes);
      }
    } else {
      *v = std::vector<double> {};
    }
    at += bytes;
    ++i;
  }
  // Vectors dropped while parked: the packed copy no longer matches.
  m_packed_->clean = (mask == 0U);
  m_packed_->drop_mask = 0;
  lp_cache_restores().fetch_add(1, std::memory_order_relaxed);
  m_parked_.store(false, std::memory_order_release);
}

void LpCache::prepare_write()
{
  if (parked()) {
    restore();
  }
  if (m_packed_) {
    const std::scoped_lock lock(m_packed_->mtx);
    m_packed_->state = {};
    m_packed_->clean = false;
  }
}

void LpCache::discard_packed() noexcept
{
  if (m_packed_) {
    const std::scoped_lock lock(m_packed_->mtx);
    m_packed_->state = {};
    m_packed_->clean = false;
    m_packed_->drop_mask = 0;
  }
  m_parked_sizes_ = {};
  m_parked_.store(false, std::memory_order_release);
}

bool LpCache::drop_parked(unsigned mask) noexcept
{
  if (!parked()) {
    // The live vectors change: a packed copy kept for a cheap re-park
    // would no longer match.
    if (m_packed_) {
      const std::scoped_lock lock(m_packed_->mtx);
      m_packed_->clean = false;
    }
    return false;
  }
  const std::scoped_lock lock(m_packed_->mtx);
  m_packed_->drop_mask |= mask;
  for (std::size_t i = 0; i < kLpCacheVectors; ++i) {
    if ((mask & (1U << i)) != 0U) {
      m_parked_sizes_.at(i) = 0;
    }
  }
  return true;
}

auto LpCache::packed_ram_bytes() const noexcept -> std::size_t
{
  return m_packed_ ? m_packed_->state.ram_bytes : 0;
}

auto LpCache::packed_disk_bytes() const noexcept -> std::size_t
{
  return m_packed_ ? m_packed_->state.disk_bytes : 0;
}

auto LpCache::restore_count() noexcept -> std::size_t
{
  return lp_cache_restores().load(std::memory_order_relaxed);
}

auto LpCache::parked_raw_reads() noexcept -> std::size_t
{
  return lp_cache_parked_raw_reads().load(std::memory_order_relaxed);
}

auto LpCache::test_raw_col_sol_size() const noexcept -> std::size_t
{
  if (parked()) {
    lp_cache_parked_raw_reads().fetch_add(1, std::memory_order_relaxed);
  }
  return m_col_sol_.size();
}

}  // namespace gtopt
