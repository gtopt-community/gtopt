/**
 * @file      materialized_cell_gauge.hpp
 * @brief     Process-wide gauge of low-memory cells materialised from
 *            their snapshot (test hook / diagnostic)
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A low-memory (`compress`) cell is *materialised* between a
 * `LinearInterface::reconstruct_backend()` (snapshot decompressed and
 * loaded into a fresh solver backend) and the next `release_backend()`.
 * `MaterializedCellGauge` counts those cells process-wide and keeps the
 * peak, so a test can assert that a pass streams its cells — e.g. that
 * the SDDP alpha / state-link setup never holds more cells than it has
 * concurrent tasks, instead of every (scene, phase) cell at once.
 *
 * Each `LinearInterface` owns one `MaterializedCellToken`; the token
 * counts at most once and is released on `release_backend()`, on
 * destruction and on move-assignment over it, so the gauge never
 * drifts.  Cost: two relaxed atomic RMWs per reconstruct / release.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <utility>

namespace gtopt
{

/// Process-wide count (and peak) of materialised low-memory cells.
class MaterializedCellGauge
{
public:
  /// Cells materialised right now.
  [[nodiscard]] static std::size_t current() noexcept
  {
    return s_current_.load(std::memory_order_relaxed);
  }

  /// Highest `current()` since the last `reset_peak()`.
  [[nodiscard]] static std::size_t peak() noexcept
  {
    return s_peak_.load(std::memory_order_relaxed);
  }

  /// Restart the peak at the current count.
  static void reset_peak() noexcept
  {
    s_peak_.store(current(), std::memory_order_relaxed);
  }

  static void add() noexcept
  {
    const auto now = s_current_.fetch_add(1, std::memory_order_relaxed) + 1;
    auto seen = s_peak_.load(std::memory_order_relaxed);
    while (
        now > seen
        && !s_peak_.compare_exchange_weak(seen, now, std::memory_order_relaxed))
    {}
  }

  static void sub() noexcept
  {
    s_current_.fetch_sub(1, std::memory_order_relaxed);
  }

private:
  inline static std::atomic<std::size_t> s_current_ {0};
  inline static std::atomic<std::size_t> s_peak_ {0};
};

/// One cell's membership in `MaterializedCellGauge` (move-only).
class MaterializedCellToken
{
public:
  MaterializedCellToken() = default;
  MaterializedCellToken(const MaterializedCellToken&) = delete;
  MaterializedCellToken& operator=(const MaterializedCellToken&) = delete;

  MaterializedCellToken(MaterializedCellToken&& other) noexcept
      : m_held_(std::exchange(other.m_held_, false))
  {
  }

  MaterializedCellToken& operator=(MaterializedCellToken&& other) noexcept
  {
    if (this != &other) {
      release();
      m_held_ = std::exchange(other.m_held_, false);
    }
    return *this;
  }

  ~MaterializedCellToken() { release(); }

  /// Count this cell (idempotent).
  void acquire() noexcept
  {
    if (!m_held_) {
      m_held_ = true;
      MaterializedCellGauge::add();
    }
  }

  /// Stop counting this cell (idempotent).
  void release() noexcept
  {
    if (m_held_) {
      m_held_ = false;
      MaterializedCellGauge::sub();
    }
  }

  [[nodiscard]] bool held() const noexcept { return m_held_; }

private:
  bool m_held_ {false};
};

}  // namespace gtopt
