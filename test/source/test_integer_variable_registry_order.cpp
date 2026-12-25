// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_integer_variable_registry_order.cpp
 * @brief     SimulationLP integer-variable registry: append + sort-once build
 * @date      Fri Dec 18 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `SimulationLP::add_integer_variable` appends to an unsorted per-(scene,
 * phase) buffer and `finalize_integer_variables` bulk-loads the sorted
 * `flat_map` once (the per-column `flat_map::try_emplace` was O(n^2) in
 * the integer columns of one cell).  These tests pin the invariants the
 * readers rely on: the same sorted key order and contents as the old
 * per-column `try_emplace`, the duplicate-column error, idempotent
 * re-registration, and lazy finalize from (const) readers.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <latch>
#include <ranges>
#include <span>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/fmap.hpp>
#include <gtopt/integer_variable.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/uid.hpp>

using namespace gtopt;

namespace
{

[[nodiscard]] auto ivro_make_simulation() -> Simulation
{
  Simulation sim;
  sim.block_array = {
      {
          .uid = Uid {0},
          .duration = 1.0,
      },
  };
  sim.stage_array = {
      {
          .uid = Uid {0},
          .first_block = 0,
          .count_block = 1,
          .chronological = true,
      },
  };
  sim.scenario_array = {
      {
          .uid = Uid {0},
      },
  };
  return sim;
}

[[nodiscard]] auto ivro_make_options() -> PlanningOptionsLP
{
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 1000.0;
  popts.model_options.use_single_bus = true;
  popts.model_options.scale_objective = 1.0;
  return PlanningOptionsLP {popts};
}

constexpr std::array<std::string_view, 3> ivro_col_names {
    "status",
    "startup",
    "shutdown",
};

/// Key of (scene 0, phase 0) with the varying fields of a commitment
/// registration: element, column name, stage and block (group).
[[nodiscard]] auto ivro_key(Uid element_uid,
                            std::string_view col_name,
                            Uid stage,
                            GroupUid group,
                            SystemKind kind = SystemKind::forward)
    -> IntegerVariable::Key
{
  return IntegerVariable::Key {
      .class_name = LPClassName {"CommitmentLP"},
      .element_uid = element_uid,
      .col_name = col_name,
      .scenario_uid = make_uid<Scenario>(0),
      .stage_uid = make_uid<Stage>(stage),
      .group_uid = group,
      .lp_key =
          LPKey {
              .scene_index = SceneIndex {0},
              .phase_index = PhaseIndex {0},
              .kind = kind,
          },
  };
}

/// N keys in the stage-major order a commitment build produces (out of
/// key order: the key sorts by element first), then scrambled by a fixed
/// permutation `k -> (k * 1237) mod n` (1237 is prime, so coprime with
/// every n used here).
[[nodiscard]] auto ivro_shuffled_keys(std::size_t n)
    -> std::vector<IntegerVariable::Key>
{
  constexpr std::size_t num_elements = 35;
  constexpr std::size_t per_block = num_elements * ivro_col_names.size();
  constexpr std::size_t num_blocks = 24;
  constexpr std::size_t per_stage = per_block * num_blocks;
  constexpr std::size_t stride = 1237;

  std::vector<IntegerVariable::Key> ordered;
  ordered.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    const auto element = static_cast<Uid>(i % num_elements);
    const auto col = ivro_col_names[(i / num_elements) % ivro_col_names.size()];
    const auto block = static_cast<Uid>((i / per_block) % num_blocks);
    const auto stage = static_cast<Uid>(i / per_stage);
    ordered.push_back(ivro_key(element, col, stage, GroupUid {block}));
  }
  std::vector<IntegerVariable::Key> keys;
  keys.reserve(n);
  for (std::size_t k = 0; k < n; ++k) {
    keys.push_back(ordered[(k * stride) % n]);
  }
  return keys;
}

/// Column index assigned to a key: its position in registration order.
[[nodiscard]] auto ivro_col(std::size_t pos) -> ColIndex
{
  return ColIndex {static_cast<Index>(pos)};
}

}  // namespace

TEST_CASE(
    "IntegerVariable registry order: shuffled 5000 keys iterate sorted")  // NOLINT
{
  const auto simulation = ivro_make_simulation();
  const auto options = ivro_make_options();
  SimulationLP sim_lp(simulation, options);

  constexpr std::size_t n = 5000;
  const auto keys = ivro_shuffled_keys(n);
  const std::vector<BlockUid> blocks {
      make_uid<Block>(0),
  };
  const auto span = std::span<const BlockUid>(blocks);

  // The reference: the previous per-column `flat_map::try_emplace`.
  flat_map<IntegerVariable::Key, ColIndex> reference;
  for (const auto& [pos, key] : std::views::enumerate(keys)) {
    const auto col = ivro_col(static_cast<std::size_t>(pos));
    const auto& iv = sim_lp.add_integer_variable(key,
                                                 col,
                                                 IntegerDomain::Binary,
                                                 IntegerScope::Block,
                                                 key.group_uid,
                                                 span);
    CHECK(iv.col() == col);
    reference.try_emplace(key, col);
  }
  REQUIRE(reference.size() == n);

  const auto& map = sim_lp.integer_variables(SceneIndex {0}, PhaseIndex {0});
  REQUIRE(map.size() == n);

  // Same keys, same order, same columns as the per-column build.
  auto ref_it = reference.begin();
  std::size_t mismatches = 0;
  for (const auto& [key, iv] : map) {
    if (ref_it == reference.end() || !(key == ref_it->first)
        || iv.col() != ref_it->second)
    {
      ++mismatches;
    }
    if (ref_it != reference.end()) {
      ++ref_it;
    }
  }
  CHECK(mismatches == 0);

  // Every registered key is found with its column.
  std::size_t missing = 0;
  for (const auto& [pos, key] : std::views::enumerate(keys)) {
    const auto found = sim_lp.integer_variable(key);
    if (!found || found->get().col() != ivro_col(static_cast<std::size_t>(pos)))
    {
      ++missing;
    }
  }
  CHECK(missing == 0);

  // A second read is a no-op (nothing pending).
  CHECK(sim_lp.integer_variables(SceneIndex {0}, PhaseIndex {0}).size() == n);
}

TEST_CASE(
    "IntegerVariable registry order: duplicate key with other col throws")  // NOLINT
{
  const auto simulation = ivro_make_simulation();
  const auto options = ivro_make_options();
  SimulationLP sim_lp(simulation, options);
  const std::vector<BlockUid> blocks {
      make_uid<Block>(0),
  };
  const auto span = std::span<const BlockUid>(blocks);
  const auto key = ivro_key(Uid {7}, "status", Uid {0}, GroupUid {3});
  constexpr auto expected_msg =
      "duplicated integer variable CommitmentLP:status in simulation map";

  std::ignore = sim_lp.add_integer_variable(key,
                                            ColIndex {10},
                                            IntegerDomain::Binary,
                                            IntegerScope::Block,
                                            key.group_uid,
                                            span);

  SUBCASE("detected while the key is still pending")
  {
    CHECK_THROWS_WITH_AS(
        std::ignore = sim_lp.add_integer_variable(key,
                                                  ColIndex {11},
                                                  IntegerDomain::Binary,
                                                  IntegerScope::Block,
                                                  key.group_uid,
                                                  span),
        expected_msg,
        std::runtime_error);
  }

  SUBCASE("detected after a reader finalized the cell")
  {
    REQUIRE(sim_lp.integer_variables(SceneIndex {0}, PhaseIndex {0}).size()
            == 1);
    CHECK_THROWS_WITH_AS(
        std::ignore = sim_lp.add_integer_variable(key,
                                                  ColIndex {11},
                                                  IntegerDomain::Binary,
                                                  IntegerScope::Block,
                                                  key.group_uid,
                                                  span),
        expected_msg,
        std::runtime_error);
  }

  // The first registration is kept either way.
  const auto found = sim_lp.integer_variable(key);
  REQUIRE(found.has_value());
  CHECK((found && found->get().col() == ColIndex {10}));
  CHECK(sim_lp.integer_variables(SceneIndex {0}, PhaseIndex {0}).size() == 1);
}

TEST_CASE(
    "IntegerVariable registry order: same key and col is idempotent")  // NOLINT
{
  const auto simulation = ivro_make_simulation();
  const auto options = ivro_make_options();
  SimulationLP sim_lp(simulation, options);
  const std::vector<BlockUid> blocks {
      make_uid<Block>(0),
  };
  const auto span = std::span<const BlockUid>(blocks);
  const auto key = ivro_key(Uid {2}, "startup", Uid {1}, GroupUid {5});
  const auto other = ivro_key(Uid {1}, "startup", Uid {1}, GroupUid {5});

  std::ignore = sim_lp.add_integer_variable(key,
                                            ColIndex {4},
                                            IntegerDomain::Binary,
                                            IntegerScope::Block,
                                            key.group_uid,
                                            span);

  SUBCASE("while pending: no throw, first entry kept")
  {
    const auto& again = sim_lp.add_integer_variable(key,
                                                    ColIndex {4},
                                                    IntegerDomain::Relaxed,
                                                    IntegerScope::Block,
                                                    key.group_uid,
                                                    span);
    CHECK(again.col() == ColIndex {4});
    CHECK(again.domain() == IntegerDomain::Binary);
  }

  SUBCASE("after finalize: no throw, first entry kept")
  {
    REQUIRE(sim_lp.integer_variables(SceneIndex {0}, PhaseIndex {0}).size()
            == 1);
    const auto& again = sim_lp.add_integer_variable(key,
                                                    ColIndex {4},
                                                    IntegerDomain::Relaxed,
                                                    IntegerScope::Block,
                                                    key.group_uid,
                                                    span);
    CHECK(again.col() == ColIndex {4});
    CHECK(again.domain() == IntegerDomain::Binary);
  }

  // A new key after the replay still merges in sorted position.
  std::ignore = sim_lp.add_integer_variable(other,
                                            ColIndex {5},
                                            IntegerDomain::Binary,
                                            IntegerScope::Block,
                                            other.group_uid,
                                            span);
  const auto& map = sim_lp.integer_variables(SceneIndex {0}, PhaseIndex {0});
  REQUIRE(map.size() == 2);
  CHECK(map.begin()->first == other);
  CHECK(map.begin()->second.col() == ColIndex {5});
  CHECK(std::next(map.begin())->second.col() == ColIndex {4});
}

TEST_CASE(
    "IntegerVariable registry order: interleaved reads merge in order")  // NOLINT
{
  const auto simulation = ivro_make_simulation();
  const auto options = ivro_make_options();
  SimulationLP sim_lp(simulation, options);
  const std::vector<BlockUid> blocks {};
  const auto span = std::span<const BlockUid>(blocks);

  constexpr std::size_t n = 600;
  const auto keys = ivro_shuffled_keys(n);
  flat_map<IntegerVariable::Key, ColIndex> reference;
  for (const auto& [pos, key] : std::views::enumerate(keys)) {
    const auto col = ivro_col(static_cast<std::size_t>(pos));
    std::ignore = sim_lp.add_integer_variable(key,
                                              col,
                                              IntegerDomain::Binary,
                                              IntegerScope::Block,
                                              key.group_uid,
                                              span);
    reference.try_emplace(key, col);
    // A reader every 97 registrations: finalize, then keep appending.
    if (pos % 97 == 0) {
      CHECK(sim_lp.integer_variables(SceneIndex {0}, PhaseIndex {0}).size()
            == reference.size());
    }
  }

  // Const reader: lazy finalize through a const view, const map returned.
  const auto& csim = std::as_const(sim_lp);
  const auto& map = csim.integer_variables(SceneIndex {0}, PhaseIndex {0});
  static_assert(
      std::is_const_v<std::remove_reference_t<decltype(csim.integer_variables(
          SceneIndex {0}, PhaseIndex {0}))>>);
  REQUIRE(map.size() == n);
  std::vector<std::pair<IntegerVariable::Key, ColIndex>> got;
  got.reserve(map.size());
  for (const auto& [key, iv] : map) {
    got.emplace_back(key, iv.col());
  }
  std::vector<std::pair<IntegerVariable::Key, ColIndex>> want;
  want.reserve(reference.size());
  for (const auto& [key, col] : reference) {
    want.emplace_back(key, col);
  }
  CHECK(got == want);
}

TEST_CASE(
    "IntegerVariable registry order: aperture cell is separate")  // NOLINT
{
  const auto simulation = ivro_make_simulation();
  const auto options = ivro_make_options();
  SimulationLP sim_lp(simulation, options);
  const std::vector<BlockUid> blocks {};
  const auto span = std::span<const BlockUid>(blocks);

  const auto fwd = ivro_key(Uid {3}, "status", Uid {0}, GroupUid {0});
  const auto ap =
      ivro_key(Uid {3}, "status", Uid {0}, GroupUid {0}, SystemKind::aperture);

  std::ignore = sim_lp.add_integer_variable(
      fwd, ColIndex {1}, IntegerDomain::Binary, IntegerScope::Block, {}, span);
  // Same fields, other registry: a different column is not a duplicate.
  CHECK_NOTHROW(std::ignore = sim_lp.add_integer_variable(ap,
                                                          ColIndex {2},
                                                          IntegerDomain::Binary,
                                                          IntegerScope::Block,
                                                          {},
                                                          span));

  sim_lp.finalize_integer_variables(
      SceneIndex {0}, PhaseIndex {0}, SystemKind::aperture);
  const auto& ap_map = sim_lp.integer_variables(
      SceneIndex {0}, PhaseIndex {0}, SystemKind::aperture);
  REQUIRE(ap_map.size() == 1);
  CHECK(ap_map.begin()->second.col() == ColIndex {2});

  const auto& fwd_map =
      sim_lp.integer_variables(SceneIndex {0}, PhaseIndex {0});
  REQUIRE(fwd_map.size() == 1);
  CHECK(fwd_map.begin()->second.col() == ColIndex {1});

  // The whole-registry accessor finalizes every forward cell.
  CHECK(sim_lp.integer_variables()[SceneIndex {0}][PhaseIndex {0}].size() == 1);
}

TEST_CASE(
    "IntegerVariable registry order: concurrent readers finalize once")  // NOLINT
{
  // Several threads read the same UNFINALIZED cell at once.  Each read
  // runs the lazy finalize; without the per-cell lock two of them would
  // sort and load the same buffer concurrently (a data race TSan reports,
  // and usually a corrupted map).  With it, the cell is finalized once
  // and every thread sees the same sorted order.
  const auto simulation = ivro_make_simulation();
  const auto options = ivro_make_options();
  SimulationLP sim_lp(simulation, options);
  const std::vector<BlockUid> blocks {};
  const auto span = std::span<const BlockUid>(blocks);

  constexpr std::size_t n = 4000;
  const auto keys = ivro_shuffled_keys(n);
  flat_map<IntegerVariable::Key, ColIndex> reference;
  for (const auto& [pos, key] : std::views::enumerate(keys)) {
    const auto col = ivro_col(static_cast<std::size_t>(pos));
    std::ignore = sim_lp.add_integer_variable(key,
                                              col,
                                              IntegerDomain::Binary,
                                              IntegerScope::Block,
                                              key.group_uid,
                                              span);
    reference.try_emplace(key, col);
  }
  std::vector<ColIndex> want;
  want.reserve(reference.size());
  for (const auto& [key, col] : reference) {
    want.push_back(col);
  }

  constexpr std::size_t num_threads = 8;
  std::vector<std::vector<ColIndex>> seen(num_threads);
  std::latch start {static_cast<std::ptrdiff_t>(num_threads)};
  {
    std::vector<std::jthread> threads;
    threads.reserve(num_threads);
    const auto& csim = std::as_const(sim_lp);
    for (std::size_t t = 0; t < num_threads; ++t) {
      threads.emplace_back(
          [&csim, &start, &out = seen[t], t]
          {
            start.arrive_and_wait();
            // Alternate the two reader entry points.
            if (t % 2 == 0) {
              const auto& map =
                  csim.integer_variables(SceneIndex {0}, PhaseIndex {0});
              out.reserve(map.size());
              for (const auto& [key, iv] : map) {
                out.push_back(iv.col());
              }
            } else {
              csim.finalize_integer_variables(SceneIndex {0}, PhaseIndex {0});
              const auto& map =
                  csim.integer_variables(SceneIndex {0}, PhaseIndex {0});
              out.reserve(map.size());
              for (const auto& [key, iv] : map) {
                out.push_back(iv.col());
              }
            }
          });
    }
  }  // jthreads join here

  for (const auto& got : seen) {
    CHECK(got.size() == n);
    CHECK(got == want);
  }
}
