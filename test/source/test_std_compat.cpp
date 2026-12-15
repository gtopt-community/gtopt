// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_std_compat.cpp
 * @brief     gtopt::compat fallbacks against the standard facilities
 * @date      2026-12-08
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * libc++ (macOS) builds use `compat::fallback::` for move_only_function,
 * views::enumerate and views::cartesian_product; libstdc++ builds use the
 * standard ones.  These tests run the fallbacks on every build, and
 * compare them with the standard facility where the library has it.
 */

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <ranges>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/std_compat.hpp>

namespace
{

template<typename Range>
[[nodiscard]] auto sc_pairs(Range&& r)
{
  std::vector<std::pair<long long, std::string>> out;
  for (auto&& [i, v] : std::forward<Range>(r)) {
    out.emplace_back(static_cast<long long>(i), v);
  }
  return out;
}

}  // namespace

TEST_CASE("compat::fallback::move_only_function")  // NOLINT
{
  using gtopt::compat::fallback::move_only_function;

  SUBCASE("empty, null and bool")
  {
    move_only_function<int()> f;
    CHECK_FALSE(f);
    CHECK(f == nullptr);
    move_only_function<int()> g {nullptr};
    CHECK_FALSE(g);
    int (*null_fp)() = nullptr;
    move_only_function<int()> h {null_fp};
    CHECK_FALSE(h);  // a null function pointer gives an empty wrapper
  }

  SUBCASE("holds a move-only callable and forwards arguments")
  {
    auto p = std::make_unique<int>(40);
    move_only_function<int(int)> f {[q = std::move(p)](int k)
                                    { return *q + k; }};
    REQUIRE(f);
    CHECK(f(2) == 42);
    auto g = std::move(f);
    CHECK(g(1) == 41);
    CHECK_FALSE(f);  // NOLINT(bugprone-use-after-move)
    g = nullptr;
    CHECK_FALSE(g);
  }

  SUBCASE("converts the result and swaps")
  {
    move_only_function<double(int)> f {[](int k) { return k * 2; }};
    move_only_function<double(int)> g;
    swap(f, g);
    CHECK_FALSE(f);
    CHECK(g(3) == doctest::Approx(6.0));
    move_only_function<void()> v {[] { return 7; }};  // result discarded
    v();
  }

  SUBCASE("rvalue-reference parameters")
  {
    move_only_function<std::size_t(std::string&&)> f {
        [](std::string&& s) { return std::move(s).size(); }};
    CHECK(f(std::string {"abc"}) == 3);
  }
}

TEST_CASE("compat::fallback::enumerate matches views::enumerate")  // NOLINT
{
  const std::vector<std::string> v {"a", "b", "c"};
  const auto want = std::vector<std::pair<long long, std::string>> {
      {0, "a"},
      {1, "b"},
      {2, "c"},
  };
  CHECK(sc_pairs(gtopt::compat::fallback::enumerate(v)) == want);
  CHECK(sc_pairs(v | gtopt::compat::fallback::enumerate) == want);
  CHECK(sc_pairs(gtopt::compat::enumerate(v)) == want);
  // sized in, sized out
  CHECK(std::ranges::size(gtopt::compat::fallback::enumerate(v)) == 3);
  // elements are references: writes go through
  std::vector<int> w {1, 2, 3};
  for (auto&& [i, x] : gtopt::compat::fallback::enumerate(w)) {
    x += static_cast<int>(i);
  }
  CHECK(w == std::vector<int> {1, 3, 5});
  // an unsized range
  auto evens = std::views::iota(0, 7)
      | std::views::filter([](int k) { return k % 2 == 0; });
  long long n = 0;
  for (auto&& [i, x] : gtopt::compat::fallback::enumerate(evens)) {
    CHECK(x == 2 * i);
    ++n;
  }
  CHECK(n == 4);
#ifdef __cpp_lib_ranges_enumerate
  CHECK(sc_pairs(std::views::enumerate(v)) == want);
#endif
}

TEST_CASE("compat::fallback::cartesian_product matches the standard")  // NOLINT
{
  const std::vector<int> a {1, 2, 3};
  const std::vector<std::string> b {"x", "y"};
  const auto collect = [](auto&& r)
  {
    std::vector<std::pair<int, std::string>> out;
    for (auto&& [x, y] : r) {
      out.emplace_back(x, y);
    }
    return out;
  };
  const auto want = std::vector<std::pair<int, std::string>> {
      {1, "x"},
      {1, "y"},
      {2, "x"},
      {2, "y"},
      {3, "x"},
      {3, "y"},
  };
  CHECK(collect(gtopt::compat::fallback::cartesian_product(a, b)) == want);
  CHECK(collect(gtopt::compat::cartesian_product(a, b)) == want);
#ifdef __cpp_lib_ranges_cartesian_product
  CHECK(collect(std::views::cartesian_product(a, b)) == want);
#endif

  SUBCASE("an empty side gives an empty product")
  {
    const std::vector<int> none;
    const std::vector<std::string> nothing;
    CHECK(collect(gtopt::compat::fallback::cartesian_product(none, b)).empty());
    CHECK(collect(gtopt::compat::fallback::cartesian_product(a, nothing))
              .empty());
  }

  SUBCASE("references reach the elements")
  {
    std::vector<int> m {1, 2};
    const std::vector<int> k {10, 20};
    for (auto&& [x, y] : gtopt::compat::fallback::cartesian_product(m, k)) {
      CHECK(&x >= m.data());
      CHECK(&y >= k.data());
    }
  }
}

TEST_CASE("compat::fallback::atomic_shared_ptr")  // NOLINT
{
  gtopt::compat::fallback::atomic_shared_ptr<const int> a;
  CHECK(a.load() == nullptr);
  a.store(std::make_shared<const int>(1), std::memory_order_release);
  CHECK(*a.load(std::memory_order_acquire) == 1);
  const auto old = a.exchange(std::make_shared<const int>(2));
  CHECK(*old == 1);
  CHECK(*static_cast<std::shared_ptr<const int>>(a) == 2);
  a.store(nullptr);
  CHECK(a.load() == nullptr);

  // concurrent writers and readers never see a torn pointer
  gtopt::compat::fallback::atomic_shared_ptr<int> b {std::make_shared<int>(0)};
  std::atomic<int> bad {0};
  {
    std::vector<std::jthread> threads;
    threads.reserve(4);
    for (int t = 0; t < 4; ++t) {
      threads.emplace_back(
          [&b, &bad, t]
          {
            for (int k = 0; k < 200; ++k) {
              b.store(std::make_shared<int>(t));
              const auto p = b.load();
              if (p == nullptr || *p < 0 || *p >= 4) {
                ++bad;
              }
            }
          });
    }
  }  // join
  CHECK(bad.load() == 0);
  CHECK(*b.load() >= 0);
}

TEST_CASE("compat::fallback::function_ref calls without owning")  // NOLINT
{
  using Ref = gtopt::compat::fallback::function_ref<int(int, int)>;
  const auto call = [](Ref f, int a, int b) { return f(a, b); };

  SUBCASE("temporary lambda for the duration of the call")
  {
    CHECK(call([](int a, int b) { return a + b; }, 2, 3) == 5);
  }

  SUBCASE("refers to the callable, does not copy it")
  {
    int calls = 0;
    auto counting = [&calls](int a, int b)
    {
      ++calls;
      return a * b;
    };
    const Ref r {counting};
    CHECK(r(4, 5) == 20);
    CHECK(r(1, 7) == 7);
    CHECK(calls == 2);
  }

  SUBCASE("mutable callable keeps its state across calls")
  {
    auto acc = [sum = 0](int a, int b) mutable
    {
      sum += a + b;
      return sum;
    };
    const Ref r {acc};
    CHECK(r(1, 1) == 2);
    CHECK(r(2, 2) == 6);
  }

  SUBCASE("wraps a std::function and converts the result")
  {
    const std::function<long(int, int)> fn = [](int a, int b)
    { return static_cast<long>(a - b); };
    CHECK(call(fn, 9, 4) == 5);
  }
}
