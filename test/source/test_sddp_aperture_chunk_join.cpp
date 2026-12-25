// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_chunk_join.cpp
 * @brief     Every aperture chunk task finishes before a chunk failure
 *            propagates (FutureJoinGuard)
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `solve_apertures_for_phase` submits one task per aperture chunk; the
 * tasks capture the function's locals by reference and the results are
 * collected with a bare `fut.get()` loop.  When one chunk threw, the
 * rethrow unwound the function while the sibling chunks were still
 * running on the pool (pool futures do not block in their destructor):
 * a use-after-scope.  `FutureJoinGuard` now waits for every chunk on
 * scope exit.  The tests reproduce the shape: a failing chunk is
 * collected first while a slow sibling still writes into the scope.
 */

#include <atomic>
#include <chrono>
#include <exception>
#include <future>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/work_pool.hpp>

using namespace gtopt;

namespace
{

constexpr auto kSiblingDelay = std::chrono::milliseconds {150};

}  // namespace

TEST_CASE(  // NOLINT
    "FutureJoinGuard - a failing chunk propagates only after every sibling "
    "chunk finished")
{
  std::atomic<bool> sibling_finished {false};
  std::atomic<bool> sibling_saw_live_scope {false};
  std::vector<std::jthread> workers;
  bool caught = false;

  try {
    // The "function scope" of the fan-out: a local the tasks read.
    const int scope_local = 42;
    std::vector<std::future<int>> futures;
    const FutureJoinGuard join_on_exit {futures};

    std::promise<int> failing;
    std::promise<int> slow;
    futures.push_back(failing.get_future());
    futures.push_back(slow.get_future());

    workers.emplace_back(
        [p = std::move(failing)] mutable
        {
          p.set_exception(
              std::make_exception_ptr(std::runtime_error {"chunk failed"}));
        });
    workers.emplace_back(
        [p = std::move(slow),
         &scope_local,
         &sibling_finished,
         &sibling_saw_live_scope] mutable
        {
          std::this_thread::sleep_for(kSiblingDelay);
          sibling_saw_live_scope.store(scope_local == 42);
          sibling_finished.store(true);
          p.set_value(scope_local);
        });

    // Collection loop as in solve_apertures_for_phase: the first get()
    // rethrows the chunk failure.
    for (auto& fut : futures) {
      std::ignore = fut.get();
    }
    FAIL("the failing chunk did not propagate");
  } catch (const std::runtime_error& e) {
    caught = true;
    CHECK(std::string_view {e.what()} == "chunk failed");
    // The guard joined the slow sibling before the scope unwound.
    CHECK(sibling_finished.load());
  }
  CHECK(caught);
  CHECK(sibling_saw_live_scope.load());
}

TEST_CASE(  // NOLINT
    "FutureJoinGuard - a throwing submission still joins the chunks already "
    "submitted")
{
  std::atomic<bool> first_finished {false};
  std::vector<std::jthread> workers;
  bool caught = false;

  try {
    std::vector<std::future<int>> futures;
    const FutureJoinGuard join_on_exit {futures};

    std::promise<int> first;
    futures.push_back(first.get_future());
    workers.emplace_back(
        [p = std::move(first), &first_finished] mutable
        {
          std::this_thread::sleep_for(kSiblingDelay);
          first_finished.store(true);
          p.set_value(1);
        });

    // The second submission fails before returning a future.
    throw std::runtime_error {"submit failed"};
  } catch (const std::runtime_error&) {
    caught = true;
    CHECK(first_finished.load());
  }
  CHECK(caught);
}

TEST_CASE(  // NOLINT
    "FutureJoinGuard - skips invalid futures and leaves consumed ones alone")
{
  std::vector<std::future<int>> futures;
  {
    const FutureJoinGuard join_on_exit {futures};
    futures.emplace_back();  // default-constructed: invalid
    std::promise<int> ready;
    ready.set_value(7);
    futures.push_back(ready.get_future());
    CHECK(futures.back().get() == 7);  // consumed: invalid again
  }
  CHECK_FALSE(futures.front().valid());
  CHECK_FALSE(futures.back().valid());
}
