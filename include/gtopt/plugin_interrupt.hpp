// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      plugin_interrupt.hpp
 * @brief     Plugin-side registry of the solves a host stop must interrupt
 *            from outside (internal #1115)
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Most backends poll the host's interrupt word from inside their solve
 * (CPLEX `CPXsetterminate`, HiGHS interrupt callbacks, Gurobi / CLP / CBC
 * callbacks).  MindOpt has no callback inside an LP solve and SCIP checks
 * its interrupt flag only between nodes, so their plugins must be told:
 * the host calls the plugin's optional `gtopt_solver_interrupt_notify`
 * export every time it raises the interrupt word, and the export calls
 * `PluginInterruptTargets::instance().notify_all()`, which stops every
 * solve registered here (`MDOterminate`, `SCIPinterruptSolve`).
 *
 * A backend registers its solver handle for the duration of the solve
 * with a `PluginInterruptGuard`, and only while the host arms the
 * interrupt (`plugin_interrupt_armed()`: a monolithic solve), so SDDP /
 * cascade solves pay nothing.  `stop` runs under the registry lock: once
 * the guard's destructor returns, `stop` is never running and never runs
 * again for that handle, so the handle may be freed right after.
 *
 * Header-only: each plugin DSO has its own registry (the function-local
 * static), like `plugin_interrupt_slot()`.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

#include <gtopt/solver_backend.hpp>

namespace gtopt
{

/// Stops one in-flight solve of a backend: called with the handle given
/// to `PluginInterruptGuard`, from the thread that raised the interrupt.
/// Must be thread-safe for the solver (it runs while the solve runs),
/// return promptly and never throw.
using PluginInterruptStopFn = void (*)(void* handle) noexcept;

class PluginInterruptTargets
{
public:
  [[nodiscard]] static PluginInterruptTargets& instance() noexcept
  {
    static PluginInterruptTargets targets;
    return targets;
  }

  /// Register @p handle; returns the id `remove` takes.
  [[nodiscard]] std::uint64_t add(void* handle, PluginInterruptStopFn stop)
  {
    const std::scoped_lock lock(m_mutex_);
    const auto id = m_next_id_++;
    m_targets_.push_back(Target {
        .id = id,
        .handle = handle,
        .stop = stop,
    });
    return id;
  }

  /// Unregister; when it returns, the target's `stop` is not running and
  /// never runs again.
  void remove(std::uint64_t id) noexcept
  {
    const std::scoped_lock lock(m_mutex_);
    std::erase_if(m_targets_, [id](const Target& t) { return t.id == id; });
  }

  /// Stop every registered solve (the plugin's
  /// `gtopt_solver_interrupt_notify`).
  void notify_all() noexcept
  {
    const std::scoped_lock lock(m_mutex_);
    for (const auto& t : m_targets_) {
      t.stop(t.handle);
    }
  }

  [[nodiscard]] std::size_t size() const
  {
    const std::scoped_lock lock(m_mutex_);
    return m_targets_.size();
  }

private:
  struct Target
  {
    std::uint64_t id {0};
    void* handle {nullptr};
    PluginInterruptStopFn stop {nullptr};
  };

  PluginInterruptTargets() = default;

  mutable std::mutex m_mutex_;
  std::vector<Target> m_targets_;
  std::uint64_t m_next_id_ {1};
};

/// RAII registration of one solve while the host arms the interrupt.
///
/// `stop_requested_at_start()` is true when the host had already raised
/// the interrupt word when the solve registered: no later notify reaches
/// it, so the backend either skips the solve or stops it itself (a solver
/// may reset a terminate request at the start of its solve).
class PluginInterruptGuard
{
public:
  PluginInterruptGuard(void* handle, PluginInterruptStopFn stop)
  {
    if (!plugin_interrupt_armed()) {
      return;
    }
    m_id_ = PluginInterruptTargets::instance().add(handle, stop);
    m_stop_requested_at_start_ = plugin_interrupt_requested();
  }
  ~PluginInterruptGuard()
  {
    if (m_id_ != 0) {
      PluginInterruptTargets::instance().remove(m_id_);
    }
  }
  PluginInterruptGuard(const PluginInterruptGuard&) = delete;
  PluginInterruptGuard& operator=(const PluginInterruptGuard&) = delete;
  PluginInterruptGuard(PluginInterruptGuard&&) = delete;
  PluginInterruptGuard& operator=(PluginInterruptGuard&&) = delete;

  /// Whether the solve is registered (the host armed the interrupt).
  [[nodiscard]] bool registered() const noexcept { return m_id_ != 0; }
  [[nodiscard]] bool stop_requested_at_start() const noexcept
  {
    return m_stop_requested_at_start_;
  }

private:
  std::uint64_t m_id_ {0};
  bool m_stop_requested_at_start_ {false};
};

}  // namespace gtopt
