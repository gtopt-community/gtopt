/**
 * @file      lp_build_parallel.hpp
 * @brief     Fixed-partition parallel loops of the LP build (flatten, Ruiz)
 * @date      2026-12-10
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `LinearProblem::flatten` and `apply_ruiz_scaling` split their loops into
 * a FIXED number of contiguous chunks, each run by exactly one thread, and
 * merge per-chunk results in chunk order.  Every element is computed with
 * the same arithmetic as the serial loop and no floating-point sum is
 * reassociated (the only reductions are max / min / integer counts), so
 * the result is bit-identical to the serial path for any thread count.
 *
 * Plain `std::jthread`s, not the `WorkPool`: these loops run inside a
 * cell-build task of the planning build pool, where a nested submit to
 * that pool could wait on itself; the threads live for one loop only
 * (tens of microseconds to start, against seconds of work: the loops only
 * go parallel above `LpMatrixOptions::lp_build_min_nnz_per_thread`).
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <exception>
#include <thread>
#include <utility>
#include <vector>

namespace gtopt
{

/// `[begin, end)` of chunk @p c when @p n items are split into @p nchunks
/// contiguous chunks (the first `n % nchunks` chunks hold one more item).
[[nodiscard]] constexpr std::pair<std::size_t, std::size_t> chunk_range(
    std::size_t n, std::size_t nchunks, std::size_t c) noexcept
{
  const auto base = n / nchunks;
  const auto extra = n % nchunks;
  const auto begin = (c * base) + std::min(c, extra);
  return {begin, begin + base + (c < extra ? 1 : 0)};
}

/// Run `fn(c)` for every chunk `c` in `[0, nchunks)`, chunk `c` on its own
/// thread (chunk 0 on the calling thread).  @p nchunks <= 1 runs inline.
/// The first exception (by chunk order) is rethrown after every thread
/// has joined.
template<typename Fn>
void parallel_chunks(std::size_t nchunks, Fn&& fn)
{
  if (nchunks <= 1) {
    if (nchunks == 1) {
      fn(std::size_t {0});
    }
    return;
  }
  std::vector<std::exception_ptr> errors(nchunks);
  {
    std::vector<std::jthread> workers;
    workers.reserve(nchunks - 1);
    for (std::size_t c = 1; c < nchunks; ++c) {
      workers.emplace_back(
          [&fn, &errors, c]
          {
            try {
              fn(c);
            } catch (...) {
              errors[c] = std::current_exception();
            }
          });
    }
    try {
      fn(std::size_t {0});
    } catch (...) {
      errors[0] = std::current_exception();
    }
  }  // join
  for (const auto& e : errors) {
    if (e) {
      std::rethrow_exception(e);
    }
  }
}

/// Run `fn(begin, end)` over @p n items split into @p nchunks fixed
/// contiguous chunks (see `chunk_range`), in parallel.
template<typename Fn>
void parallel_ranges(std::size_t n, std::size_t nchunks, Fn&& fn)
{
  nchunks = std::max<std::size_t>(1, std::min(nchunks, n));
  parallel_chunks(nchunks,
                  [&](std::size_t c)
                  {
                    const auto [b, e] = chunk_range(n, nchunks, c);
                    fn(b, e);
                  });
}

/// Threads of one LP-build loop over @p work items: @p threads (<= 0 =
/// 1), reduced so every thread gets at least @p min_per_thread items.
[[nodiscard]] constexpr std::size_t lp_build_chunks(
    int threads, std::size_t work, std::size_t min_per_thread) noexcept
{
  const auto t = static_cast<std::size_t>(std::max(threads, 1));
  const auto by_work =
      std::max<std::size_t>(1, min_per_thread == 0 ? t : work / min_per_thread);
  return std::min(t, by_work);
}

}  // namespace gtopt
