// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      parallel_chunks.hpp
 * @brief     Split an index range into contiguous chunks run on jthreads
 *
 * `run_chunked(n, nthreads, fn)` calls `fn(lo, hi)` for contiguous chunks
 * covering `[0, n)`, one `std::jthread` per chunk (serially on the calling
 * thread when one thread suffices).  An exception thrown inside a chunk is
 * captured instead of escaping the thread function (which would call
 * `std::terminate` and kill the run): every thread is joined, then the
 * first captured exception is rethrown on the calling thread.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <exception>
#include <thread>
#include <vector>

namespace gtopt
{

template<typename F>
void run_chunked(std::size_t n, std::size_t nthreads, F&& fn)
{
  if (n == 0) {
    return;
  }
  if (nthreads <= 1) {
    fn(std::size_t {0}, n);
    return;
  }
  const auto chunk = (n + nthreads - 1) / nthreads;
  const auto nchunks = (n + chunk - 1) / chunk;
  std::vector<std::exception_ptr> errors(nchunks);
  {
    std::vector<std::jthread> pool;
    pool.reserve(nchunks);
    for (std::size_t c = 0; c < nchunks; ++c) {
      const auto lo = c * chunk;
      const auto hi = std::min(lo + chunk, n);
      pool.emplace_back(
          [&fn, &errors, c, lo, hi]
          {
            try {
              fn(lo, hi);
            } catch (...) {
              errors[c] = std::current_exception();
            }
          });
    }
  }  // joins every thread
  for (const auto& e : errors) {
    if (e) {
      std::rethrow_exception(e);
    }
  }
}

}  // namespace gtopt
