// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_stable_vector.cpp
 * @brief     StableVector append fast path (fill-chunk tracking)
 *
 * `emplace_back` appends to the cached fill chunk instead of computing
 * the chunk of every index.  The element sequence, every element's
 * address and every index -> element mapping must be exactly those of
 * the plain chunk-of-index placement, across chunk boundaries, after a
 * `reserve` that allocates chunks ahead, after copies / moves made in
 * the middle of a chunk and after `clear`.
 */

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/stable_vector.hpp>

using namespace gtopt;

namespace
{

/// Contents equal a reference vector, element i reachable as sv[i],
/// through the iterators and `at`.
template<typename T>
[[nodiscard]] bool sv_equals(const StableVector<T>& sv,
                             const std::vector<T>& ref)
{
  if (sv.size() != ref.size()) {
    return false;
  }
  std::size_t i = 0;
  for (const auto& v : sv) {
    if (!(v == ref[i]) || !(sv[i] == ref[i]) || !(sv.at(i) == ref[i])) {
      return false;
    }
    ++i;
  }
  return i == ref.size();
}

}  // namespace

TEST_CASE("StableVector append across chunk boundaries")  // NOLINT
{
  StableVector<int> sv;
  std::vector<int> ref;
  std::vector<const int*> addr;
  // 64 + 128 + 256 + 512 + some: crosses four boundaries.
  for (int i = 0; i < 1100; ++i) {
    const auto& e = sv.emplace_back(i * 3);
    CHECK(&e == &sv[static_cast<std::size_t>(i)]);
    addr.push_back(&e);
    ref.push_back(i * 3);
  }
  CHECK(sv_equals(sv, ref));
  CHECK(sv.back() == 1099 * 3);
  // References never moved.
  for (std::size_t i = 0; i < addr.size(); ++i) {
    CHECK(addr[i] == &sv[i]);
  }
  CHECK(sv.capacity() >= sv.size());
}

TEST_CASE("StableVector append after reserve ahead")  // NOLINT
{
  for (const std::size_t n : {std::size_t {1},
                              std::size_t {64},
                              std::size_t {65},
                              std::size_t {500},
                              std::size_t {5000}})
  {
    CAPTURE(n);
    StableVector<std::size_t> sv;
    sv.reserve(n);
    const auto cap = sv.capacity();
    CHECK(cap >= n);
    std::vector<std::size_t> ref;
    for (std::size_t i = 0; i < n + 70; ++i) {
      const auto& e = sv.emplace_back(i);
      CHECK(&e == &sv[i]);
      ref.push_back(i);
    }
    CHECK(sv_equals(sv, ref));
    // reserve + appends within it allocated nothing new.
    if (n + 70 <= cap) {
      CHECK(sv.capacity() == cap);
    }
  }
}

TEST_CASE("StableVector copy / move mid-chunk then append")  // NOLINT
{
  for (const std::size_t n : {std::size_t {0},
                              std::size_t {1},
                              std::size_t {63},
                              std::size_t {64},
                              std::size_t {100},
                              std::size_t {192},
                              std::size_t {193}})
  {
    CAPTURE(n);
    StableVector<std::string> src;
    std::vector<std::string> ref;
    for (std::size_t i = 0; i < n; ++i) {
      src.emplace_back(std::to_string(i));
      ref.push_back(std::to_string(i));
    }

    StableVector<std::string> copy(src);
    StableVector<std::string> assigned;
    assigned.emplace_back("junk");
    assigned = src;
    auto moved_from = src;
    StableVector<std::string> moved(std::move(moved_from));

    auto ref2 = ref;
    for (std::size_t i = n; i < n + 300; ++i) {
      const auto s = std::to_string(i);
      const auto& a = copy.emplace_back(s);
      CHECK(&a == &copy[i]);
      assigned.emplace_back(s);
      moved.emplace_back(s);
      ref2.push_back(s);
    }
    CHECK(sv_equals(copy, ref2));
    CHECK(sv_equals(assigned, ref2));
    CHECK(sv_equals(moved, ref2));
    // The source is untouched by appends to its copies.
    CHECK(sv_equals(src, ref));

    // A moved-from vector is empty and reusable.
    CHECK(moved_from.empty());  // NOLINT(bugprone-use-after-move)
    moved_from.emplace_back("x");  // NOLINT(bugprone-use-after-move)
    CHECK(sv_equals(moved_from, std::vector<std::string> {"x"}));

    // Move assignment.
    StableVector<std::string> target;
    target.emplace_back("old");
    target = std::move(copy);
    target.emplace_back("tail");
    ref2.emplace_back("tail");
    CHECK(sv_equals(target, ref2));
  }
}

TEST_CASE("StableVector clear then reuse")  // NOLINT
{
  StableVector<int> sv;
  for (int i = 0; i < 300; ++i) {
    sv.emplace_back(i);
  }
  sv.clear();
  CHECK(sv.empty());
  std::vector<int> ref;
  for (int i = 0; i < 200; ++i) {
    const auto& e = sv.emplace_back(-i);
    CHECK(&e == &sv[static_cast<std::size_t>(i)]);
    ref.push_back(-i);
  }
  CHECK(sv_equals(sv, ref));
  sv.push_back(7);
  const int eight = 8;
  sv.push_back(eight);
  ref.push_back(7);
  ref.push_back(8);
  CHECK(sv_equals(sv, ref));
}
