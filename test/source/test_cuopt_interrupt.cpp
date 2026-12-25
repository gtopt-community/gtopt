// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cuopt_interrupt.cpp
 * @brief     cuOpt solve interrupt gate: the host stop word reaches
 *            cuOptSetInterruptFlag only when the libcuopt exports it
 * @date      2026-12-23
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A cuOpt solve ignored SIGTERM until it ended (an hour-long polish LP had
 * to be killed).  The gate is header-only, so it is checked here with a
 * fake setter, no GPU needed.
 */

#include <doctest/doctest.h>
#include <gtopt/cuopt_interrupt.hpp>
#include <gtopt/cuopt_solve_attempt.hpp>
#include <gtopt/signal_manager.hpp>

using namespace gtopt;

namespace
{

struct FakeSetterLog
{
  int calls {0};
  void* settings {nullptr};
  const int* flag {nullptr};
  int result {0};
};

// The fake setter has the C-API signature, so its state lives in a global.
FakeSetterLog g_fake_setter;  // NOLINT

int fake_setter(void* settings, const int* flag)
{
  ++g_fake_setter.calls;
  g_fake_setter.settings = settings;
  g_fake_setter.flag = flag;
  return g_fake_setter.result;
}

}  // namespace

TEST_CASE("cuOpt interrupt gate needs setter, host word and an armed solve")
{
  int word = 0;
  CHECK(cuopt_interrupt_applies(&fake_setter, &word, /*armed=*/true));
  CHECK_FALSE(cuopt_interrupt_applies(nullptr, &word, /*armed=*/true));
  CHECK_FALSE(cuopt_interrupt_applies(&fake_setter, nullptr, /*armed=*/true));
  CHECK_FALSE(cuopt_interrupt_applies(&fake_setter, &word, /*armed=*/false));
}

TEST_CASE("cuOpt interrupt registers the host word on the settings")
{
  g_fake_setter = FakeSetterLog {};
  int word = 0;
  int settings_object = 0;
  CHECK(cuopt_register_interrupt(
      &fake_setter, &settings_object, &word, /*armed=*/true));
  CHECK(g_fake_setter.calls == 1);
  CHECK(g_fake_setter.settings == &settings_object);
  // The host's own word, not a copy: a later stop request must reach the
  // running solve.
  CHECK(g_fake_setter.flag == &word);
}

TEST_CASE("cuOpt interrupt is not registered without the symbol or unarmed")
{
  g_fake_setter = FakeSetterLog {};
  int word = 0;
  int settings_object = 0;
  CHECK_FALSE(cuopt_register_interrupt(
      nullptr, &settings_object, &word, /*armed=*/true));
  CHECK_FALSE(cuopt_register_interrupt(
      &fake_setter, &settings_object, &word, /*armed=*/false));
  CHECK_FALSE(cuopt_register_interrupt(
      &fake_setter, &settings_object, nullptr, /*armed=*/true));
  CHECK(g_fake_setter.calls == 0);
}

TEST_CASE("cuOpt interrupt reports a failing setter")
{
  g_fake_setter = FakeSetterLog {.result = 1};
  int word = 0;
  int settings_object = 0;
  CHECK_FALSE(cuopt_register_interrupt(
      &fake_setter, &settings_object, &word, /*armed=*/true));
  CHECK(g_fake_setter.calls == 1);
}

TEST_CASE("cuOpt interrupted termination has its name")
{
  CHECK(cuopt_termination_name(k_cuopt_termination_interrupted)
        == "interrupted");
  CHECK(cuopt_termination_name(13) == "unknown");
}

// End to end with the host side: the word the registry hands every plugin
// (solver_interrupt_word, via gtopt_solver_set_interrupt_flag) is the one
// registered, and a stop request inside a monolithic InterruptScope makes
// it non-zero, which is what cuOpt polls.  Outside a scope (SDDP) nothing
// is registered.
TEST_CASE("cuOpt interrupt sees a stop request through the host word")
{
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();
  int settings_object = 0;

  SUBCASE("unarmed (no InterruptScope): not registered")
  {
    g_fake_setter = FakeSetterLog {};
    CHECK_FALSE(cuopt_register_interrupt(&fake_setter,
                                         &settings_object,
                                         solver_interrupt_word(),
                                         solver_interrupt_armed()));
    CHECK(g_fake_setter.calls == 0);
  }

  SUBCASE("armed: the stop request reaches the registered flag")
  {
    g_fake_setter = FakeSetterLog {};
    const ProcessControl::InterruptScope scope;
    REQUIRE(cuopt_register_interrupt(&fake_setter,
                                     &settings_object,
                                     solver_interrupt_word(),
                                     solver_interrupt_armed()));
    REQUIRE(g_fake_setter.flag != nullptr);
    CHECK(*g_fake_setter.flag == 0);
    pc.request_stop(StopLevel::graceful, "test");
    CHECK(*g_fake_setter.flag != 0);
  }

  pc.reset_for_testing();
}
