// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_resource_pool.cpp
 * @brief     ResourcePool<Env> invariants: never blocks, keep-warm reuse,
 *            extras closed on return, exception safety, stats
 *
 * TSan filter: gtoptTests -tc="ResourcePool*"
 */

#include <algorithm>
#include <atomic>
#include <barrier>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/resource_pool.hpp>

using namespace gtopt;

namespace
{

/// An environment that counts the live instances.
struct CountedEnv
{
  explicit CountedEnv(std::atomic<int>& live, int id)
      : live_(live)
      , id_(id)
  {
    ++live_;
  }
  CountedEnv(const CountedEnv&) = delete;
  CountedEnv& operator=(const CountedEnv&) = delete;
  CountedEnv(CountedEnv&&) = delete;
  CountedEnv& operator=(CountedEnv&&) = delete;
  ~CountedEnv() { --live_; }

  std::atomic<int>& live_;
  int id_;
  int uses {0};
};

struct Fixture
{
  std::atomic<int> live {0};
  std::atomic<int> next_id {0};

  [[nodiscard]] ResourcePool<CountedEnv>::Factory factory()
  {
    return [this] { return std::make_unique<CountedEnv>(live, next_id++); };
  }
};

}  // namespace

TEST_CASE("ResourcePool reuses up to the keep-warm target")  // NOLINT
{
  Fixture fx;
  ResourcePool<CountedEnv> pool {fx.factory(), {.keep_warm = 2}};
  CHECK(pool.keep_warm() == 2);

  int first_id = -1;
  {
    auto a = pool.acquire();
    first_id = a->id_;
    ++a->uses;
  }
  {
    auto b = pool.acquire();  // the same environment comes back
    CHECK(b->id_ == first_id);
    CHECK(b->uses == 1);
  }
  const auto s = pool.stats();
  CHECK(s.created == 1);
  CHECK(s.reused == 1);
  CHECK(s.in_use == 0);
  CHECK(s.idle == 1);
  CHECK(fx.live.load() == 1);
}

TEST_CASE("ResourcePool closes extras on return")  // NOLINT
{
  Fixture fx;
  ResourcePool<CountedEnv> pool {fx.factory(), {.keep_warm = 2}};
  {
    std::vector<ResourcePool<CountedEnv>::Lease> leases;
    leases.reserve(5);
    for (int i = 0; i < 5; ++i) {
      leases.push_back(pool.acquire());  // never waits
    }
    CHECK(fx.live.load() == 5);
    const auto s = pool.stats();
    CHECK(s.in_use == 5);
    CHECK(s.peak_in_use == 5);
    CHECK(s.extra_created == 3);
  }
  // back to the target: 2 kept, 3 extras destroyed
  const auto s = pool.stats();
  CHECK(s.idle == 2);
  CHECK(s.closed_extra == 3);
  CHECK(s.in_use == 0);
  CHECK(fx.live.load() == 2);
}

TEST_CASE("ResourcePool never blocks under N+k concurrent acquires")  // NOLINT
{
  Fixture fx;
  constexpr std::size_t keep = 2;
  constexpr int threads = 8;
  ResourcePool<CountedEnv> pool {fx.factory(), {.keep_warm = keep}};
  // Every thread holds its lease until ALL threads hold one: with a
  // blocking cap of `keep` this would deadlock (the barrier never opens).
  std::barrier all_holding {threads};
  std::atomic<int> distinct_errors {0};
  {
    std::vector<std::jthread> pool_threads;
    pool_threads.reserve(threads);
    for (int t = 0; t < threads; ++t) {
      pool_threads.emplace_back(
          [&]
          {
            for (int round = 0; round < 20; ++round) {
              auto lease = pool.acquire();
              if (lease->uses != 0) {
                ++distinct_errors;  // two holders of one env
              }
              ++lease->uses;
              if (round == 0) {
                all_holding.arrive_and_wait();
              }
              --lease->uses;
            }
          });
    }
  }
  CHECK(distinct_errors.load() == 0);
  const auto s = pool.stats();
  CHECK(s.in_use == 0);
  CHECK(s.peak_in_use >= static_cast<std::size_t>(threads));
  CHECK(s.idle <= keep);
  CHECK(fx.live.load() == static_cast<int>(s.idle));
  CHECK(s.created + s.reused == static_cast<std::uint64_t>(threads) * 20);
}

TEST_CASE("ResourcePool exception safety")  // NOLINT
{
  Fixture fx;

  SUBCASE("a throwing factory propagates and leaves the pool unchanged")
  {
    bool fail = true;
    ResourcePool<CountedEnv> pool {[&] -> std::unique_ptr<CountedEnv>
                                   {
                                     if (fail) {
                                       throw std::runtime_error("no license");
                                     }
                                     return std::make_unique<CountedEnv>(
                                         fx.live, 0);
                                   },
                                   {.keep_warm = 1}};
    CHECK_THROWS_WITH_AS(
        (void)pool.acquire(), "no license", std::runtime_error);
    auto s = pool.stats();
    CHECK(s.factory_failures == 1);
    CHECK(s.in_use == 0);
    CHECK(s.created == 0);
    fail = false;
    CHECK(pool.acquire().get() != nullptr);
    s = pool.stats();
    CHECK(s.created == 1);
    CHECK(s.idle == 1);
  }

  SUBCASE("a null factory result is an error")
  {
    ResourcePool<CountedEnv> pool {
        [] { return std::unique_ptr<CountedEnv> {}; }, {.keep_warm = 1}};
    CHECK_THROWS_AS((void)pool.acquire(), std::runtime_error);
    CHECK(pool.stats().factory_failures == 1);
  }

  SUBCASE("a task that throws discards its environment")
  {
    ResourcePool<CountedEnv> pool {fx.factory(), {.keep_warm = 2}};
    CHECK_THROWS_WITH_AS(pool.with(
                             [](CountedEnv& env) -> int
                             {
                               ++env.uses;
                               throw std::logic_error("task failed");
                             }),
                         "task failed",
                         std::logic_error);
    auto s = pool.stats();
    CHECK(s.discarded == 1);
    CHECK(s.idle == 0);
    CHECK(s.in_use == 0);
    CHECK(fx.live.load() == 0);
    // the next task gets a fresh environment
    CHECK(pool.with([](CountedEnv& env) { return env.uses; }) == 0);
  }

  SUBCASE("discard() drops a healthy-looking environment")
  {
    ResourcePool<CountedEnv> pool {fx.factory(), {.keep_warm = 2}};
    {
      auto lease = pool.acquire();
      lease.discard();
    }
    CHECK(pool.stats().discarded == 1);
    CHECK(fx.live.load() == 0);
  }
}

TEST_CASE("ResourcePool memory pressure, trim, lifetime")  // NOLINT
{
  Fixture fx;

  SUBCASE("memory pressure closes on return")
  {
    std::atomic<bool> pressure {true};
    ResourcePool<CountedEnv> pool {
        fx.factory(),
        {.keep_warm = 4, .memory_pressure = [&] { return pressure.load(); }}};
    {
      auto a = pool.acquire();
    }
    auto s = pool.stats();
    CHECK(s.closed_pressure == 1);
    CHECK(s.idle == 0);
    pressure = false;
    {
      auto a = pool.acquire();
    }
    CHECK(pool.stats().idle == 1);
  }

  SUBCASE("trim")
  {
    ResourcePool<CountedEnv> pool {fx.factory(), {.keep_warm = 3}};
    {
      auto a = pool.acquire();
      auto b = pool.acquire();
      auto c = pool.acquire();
    }
    CHECK(pool.stats().idle == 3);
    pool.trim(1);
    CHECK(pool.stats().idle == 1);
    CHECK(fx.live.load() == 1);
  }

  SUBCASE("a lease may outlive the pool")
  {
    ResourcePool<CountedEnv>::Lease survivor;
    {
      ResourcePool<CountedEnv> pool {fx.factory(), {.keep_warm = 2}};
      {
        auto idle = pool.acquire();
      }
      survivor = pool.acquire();
      CHECK(fx.live.load() == 1);
    }
    CHECK(survivor);
    CHECK(fx.live.load() == 1);
    survivor.release();
    CHECK_FALSE(survivor);
    CHECK(fx.live.load() == 0);
    survivor.release();  // idempotent
  }

  SUBCASE("default keep-warm is the physical core count")
  {
    const ResourcePool<CountedEnv> pool {fx.factory()};
    CHECK(pool.keep_warm() == std::max<std::size_t>(1, physical_concurrency()));
  }

  SUBCASE("move a lease")
  {
    ResourcePool<CountedEnv> pool {fx.factory(), {.keep_warm = 1}};
    auto a = pool.acquire();
    auto b = std::move(a);
    CHECK_FALSE(a);  // NOLINT(bugprone-use-after-move)
    CHECK(b);
    b = pool.acquire();  // the first goes back to the pool
    CHECK(pool.stats().in_use == 1);
  }
}
