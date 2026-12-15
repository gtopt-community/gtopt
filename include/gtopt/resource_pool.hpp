/**
 * @file      resource_pool.hpp
 * @brief     Adaptive pool of expensive, reusable environments (solver
 *            environments, stability simulators): never blocks
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The policy (owner, 2026-12-04): environments are memory-expensive, so
 * they are reused only up to a **keep-warm target** (the physical core
 * count by default), never capped:
 *
 * - `acquire()` hands out an idle environment when there is one, else it
 *   creates a new one AT ONCE.  A thread never waits for a slot: with
 *   more threads than cores, extras are made on demand.
 * - On return the environment is kept idle while fewer than the target
 *   are idle and there is no memory pressure; otherwise it is destroyed
 *   (an extra, or memory is short), so the pool shrinks back by itself.
 * - The factory runs outside the lock; an exception from it propagates
 *   to the caller of `acquire()` and leaves the pool unchanged.  A lease
 *   released by an exception (stack unwinding) or marked `discard()` is
 *   destroyed, never handed out again (its state is unknown).
 * - Environments are destroyed outside the lock.
 *
 * Determinism is the environment's job: whatever a previous task left in
 * it, the user resets what the next result depends on (gtopt's solver
 * path reloads the LP and the saved basis; StabilityEnv::initialize()).
 *
 * Leases may outlive the pool object: the shared state lives until the
 * last lease is returned, and an environment returned after the pool is
 * gone is destroyed.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

#include <gtopt/hardware_info.hpp>

namespace gtopt
{

/// Knobs of a `ResourcePool`.
struct ResourcePoolOptions
{
  /// Idle environments kept warm; 0 = `physical_concurrency()`.
  std::size_t keep_warm {0};
  /// Asked on every return: true = memory is short, destroy instead of
  /// keeping (e.g. wired to the work pool's memory clamp).  Empty = never.
  std::function<bool()> memory_pressure {};
};

/// Counters of a `ResourcePool` (a snapshot).
struct ResourcePoolStats
{
  std::uint64_t created {0};  ///< factory calls that succeeded
  std::uint64_t reused {0};  ///< acquires served from the idle set
  std::uint64_t extra_created {0};  ///< creations beyond the keep-warm target
  std::uint64_t closed_extra {0};  ///< destroyed on return: target reached
  std::uint64_t closed_pressure {0};  ///< destroyed on return: memory short
  std::uint64_t discarded {0};  ///< destroyed: exception or discard()
  std::uint64_t factory_failures {0};  ///< factory threw
  std::size_t in_use {0};
  std::size_t idle {0};
  std::size_t peak_in_use {0};
  std::size_t keep_warm {0};
};

template<typename Env>
class ResourcePool
{
  struct State
  {
    std::function<std::unique_ptr<Env>()> factory;
    ResourcePoolOptions options;
    std::size_t keep_warm {1};
    mutable std::mutex mutex;
    std::vector<std::unique_ptr<Env>> idle;
    ResourcePoolStats stats;
    bool closed {false};

    /// Take an environment back; destroyed outside the lock when not kept.
    void give_back(std::unique_ptr<Env> env, bool discard)
    {
      const bool pressure =
          !discard && options.memory_pressure && options.memory_pressure();
      {
        const std::scoped_lock lock(mutex);
        --stats.in_use;
        if (discard) {
          ++stats.discarded;
        } else if (closed || idle.size() >= keep_warm) {
          ++stats.closed_extra;
        } else if (pressure) {
          ++stats.closed_pressure;
        } else {
          idle.push_back(std::move(env));
          stats.idle = idle.size();
          return;
        }
      }
      env.reset();  // outside the lock
    }
  };

public:
  using Factory = std::function<std::unique_ptr<Env>()>;

  /// A borrowed environment; returned to the pool on destruction.
  class Lease
  {
  public:
    Lease() = default;
    Lease(Lease&& o) noexcept
        : m_state_(std::move(o.m_state_))
        , m_env_(std::move(o.m_env_))
        , m_discard_(o.m_discard_)
        , m_exceptions_(o.m_exceptions_)
    {
    }
    Lease& operator=(Lease&& o) noexcept
    {
      if (this != &o) {
        release();
        m_state_ = std::move(o.m_state_);
        m_env_ = std::move(o.m_env_);
        m_discard_ = o.m_discard_;
        m_exceptions_ = o.m_exceptions_;
      }
      return *this;
    }
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    ~Lease() { release(); }

    [[nodiscard]] Env& operator*() const noexcept { return *m_env_; }
    [[nodiscard]] Env* operator->() const noexcept { return m_env_.get(); }
    [[nodiscard]] Env* get() const noexcept { return m_env_.get(); }
    [[nodiscard]] explicit operator bool() const noexcept
    {
      return m_env_ != nullptr;
    }

    /// Destroy the environment on return instead of keeping it (its
    /// state is not trusted any more).
    void discard() noexcept { m_discard_ = true; }

    /// Return it now (idempotent).
    void release() noexcept
    {
      if (m_env_ == nullptr) {
        return;
      }
      const bool unwinding = std::uncaught_exceptions() > m_exceptions_;
      if (m_state_ != nullptr) {
        m_state_->give_back(std::move(m_env_), m_discard_ || unwinding);
      }
      m_env_.reset();
      m_state_.reset();
    }

  private:
    friend class ResourcePool;
    Lease(std::shared_ptr<State> state, std::unique_ptr<Env> env)
        : m_state_(std::move(state))
        , m_env_(std::move(env))
        , m_exceptions_(std::uncaught_exceptions())
    {
    }

    std::shared_ptr<State> m_state_ {};
    std::unique_ptr<Env> m_env_ {};
    bool m_discard_ {false};
    int m_exceptions_ {0};
  };

  explicit ResourcePool(Factory factory, ResourcePoolOptions options = {})
      : m_state_(std::make_shared<State>())
  {
    m_state_->factory = std::move(factory);
    m_state_->keep_warm = options.keep_warm != 0
        ? options.keep_warm
        : std::max<std::size_t>(1, physical_concurrency());
    m_state_->options = std::move(options);
    m_state_->stats.keep_warm = m_state_->keep_warm;
  }

  ResourcePool(const ResourcePool&) = delete;
  ResourcePool& operator=(const ResourcePool&) = delete;
  ResourcePool(ResourcePool&&) noexcept = default;
  ResourcePool& operator=(ResourcePool&&) noexcept = default;

  /// Idle environments are destroyed; leases still out are destroyed
  /// when returned.
  ~ResourcePool()
  {
    if (m_state_ == nullptr) {
      return;
    }
    std::vector<std::unique_ptr<Env>> drop;
    {
      const std::scoped_lock lock(m_state_->mutex);
      m_state_->closed = true;
      drop.swap(m_state_->idle);
      m_state_->stats.idle = 0;
    }
  }

  /// An environment: idle if any, else a new one, never a wait.  Throws
  /// what the factory throws (the pool is then unchanged).
  [[nodiscard]] Lease acquire()
  {
    {
      const std::scoped_lock lock(m_state_->mutex);
      auto& s = m_state_->stats;
      if (!m_state_->idle.empty()) {
        auto env = std::move(m_state_->idle.back());
        m_state_->idle.pop_back();
        ++s.reused;
        note_out(s);
        return Lease {m_state_, std::move(env)};
      }
    }
    std::unique_ptr<Env> env;
    try {
      env = m_state_->factory();
    } catch (...) {
      const std::scoped_lock lock(m_state_->mutex);
      ++m_state_->stats.factory_failures;
      throw;
    }
    if (env == nullptr) {
      const std::scoped_lock lock(m_state_->mutex);
      ++m_state_->stats.factory_failures;
      throw std::runtime_error("ResourcePool: the factory returned null");
    }
    const std::scoped_lock lock(m_state_->mutex);
    auto& s = m_state_->stats;
    ++s.created;
    if (s.in_use >= m_state_->keep_warm) {
      ++s.extra_created;
    }
    note_out(s);
    return Lease {m_state_, std::move(env)};
  }

  /// `f(env)` with a leased environment; an exception from @p f discards
  /// the environment and propagates.
  template<typename F>
  decltype(auto) with(F&& f)
  {
    auto lease = acquire();
    return std::invoke(std::forward<F>(f), *lease);
  }

  /// Destroy idle environments beyond @p keep (e.g. 0 after a phase).
  void trim(std::size_t keep = 0)
  {
    std::vector<std::unique_ptr<Env>> drop;
    {
      const std::scoped_lock lock(m_state_->mutex);
      auto& idle = m_state_->idle;
      while (idle.size() > keep) {
        drop.push_back(std::move(idle.back()));
        idle.pop_back();
      }
      m_state_->stats.idle = idle.size();
    }
  }

  [[nodiscard]] ResourcePoolStats stats() const
  {
    const std::scoped_lock lock(m_state_->mutex);
    return m_state_->stats;
  }

  [[nodiscard]] std::size_t keep_warm() const noexcept
  {
    return m_state_->keep_warm;
  }

private:
  /// Count one more lease out (called under the lock).
  void note_out(ResourcePoolStats& s) const noexcept
  {
    ++s.in_use;
    s.peak_in_use = std::max(s.peak_in_use, s.in_use);
    s.idle = m_state_->idle.size();
  }

  std::shared_ptr<State> m_state_;
};

}  // namespace gtopt
