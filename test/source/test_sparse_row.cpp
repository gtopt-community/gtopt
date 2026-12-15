#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <random>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_problem.hpp>
#include <gtopt/sparse_row.hpp>

using namespace gtopt;

TEST_SUITE("SparseRow")
{
  using namespace gtopt;
  TEST_CASE("SparseRow - Default Construction")
  {
    const SparseRow row;
    CHECK(row.lowb == 0.0);
    CHECK(row.uppb == 0.0);
    CHECK(row.size() == 0);
  }

  TEST_CASE("SparseRow - Bound Setting")
  {
    SparseRow row;

    SUBCASE("Bound")
    {
      row.bound(-1.0, 1.0);
      CHECK(row.lowb == -1.0);
      CHECK(row.uppb == 1.0);
    }

    SUBCASE("Less Equal")
    {
      row.less_equal(5.0);
      CHECK(row.lowb == -LinearProblem::DblMax);
      CHECK(row.uppb == 5.0);
    }

    SUBCASE("Greater Equal")
    {
      row.greater_equal(3.0);
      CHECK(row.lowb == 3.0);
      CHECK(row.uppb == LinearProblem::DblMax);
    }

    SUBCASE("Equal")
    {
      row.equal(2.5);
      CHECK(row.lowb == 2.5);
      CHECK(row.uppb == 2.5);
    }
  }

  TEST_CASE("Coefficient Access")
  {
    SparseRow row;

    SUBCASE("Get/Set Coefficients")
    {
      CHECK(row.get_coeff(ColIndex {0}) == 0.0);
      CHECK(row[ColIndex {0}] == 0.0);

      row.set_coeff(ColIndex {0}, 1.5);
      CHECK(row.get_coeff(ColIndex {0}) == 1.5);
      CHECK(row[ColIndex {0}] == 1.5);

      row[ColIndex {1}] = 2.5;
      CHECK(row.get_coeff(ColIndex {1}) == 2.5);
      CHECK(row[ColIndex {1}] == 2.5);
    }

    SUBCASE("Size and Reserve")
    {
      CHECK(row.size() == 0);
      row.reserve(10);
      row.set_coeff(ColIndex {5}, 1.0);
      CHECK(row.size() == 1);
    }
  }

  TEST_CASE("Const Access")
  {
    SparseRow row;
    row.set_coeff(ColIndex {1}, 3.0);
    row.set_coeff(ColIndex {2}, 4.0);

    const SparseRow& const_row = row;
    CHECK(const_row.get_coeff(ColIndex {1}) == 3.0);
    CHECK(const_row[ColIndex {2}] == 4.0);
    CHECK(const_row.size() == 2);
  }

  TEST_CASE("To Flat Conversion")
  {
    SparseRow row;
    row.set_coeff(ColIndex {1}, 1.0);
    row.set_coeff(ColIndex {3}, 2.0);
    row.set_coeff(ColIndex {5}, 0.001);  // Below default epsilon

    SUBCASE("Default Epsilon")
    {
      auto [indices, values] = row.to_flat(0.01);
      CHECK(indices.size() == 2);
      CHECK(values.size() == 2);
      CHECK(indices[0] == 1);
      CHECK(values[0] == 1.0);
      CHECK(indices[1] == 3);
      CHECK(values[1] == 2.0);
    }

    SUBCASE("Custom Epsilon")
    {
      auto [indices, values] = row.to_flat(0.0001);
      CHECK(indices.size() == 3);
      CHECK(values[2] == 0.001);
    }

    SUBCASE("Different Types")
    {
      auto [indices, values] = row.to_flat<int, float>();
      static_assert(std::is_same_v<decltype(indices)::value_type, int>);
      static_assert(std::is_same_v<decltype(values)::value_type, float>);
    }
  }

  TEST_CASE("SparseRow - Compile Time Evaluation")
  {
    SparseRow row;
    row.bound(-1.0, 1.0);
    row.set_coeff(ColIndex {0}, 1.0);

    CHECK(row.lowb == -1.0);
    CHECK(row.uppb == 1.0);
    CHECK(row.size() == 1);
  }

  TEST_CASE("Overwrite Coefficients")
  {
    SparseRow row;

    row.set_coeff(ColIndex {0}, 1.0);
    CHECK(row.get_coeff(ColIndex {0}) == 1.0);
    CHECK(row.size() == 1);

    row.set_coeff(ColIndex {0}, 5.0);
    CHECK(row.get_coeff(ColIndex {0}) == 5.0);
    CHECK(row.size() == 1);

    row[ColIndex {0}] = -3.0;
    CHECK(row.get_coeff(ColIndex {0}) == -3.0);
    CHECK(row.size() == 1);
  }

  TEST_CASE("Empty Row To Flat")
  {
    const SparseRow row;
    auto [indices, values] = row.to_flat();
    CHECK(indices.empty());
    CHECK(values.empty());
  }

  TEST_CASE("To Flat With Zero Epsilon")
  {
    SparseRow row;
    row.set_coeff(ColIndex {0}, 0.0);
    row.set_coeff(ColIndex {1}, 1.0);
    row.set_coeff(ColIndex {2}, -1.0);

    auto [indices, values] = row.to_flat(0.0);
    CHECK(indices.size() == 3);
    CHECK(values.size() == 3);
  }

  TEST_CASE("Negative Coefficients")
  {
    SparseRow row;
    row.set_coeff(ColIndex {0}, -10.5);
    row.set_coeff(ColIndex {1}, -0.001);

    CHECK(row.get_coeff(ColIndex {0}) == -10.5);
    CHECK(row.get_coeff(ColIndex {1}) == -0.001);

    auto [indices, values] = row.to_flat(0.01);
    CHECK(indices.size() == 1);
    CHECK(values[0] == -10.5);
  }

  TEST_CASE("Bound Method Chaining")
  {
    SparseRow row;

    SUBCASE("less_equal overwrites equal")
    {
      row.equal(5.0);
      row.less_equal(10.0);
      CHECK(row.lowb == -LinearProblem::DblMax);
      CHECK(row.uppb == 10.0);
    }

    SUBCASE("greater_equal overwrites less_equal")
    {
      row.less_equal(10.0);
      row.greater_equal(3.0);
      CHECK(row.lowb == 3.0);
      CHECK(row.uppb == LinearProblem::DblMax);
    }

    SUBCASE("bound with negative values")
    {
      row.bound(-100.0, -50.0);
      CHECK(row.lowb == -100.0);
      CHECK(row.uppb == -50.0);
    }
  }

  TEST_CASE("Large Number of Coefficients")
  {
    SparseRow row;
    row.reserve(100);

    for (int i = 0; i < 100; ++i) {
      row.set_coeff(ColIndex {i}, static_cast<double>(i));
    }

    CHECK(row.size() == 100);
    CHECK(row.get_coeff(ColIndex {0}) == 0.0);
    CHECK(row.get_coeff(ColIndex {50}) == 50.0);
    CHECK(row.get_coeff(ColIndex {99}) == 99.0);

    auto [indices, values] = row.to_flat(0.5);
    CHECK(indices.size() == 99);
  }

  TEST_CASE("To Flat Fast Path No Filtering")
  {
    SparseRow row;
    row.set_coeff(ColIndex {0}, 1.0);
    row.set_coeff(ColIndex {2}, -3.5);
    row.set_coeff(ColIndex {5}, 0.001);

    // Default eps=0.0 takes the fast path (no filtering)
    auto [indices, values] = row.to_flat();
    CHECK(indices.size() == 3);
    CHECK(values.size() == 3);
    CHECK(indices[0] == 0);
    CHECK(indices[1] == 2);
    CHECK(indices[2] == 5);
    CHECK(values[0] == 1.0);
    CHECK(values[1] == -3.5);
    CHECK(values[2] == 0.001);
  }

  TEST_CASE("To Flat Negative Epsilon Fast Path")
  {
    SparseRow row;
    row.set_coeff(ColIndex {0}, 0.0);
    row.set_coeff(ColIndex {1}, 1e-15);
    row.set_coeff(ColIndex {2}, 1.0);

    // Negative eps also takes the fast path
    auto [indices, values] = row.to_flat(-1.0);
    CHECK(indices.size() == 3);
    CHECK(values.size() == 3);
    CHECK(values[0] == 0.0);
    CHECK(values[1] == 1e-15);
    CHECK(values[2] == 1.0);
  }

  TEST_CASE("row_index_size — sized-range factory")
  {
    SUBCASE("empty container")
    {
      const std::vector<double> v;
      CHECK(row_index_size(v) == RowIndex {0});
    }
    SUBCASE("non-empty container")
    {
      const std::vector<double> v(128, 0.0);
      CHECK(row_index_size(v) == RowIndex {128});
    }
    SUBCASE("constexpr-friendly")
    {
      constexpr std::array<int, 3> arr {};
      constexpr auto idx = row_index_size(arr);
      static_assert(idx == RowIndex {3});
    }
  }

  TEST_CASE("reserve keeps overwrite and sum semantics")
  {
    // The hot LP builders reserve their rows up front; the coefficients
    // must be the same as without: `row[c] = v` overwrites a repeated
    // column, `row[c] += v` sums it, in any insert order.
    const std::array<std::pair<int, double>, 7> writes {{
        {5, 1.0},
        {2, -2.0},
        {5, 3.0},
        {9, 0.5},
        {2, 4.0},
        {0, 7.0},
        {9, -0.5},
    }};
    const auto build = [&](bool reserve, bool sum)
    {
      SparseRow row;
      if (reserve) {
        row.reserve(writes.size());
      }
      for (const auto& [c, v] : writes) {
        if (sum) {
          row[ColIndex {c}] += v;
        } else {
          row[ColIndex {c}] = v;
        }
      }
      return row.cmap;
    };
    for (const bool sum : {false, true}) {
      const auto plain = build(false, sum);
      const auto reserved = build(true, sum);
      CHECK(plain == reserved);
      CHECK(plain.size() == 4);
    }
    const auto over = build(true, false);
    CHECK(over.at(ColIndex {5}) == doctest::Approx(3.0));
    CHECK(over.at(ColIndex {2}) == doctest::Approx(4.0));
    CHECK(over.at(ColIndex {9}) == doctest::Approx(-0.5));
    const auto summed = build(true, true);
    CHECK(summed.at(ColIndex {5}) == doctest::Approx(4.0));
    CHECK(summed.at(ColIndex {2}) == doctest::Approx(2.0));
    CHECK(summed.at(ColIndex {9}) == doctest::Approx(0.0));
    // Keys stay sorted.
    std::vector<ColIndex> keys;
    for (const auto& [c, v] : summed) {
      keys.push_back(c);
    }
    CHECK(std::ranges::is_sorted(keys));
  }

  TEST_CASE("set_coeff_back equals operator[] assignment bitwise")
  {
    // `set_coeff_back` appends with an end hint when the column is above
    // every key, else falls back to `cmap[c] = e`: the row must be the
    // same as with plain `row[c] = e` for ANY write sequence (ascending
    // appends, repeats, out-of-order keys, signed zeros).
    const auto same = [](const SparseRow::cmap_t& a, const SparseRow::cmap_t& b)
    {
      if (a.size() != b.size()) {
        return false;
      }
      auto ia = a.begin();
      auto ib = b.begin();
      for (; ia != a.end(); ++ia, ++ib) {
        const auto [ka, va] = *ia;
        const auto [kb, vb] = *ib;
        if (ka != kb
            || std::bit_cast<std::uint64_t>(va)
                != std::bit_cast<std::uint64_t>(vb))
        {
          return false;
        }
      }
      return true;
    };

    std::mt19937 rng {2026};  // NOLINT(bugprone-random-generator-seed)
    std::uniform_int_distribution<int> pick_col(0, 40);
    std::uniform_int_distribution<int> pick_kind(0, 9);
    std::uniform_real_distribution<double> pick_val(-3.0, 3.0);
    int bad = 0;
    for (int trial = 0; trial < 400; ++trial) {
      SparseRow ref;
      SparseRow fast;
      if (trial % 2 == 0) {
        fast.reserve(8);
      }
      int next = 0;  // ascending "new column" stream
      for (int w = 0; w < 30; ++w) {
        const int kind = pick_kind(rng);
        // 60 %: a new, larger column (the build pattern); 40 %: any key
        const int c = kind < 6 ? next++ : pick_col(rng);
        double v = pick_val(rng);
        if (kind == 9) {
          v = (w % 2 == 0) ? 0.0 : -0.0;
        }
        ref[ColIndex {c}] = v;
        fast.set_coeff_back(ColIndex {c}, v);
      }
      if (!same(ref.cmap, fast.cmap)) {
        ++bad;
      }
    }
    CHECK(bad == 0);

    SparseRow row;
    row.set_coeff_back(ColIndex {3}, 1.0)
        .set_coeff_back(ColIndex {7}, 2.0)
        .set_coeff_back(ColIndex {5}, 3.0)  // below the last key
        .set_coeff_back(ColIndex {7}, -4.0);  // overwrite of the last key
    REQUIRE(row.size() == 3);
    CHECK(row.get_coeff(ColIndex {3}) == doctest::Approx(1.0));
    CHECK(row.get_coeff(ColIndex {5}) == doctest::Approx(3.0));
    CHECK(row.get_coeff(ColIndex {7}) == doctest::Approx(-4.0));
    std::vector<ColIndex> keys;
    for (const auto& [c, v] : row.cmap) {
      keys.push_back(c);
    }
    CHECK(std::ranges::is_sorted(keys));
    // -0.0 is stored as -0.0 (no `0.0 + v` round trip).
    SparseRow z;
    z.set_coeff_back(ColIndex {1}, -0.0);
    CHECK(std::signbit(z.get_coeff(ColIndex {1})));
  }
}
