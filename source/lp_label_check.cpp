/**
 * @file      lp_label_check.cpp
 * @brief     Deferred (build-end) duplicate LP label detection
 * @date      2026-12-10
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <string_view>
#include <vector>

#include <gtopt/lp_label_check.hpp>

namespace gtopt
{

namespace
{

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<detail::LabelHashHook> g_label_hash_hook {nullptr};

}  // namespace

namespace detail
{

LabelHashHook set_label_hash_hook(LabelHashHook hook) noexcept
{
  return g_label_hash_hook.exchange(hook, std::memory_order_relaxed);
}

LabelHashHook label_hash_hook() noexcept
{
  return g_label_hash_hook.load(std::memory_order_relaxed);
}

void radix_sort_label_hashes(std::span<LabelHashEntry> entries)
{
  constexpr unsigned k_bits = 16;
  constexpr std::size_t k_buckets = std::size_t {1} << k_bits;
  constexpr std::uint64_t k_digit_mask = k_buckets - 1;
  const auto n = entries.size();
  if (n < 2) {
    return;
  }
  if (n <= 64) {
    std::ranges::stable_sort(entries, {}, &LabelHashEntry::key);
    return;
  }

  std::vector<LabelHashEntry> scratch(n);
  std::vector<std::size_t> count(k_buckets);
  std::span<LabelHashEntry> src = entries;
  std::span<LabelHashEntry> dst = scratch;
  for (unsigned shift = 0; shift < 64; shift += k_bits) {
    std::ranges::fill(count, 0);
    for (const auto& e : src) {
      ++count[(e.key >> shift) & k_digit_mask];
    }
    // A digit shared by every key leaves the order unchanged.
    if (count[(src[0].key >> shift) & k_digit_mask] == n) {
      continue;
    }
    std::size_t sum = 0;
    for (auto& c : count) {
      const auto c0 = c;
      c = sum;
      sum += c0;
    }
    for (const auto& e : src) {
      dst[count[(e.key >> shift) & k_digit_mask]++] = e;
    }
    std::swap(src, dst);
  }
  if (src.data() != entries.data()) {
    std::ranges::copy(src, entries.begin());
  }
}

}  // namespace detail

}  // namespace gtopt
