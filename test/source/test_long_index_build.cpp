// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_long_index_build.cpp
 * @brief     `input_options.long_index_build`: sorted vs incremental builds
 *            of the long-table row index
 * @date      2026-12-05
 *
 * Invariants of `UidToArrowIdx<...>::make_arrow_uids_idx_long(table, build)`:
 * the `sorted` build (default: bucket rows by uid, sort each bucket once)
 * and the legacy `incremental` build (one `emplace` per row) return the
 * same per-uid submaps, the same present-axis mask and report the same
 * duplicate row, for every arity, every row order and every subset of the
 * scenario / stage / block columns.  Helpers are prefixed `lib_` for unity
 * builds.
 */

#include <cstdint>
#include <numeric>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <doctest/doctest.h>
#include <gtopt/input_options.hpp>
#include <gtopt/uididx_traits.hpp>

#include "log_capture.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] auto lib_i32(const std::vector<int32_t>& v) -> ArrowArray
{
  arrow::Int32Builder b;
  REQUIRE(b.AppendValues(v).ok());
  std::shared_ptr<arrow::Array> a;
  REQUIRE(b.Finish(&a).ok());
  return a;
}

[[nodiscard]] auto lib_f64(const std::vector<double>& v) -> ArrowArray
{
  arrow::DoubleBuilder b;
  REQUIRE(b.AppendValues(v).ok());
  std::shared_ptr<arrow::Array> a;
  REQUIRE(b.Finish(&a).ok());
  return a;
}

/// Row order of a generated long table.
enum class LibOrder : std::uint8_t
{
  canonical,  ///< uid, scenario, stage, block (ascending key per uid)
  stage_outer,  ///< uid, stage, scenario, block (the ose2gtopt order)
  key_outer,  ///< scenario, stage, block, uid (uids interleaved per row)
  shuffled,  ///< deterministic pseudo-random permutation
};

/// Long rows; an empty axis vector means "column absent".
struct LibRows
{
  std::vector<int32_t> scenario {};
  std::vector<int32_t> stage {};
  std::vector<int32_t> block {};
  std::vector<int32_t> uid {};
  std::vector<double> value {};
};

/// Dense grid of @p uids x scenarios x stages x blocks in @p order.  An
/// axis with count 0 is left out of the table (broadcast axis).
[[nodiscard]] auto lib_grid(const std::vector<int32_t>& uids,
                            int nsc,
                            int nst,
                            int nbl,
                            LibOrder order) -> LibRows
{
  struct Row
  {
    int32_t u, s, t, b;
  };
  std::vector<Row> rows;
  const int sc_n = std::max(nsc, 1);
  const int st_n = std::max(nst, 1);
  const int bl_n = std::max(nbl, 1);
  const auto push = [&](int32_t u, int s, int t, int b)
  {
    rows.push_back({
        .u = u,
        .s = nsc > 0 ? s : 0,
        .t = nst > 0 ? t : 0,
        .b = nbl > 0 ? b : 0,
    });
  };
  switch (order) {
    case LibOrder::canonical:
    case LibOrder::shuffled:
      for (const auto u : uids) {
        for (int s = 1; s <= sc_n; ++s) {
          for (int t = 1; t <= st_n; ++t) {
            for (int b = 1; b <= bl_n; ++b) {
              push(u, s, t, b);
            }
          }
        }
      }
      break;
    case LibOrder::stage_outer:
      for (const auto u : uids) {
        for (int t = 1; t <= st_n; ++t) {
          for (int s = 1; s <= sc_n; ++s) {
            for (int b = 1; b <= bl_n; ++b) {
              push(u, s, t, b);
            }
          }
        }
      }
      break;
    case LibOrder::key_outer:
      for (int s = 1; s <= sc_n; ++s) {
        for (int t = 1; t <= st_n; ++t) {
          for (int b = 1; b <= bl_n; ++b) {
            for (const auto u : uids) {
              push(u, s, t, b);
            }
          }
        }
      }
      break;
  }
  if (order == LibOrder::shuffled) {
    // Deterministic Fisher-Yates with a fixed LCG (no <random> engine
    // state differences across standard libraries).
    std::uint64_t state = 0x9E3779B97F4A7C15ULL;
    for (std::size_t i = rows.size(); i > 1; --i) {
      state = (state * 6364136223846793005ULL) + 1442695040888963407ULL;
      const auto j = static_cast<std::size_t>((state >> 33U) % i);
      std::swap(rows[i - 1], rows[j]);
    }
  }
  LibRows out;
  for (const auto& r : rows) {
    if (nsc > 0) {
      out.scenario.push_back(r.s);
    }
    if (nst > 0) {
      out.stage.push_back(r.t);
    }
    if (nbl > 0) {
      out.block.push_back(r.b);
    }
    out.uid.push_back(r.u);
    out.value.push_back((r.u * 1000.0) + (r.s * 100.0) + (r.t * 10.0) + r.b);
  }
  return out;
}

[[nodiscard]] auto lib_table(const LibRows& rows) -> ArrowTable
{
  arrow::FieldVector fields;
  arrow::ArrayVector arrays;
  const auto add = [&](const char* name, const std::vector<int32_t>& v)
  {
    if (!v.empty() || rows.uid.empty()) {
      fields.push_back(arrow::field(name, arrow::int32()));
      arrays.push_back(lib_i32(v));
    }
  };
  add("scenario", rows.scenario);
  add("stage", rows.stage);
  add("block", rows.block);
  fields.push_back(arrow::field("uid", arrow::int32()));
  arrays.push_back(lib_i32(rows.uid));
  fields.push_back(arrow::field("value", arrow::float64()));
  arrays.push_back(lib_f64(rows.value));
  return arrow::Table::Make(arrow::schema(fields), arrays);
}

/// Both builds of one arity: identical uid sets, identical submaps
/// (key and row of every entry), identical masks.  Returns the number of
/// indexed entries.
template<typename... Uids>
auto lib_check_same(const ArrowTable& table) -> std::size_t
{
  using Idx = UidToArrowIdx<Uids...>;
  auto [sorted, sorted_mask] =
      Idx::make_arrow_uids_idx_long(table, LongIndexBuild::sorted);
  auto [incr, incr_mask] =
      Idx::make_arrow_uids_idx_long(table, LongIndexBuild::incremental);

  CHECK(sorted_mask == incr_mask);
  REQUIRE(sorted.size() == incr.size());
  std::size_t entries = 0;
  auto it_s = sorted.begin();
  auto it_i = incr.begin();
  for (; it_s != sorted.end(); ++it_s, ++it_i) {
    const auto& [uid_s, map_s] = *it_s;
    const auto& [uid_i, map_i] = *it_i;
    CHECK(uid_s == uid_i);
    REQUIRE(map_s);
    REQUIRE(map_i);
    REQUIRE(map_s->size() == map_i->size());
    auto e_s = map_s->begin();
    auto e_i = map_i->begin();
    for (; e_s != map_s->end(); ++e_s, ++e_i) {
      CHECK((*e_s).first == (*e_i).first);
      CHECK((*e_s).second == (*e_i).second);
    }
    entries += map_s->size();
  }
  return entries;
}

}  // namespace

TEST_CASE("long_index_build - default is sorted")  // NOLINT
{
  const InputOptions unset {};
  CHECK(unset.effective_long_index_build() == LongIndexBuild::sorted);
  CHECK_FALSE(unset.long_index_build.has_value());

  InputOptions legacy {
      .long_index_build = LongIndexBuild::incremental,
  };
  CHECK(legacy.effective_long_index_build() == LongIndexBuild::incremental);

  // merge: a set value wins over an unset one, an unset one keeps it.
  InputOptions merged {};
  merged.merge(legacy);
  CHECK(merged.effective_long_index_build() == LongIndexBuild::incremental);
  legacy.merge(InputOptions {});
  CHECK(legacy.effective_long_index_build() == LongIndexBuild::incremental);

  CHECK(enum_name(LongIndexBuild::sorted) == "sorted");
  CHECK(enum_name(LongIndexBuild::incremental) == "incremental");
  CHECK(enum_from_name<LongIndexBuild>("incremental")
            .value_or(LongIndexBuild::sorted)
        == LongIndexBuild::incremental);
  CHECK_FALSE(enum_from_name<LongIndexBuild>("bogus").has_value());
}

TEST_CASE(  // NOLINT
    "long_index_build - sorted == incremental, (Scenario, Stage, Block)")
{
  const std::vector<int32_t> uids {7, 3, 1000, 42};
  for (const auto order : {LibOrder::canonical,
                           LibOrder::stage_outer,
                           LibOrder::key_outer,
                           LibOrder::shuffled})
  {
    CAPTURE(static_cast<int>(order));
    SUBCASE("all three axes")
    {
      const auto t = lib_table(lib_grid(uids, 3, 4, 5, order));
      CHECK(lib_check_same<ScenarioUid, StageUid, BlockUid>(t)
            == uids.size() * 3 * 4 * 5);
    }
    SUBCASE("no scenario column (broadcast over scenarios)")
    {
      const auto t = lib_table(lib_grid(uids, 0, 4, 5, order));
      CHECK(lib_check_same<ScenarioUid, StageUid, BlockUid>(t)
            == uids.size() * 4 * 5);
    }
    SUBCASE("no block column (broadcast over blocks)")
    {
      const auto t = lib_table(lib_grid(uids, 3, 4, 0, order));
      CHECK(lib_check_same<ScenarioUid, StageUid, BlockUid>(t)
            == uids.size() * 3 * 4);
    }
    SUBCASE("stage column only")
    {
      const auto t = lib_table(lib_grid(uids, 0, 4, 0, order));
      CHECK(lib_check_same<ScenarioUid, StageUid, BlockUid>(t)
            == uids.size() * 4);
    }
    SUBCASE("no stage column")
    {
      const auto t = lib_table(lib_grid(uids, 3, 0, 5, order));
      CHECK(lib_check_same<ScenarioUid, StageUid, BlockUid>(t)
            == uids.size() * 3 * 5);
    }
  }
}

TEST_CASE("long_index_build - sorted == incremental, other arities")  // NOLINT
{
  const std::vector<int32_t> uids {2, 9, 5};
  for (const auto order :
       {LibOrder::canonical, LibOrder::key_outer, LibOrder::shuffled})
  {
    CAPTURE(static_cast<int>(order));
    SUBCASE("(Stage, Block)")
    {
      const auto t = lib_table(lib_grid(uids, 0, 6, 4, order));
      CHECK(lib_check_same<StageUid, BlockUid>(t) == uids.size() * 6 * 4);
    }
    SUBCASE("(Stage, Block) stage only")
    {
      const auto t = lib_table(lib_grid(uids, 0, 6, 0, order));
      CHECK(lib_check_same<StageUid, BlockUid>(t) == uids.size() * 6);
    }
    SUBCASE("(Scenario, Stage)")
    {
      const auto t = lib_table(lib_grid(uids, 4, 6, 0, order));
      CHECK(lib_check_same<ScenarioUid, StageUid>(t) == uids.size() * 4 * 6);
    }
    SUBCASE("(Scenario, Stage) stage only")
    {
      const auto t = lib_table(lib_grid(uids, 0, 6, 0, order));
      CHECK(lib_check_same<ScenarioUid, StageUid>(t) == uids.size() * 6);
    }
    SUBCASE("(Stage)")
    {
      const auto t = lib_table(lib_grid(uids, 0, 6, 0, order));
      CHECK(lib_check_same<StageUid>(t) == uids.size() * 6);
    }
  }
}

TEST_CASE("long_index_build - empty table")  // NOLINT
{
  const auto t = lib_table(LibRows {});
  REQUIRE(t->num_rows() == 0);
  CHECK(lib_check_same<ScenarioUid, StageUid, BlockUid>(t) == 0);
  CHECK(lib_check_same<StageUid, BlockUid>(t) == 0);
  CHECK(lib_check_same<ScenarioUid, StageUid>(t) == 0);
  CHECK(lib_check_same<StageUid>(t) == 0);

  auto [groups, mask] =
      UidToArrowIdx<ScenarioUid, StageUid, BlockUid>::make_arrow_uids_idx_long(
          t, LongIndexBuild::sorted);
  CHECK(groups.empty());
  CHECK((mask & kArrowSparseZeroFillBit) != 0);
}

TEST_CASE(  // NOLINT
    "long_index_build - sparse elements and uid subsets")
{
  // uid 5 has every (stage, block) key, uid 2 only some of them and in
  // reverse order, uid 1000 a single row; rows of the three interleave.
  const LibRows rows {
      .stage = {3, 1, 2, 2, 1, 3, 3, 1},
      .block = {2, 1, 2, 1, 2, 1, 2, 1},
      .uid = {5, 5, 2, 5, 5, 2, 1000, 2},
      .value = {1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0},
  };
  const auto t = lib_table(rows);
  CHECK(lib_check_same<StageUid, BlockUid>(t) == rows.uid.size());

  auto [groups, mask] =
      UidToArrowIdx<StageUid, BlockUid>::make_arrow_uids_idx_long(
          t, LongIndexBuild::sorted);
  REQUIRE(groups.size() == 3);
  using K = std::tuple<StageUid, BlockUid>;
  REQUIRE(groups.contains(2));
  const auto& g2 = groups.at(2);
  CHECK(g2->size() == 3);
  CHECK(g2->at(K {make_uid<Stage>(1), make_uid<Block>(1)}) == 7);
  CHECK(g2->at(K {make_uid<Stage>(2), make_uid<Block>(2)}) == 2);
  CHECK(g2->at(K {make_uid<Stage>(3), make_uid<Block>(1)}) == 5);
  REQUIRE(groups.contains(1000));
  CHECK(groups.at(1000)->size() == 1);
  CHECK(groups.at(1000)->at(K {make_uid<Stage>(3), make_uid<Block>(2)}) == 6);
  // The submap is sorted by key whatever the row order.
  REQUIRE(groups.contains(5));
  const auto& g5 = groups.at(5);
  CHECK(std::ranges::is_sorted(g5->begin(),
                               g5->end(),
                               [](const auto& a, const auto& b)
                               { return a.first < b.first; }));
}

TEST_CASE(  // NOLINT
    "long_index_build - duplicates throw and name the same row")
{
  SUBCASE("first duplicate in row order across uids")
  {
    // uid 1 duplicates its key at row 3, uid 2 at row 2: row order says
    // the error is uid 2, row 2 — even though the sorted build visits
    // uid 1 first.
    const LibRows rows {
        .stage = {1, 1, 1, 1},
        .block = {1, 1, 1, 1},
        .uid = {1, 2, 2, 1},
        .value = {1.0, 2.0, 3.0, 4.0},
    };
    const auto t = lib_table(rows);
    for (const auto build :
         {LongIndexBuild::sorted, LongIndexBuild::incremental})
    {
      CAPTURE(static_cast<int>(build));
      const gtopt::test::LogCapture logs;
      CHECK_THROWS_AS(
          (UidToArrowIdx<StageUid, BlockUid>::make_arrow_uids_idx_long(t,
                                                                       build)),
          std::runtime_error);
      CHECK(logs.contains("for uid 2 at row 2"));
      CHECK_FALSE(logs.contains("at row 3"));
    }
  }

  SUBCASE("a key three times reports its second row")
  {
    const LibRows rows {
        .scenario = {1, 1, 2, 1},
        .stage = {1, 1, 1, 1},
        .block = {1, 1, 1, 1},
        .uid = {4, 4, 4, 4},
        .value = {1.0, 2.0, 3.0, 4.0},
    };
    const auto t = lib_table(rows);
    for (const auto build :
         {LongIndexBuild::sorted, LongIndexBuild::incremental})
    {
      CAPTURE(static_cast<int>(build));
      const gtopt::test::LogCapture logs;
      CHECK_THROWS_AS((UidToArrowIdx<ScenarioUid, StageUid, BlockUid>::
                           make_arrow_uids_idx_long(t, build)),
                      std::runtime_error);
      CHECK(logs.contains("for uid 4 at row 1"));
    }
  }

  SUBCASE("every arity rejects duplicates in both builds")
  {
    const LibRows rows {
        .scenario = {1, 1},
        .stage = {2, 2},
        .uid = {8, 8},
        .value = {1.0, 2.0},
    };
    const auto t = lib_table(rows);
    for (const auto build :
         {LongIndexBuild::sorted, LongIndexBuild::incremental})
    {
      CAPTURE(static_cast<int>(build));
      CHECK_THROWS_AS(
          (UidToArrowIdx<ScenarioUid, StageUid>::make_arrow_uids_idx_long(
              t, build)),
          std::runtime_error);
      CHECK_THROWS_AS(
          (UidToArrowIdx<StageUid>::make_arrow_uids_idx_long(t, build)),
          std::runtime_error);
      CHECK_THROWS_AS(
          (UidToArrowIdx<StageUid, BlockUid>::make_arrow_uids_idx_long(t,
                                                                       build)),
          std::runtime_error);
    }
  }
}

TEST_CASE(  // NOLINT
    "long_index_build - large stage-outer table, both builds agree")
{
  // A scaled-down copy of the PNCP inflow layout (rows per uid written
  // stage-outer): the shape that made the incremental build quadratic.
  const std::vector<int32_t> uids {1, 2, 3, 4, 5, 6};
  const auto t = lib_table(lib_grid(uids, 8, 30, 6, LibOrder::stage_outer));
  CHECK(lib_check_same<ScenarioUid, StageUid, BlockUid>(t)
        == uids.size() * 8 * 30 * 6);
}
