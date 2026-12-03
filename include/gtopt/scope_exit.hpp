// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      scope_exit.hpp
 * @brief     Run a cleanup callable on every exit from a scope
 *
 * `ScopeExit` runs its callable when it is destroyed: on a normal return,
 * an early return and while an exception unwinds.  Code that edits a live
 * LP temporarily (bounds, objective, integrality) uses it so the edit is
 * undone on every path, not only on the paths that reach a hand-written
 * restore.  `release()` cancels the call.  The callable must not throw:
 * an exception escaping it is swallowed (a destructor runs during
 * unwinding, where a second exception would call `std::terminate`).
 */

#pragma once

#include <type_traits>
#include <utility>

namespace gtopt
{

template<typename F>
  requires std::is_invocable_v<F&>
class [[nodiscard]] ScopeExit
{
public:
  explicit ScopeExit(F fn) noexcept(std::is_nothrow_move_constructible_v<F>)
      : m_fn_(std::move(fn))
  {
  }

  ScopeExit(const ScopeExit&) = delete;
  ScopeExit(ScopeExit&&) = delete;
  ScopeExit& operator=(const ScopeExit&) = delete;
  ScopeExit& operator=(ScopeExit&&) = delete;

  ~ScopeExit() noexcept
  {
    if (m_active_) {
      try {
        m_fn_();
      } catch (...) {  // NOLINT(bugprone-empty-catch)
        // cleanup is best effort; never throw from a destructor
      }
    }
  }

  /// Do not run the callable on exit.
  void release() noexcept { m_active_ = false; }

private:
  F m_fn_;
  bool m_active_ {true};
};

}  // namespace gtopt
