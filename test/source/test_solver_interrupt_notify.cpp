// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solver_interrupt_notify.cpp
 * @brief     A stop request reaches a solve stuck inside its solver
 *            (internal #1115)
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * - `detail::InterruptStallWatch`: the dispatcher's warning when a stop
 *   raised the interrupt word but the solve does not return.
 * - The host's interrupt notifiers (`add_solver_interrupt_notifier`):
 *   called on every raise of the interrupt word, never on a clear.
 * - The plugin side (`gtopt/plugin_interrupt.hpp`) with a stub backend
 *   in this process: a solve registers only while the host arms the
 *   interrupt, a stop from another thread stops a stuck stub solve, a
 *   stop raised before the solve is reported to it.
 * - HiGHS (always available): an armed LP solve under a raised stop
 *   returns interrupted, without algorithm fallbacks, and the next solve
 *   of the process is not affected.
 */

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <thread>
#include <tuple>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/plugin_interrupt.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>

using namespace gtopt;

namespace
{

// NOLINTNEXTLINE(*-avoid-non-const-global-variables)
std::atomic<int> g_notify_calls {0};

void counting_notifier()
{
  g_notify_calls.fetch_add(1, std::memory_order_relaxed);
}

/// In-process stand-in of a plugin's `gtopt_solver_interrupt_notify`.
void stub_plugin_notify()
{
  PluginInterruptTargets::instance().notify_all();
}

template<std::size_t N>
void filler_notifier()
{
}

template<std::size_t... I>
constexpr auto make_filler_notifiers(std::index_sequence<I...> /*seq*/)
{
  return std::array<SolverInterruptNotifier, sizeof...(I)> {
      &filler_notifier<I>...,
  };
}

/// One stub solve: the "solver" spins until its stop function runs.
struct StubSolve
{
  std::atomic<bool> stop {false};
  std::atomic<int> stops {0};
};

void stub_stop(void* handle) noexcept
{
  auto* solve = static_cast<StubSolve*>(handle);
  solve->stops.fetch_add(1, std::memory_order_relaxed);
  solve->stop.store(true, std::memory_order_release);
}

/// Wire this test binary like a loaded plugin: its interrupt slot points
/// at the host words and its notify export is registered.  Restores the
/// slot, unregisters and clears the stop state on exit.
class StubPluginWiring
{
public:
  StubPluginWiring()
      : m_saved_(plugin_interrupt_slot().load(std::memory_order_acquire))
      , m_registered_(wire())
  {
  }
  ~StubPluginWiring()
  {
    remove_solver_interrupt_notifier(&stub_plugin_notify);
    plugin_interrupt_slot().store(m_saved_, std::memory_order_release);
    ProcessControl::instance().reset_for_testing();
  }
  StubPluginWiring(const StubPluginWiring&) = delete;
  StubPluginWiring& operator=(const StubPluginWiring&) = delete;
  StubPluginWiring(StubPluginWiring&&) = delete;
  StubPluginWiring& operator=(StubPluginWiring&&) = delete;

  [[nodiscard]] bool registered() const noexcept { return m_registered_; }

private:
  [[nodiscard]] static bool wire()
  {
    ProcessControl::instance().reset_for_testing();
    plugin_interrupt_slot().store(solver_interrupt_word(),
                                  std::memory_order_release);
    return add_solver_interrupt_notifier(&stub_plugin_notify);
  }

  int* m_saved_ {nullptr};
  bool m_registered_ {false};
};

}  // namespace

TEST_CASE("InterruptStallWatch warns once per stall")  // NOLINT
{
  using namespace std::chrono_literals;
  using Watch = detail::InterruptStallWatch;
  Watch watch;
  const auto t0 = Watch::Clock::time_point {} + 1h;

  CHECK_FALSE(watch.on_tick(t0, /*stalled=*/false).has_value());
  // The stall starts: nothing until the threshold.
  CHECK_FALSE(watch.on_tick(t0, /*stalled=*/true).has_value());
  CHECK_FALSE(
      watch.on_tick(t0 + Watch::threshold - 1s, /*stalled=*/true).has_value());
  const auto first = watch.on_tick(t0 + Watch::threshold, /*stalled=*/true);
  REQUIRE(first.has_value());
  CHECK(first.value_or(Watch::Clock::duration {}) == Watch::threshold);
  // Once per stall.
  CHECK_FALSE(
      watch.on_tick(t0 + Watch::threshold + 10s, /*stalled=*/true).has_value());
  // The solve returned: the stall ends; a later one warns again.
  CHECK_FALSE(watch.on_tick(t0 + Watch::threshold + 11s, /*stalled=*/false)
                  .has_value());
  const auto t1 = t0 + (2 * Watch::threshold);
  CHECK_FALSE(watch.on_tick(t1, /*stalled=*/true).has_value());
  CHECK(
      watch.on_tick(t1 + Watch::threshold + 1s, /*stalled=*/true).has_value());
}

TEST_CASE("solver interrupt notifiers run on every raise, never on a clear")
{
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();
  g_notify_calls.store(0);

  CHECK_FALSE(add_solver_interrupt_notifier(nullptr));
  REQUIRE(add_solver_interrupt_notifier(&counting_notifier));
  // Registering again is a no-op (the same plugin loaded twice).
  CHECK(add_solver_interrupt_notifier(&counting_notifier));

  set_solver_interrupt(/*on=*/true);
  CHECK(g_notify_calls.load() == 1);
  set_solver_interrupt(/*on=*/false);
  CHECK(g_notify_calls.load() == 1);

  SUBCASE("a stop during an armed solve notifies")
  {
    {
      const ProcessControl::InterruptScope scope;
      CHECK(g_notify_calls.load() == 1);
      std::ignore = pc.request_stop(StopLevel::graceful, "test");
      CHECK(g_notify_calls.load() == 2);
    }
    CHECK_FALSE(solver_interrupt_requested());
  }

  SUBCASE("a stop outside an armed solve does not")
  {
    std::ignore = pc.request_stop(StopLevel::graceful, "test");
    CHECK(g_notify_calls.load() == 1);
  }

  remove_solver_interrupt_notifier(&counting_notifier);
  pc.reset_for_testing();
  const int before = g_notify_calls.load();
  set_solver_interrupt(/*on=*/true);
  CHECK(g_notify_calls.load() == before);
  set_solver_interrupt(/*on=*/false);
}

TEST_CASE("solver interrupt notifier table is bounded")  // NOLINT
{
  constexpr auto fillers = make_filler_notifiers(
      std::make_index_sequence<max_solver_interrupt_notifiers + 1> {});
  std::size_t added = 0;
  bool refused = false;
  for (auto* fn : fillers) {
    if (add_solver_interrupt_notifier(fn)) {
      ++added;
    } else {
      refused = true;
    }
  }
  // Slots taken by plugins loaded earlier in this process count too.
  CHECK(added <= max_solver_interrupt_notifiers);
  CHECK(refused);
  for (auto* fn : fillers) {
    remove_solver_interrupt_notifier(fn);
  }
}

TEST_CASE("PluginInterruptGuard registers a solve only while armed")
{
  const StubPluginWiring wiring;
  REQUIRE(wiring.registered());
  auto& pc = ProcessControl::instance();
  auto& targets = PluginInterruptTargets::instance();
  StubSolve solve;

  SUBCASE("not armed (SDDP / cascade solves): nothing registered")
  {
    const PluginInterruptGuard guard(&solve, &stub_stop);
    CHECK_FALSE(guard.registered());
    CHECK(targets.size() == 0);
  }

  SUBCASE("armed: a stop stops the solve once, then it unregisters")
  {
    {
      const ProcessControl::InterruptScope scope;
      const PluginInterruptGuard guard(&solve, &stub_stop);
      CHECK(guard.registered());
      CHECK_FALSE(guard.stop_requested_at_start());
      CHECK(targets.size() == 1);
      CHECK(solve.stops.load() == 0);
      std::ignore = pc.request_stop(StopLevel::graceful, "test");
      CHECK(solve.stops.load() == 1);
    }
    CHECK(targets.size() == 0);
    // A later raise reaches nothing: the handle may be freed.
    set_solver_interrupt(/*on=*/true);
    CHECK(solve.stops.load() == 1);
    set_solver_interrupt(/*on=*/false);
  }

  SUBCASE("a stop raised before the solve registers is reported to it")
  {
    const ProcessControl::InterruptScope scope;
    std::ignore = pc.request_stop(StopLevel::fast, "test");
    const PluginInterruptGuard guard(&solve, &stub_stop);
    CHECK(guard.registered());
    CHECK(guard.stop_requested_at_start());
    // No notify reached it (it was not registered yet): the backend stops
    // or skips the solve itself.
    CHECK(solve.stops.load() == 0);
  }
}

TEST_CASE(  // NOLINT
    "a stop request stops a stub solve stuck in its solver (#1115)")
{
  const StubPluginWiring wiring;
  REQUIRE(wiring.registered());
  auto& pc = ProcessControl::instance();
  const ProcessControl::InterruptScope scope;
  StubSolve solve;
  std::atomic<bool> registered {false};
  std::atomic<bool> stopped_in_time {false};

  std::jthread solver(
      [&]
      {
        // What SystemLP::resolve + a MindOpt / SCIP backend do.
        const ProcessControl::InterruptibleSolve interruptible;
        const PluginInterruptGuard guard(&solve, &stub_stop);
        registered.store(true, std::memory_order_release);
        // The "simplex" never ends on its own; bounded so a regression
        // fails the test instead of hanging the suite.
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds {30};
        while (!solve.stop.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < deadline)
        {
          std::this_thread::yield();
        }
        stopped_in_time.store(solve.stop.load(std::memory_order_acquire),
                              std::memory_order_release);
      });
  while (!registered.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  CHECK(pc.interruptible_solves_in_flight() == 1);

  // The signal dispatcher's side of the first SIGTERM.
  std::ignore = pc.request_stop(StopLevel::graceful, "SIGTERM");
  solver.join();

  CHECK(stopped_in_time.load());
  CHECK(solve.stops.load() == 1);
  CHECK(pc.interruptible_solves_in_flight() == 0);
  // Graceful: the last interrupted solve returned, the word is down for
  // the follow-up LPs (MIP polish, dual recovery).
  CHECK_FALSE(solver_interrupt_requested());
}

namespace
{

/// A 20 x 20 transportation LP: from the slack basis the dual simplex
/// needs many iterations, so HiGHS reaches its interrupt check.
void add_transport_lp(LinearInterface& li)
{
  constexpr int n = 20;
  std::array<std::array<ColIndex, n>, n> x {};
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      x.at(i).at(j) = li.add_col(SparseCol {
          .cost = 1.0 + static_cast<double>(((i * 7) + (j * 13)) % 17),
      });
    }
  }
  for (int i = 0; i < n; ++i) {
    SparseRow supply;
    for (int j = 0; j < n; ++j) {
      supply[x.at(i).at(j)] = 1.0;
    }
    supply.uppb = 10.0;
    std::ignore = li.add_row(supply);
  }
  for (int j = 0; j < n; ++j) {
    SparseRow demand;
    for (int i = 0; i < n; ++i) {
      demand[x.at(i).at(j)] = 1.0;
    }
    demand.lowb = 9.0;
    demand.uppb = DblMax;
    std::ignore = li.add_row(demand);
  }
}

[[nodiscard]] SolverOptions transport_options()
{
  SolverOptions so;
  so.algorithm = LPAlgo::dual;
  so.presolve = false;
  return so;
}

}  // namespace

TEST_CASE(  // NOLINT
    "HiGHS: an armed LP solve under a raised stop returns interrupted")
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("highs")) {
    MESSAGE("HiGHS plugin not available, skipping");
    return;
  }
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();
  {
    const ProcessControl::InterruptScope scope;
    std::ignore = pc.request_stop(StopLevel::fast, "test");
    REQUIRE(solver_interrupt_requested());
    LinearInterface li("highs");
    add_transport_lp(li);
    std::ignore = li.initial_solve(transport_options());
    // The simplex interrupt callback stops at its first check.
    CHECK_FALSE(li.is_optimal());
    CHECK(li.solver_stats().fallback_solves == 0);
  }
  CHECK_FALSE(solver_interrupt_requested());
  pc.reset_for_testing();

  // Same process, no stop: the LP solves to optimality.
  LinearInterface li("highs");
  add_transport_lp(li);
  const auto result = li.initial_solve(transport_options());
  REQUIRE(result.has_value());
  CHECK(li.is_optimal());
}
