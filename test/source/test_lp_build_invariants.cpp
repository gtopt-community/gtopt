// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_build_invariants.cpp
 * @brief     Invariants of the LP-build performance paths
 *
 * Covers the build-path caches and the parallel build modes:
 *  - `AmplVariable` run encoding of per-block column maps (`block_run`):
 *    resolves every block exactly as the copied `BIndexHolder` did;
 *  - `UcExpressionCache`: one parse per (name, expression), shared
 *    immutable AST, parse errors never cached, thread-safe under
 *    concurrent cell builds;
 *  - schedule Arrow-value cache (`InputTraits::resolve_sched_values`):
 *    same values as the per-access path, one pointer into the uid index's
 *    own ChunkedArray (no private copy, no float widening);
 *  - every `BuildMode` writes byte-identical LP files for a multi-scene,
 *    multi-phase case with user constraints, and a failing cell under
 *    `direct_parallel` propagates as an exception (no std::terminate).
 */

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <latch>
#include <map>
#include <random>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <arrow/api.h>
#include <doctest/doctest.h>
#include <gtopt/ampl_variable.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/input_traits.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/user_constraint_lp.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] BIndexHolder<ColIndex> make_cols(
    const std::vector<std::pair<int, int>>& entries)
{
  BIndexHolder<ColIndex> cols;
  for (const auto& [b, c] : entries) {
    cols[make_uid<Block>(b)] = ColIndex {c};
  }
  return cols;
}

/// `col_at` of the registry value equals the map lookup for every block
/// in [lo, hi] (absent blocks included).
void check_same_resolution(const BIndexHolder<ColIndex>& cols, int lo, int hi)
{
  const auto var = AmplVariable::from_block_cols(cols);
  for (int b = lo; b <= hi; ++b) {
    const auto buid = make_uid<Block>(b);
    const auto it = cols.find(buid);
    const auto got = var.col_at(buid);
    if (it == cols.end()) {
      CHECK_FALSE(got.has_value());
    } else {
      REQUIRE(got.has_value());
      CHECK(got.value_or(ColIndex {-1}) == it->second);
    }
  }
}

}  // namespace

TEST_CASE("AmplVariable block_run encodes contiguous per-block maps")  // NOLINT
{
  SUBCASE("empty map has no run and resolves nothing")
  {
    const BIndexHolder<ColIndex> cols;
    CHECK_FALSE(AmplVariable::block_run_of(cols).has_value());
    const auto var = AmplVariable::from_block_cols(cols);
    CHECK(var.block_run.count == 0);
    CHECK_FALSE(var.col_at(make_uid<Block>(1)).has_value());
  }

  SUBCASE("single block")
  {
    const auto cols = make_cols({{7, 42}});
    const auto run = AmplVariable::block_run_of(cols);
    REQUIRE(run.has_value());
    CHECK(run.value_or(AmplVariable::BlockColRun {}).count == 1);
    const auto var = AmplVariable::from_block_cols(cols);
    CHECK(var.block_cols.empty());
    check_same_resolution(cols, 0, 10);
  }

  SUBCASE("consecutive blocks, consecutive columns")
  {
    const auto cols = make_cols({{3, 10}, {4, 11}, {5, 12}, {6, 13}});
    const auto var = AmplVariable::from_block_cols(cols);
    CHECK(var.block_cols.empty());
    CHECK(var.block_run.count == 4);
    CHECK(var.block_run.col_stride == 1);
    check_same_resolution(cols, 0, 12);
  }

  SUBCASE("consecutive blocks, strided columns (interleaved cols)")
  {
    const auto cols = make_cols({{1, 5}, {2, 8}, {3, 11}});
    const auto var = AmplVariable::from_block_cols(cols);
    CHECK(var.block_cols.empty());
    CHECK(var.block_run.col_stride == 3);
    check_same_resolution(cols, -2, 8);
  }

  SUBCASE("descending columns (negative stride)")
  {
    const auto cols = make_cols({{1, 9}, {2, 7}, {3, 5}});
    const auto var = AmplVariable::from_block_cols(cols);
    CHECK(var.block_cols.empty());
    check_same_resolution(cols, 0, 5);
  }

  SUBCASE("gap in the block uids falls back to the map")
  {
    const auto cols = make_cols({{1, 5}, {2, 6}, {4, 7}});
    CHECK_FALSE(AmplVariable::block_run_of(cols).has_value());
    const auto var = AmplVariable::from_block_cols(cols);
    CHECK(var.block_run.count == 0);
    CHECK(var.block_cols.size() == 3);
    check_same_resolution(cols, 0, 6);
  }

  SUBCASE("irregular columns fall back to the map")
  {
    const auto cols = make_cols({{1, 5}, {2, 6}, {3, 8}});
    CHECK_FALSE(AmplVariable::block_run_of(cols).has_value());
    check_same_resolution(cols, 0, 5);
  }

  SUBCASE("randomised: run and map resolve identically")
  {
    // Fixed seed: a reproducible sequence is the point here.
    constexpr std::uint32_t seed = 20261206U;
    std::mt19937 rng(seed);  // NOLINT(bugprone-random-generator-seed)
    for (int trial = 0; trial < 500; ++trial) {
      const int n = static_cast<int>(rng() % 12U) + 1;
      const int first_block = static_cast<int>(rng() % 50U);
      const int first_col = static_cast<int>(rng() % 1000U);
      const int stride = static_cast<int>(rng() % 7U) - 3;
      const bool perturb = (rng() % 3U) == 0U;
      std::vector<std::pair<int, int>> entries;
      for (int i = 0; i < n; ++i) {
        int b = first_block + i;
        int c = first_col + (i * stride);
        if (perturb && i == n / 2) {
          if ((rng() % 2U) == 0U) {
            b += 1;  // may create a gap (or collide: map keeps one)
          } else {
            c += 1;  // breaks the progression
          }
        }
        entries.emplace_back(b, c);
      }
      check_same_resolution(
          make_cols(entries), first_block - 2, first_block + n + 2);
    }
  }

  SUBCASE("offset overload keeps the run and the offsets")
  {
    const auto cols = make_cols({{1, 20}, {2, 21}});
    BIndexHolder<double> offsets;
    offsets[make_uid<Block>(1)] = 1.5;
    auto var = AmplVariable::from_block_cols(cols);
    var.extras = std::make_unique<AmplVariable::Extras>(
        AmplVariable::Extras {.block_offsets = offsets});
    CHECK(var.col_at(make_uid<Block>(2)).value_or(ColIndex {-1})
          == ColIndex {21});
    CHECK(var.offset_at(make_uid<Block>(1)) == doctest::Approx(1.5));
    CHECK(var.offset_at(make_uid<Block>(2)) == doctest::Approx(0.0));
    // A block with a column is never a constant-only entry.
    CHECK_FALSE(var.constant_at(make_uid<Block>(1)).has_value());
  }
}

TEST_CASE("UcExpressionCache parses each expression once")  // NOLINT
{
  const PamplLimits limits {};

  SUBCASE("same key returns the same AST, parsed once")
  {
    UcExpressionCache cache;
    const auto a =
        cache.get_or_parse("c1", "generator('g1').generation <= 10", limits);
    const auto b =
        cache.get_or_parse("c1", "generator('g1').generation <= 10", limits);
    REQUIRE(a != nullptr);
    CHECK(a.get() == b.get());
    CHECK(cache.size() == 1);
    CHECK(cache.parse_count() == 1);
  }

  SUBCASE("name and expression both key the cache")
  {
    UcExpressionCache cache;
    const auto a =
        cache.get_or_parse("c1", "generator('g1').generation <= 10", limits);
    const auto b =
        cache.get_or_parse("c2", "generator('g1').generation <= 10", limits);
    const auto c =
        cache.get_or_parse("c1", "generator('g1').generation <= 20", limits);
    CHECK(a.get() != b.get());
    CHECK(a.get() != c.get());
    CHECK(cache.size() == 3);
    CHECK(cache.parse_count() == 3);
  }

  SUBCASE("a name that prefixes another is a different key")
  {
    UcExpressionCache cache;
    std::ignore =
        cache.get_or_parse("c1", "generator('g1').generation <= 1", limits);
    std::ignore =
        cache.get_or_parse("c", "generator('g1').generation <= 1", limits);
    std::ignore =
        cache.get_or_parse("c1", "generator('g1').generation <= 1 ", limits);
    CHECK(cache.size() == 3);
  }

  SUBCASE("parse errors propagate every time and are not cached")
  {
    UcExpressionCache cache;
    CHECK_THROWS(std::ignore = cache.get_or_parse(
                     "bad", "generator('g1').generation <=", limits));
    CHECK_THROWS(std::ignore = cache.get_or_parse(
                     "bad", "generator('g1').generation <=", limits));
    CHECK(cache.size() == 0);
    CHECK(cache.parse_count() == 0);
  }

  SUBCASE("AST outlives the cache while held")
  {
    std::shared_ptr<const ConstraintExpr> held;
    {
      UcExpressionCache cache;
      held =
          cache.get_or_parse("c1", "generator('g1').generation <= 10", limits);
    }
    REQUIRE(held != nullptr);
    CHECK(held.use_count() == 1);
    CHECK(held->name == "c1");
  }

  SUBCASE("concurrent lookups: one AST per key, every thread sees it")
  {
    constexpr int n_threads = 8;
    constexpr int n_keys = 64;
    constexpr int rounds = 20;
    UcExpressionCache cache;
    std::vector<std::vector<const ConstraintExpr*>> seen(
        n_threads, std::vector<const ConstraintExpr*>(n_keys, nullptr));
    std::atomic<int> mismatches {0};
    std::latch start(n_threads);
    {
      std::vector<std::jthread> threads;
      threads.reserve(n_threads);
      for (int t = 0; t < n_threads; ++t) {
        threads.emplace_back(
            [&, t]
            {
              start.arrive_and_wait();
              for (int r = 0; r < rounds; ++r) {
                for (int k = 0; k < n_keys; ++k) {
                  // Threads walk the keys in different orders.
                  const int key = ((k * (t + 1)) + r) % n_keys;
                  const auto ast = cache.get_or_parse(
                      std::format("c{}", key),
                      std::format("generator('g1').generation <= {}", key),
                      limits);
                  auto& slot = seen[t][key];
                  if (slot == nullptr) {
                    slot = ast.get();
                  } else if (slot != ast.get()) {
                    mismatches.fetch_add(1);
                  }
                }
              }
            });
      }
    }
    CHECK(mismatches.load() == 0);
    CHECK(cache.size() == n_keys);
    // Racing first parses may duplicate work, but never beyond one parse
    // per thread per key, and at least one per key.
    CHECK(cache.parse_count() >= n_keys);
    CHECK(cache.parse_count() <= static_cast<std::size_t>(n_keys * n_threads));
    for (int k = 0; k < n_keys; ++k) {
      for (int t = 1; t < n_threads; ++t) {
        CHECK(seen[t][k] == seen[0][k]);
      }
    }
  }
}

TEST_CASE("Schedule Arrow value cache matches the per-access path")  // NOLINT
{
  using TIdx = InputTraits::array_vector_uid_idx_v<StageUid>;

  SUBCASE("double column")
  {
    arrow::DoubleBuilder bld;
    REQUIRE(bld.AppendValues({1.5, 2.5, 3.5}).ok());
    std::shared_ptr<arrow::Array> arr;
    REQUIRE(bld.Finish(&arr).ok());
    const auto chunked = std::make_shared<arrow::ChunkedArray>(arr);
    const TIdx idx {InputTraits::arrow_array_uid_idx_t<StageUid> {
        chunked, nullptr, ArrowPresentMask {0}}};
    const auto cached = InputTraits::resolve_sched_values<double>(idx);
    REQUIRE(static_cast<bool>(cached));
    // A non-owning view of the very buffer the per-access path reads.
    const auto direct = sched_double_values(chunked);
    CHECK(cached.data == direct.values.data());
    for (std::int64_t i = 0; i < 3; ++i) {
      CHECK(cached.Value(i) == doctest::Approx(direct.Value(i)));
    }
  }

  SUBCASE("float column is not cached (no private widened copy)")
  {
    arrow::FloatBuilder bld;
    REQUIRE(bld.AppendValues({0.5F, 4.0F}).ok());
    std::shared_ptr<arrow::Array> arr;
    REQUIRE(bld.Finish(&arr).ok());
    const auto chunked = std::make_shared<arrow::ChunkedArray>(arr);
    const TIdx idx {InputTraits::arrow_array_uid_idx_t<StageUid> {
        chunked, nullptr, ArrowPresentMask {0}}};
    CHECK_FALSE(
        static_cast<bool>(InputTraits::resolve_sched_values<double>(idx)));
    // The per-access path still widens it.
    const auto widened = sched_double_values(chunked);
    CHECK(widened.Value(0) == doctest::Approx(0.5));
    CHECK(widened.Value(1) == doctest::Approx(4.0));
  }

  SUBCASE("the cache costs one pointer per schedule")
  {
    static_assert(sizeof(InputTraits::sched_values_t<double>)
                  == sizeof(const double*));
    static_assert(sizeof(InputTraits::sched_values_t<IntBool>)
                  == sizeof(const std::int32_t*));
  }

  SUBCASE("int32 column for an integer schedule")
  {
    arrow::Int32Builder bld;
    REQUIRE(bld.AppendValues({1, 0, 1}).ok());
    std::shared_ptr<arrow::Array> arr;
    REQUIRE(bld.Finish(&arr).ok());
    const auto chunked = std::make_shared<arrow::ChunkedArray>(arr);
    const TIdx idx {InputTraits::arrow_array_uid_idx_t<StageUid> {
        chunked, nullptr, ArrowPresentMask {0}}};
    const auto cached = InputTraits::resolve_sched_values<IntBool>(idx);
    REQUIRE(static_cast<bool>(cached));
    CHECK(cached.Value(1) == 0);
  }

  SUBCASE("type mismatch leaves the cache empty (per-access path throws)")
  {
    arrow::StringBuilder bld;
    REQUIRE(bld.Append("x").ok());
    std::shared_ptr<arrow::Array> arr;
    REQUIRE(bld.Finish(&arr).ok());
    const auto chunked = std::make_shared<arrow::ChunkedArray>(arr);
    const TIdx idx {InputTraits::arrow_array_uid_idx_t<StageUid> {
        chunked, nullptr, ArrowPresentMask {0}}};
    CHECK_FALSE(
        static_cast<bool>(InputTraits::resolve_sched_values<double>(idx)));
    CHECK_FALSE(
        static_cast<bool>(InputTraits::resolve_sched_values<IntBool>(idx)));
    CHECK_THROWS(std::ignore = sched_double_values(chunked));
  }

  SUBCASE("non-file schedules have no cache")
  {
    const TIdx idx {InputTraits::vector_uid_idx_t<StageUid> {}};
    CHECK_FALSE(
        static_cast<bool>(InputTraits::resolve_sched_values<double>(idx)));
    const TIdx null_arrow {InputTraits::arrow_array_uid_idx_t<StageUid> {
        nullptr, nullptr, ArrowPresentMask {0}}};
    CHECK_FALSE(static_cast<bool>(
        InputTraits::resolve_sched_values<double>(null_arrow)));
  }
}

namespace
{

/// 2 scenes x 4 phases (one stage each, 3 blocks per stage), 2 buses,
/// 3 generators, user constraints of several shapes.  @p extra_options is
/// spliced into `options` (leading comma included); @p file_scheds reads
/// g1's `pmax` and `gcost` from CSV files under the `input_directory` the
/// caller sets in @p extra_options.
[[nodiscard]] std::string multi_cell_uc_json(
    std::string_view build_mode,
    std::string_view extra_uc = {},
    std::string_view extra_options = {},
    bool file_scheds = false)
{
  std::string ucs = R"(
        {"uid": 1, "name": "cap_sum",
         "expression": "sum(generator('g1', 'g2').generation) <= 400"},
        {"uid": 2, "name": "cap_all",
         "expression": "sum(generator(all).generation) <= 500"},
        {"uid": 3, "name": "ramp_g1",
         "expression": "generator('g1').generation - generator('g1').generation_prev <= 300"},
        {"uid": 4, "name": "flow_cap",
         "expression": "line('l1').flow <= 250"})";
  if (!extra_uc.empty()) {
    ucs += ",\n";
    ucs += extra_uc;
  }
  return std::format(R"json({{
    "options": {{
      "build_mode": "{}"{},
      "model_options": {{
        "use_single_bus": false, "use_kirchhoff": true,
        "scale_objective": 1000, "demand_fail_cost": 1000
      }}
    }},
    "simulation": {{
      "block_array": [
        {{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}}, {{"uid": 3, "duration": 2}},
        {{"uid": 4, "duration": 1}}, {{"uid": 5, "duration": 1}}, {{"uid": 6, "duration": 2}},
        {{"uid": 7, "duration": 1}}, {{"uid": 8, "duration": 1}}, {{"uid": 9, "duration": 2}},
        {{"uid": 10, "duration": 1}}, {{"uid": 11, "duration": 1}}, {{"uid": 12, "duration": 2}}
      ],
      "stage_array": [
        {{"uid": 1, "first_block": 0, "count_block": 3, "chronological": true}},
        {{"uid": 2, "first_block": 3, "count_block": 3, "chronological": true}},
        {{"uid": 3, "first_block": 6, "count_block": 3, "chronological": true}},
        {{"uid": 4, "first_block": 9, "count_block": 3, "chronological": true}}
      ],
      "scenario_array": [
        {{"uid": 1, "probability_factor": 0.5}},
        {{"uid": 2, "probability_factor": 0.5}}
      ],
      "phase_array": [
        {{"uid": 1, "first_stage": 0, "count_stage": 1}},
        {{"uid": 2, "first_stage": 1, "count_stage": 1}},
        {{"uid": 3, "first_stage": 2, "count_stage": 1}},
        {{"uid": 4, "first_stage": 3, "count_stage": 1}}
      ],
      "scene_array": [
        {{"uid": 1, "first_scenario": 0, "count_scenario": 1}},
        {{"uid": 2, "first_scenario": 1, "count_scenario": 1}}
      ]
    }},
    "system": {{
      "name": "lp_build_invariants",
      "bus_array": [{{"uid": 1, "name": "b1"}}, {{"uid": 2, "name": "b2"}}],
      "generator_array": [
        {{"uid": 1, "name": "g1", "bus": "b1", "pmin": 0, "pmax": {}, "gcost": {}, "capacity": 300}},
        {{"uid": 2, "name": "g2", "bus": "b1", "pmin": 0, "pmax": 200, "gcost": 35, "capacity": 200}},
        {{"uid": 3, "name": "g3", "bus": "b2", "pmin": 0, "pmax": 100, "gcost": 50, "capacity": 100}}
      ],
      "demand_array": [
        {{"uid": 1, "name": "d2", "bus": "b2", "lmax": 180}}
      ],
      "line_array": [
        {{"uid": 1, "name": "l1", "bus_a": "b1", "bus_b": "b2",
          "reactance": 0.02, "tmax_ab": 300, "tmax_ba": 300}}
      ],
      "user_constraint_array": [{}
      ]
    }}
  }})json",
                     build_mode,
                     extra_options,
                     file_scheds ? R"("pmax_f")" : "300",
                     file_scheds ? R"("gcost_f")" : "20",
                     ucs);
}

/// Generator/pmax_f.csv (per stage and block) and Generator/gcost_f.csv
/// (per stage) for g1 (uid 1), with values that differ per cell.
void write_g1_file_scheds(const std::filesystem::path& input_dir)
{
  std::filesystem::create_directories(input_dir / "Generator");
  {
    std::ofstream out(input_dir / "Generator" / "pmax_f.csv");
    out << "stage,block,uid,value\n";
    for (int block = 1; block <= 12; ++block) {
      out << std::format("{},{},1,{:.1f}\n",
                         ((block - 1) / 3) + 1,
                         block,
                         150.0 + (10 * block));
    }
  }
  std::ofstream out(input_dir / "Generator" / "gcost_f.csv");
  out << "stage,uid,value\n";
  for (int stage = 1; stage <= 4; ++stage) {
    out << std::format("{},1,{:.1f}\n", stage, 18.0 + stage);
  }
}

[[nodiscard]] std::map<std::string, std::string> write_all_lps(
    const PlanningLP& planning_lp, const std::filesystem::path& dir)
{
  std::filesystem::create_directories(dir);
  REQUIRE(planning_lp.write_lp((dir / "lp").string()));
  std::map<std::string, std::string> files;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    std::ifstream in(entry.path(), std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    files.emplace(entry.path().filename().string(), ss.str());
  }
  return files;
}

[[nodiscard]] LpMatrixOptions named_lp_options()
{
  LpMatrixOptions flat_options;
  flat_options.row_with_names = true;
  flat_options.row_with_name_map = true;
  flat_options.col_with_names = true;
  flat_options.col_with_name_map = true;
  return flat_options;
}

}  // namespace

TEST_CASE("Every build mode writes identical LPs (multi-cell, UCs)")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("lp_build_modes");
  std::map<std::string, std::string> reference;
  for (const std::string_view mode :
       {"serial", "scene-parallel", "full-parallel", "direct-parallel"})
  {
    CAPTURE(mode);
    auto planning = parse_planning_json(multi_cell_uc_json(mode));
    const PlanningLP planning_lp(std::move(planning), named_lp_options());

    // 4 UCs x 8 cells share 4 ASTs.  Serial parses each exactly once;
    // concurrent first lookups may parse a key more than once (the first
    // insert wins), never more than once per cell.
    const auto& cache = planning_lp.simulation().uc_expression_cache();
    CHECK(cache.size() == 4);
    if (mode == "serial") {
      CHECK(cache.parse_count() == 4);
    } else {
      CHECK(cache.parse_count() >= 4);
      CHECK(cache.parse_count() <= 4 * 8);
    }

    const auto files = write_all_lps(planning_lp, root / std::string(mode));
    CHECK(files.size() == 8);
    if (reference.empty()) {
      reference = files;
      continue;
    }
    REQUIRE(files.size() == reference.size());
    for (const auto& [name, text] : reference) {
      CAPTURE(name);
      const auto it = files.find(name);
      REQUIRE(it != files.end());
      CHECK(it->second == text);
    }
  }
  std::filesystem::remove_all(root);
}

TEST_CASE(  // NOLINT
    "Schedule and UC-expression cache options off write identical LPs")
{
  // `input_options.schedule_value_cache` / `uc_expression_cache` = false
  // restore the legacy per-access schedule reads and per-cell UC parses;
  // every on/off combination, serial and direct-parallel, writes the same
  // LP files as the default (both on) serial build.
  const auto root = gtopt::test::unique_test_dir("lp_build_cache_opts");
  const auto input_dir = root / "input";
  write_g1_file_scheds(input_dir);

  std::map<std::string, std::string> reference;
  int run = 0;
  for (const std::string_view mode : {"serial", "direct-parallel"}) {
    for (const bool sched_cache : {true, false}) {
      for (const bool uc_cache : {true, false}) {
        CAPTURE(mode);
        CAPTURE(sched_cache);
        CAPTURE(uc_cache);
        const auto opts =
            std::format(R"(, "input_directory": "{}", "input_format": "csv",)"
                        R"( "input_options": {{"schedule_value_cache": {},)"
                        R"( "uc_expression_cache": {}}})",
                        input_dir.generic_string(),
                        sched_cache,
                        uc_cache);
        auto planning = parse_planning_json(
            multi_cell_uc_json(mode, {}, opts, /*file_scheds=*/true));
        CHECK(planning.options.input_options.effective_schedule_value_cache()
              == sched_cache);
        CHECK(planning.options.input_options.effective_uc_expression_cache()
              == uc_cache);
        const PlanningLP planning_lp(std::move(planning), named_lp_options());

        const auto& cache = planning_lp.simulation().uc_expression_cache();
        if (uc_cache) {
          CHECK(cache.size() == 4);
        } else {
          CHECK(cache.size() == 0);
          CHECK(cache.parse_count() == 0);
        }

        const auto files =
            write_all_lps(planning_lp, root / std::format("run{}", run++));
        CHECK(files.size() == 8);
        if (reference.empty()) {
          reference = files;
          // The file schedules reached the LP: it differs from the same
          // case with g1's inline pmax / gcost.
          const PlanningLP inline_lp(
              parse_planning_json(multi_cell_uc_json("serial")),
              named_lp_options());
          CHECK(write_all_lps(inline_lp, root / "inline") != reference);
          continue;
        }
        REQUIRE(files.size() == reference.size());
        for (const auto& [name, text] : reference) {
          CAPTURE(name);
          const auto it = files.find(name);
          REQUIRE(it != files.end());
          CHECK(it->second == text);
        }
      }
    }
  }
  std::filesystem::remove_all(root);
}

TEST_CASE("A failing cell propagates from every build mode")  // NOLINT
{
  // A malformed expression throws from every cell's UserConstraintLP
  // constructor: concurrently in the parallel modes.  direct_parallel must
  // rethrow it after the join instead of terminating the process.
  const std::string bad_uc =
      R"({"uid": 9, "name": "broken", "expression": "generator('g1').generation <="})";
  for (const std::string_view mode :
       {"serial", "scene-parallel", "full-parallel", "direct-parallel"})
  {
    CAPTURE(mode);
    CHECK_THROWS(
        [&]
        {
          auto planning = parse_planning_json(multi_cell_uc_json(mode, bad_uc));
          const PlanningLP planning_lp(std::move(planning), named_lp_options());
        }());
  }
}

TEST_CASE("SparseRow inserts in any order build the same map")  // NOLINT
{
  SUBCASE("ascending, descending, duplicate and mixed orders")
  {
    const std::vector<std::vector<int>> orders = {
        {0, 1, 2, 3, 4},
        {4, 3, 2, 1, 0},
        {2, 2, 2},
        {5, 1, 7, 1, 9, 0, 9, 3},
        {},
    };
    for (const auto& order : orders) {
      SparseRow row;
      SparseRow::cmap_t reference;
      double v = 1.0;
      for (const int c : order) {
        row[ColIndex {c}] += v;
        reference[ColIndex {c}] += v;
        v += 1.0;
      }
      REQUIRE(row.size() == reference.size());
      CHECK(std::ranges::equal(row.cmap, reference));
      CHECK(std::ranges::is_sorted(row.cmap | std::views::keys));
    }
  }

  SUBCASE("set_coeff overwrites, operator[] accumulates")
  {
    SparseRow row;
    row.set_coeff(ColIndex {3}, 1.0).set_coeff(ColIndex {1}, 2.0);
    row.set_coeff(ColIndex {3}, 5.0);
    row[ColIndex {7}] = 4.0;
    row[ColIndex {7}] += 1.0;
    CHECK(row.size() == 3);
    CHECK(row.get_coeff(ColIndex {1}) == doctest::Approx(2.0));
    CHECK(row.get_coeff(ColIndex {3}) == doctest::Approx(5.0));
    CHECK(row.get_coeff(ColIndex {7}) == doctest::Approx(5.0));
  }

  SUBCASE("randomised against a plain flat_map")
  {
    constexpr std::uint32_t seed = 7U;
    std::mt19937 rng(seed);  // NOLINT(bugprone-random-generator-seed)
    for (int trial = 0; trial < 200; ++trial) {
      SparseRow row;
      SparseRow::cmap_t reference;
      const int n = static_cast<int>(rng() % 40U);
      int next = 0;
      for (int i = 0; i < n; ++i) {
        // Mostly ascending (the build pattern), sometimes anywhere.
        const int c = (rng() % 4U) == 0U
            ? static_cast<int>(rng() % 64U)
            : (next += 1 + static_cast<int>(rng() % 3U));
        const double val = static_cast<double>(rng() % 100U) - 50.0;
        row[ColIndex {c}] += val;
        reference[ColIndex {c}] += val;
      }
      CHECK(std::ranges::equal(row.cmap, reference));
    }
  }
}
