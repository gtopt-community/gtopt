/**
 * @file      sddp_backward_trace.hpp
 * @brief     Opt-in determinism trace of the SDDP backward solves
 * @date      2026-12-07
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `GTOPT_SDDP_BACKWARD_TRACE=1` makes every backward solve (each aperture
 * and each target re-solve) log one `BWDTRACE` line with hashes of what
 * went in (seeded basis, row and column bounds in installed order) and
 * what came out (objective bits, resident basis).  Two runs of the same
 * case can then be compared by key to find the first solve that differs
 *. Off by default: nothing is hashed or logged.
 */

#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

#include <gtopt/basis.hpp>

namespace gtopt
{

/// True when `$GTOPT_SDDP_BACKWARD_TRACE` is set to a non-empty value
/// other than `0`.  Read once per process.
[[nodiscard]] inline bool sddp_backward_trace_enabled() noexcept
{
  static const bool enabled = [] noexcept
  {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read-only environment lookup
    const char* env = std::getenv("GTOPT_SDDP_BACKWARD_TRACE");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  return enabled;
}

/// FNV-1a 64-bit offset basis.
inline constexpr std::uint64_t trace_hash_seed = 0xcbf29ce484222325ULL;

/// FNV-1a over one 64-bit word.
[[nodiscard]] constexpr std::uint64_t trace_hash_word(std::uint64_t h,
                                                      std::uint64_t w) noexcept
{
  constexpr std::uint64_t prime = 0x100000001b3ULL;
  for (int i = 0; i < 8; ++i) {
    h ^= (w >> (8 * i)) & 0xffU;
    h *= prime;
  }
  return h;
}

/// Order-sensitive hash of the bit patterns of @p values.
[[nodiscard]] constexpr std::uint64_t trace_hash_doubles(
    std::span<const double> values, std::uint64_t h = trace_hash_seed) noexcept
{
  h = trace_hash_word(h, values.size());
  for (const double v : values) {
    h = trace_hash_word(h, std::bit_cast<std::uint64_t>(v));
  }
  return h;
}

/// Order-sensitive hash of a basis (column statuses, then row statuses).
/// An empty basis hashes to 0 so "no seed" is easy to spot in a trace.
[[nodiscard]] inline std::uint64_t trace_hash_basis(const Basis& basis) noexcept
{
  if (basis.empty()) {
    return 0;
  }
  std::uint64_t h = trace_hash_word(trace_hash_seed, basis.col_status.size());
  for (const auto s : basis.col_status) {
    h = trace_hash_word(h, static_cast<std::uint64_t>(s));
  }
  h = trace_hash_word(h, basis.row_status.size());
  for (const auto s : basis.row_status) {
    h = trace_hash_word(h, static_cast<std::uint64_t>(s));
  }
  return h;
}

}  // namespace gtopt
