// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_label_check.cpp
 * @brief     Deferred duplicate LP label check (`lp_label_check.hpp`)
 *
 * The deferred check (`LinearProblem::set_defer_label_check`, planning
 * option `lp_matrix_options.deferred_label_check`, default true) must
 * detect exactly what the eager add-time check detects, with the same
 * message and index pair, only raised at `flatten()`:
 *  - duplicates in columns, in rows, none across separate cells;
 *  - forced hash collisions (test hook) never produce a false positive;
 *  - random LPs: eager and deferred report the same first duplicate;
 *  - the stable radix sort matches `std::stable_sort`.
 */

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_lp_matrix_options.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_label_check.hpp>
#include <gtopt/planning_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

/// RAII installer of the label-hash test hook.
class HashHookGuard
{
public:
  explicit HashHookGuard(detail::LabelHashHook hook) noexcept
      : m_prev_(detail::set_label_hash_hook(hook))
  {
  }
  HashHookGuard(const HashHookGuard&) = delete;
  HashHookGuard& operator=(const HashHookGuard&) = delete;
  HashHookGuard(HashHookGuard&&) = delete;
  HashHookGuard& operator=(HashHookGuard&&) = delete;
  ~HashHookGuard() { detail::set_label_hash_hook(m_prev_); }

private:
  detail::LabelHashHook m_prev_;
};

std::uint64_t all_collide(std::uint64_t /*h*/) noexcept
{
  return 42;
}

std::uint64_t four_buckets(std::uint64_t h) noexcept
{
  return h & 3U;
}

constexpr std::array<std::string_view, 3> kClasses {"Gen", "Bus", "Line"};
constexpr std::array<std::string_view, 3> kVars {"p", "theta", "f"};

/// Labelled column number @p k of a deterministic label space: distinct
/// k give distinct labels (class, var, uid and block all vary).
SparseCol make_col(int k)
{
  return SparseCol {
      .uppb = 1.0,
      .class_name = kClasses[k % 3],
      .variable_name = kVars[(k / 3) % 3],
      .variable_uid = Uid {k / 9},
      .context = make_block_context(
          make_uid<Scenario>(1), make_uid<Stage>(1), make_uid<Block>(k % 5)),
  };
}

SparseRow make_row(int k)
{
  SparseRow row;
  row.class_name = kClasses[k % 3];
  row.constraint_name = kVars[(k / 3) % 3];
  row.variable_uid = Uid {k / 9};
  row.context = make_block_context(
      make_uid<Scenario>(1), make_uid<Stage>(1), make_uid<Block>(k % 5));
  return row;
}

/// The eager check's message for the first duplicate of @p keys (label
/// ids), or empty when none: add one by one, catch the first throw.
std::string eager_message(const std::vector<int>& col_keys,
                          const std::vector<int>& row_keys)
{
  LinearProblem lp;
  try {
    for (const auto k : col_keys) {
      std::ignore = lp.add_col(make_col(k));
    }
    for (const auto k : row_keys) {
      std::ignore = lp.add_row(make_row(k));
    }
  } catch (const std::runtime_error& e) {
    return e.what();
  }
  return {};
}

/// Same, deferred: add everything, then flatten.
std::string deferred_message(const std::vector<int>& col_keys,
                             const std::vector<int>& row_keys)
{
  LinearProblem lp;
  lp.set_defer_label_check(/*defer=*/true);
  for (const auto k : col_keys) {
    std::ignore = lp.add_col(make_col(k));
  }
  for (const auto k : row_keys) {
    std::ignore = lp.add_row(make_row(k));
  }
  try {
    std::ignore = lp.flatten();
  } catch (const std::runtime_error& e) {
    return e.what();
  }
  return {};
}

}  // namespace

TEST_CASE("lp_label_check - radix sort is a stable sort by key")  // NOLINT
{
  std::mt19937_64 rng {12345};  // NOLINT(bugprone-random-generator-seed)
  for (const std::size_t n : {0UZ, 1UZ, 7UZ, 64UZ, 65UZ, 1000UZ, 70000UZ}) {
    for (const std::uint64_t key_mask :
         {~std::uint64_t {0}, std::uint64_t {0xFF}, std::uint64_t {0}})
    {
      std::vector<detail::LabelHashEntry> v(n);
      for (std::size_t i = 0; i < n; ++i) {
        v[i] = {
            .key = rng() & key_mask,
            .index = static_cast<std::uint32_t>(i),
        };
      }
      auto expected = v;
      std::ranges::stable_sort(expected, {}, &detail::LabelHashEntry::key);
      detail::radix_sort_label_hashes(v);
      CHECK(v == expected);
    }
  }
}

TEST_CASE("lp_label_check - column duplicate found at flatten")  // NOLINT
{
  LinearProblem lp;
  lp.set_defer_label_check(/*defer=*/true);
  CHECK(lp.defer_label_check());
  for (int k = 0; k < 20; ++k) {
    std::ignore = lp.add_col(make_col(k));
  }
  // Deferred: the add itself does not throw.
  CHECK_NOTHROW(std::ignore = lp.add_col(make_col(7)));
  CHECK(find_duplicate_col_label(lp.get_cols())
        == std::optional {DuplicateLabel {.first = 7, .duplicate = 20}});
  CHECK_THROWS_WITH_AS(std::ignore = lp.flatten(),
                       doctest::Contains("first at col 7, duplicate at col 20"),
                       std::runtime_error);
  CHECK_THROWS_AS(lp.throw_on_duplicate_labels(), std::runtime_error);

  // Check off: deferred mode is silent as well.
  lp.set_check_duplicate_labels(/*check=*/false);
  CHECK_NOTHROW(std::ignore = lp.flatten());
}

TEST_CASE("lp_label_check - row duplicate found at flatten")  // NOLINT
{
  LinearProblem lp;
  lp.set_defer_label_check(/*defer=*/true);
  const auto c = lp.add_col(make_col(0));
  for (int k = 0; k < 12; ++k) {
    auto row = make_row(k);
    row[c] = 1.0;
    std::ignore = lp.add_row(std::move(row));
  }
  auto dup = make_row(3);
  dup[c] = 2.0;
  std::ignore = lp.add_row(std::move(dup));
  CHECK(find_duplicate_row_label(lp.get_rows())
        == std::optional {DuplicateLabel {.first = 3, .duplicate = 12}});
  CHECK_THROWS_WITH_AS(
      std::ignore = lp.flatten(),
      doctest::Contains("Duplicate LP row metadata: class='Gen' cons='theta' "
                        "uid=0 (first at row 3, duplicate at row 12)"),
      std::runtime_error);
}

TEST_CASE("lp_label_check - reported pair is the eager one")  // NOLINT
{
  // Label 5 repeats at 9 and 11, label 2 at 10: the eager check throws at
  // index 9 (the first insert that collides) naming index 5.
  const std::vector<int> keys {0, 1, 2, 3, 4, 5, 6, 7, 8, 5, 2, 5};
  CHECK(eager_message(keys, {}) == deferred_message(keys, {}));
  CHECK(deferred_message(keys, {}).find("first at col 5, duplicate at col 9")
        != std::string::npos);

  // Three copies of one label: first = the first copy.
  const std::vector<int> triple {4, 1, 4, 4};
  CHECK(deferred_message(triple, {}).find("first at col 0, duplicate at col 2")
        != std::string::npos);
}

TEST_CASE("lp_label_check - anonymous and distinct labels pass")  // NOLINT
{
  LinearProblem lp;
  lp.set_defer_label_check(/*defer=*/true);
  // Fully anonymous columns / rows are never checked.
  for (int k = 0; k < 4; ++k) {
    std::ignore = lp.add_col(SparseCol {.uppb = 1.0});
    std::ignore = lp.add_row(SparseRow {});
  }
  // Labels that differ in one field only, including the context variant
  // alternative (stage vs block context of the same uids).
  std::ignore = lp.add_col(SparseCol {
      .class_name = "X",
      .variable_name = "v",
      .variable_uid = Uid {1},
      .context = make_stage_context(make_uid<Scenario>(1), make_uid<Stage>(1)),
  });
  std::ignore = lp.add_col(SparseCol {
      .class_name = "X",
      .variable_name = "v",
      .variable_uid = Uid {1},
      .context = make_block_context(
          make_uid<Scenario>(1), make_uid<Stage>(1), make_uid<Block>(1)),
  });
  std::ignore = lp.add_col(SparseCol {
      .class_name = "X",
      .variable_name = "w",
      .variable_uid = Uid {1},
      .context = make_stage_context(make_uid<Scenario>(1), make_uid<Stage>(1)),
  });
  std::ignore = lp.add_col(SparseCol {
      .class_name = "Y",
      .variable_name = "v",
      .variable_uid = Uid {1},
      .context = make_stage_context(make_uid<Scenario>(1), make_uid<Stage>(1)),
  });
  CHECK_FALSE(find_duplicate_col_label(lp.get_cols()).has_value());
  CHECK_FALSE(find_duplicate_row_label(lp.get_rows()).has_value());
  CHECK_NOTHROW(std::ignore = lp.flatten());
}

TEST_CASE("lp_label_check - forced hash collisions")  // NOLINT
{
  std::vector<SparseCol> cols;
  cols.reserve(302);
  for (int k = 0; k < 300; ++k) {
    cols.push_back(make_col(k));
  }
  for (const auto hook : {&all_collide, &four_buckets}) {
    const HashHookGuard guard {hook};
    // Every label distinct: equal hashes alone are no duplicate.
    CHECK_FALSE(find_duplicate_col_label(cols).has_value());

    // A true duplicate among colliding hashes: exact pair still found.
    auto with_dup = cols;
    with_dup.push_back(make_col(123));
    with_dup.push_back(make_col(17));
    CHECK(find_duplicate_col_label(with_dup)
          == std::optional {DuplicateLabel {.first = 123, .duplicate = 300}});
  }
  CHECK(detail::label_hash_hook() == nullptr);
}

TEST_CASE("lp_label_check - separate cells never collide")  // NOLINT
{
  // The check is per LinearProblem (one per scene/phase cell): the same
  // labels in two cells are not duplicates, a repeat inside one is.
  const auto build = [](bool add_dup)
  {
    LinearProblem lp;
    lp.set_defer_label_check(/*defer=*/true);
    for (int k = 0; k < 50; ++k) {
      std::ignore = lp.add_col(make_col(k));
    }
    if (add_dup) {
      std::ignore = lp.add_col(make_col(49));
    }
    return lp;
  };
  auto cell_a = build(false);
  auto cell_b = build(false);
  CHECK_NOTHROW(std::ignore = cell_a.flatten());
  CHECK_NOTHROW(std::ignore = cell_b.flatten());
  auto cell_c = build(true);
  CHECK_THROWS_WITH_AS(
      std::ignore = cell_c.flatten(),
      doctest::Contains("first at col 49, duplicate at col 50"),
      std::runtime_error);
}

TEST_CASE("lp_label_check - random LPs: eager and deferred agree")  // NOLINT
{
  std::mt19937 rng {2026};  // NOLINT(bugprone-random-generator-seed)
  int with_dup = 0;
  for (int trial = 0; trial < 200; ++trial) {
    const auto ncols = static_cast<int>(rng() % 400);
    const auto nrows = static_cast<int>(rng() % 400);
    const auto space = 50 + static_cast<int>(rng() % 3000);
    std::vector<int> col_keys;
    std::vector<int> row_keys;
    col_keys.reserve(static_cast<std::size_t>(ncols));
    row_keys.reserve(static_cast<std::size_t>(nrows));
    for (int i = 0; i < ncols; ++i) {
      col_keys.push_back(
          static_cast<int>(rng() % static_cast<unsigned>(space)));
    }
    for (int i = 0; i < nrows; ++i) {
      row_keys.push_back(
          static_cast<int>(rng() % static_cast<unsigned>(space)));
    }
    // Columns are all added before the rows, so the eager check sees the
    // same order as the deferred one (columns first, then rows).
    const auto eager = eager_message(col_keys, row_keys);
    CHECK(eager == deferred_message(col_keys, row_keys));
    with_dup += eager.empty() ? 0 : 1;
  }
  // The generator covers both outcomes.
  CHECK(with_dup > 20);
  CHECK(with_dup < 200);
}

TEST_CASE("lp_label_check - deferred_label_check option")  // NOLINT
{
  SUBCASE("JSON parsing, round trip, merge")
  {
    const auto unset = daw::json::from_json<LpMatrixOptions>("{}");
    CHECK_FALSE(unset.deferred_label_check.has_value());
    const auto set = daw::json::from_json<LpMatrixOptions>(
        R"({"deferred_label_check": false})");
    CHECK_FALSE(set.deferred_label_check.value_or(true));
    const auto rt =
        daw::json::from_json<LpMatrixOptions>(daw::json::to_json(set));
    CHECK(rt.deferred_label_check == set.deferred_label_check);
    LpMatrixOptions filled;
    filled.fill_unset_from(set);
    CHECK(filled.deferred_label_check == set.deferred_label_check);
  }

  SUBCASE("both modes build the same planning LP")
  {
    const auto solve = [](std::optional<bool> deferred)
    {
      auto planning = gtopt::test_json::planning_from_json(R"json(
{
  "options": {
    "method": "monolithic",
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1, "demand_fail_cost": 1000
    }
  },
  "simulation": {
    "block_array": [ {"uid": 1, "duration": 1}, {"uid": 2, "duration": 2} ],
    "stage_array": [ {"uid": 1, "first_block": 0, "count_block": 2} ],
    "scenario_array": [ {"uid": 1, "probability_factor": 1} ]
  },
  "system": {
    "name": "label_check",
    "bus_array": [ {"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"} ],
    "generator_array": [ {"uid": 1, "name": "g1", "bus": "b1",
                          "pmax": 500, "gcost": 10, "capacity": 500} ],
    "demand_array": [ {"uid": 1, "name": "d2", "bus": "b2", "lmax": 100} ],
    "line_array": [ {"uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
                     "reactance": 0.05, "tmax_ab": 200, "tmax_ba": 200} ]
  }
}
)json");
      planning.options.lp_matrix_options.deferred_label_check = deferred;
      PlanningLP planning_lp(std::move(planning));
      const auto result = planning_lp.resolve();
      REQUIRE(result.has_value());
      const auto& li = planning_lp.systems().front().front().linear_interface();
      return std::tuple {
          li.get_numcols(),
          li.get_numrows(),
          li.get_obj_value(),
      };
    };
    const auto def = solve(std::nullopt);
    const auto on = solve(true);
    const auto off = solve(false);
    CHECK(std::get<0>(def) == std::get<0>(off));
    CHECK(std::get<1>(def) == std::get<1>(off));
    CHECK(std::get<0>(on) == std::get<0>(off));
    CHECK(std::get<2>(def) == doctest::Approx(std::get<2>(off)));
    CHECK(std::get<2>(on) == doctest::Approx(std::get<2>(off)));
    // 100 MW served over 3 h at 10 $/MWh.
    CHECK(std::get<2>(def) == doctest::Approx(3000.0));
  }
}
