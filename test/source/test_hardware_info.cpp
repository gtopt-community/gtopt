// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <cmath>
#include <optional>
#include <string>
#include <thread>

#include <doctest/doctest.h>
#include <gtopt/hardware_info.hpp>

#include "config_test_helpers.hpp"

using namespace gtopt;

namespace
{

/// Lifts the process thread cap (`$GTOPT_TEST_THREADS`, set by ctest)
/// for one test case that compares against the detected core count.
class HwInfoNoThreadCap
{
public:
  HwInfoNoThreadCap()
      : m_saved_ {thread_cap()}
  {
    set_thread_cap(0);
  }
  ~HwInfoNoThreadCap() { set_thread_cap(m_saved_); }
  HwInfoNoThreadCap(const HwInfoNoThreadCap&) = delete;
  HwInfoNoThreadCap(HwInfoNoThreadCap&&) = delete;
  auto operator=(const HwInfoNoThreadCap&) -> HwInfoNoThreadCap& = delete;
  auto operator=(HwInfoNoThreadCap&&) -> HwInfoNoThreadCap& = delete;

private:
  unsigned m_saved_;
};

}  // namespace

TEST_CASE("physical_concurrency returns a positive value")  // NOLINT
{
  const auto phys = physical_concurrency();
  CHECK(phys > 0);
}

TEST_CASE("physical_concurrency <= hardware_concurrency")  // NOLINT
{
  const auto phys = physical_concurrency();
  const auto logical = std::thread::hardware_concurrency();
  CHECK(phys <= logical);
}

TEST_CASE("smt_ratio is at least 1")  // NOLINT
{
  const auto ratio = smt_ratio();
  CHECK(ratio >= 1);
}

TEST_CASE("smt_ratio * physical_concurrency ~ hardware_concurrency")  // NOLINT
{
  const HwInfoNoThreadCap no_cap;
  const auto phys = physical_concurrency();
  const auto logical = std::thread::hardware_concurrency();
  const auto ratio = smt_ratio();

  // The product should approximate the logical count within rounding
  const auto product = ratio * phys;
  CHECK(product >= logical / 2);
  CHECK(product <= logical * 2);
}

TEST_CASE("physical_concurrency is consistent across calls")  // NOLINT
{
  const auto first = physical_concurrency();
  const auto second = physical_concurrency();
  CHECK(first == second);
}

TEST_CASE(
    "detected_physical_concurrency is stable and matches default")  // NOLINT
{
  const HwInfoNoThreadCap no_cap;
  // No quota set: physical_concurrency() must equal the detected value.
  set_cpu_quota_pct(0.0);  // ensure clean state
  const auto detected = detected_physical_concurrency();
  CHECK(detected > 0);
  CHECK(physical_concurrency() == detected);
  CHECK(get_cpu_quota_pct() == 0.0);
}

TEST_CASE("set_cpu_quota_pct clamps physical_concurrency")  // NOLINT
{
  const HwInfoNoThreadCap no_cap;
  const auto detected = detected_physical_concurrency();
  REQUIRE(detected > 0);

  SUBCASE("30% clamps to ceil(detected * 0.30), at least 1")
  {
    set_cpu_quota_pct(30.0);
    const auto expected = std::max(
        1U,
        static_cast<unsigned>(std::ceil(static_cast<double>(detected) * 0.30)));
    CHECK(physical_concurrency() == expected);
    CHECK(get_cpu_quota_pct() == doctest::Approx(30.0));
    // detected_physical_concurrency() must NOT change.
    CHECK(detected_physical_concurrency() == detected);
  }

  SUBCASE("50% on a multi-core box yields a clamped count")
  {
    set_cpu_quota_pct(50.0);
    const auto expected = std::max(
        1U,
        static_cast<unsigned>(std::ceil(static_cast<double>(detected) * 0.50)));
    CHECK(physical_concurrency() == expected);
    CHECK(physical_concurrency() <= detected);
  }

  SUBCASE("Tiny percentages floor to at least 1 thread")
  {
    set_cpu_quota_pct(0.001);
    CHECK(physical_concurrency() >= 1);
    CHECK(get_cpu_quota_pct() == doctest::Approx(0.001));
  }

  // Restore default for subsequent test cases.
  set_cpu_quota_pct(0.0);
  CHECK(physical_concurrency() == detected);
}

TEST_CASE("set_cpu_quota_pct rejects out-of-range values")  // NOLINT
{
  const HwInfoNoThreadCap no_cap;
  const auto detected = detected_physical_concurrency();
  set_cpu_quota_pct(0.0);  // start clean

  SUBCASE("Zero disables clamping")
  {
    set_cpu_quota_pct(50.0);
    REQUIRE(physical_concurrency() != 0);
    set_cpu_quota_pct(0.0);
    CHECK(physical_concurrency() == detected);
    CHECK(get_cpu_quota_pct() == 0.0);
  }

  SUBCASE("Negative values are ignored")
  {
    set_cpu_quota_pct(50.0);  // active clamp
    set_cpu_quota_pct(-10.0);  // should reset
    CHECK(physical_concurrency() == detected);
    CHECK(get_cpu_quota_pct() == 0.0);
  }

  SUBCASE("Values >= 100 are ignored (no clamp)")
  {
    set_cpu_quota_pct(50.0);
    set_cpu_quota_pct(100.0);
    CHECK(physical_concurrency() == detected);
    CHECK(get_cpu_quota_pct() == 0.0);

    set_cpu_quota_pct(150.0);
    CHECK(physical_concurrency() == detected);
    CHECK(get_cpu_quota_pct() == 0.0);
  }

  SUBCASE("NaN is ignored")
  {
    set_cpu_quota_pct(50.0);
    set_cpu_quota_pct(std::nan(""));
    CHECK(physical_concurrency() == detected);
    CHECK(get_cpu_quota_pct() == 0.0);
  }
}

TEST_CASE("smt_ratio uses detected count, ignores CPU quota")  // NOLINT
{
  set_cpu_quota_pct(0.0);
  const auto ratio_before = smt_ratio();

  set_cpu_quota_pct(25.0);
  const auto ratio_after = smt_ratio();
  CHECK(ratio_after == ratio_before);

  set_cpu_quota_pct(0.0);  // restore
}

TEST_CASE("thread cap bounds physical_concurrency")  // NOLINT
{
  const HwInfoNoThreadCap no_cap;
  set_cpu_quota_pct(0.0);
  const auto detected = detected_physical_concurrency();
  REQUIRE(detected > 0);

  SUBCASE("a cap below the core count clamps")
  {
    set_thread_cap(1);
    CHECK(thread_cap() == 1);
    CHECK(physical_concurrency() == 1);
    // The detected count is unchanged (logs, SMT ratio).
    CHECK(detected_physical_concurrency() == detected);
  }

  SUBCASE("a cap above the core count changes nothing")
  {
    set_thread_cap(detected + 7);
    CHECK(physical_concurrency() == detected);
  }

  SUBCASE("the cap also bounds a CPU quota")
  {
    set_cpu_quota_pct(99.0);
    set_thread_cap(1);
    CHECK(physical_concurrency() == 1);
    set_cpu_quota_pct(0.0);
  }

  SUBCASE("0 = no cap (old behaviour)")
  {
    set_thread_cap(0);
    CHECK(thread_cap() == 0);
    CHECK(physical_concurrency() == detected);
  }
}

TEST_CASE("thread_cap_from_env parses GTOPT_TEST_THREADS")  // NOLINT
{
  namespace tc = gtopt::test::config;
  const auto parsed = [](const std::optional<std::string>& value)
  {
    const tc::ScopedEnv env {thread_cap_env, value};
    return thread_cap_from_env();
  };
  CHECK(parsed(std::nullopt) == 0);
  CHECK(parsed(std::string {}) == 0);
  CHECK(parsed(std::string {"2"}) == 2);
  CHECK(parsed(std::string {"16"}) == 16);
  CHECK(parsed(std::string {"0"}) == 0);
  CHECK(parsed(std::string {"-3"}) == 0);
  CHECK(parsed(std::string {"2x"}) == 0);
  CHECK(parsed(std::string {"many"}) == 0);
}

TEST_CASE(
    "machine_max_threads ignores the budget, explicit requests")  // NOLINT
{
  const int machine = machine_max_threads();
  CHECK(machine >= 1);
  CHECK(machine >= static_cast<int>(std::thread::hardware_concurrency()));
  CHECK(machine >= static_cast<int>(detected_physical_concurrency()));

  // The $GTOPT_TEST_THREADS cap bounds physical_concurrency(), never the
  // machine bound of an explicit solver `threads` (issue #1079).
  const auto saved = thread_cap();
  set_thread_cap(1);
  CHECK(machine_max_threads() == machine);
  set_thread_cap(saved);

  CHECK(clamp_explicit_threads(1) == 1);
  if (machine >= 2) {
    CHECK(clamp_explicit_threads(2) == 2);
  }
  CHECK(clamp_explicit_threads(machine) == machine);
  CHECK(clamp_explicit_threads(1'000'000'000) == machine);
  CHECK(clamp_explicit_threads(0) == 0);  // auto: resolved by the backend
  CHECK(clamp_explicit_threads(-1) == -1);
}
