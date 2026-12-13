// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_output_plan.cpp
 * @brief     `output_plan = capture`: the replayed output equals the live
 *            `add_to_output` visit and the rebuilt-collections write-out
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 *  - OutputContext level: every emit kind (index sol / rc / dual with
 *    every factor family, ST and T preludes, GSTB, column-list sums,
 *    precomputed values, integer snap + dense) captured, optionally
 *    compressed, replayed — equal to the live collection;
 *  - emits a plan cannot express taint the element type (solution reads,
 *    st-scaled duals, dual-derived values, simulation registries) or the
 *    whole plan (`system_context()`);
 *  - SystemLP level: `capture` writes the same Parquet tables as the
 *    resident collections and the `rebuild` path, per_phase and
 *    per_scene, under `off` + drop and `compress`, after an eviction
 *    (rebuild fallback) and after an evict + rehydrate + drop cycle
 *    (replay again).
 */

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/output_context.hpp>
#include <gtopt/output_plan.hpp>
#include <gtopt/output_scene_sink.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/spill_store.hpp>
#include <gtopt/system_lp.hpp>
#include <parquet/arrow/reader.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

auto opl_simulation() -> Simulation
{
  return Simulation {
      .block_array =
          {
              {.uid = Uid {1}, .duration = 1.0},
              {.uid = Uid {2}, .duration = 2.5},
              {.uid = Uid {3}, .duration = 3.0},
              {.uid = Uid {4}, .duration = 1.5},
          },
      .stage_array =
          {
              {.uid = Uid {1}, .first_block = 0, .count_block = 2},
              {.uid = Uid {2}, .first_block = 2, .count_block = 2},
          },
      .scenario_array =
          {
              {.uid = Uid {3}, .probability_factor = 0.25},
              {.uid = Uid {5}, .probability_factor = 0.75},
          },
  };
}

/// Two buses, a line (its output reads the solution: kept resident and
/// visited live), a cheap and an expandable generator (ST / T capacity
/// streams), two demands.
auto opl_system() -> System
{
  return System {
      .name = "OutputPlan",
      .bus_array =
          {
              {.uid = Uid {1}, .name = "b1"},
              {.uid = Uid {2}, .name = "b2"},
          },
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .capacity = 120.0,
              },
              {
                  .uid = Uid {2},
                  .name = "d2",
                  .bus = Uid {2},
                  .capacity = 180.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {7},
                  .name = "g_cheap",
                  .bus = Uid {1},
                  .gcost = 12.345678901,
                  .capacity = 200.0,
              },
              {
                  .uid = Uid {101333},
                  .name = "g_exp",
                  .bus = Uid {2},
                  .gcost = 47.6543210987,
                  .capacity = 20.0,
                  .expcap = 200.0,
                  .expmod = 1.0,
                  .annual_capcost = 10.0,
              },
          },
      .line_array =
          {
              {
                  .uid = Uid {1},
                  .name = "l12",
                  .bus_a = Uid {1},
                  .bus_b = Uid {2},
                  .voltage = 220.0,
                  .reactance = 0.1,
                  .tmax_ba = 90.0,
                  .tmax_ab = 90.0,
                  .capacity = 90.0,
              },
          },
  };
}

auto opl_options(const fs::path& dir, OutputPartition partition)
    -> PlanningOptions
{
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 1000.0;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.use_single_bus = false;
  popts.model_options.use_kirchhoff = true;
  popts.output_directory = dir.string();
  popts.output_format = DataFormat::parquet;
  popts.output_partition = partition;
  return popts;
}

// ── OutputContext level ────────────────────────────────────────────────

using STKey = std::tuple<ScenarioUid, StageUid>;

constexpr std::array<std::tuple<int, int, int>, 8> opl_grid {{
    {3, 1, 1},
    {3, 1, 2},
    {3, 2, 3},
    {3, 2, 4},
    {5, 1, 1},
    {5, 1, 2},
    {5, 2, 3},
    {5, 2, 4},
}};

template<typename Value, typename Make>
auto opl_stb(Make make) -> STBIndexHolder<Value>
{
  STBIndexHolder<Value> h;
  int k = 0;
  for (const auto& [s, t, b] : opl_grid) {
    h[STKey {make_uid<Scenario>(s), make_uid<Stage>(t)}][make_uid<Block>(b)] =
        make(k++);
  }
  return h;
}

/// Every emit kind, LP indices spread over the whole LP.
void opl_emit_all(OutputContext& oc, int ncols, int nrows)
{
  const Id id {Uid {11}, "e11"};
  const Id id2 {Uid {12}, "e12"};
  const auto col = [ncols](int k) { return ColIndex {((k * 3) + 1) % ncols}; };
  const auto row = [nrows](int k) { return RowIndex {((k * 5) + 2) % nrows}; };

  const auto stb_cols = opl_stb<ColIndex>(col);
  const auto stb_rows = opl_stb<RowIndex>(row);
  oc.add_col_sol("Generator", "generation", id, stb_cols);
  oc.add_col_cost("Generator", "generation", id, stb_cols);
  oc.add_row_dual("Bus", "balance", id, stb_rows);
  oc.add_row_dual_raw("Bus", "raw", id, stb_rows);
  oc.add_col_sol("Generator", "generation", id2, stb_cols);

  GSTBIndexHolder<ColIndex> gstb_cols;
  GSTBIndexHolder<RowIndex> gstb_rows;
  int k = 0;
  for (const auto& [s, t, b] : opl_grid) {
    gstb_cols[{make_uid<Scenario>(s), make_uid<Stage>(t), make_uid<Block>(b)}] =
        col(k + 2);
    gstb_rows[{make_uid<Scenario>(s), make_uid<Stage>(t), make_uid<Block>(b)}] =
        row(k + 3);
    ++k;
  }
  oc.add_col_sol("Demand", "gstb", id, gstb_cols);
  oc.add_col_cost("Demand", "gstb", id, gstb_cols);
  oc.add_row_dual("Demand", "gstb", id, gstb_rows);

  STIndexHolder<ColIndex> st_cols;
  STIndexHolder<RowIndex> st_rows;
  TIndexHolder<ColIndex> t_cols;
  TIndexHolder<RowIndex> t_rows;
  k = 0;
  for (const int s : {3, 5}) {
    for (const int t : {1, 2}) {
      st_cols[STKey {make_uid<Scenario>(s), make_uid<Stage>(t)}] = col(k + 4);
      st_rows[STKey {make_uid<Scenario>(s), make_uid<Stage>(t)}] = row(k + 5);
      ++k;
    }
  }
  for (const int t : {1, 2}) {
    t_cols[make_uid<Stage>(t)] = col(t + 6);
    t_rows[make_uid<Stage>(t)] = row(t + 7);
  }
  oc.add_col_sol("Generator", "capainst", id, st_cols);
  oc.add_col_cost("Generator", "capainst", id, st_cols);
  oc.add_row_dual("Generator", "capainst", id, st_rows);
  oc.add_col_sol("Generator", "expmod", id, t_cols);
  oc.add_col_cost("Generator", "expmod", id, t_cols);
  oc.add_row_dual("Generator", "expmod", id, t_rows);

  // Column-list sum (aggregated line flow).
  const auto sums = opl_stb<std::vector<ColIndex>>(
      [&](int i)
      { return std::vector<ColIndex> {col(i), col(i + 9), col(i + 17)}; });
  oc.add_col_sol("Line", "flow", id, sums);

  // Precomputed values (element data).
  const auto values =
      opl_stb<double>([](int i) { return (0.1 * i) - 0.35 + (i * 1e-9); });
  oc.add_col_sol_values("Demand", "fixed", id, values);
  oc.add_col_cost_values("Generator", "fixed", id, values);
  oc.add_row_dual_values("Demand", "fixed", id, values);

  // Integer stream: dense + snapped.
  oc.add_col_sol_integer("Commitment", "status", id, stb_cols);
  oc.add_col_sol_integer(
      "Commitment", "relaxed", id, stb_cols, /*relaxed=*/true);

  // A negative uid: written as -1 with a `uid:-1` label.
  oc.add_col_sol("Generator", "generation", Id {Uid {-1}, "x"}, stb_cols);
}

void opl_check_same(const OutputContext& live, const OutputContext& rep)
{
  const auto& a = live.fields();
  const auto& b = rep.fields();
  REQUIRE(a.size() == b.size());
  for (const auto& [key, fa] : a) {
    CAPTURE(std::string(key[0]));
    CAPTURE(std::string(key[1]));
    CAPTURE(std::string(key[2]));
    const auto it = b.find(key);
    REQUIRE(it != b.end());
    const auto& fb = it->second;
    REQUIRE(fa.size() == fb.size());
    for (std::size_t i = 0; i < fa.size(); ++i) {
      const auto& ea = fa[i];
      const auto& eb = fb[i];
      CHECK(ea.uid == eb.uid);
      CHECK(ea.name == eb.name);
      CHECK(ea.dense == eb.dense);
      REQUIRE(ea.prelude != nullptr);
      REQUIRE(eb.prelude != nullptr);
      CHECK(ea.prelude->stage_uids == eb.prelude->stage_uids);
      CHECK(ea.prelude->scenario_uids == eb.prelude->scenario_uids);
      CHECK(ea.prelude->block_uids == eb.prelude->block_uids);
      REQUIRE(ea.entries.size() == eb.entries.size());
      for (std::size_t j = 0; j < ea.entries.size(); ++j) {
        CHECK(ea.entries[j].first == eb.entries[j].first);
        CHECK(ea.entries[j].second
              == doctest::Approx(eb.entries[j].second).epsilon(1e-12));
      }
    }
  }
}

struct OplCell
{
  PlanningOptionsLP options;
  Simulation simulation;
  System system;  ///< outlives `system_lp` (it keeps a reference)
  SimulationLP simulation_lp;
  SystemLP system_lp;

  explicit OplCell(const PlanningOptions& popts)
      : options(popts)
      , simulation(opl_simulation())
      , system(opl_system())
      , simulation_lp(simulation, options)
      , system_lp(system, simulation_lp)
  {
  }
};

auto opl_context(SystemLP& sys) -> OutputContext
{
  return OutputContext(sys.system_context(),
                       sys.linear_interface(),
                       sys.scene().uid(),
                       sys.phase().uid(),
                       /*is_continuous_phase=*/false);
}

auto opl_capture_all(SystemLP& sys, OutputPlan& plan, int ncols, int nrows)
    -> bool
{
  OutputContext cap(sys.system_context(),
                    sys.linear_interface(),
                    sys.scene().uid(),
                    sys.phase().uid(),
                    /*is_continuous_phase=*/false,
                    plan);
  CHECK(cap.capturing());
  opl_emit_all(cap, ncols, nrows);
  plan.types.push_back(OutputPlan::TypeSegment {
      .stream_begin = 0,
      .stream_end = static_cast<std::uint32_t>(plan.streams.size()),
      .count = 1,
      .planned = true,
  });
  return !cap.plan_read_taint() && !cap.plan_ctx_taint();
}

}  // namespace

TEST_CASE("output plan: every emit kind replays as collected live")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("output_plan_emit");
  OplCell cell(opl_options(dir, OutputPartition::per_phase));
  auto& sys = cell.system_lp;
  REQUIRE(sys.linear_interface().resolve().has_value());
  const auto ncols = static_cast<int>(sys.linear_interface().get_numcols());
  const auto nrows = static_cast<int>(sys.linear_interface().get_numrows());
  REQUIRE(ncols > 20);
  REQUIRE(nrows > 10);

  auto live = opl_context(sys);
  opl_emit_all(live, ncols, nrows);
  REQUIRE(live.fields().size() > 15);

  OutputPlan plan;
  REQUIRE(opl_capture_all(sys, plan, ncols, nrows));
  CHECK(plan.usable);
  CHECK_FALSE(plan.streams.empty());
  CHECK_FALSE(plan.sum_cols.empty());
  CHECK_FALSE(plan.values.empty());

  SUBCASE("resident plan")
  {
    auto rep = opl_context(sys);
    rep.replay(plan, 0);
    opl_check_same(live, rep);
  }

  SUBCASE("compressed and expanded plan")
  {
    const auto resident = plan.bytes();
    plan.compress(CompressionCodec::zstd, /*checksum=*/true);
    CHECK(plan.compressed());
    CHECK(plan.slots.empty());
    CHECK(plan.refs.empty());
    CHECK(plan.bytes() < resident);
    plan.expand();
    CHECK_FALSE(plan.compressed());
    auto rep = opl_context(sys);
    rep.replay(plan, 0);
    opl_check_same(live, rep);
  }

  fs::remove_all(dir);
}

TEST_CASE("output plan: emits a plan cannot express taint")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("output_plan_taint");
  OplCell cell(opl_options(dir, OutputPartition::per_phase));
  auto& sys = cell.system_lp;
  OutputPlan plan;
  OutputContext cap(sys.system_context(),
                    sys.linear_interface(),
                    sys.scene().uid(),
                    sys.phase().uid(),
                    /*is_continuous_phase=*/false,
                    plan);
  const Id id {Uid {1}, "e"};

  SUBCASE("solution reads")
  {
    CHECK(cap.primal(ColIndex {0}) == 0.0);
    CHECK(cap.plan_read_taint());
    cap.reset_plan_taint();
    CHECK(cap.dual(RowIndex {0}) == 0.0);
    CHECK(cap.plan_read_taint());
    cap.reset_plan_taint();
    CHECK(cap.cost(ColIndex {0}) == 0.0);
    CHECK(cap.plan_read_taint());
    cap.reset_plan_taint();
    CHECK_FALSE(cap.has_row_duals());
    CHECK(cap.plan_read_taint());
    cap.reset_plan_taint();
    CHECK_FALSE(cap.has_col_costs());
    CHECK(cap.plan_read_taint());
    CHECK_FALSE(cap.plan_ctx_taint());
  }

  SUBCASE("st-scaled duals, dual-derived values, simulation")
  {
    const auto rows = opl_stb<RowIndex>([](int i) { return RowIndex {i}; });
    STIndexHolder<double> st_scale;
    st_scale[STKey {make_uid<Scenario>(3), make_uid<Stage>(1)}] = 2.0;
    cap.add_row_dual("Battery", "energy", id, rows, st_scale);
    CHECK(cap.plan_read_taint());
    CHECK(plan.streams.empty());
    cap.reset_plan_taint();
    const auto values = opl_stb<double>([](int i) { return 1.0 * i; });
    cap.add_dual_derived_values("Bus", "derived", id, values);
    CHECK(cap.plan_read_taint());
    cap.reset_plan_taint();
    (void)cap.simulation();
    CHECK(cap.plan_read_taint());
    CHECK_FALSE(cap.plan_ctx_taint());
    // Cell scene / phase are plain data.
    cap.reset_plan_taint();
    CHECK(cap.cell_scene().uid() == sys.scene().uid());
    CHECK(cap.cell_phase().uid() == sys.phase().uid());
    CHECK_FALSE(cap.plan_read_taint());
  }

  SUBCASE("system_context taints the whole plan")
  {
    (void)cap.system_context();
    CHECK(cap.plan_ctx_taint());
    cap.reset_plan_taint();
    CHECK_FALSE(cap.plan_ctx_taint());
  }

  SUBCASE("deferred errors are not recorded")
  {
    cap.add_deferred_error("x");
    CHECK(cap.plan_read_taint());
    CHECK(cap.deferred_errors().empty());
  }

  fs::remove_all(dir);
}

TEST_CASE("output plan: block slot decoding inverts flat_sparse")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("output_plan_decode");
  OplCell cell(opl_options(dir, OutputPartition::per_phase));
  const auto& sc = cell.system_lp.system_context();
  const auto stb = opl_stb<double>([](int i) { return 1.0 + i; });
  const auto entries = sc.flat_sparse(stb, [](double v) { return v; });
  REQUIRE(entries.size() == opl_grid.size());
  for (const auto& [slot, v] : entries) {
    const auto k = static_cast<std::size_t>(v - 1.0);
    const auto [s, t, b] = opl_grid[k];
    const auto c = sc.decode_block_slot(slot);
    CHECK(c.si == (s == 3 ? 0U : 1U));
    CHECK(c.stage_pos == (t == 1 ? 0U : 1U));
    CHECK(c.bi == static_cast<std::size_t>((b - 1) % 2));
  }
  STIndexHolder<double> st;
  st[STKey {make_uid<Scenario>(5), make_uid<Stage>(2)}] = 1.0;
  const auto st_entries = sc.flat_sparse(st, [](double v) { return v; });
  REQUIRE(st_entries.size() == 1);
  const auto [si, ti] = sc.decode_stage_slot(st_entries.front().first);
  CHECK(si == 1U);
  CHECK(ti == 1U);
  fs::remove_all(dir);
}

// ── SystemLP level ─────────────────────────────────────────────────────

namespace
{

enum class OplMode : std::uint8_t
{
  kept,  ///< collections resident (no drop)
  rebuild,  ///< drop + throw-away flatten at write-out
  capture,  ///< drop + replay the plan
  compress,  ///< low_memory compress + capture
  evicted,  ///< compress + capture, fully evicted before write (fallback)
  rehydrated,  ///< compress + capture, evicted, rebuilt, dropped again
};

auto opl_read(const fs::path& file) -> std::shared_ptr<arrow::Table>
{
  auto in = arrow::io::ReadableFile::Open(file.string());
  REQUIRE(in.ok());
  auto reader = parquet::arrow::OpenFile(*in, arrow::default_memory_pool());
  REQUIRE(reader.ok());
  auto table = (*reader)->ReadTable();
  REQUIRE(table.ok());
  auto combined = (*table)->CombineChunks();
  REQUIRE(combined.ok());
  return *combined;
}

struct OplWritten
{
  fs::path dir;
  bool had_plan {false};
  bool plan_compressed {false};
  bool plan_fully_packed {false};
  bool plan_spilled {false};
  std::size_t spill_files_before_write {0};
  std::size_t spill_files_after_write {0};
  bool plan_freed {false};
  std::size_t planned_types {0};
  std::size_t live_types {0};
};

auto opl_count_files(const fs::path& dir) -> std::size_t
{
  std::size_t n = 0;
  if (fs::exists(dir)) {
    for (const auto& e : fs::recursive_directory_iterator(dir)) {
      n += e.is_regular_file() ? 1 : 0;
    }
  }
  return n;
}

auto opl_write(OplMode mode,
               OutputPartition partition,
               ResidentStorage storage = ResidentStorage::memory,
               SpillStore* store = nullptr) -> OplWritten
{
  const auto dir = gtopt::test::unique_test_dir("output_plan_write");
  const PlanningOptionsLP options(opl_options(dir, partition));
  const auto simulation = opl_simulation();
  SimulationLP simulation_lp(simulation, options);
  LpMatrixOptions flat_opts;
  switch (mode) {
    case OplMode::kept:
      break;
    case OplMode::rebuild:
      flat_opts.drop_disposable_collections = true;
      flat_opts.output_plan = OutputPlanMode::rebuild;
      break;
    case OplMode::capture:
      flat_opts.drop_disposable_collections = true;
      flat_opts.output_plan = OutputPlanMode::capture;
      break;
    case OplMode::compress:
    case OplMode::evicted:
    case OplMode::rehydrated:
      flat_opts.low_memory_mode = LowMemoryMode::compress;
      flat_opts.output_plan = OutputPlanMode::capture;
      break;
  }
  flat_opts.output_plan_storage = storage;
  flat_opts.spill_store = store;
  const auto system = opl_system();
  SystemLP sys(system, simulation_lp, flat_opts);
  OplWritten out {.dir = dir};
  out.had_plan = sys.output_plan() != nullptr;
  out.plan_compressed = out.had_plan && sys.output_plan()->compressed();
  out.plan_fully_packed = out.had_plan && sys.output_plan()->fully_packed;
  out.plan_spilled = out.had_plan && !sys.output_plan()->spilled.empty();
  if (out.had_plan) {
    for (const auto& seg : sys.output_plan()->types) {
      if (seg.count == 0) {
        continue;
      }
      ++(seg.planned ? out.planned_types : out.live_types);
    }
  }
  REQUIRE(sys.linear_interface().resolve().has_value());
  if (mode == OplMode::evicted || mode == OplMode::rehydrated) {
    sys.clear_collections_for_eviction();
    CHECK_FALSE(sys.collections_resident());
  }
  if (mode == OplMode::rehydrated) {
    sys.rebuild_collections_if_needed();
    sys.clear_disposable_collections();
  }

  // The blob is written by the store's background thread: count it once
  // the queue is drained.
  if (store != nullptr) {
    store->drain();
  }
  out.spill_files_before_write =
      store != nullptr ? opl_count_files(store->dir()) : 0;
  if (partition == OutputPartition::per_scene) {
    const auto scene = Uid {sys.scene().uid()};
    const auto phase = Uid {sys.phase().uid()};
    OutputSceneSink sink("parquet", "zstd", {phase});
    sink.begin_cell(scene, phase);
    sys.write_out(&sink);
    sink.cell_done(scene, phase);
    sink.finish();
  } else {
    sys.write_out();
  }
  out.plan_freed = sys.output_plan() == nullptr;
  out.spill_files_after_write =
      store != nullptr ? opl_count_files(store->dir()) : 0;
  return out;
}

void opl_compare_dirs(const fs::path& ref, const fs::path& got)
{
  std::size_t files = 0;
  for (const auto& e : fs::recursive_directory_iterator(ref)) {
    if (!e.is_regular_file() || e.path().extension() != ".parquet") {
      continue;
    }
    const auto rel = fs::relative(e.path(), ref);
    CAPTURE(rel.string());
    REQUIRE(fs::exists(got / rel));
    const auto a = opl_read(e.path());
    const auto b = opl_read(got / rel);
    REQUIRE(a->schema()->Equals(*b->schema()));
    REQUIRE(a->num_rows() == b->num_rows());
    CHECK(a->Equals(*b));
    ++files;
  }
  // No extra files either.
  std::size_t got_files = 0;
  for (const auto& e : fs::recursive_directory_iterator(got)) {
    if (e.is_regular_file() && e.path().extension() == ".parquet") {
      ++got_files;
    }
  }
  CHECK(got_files == files);
  CHECK(files > 8);
}

}  // namespace

TEST_CASE(
    "output plan: capture writes the same tables as rebuild and kept")  // NOLINT
{
  for (const auto partition :
       {OutputPartition::per_phase, OutputPartition::per_scene})
  {
    CAPTURE(static_cast<int>(partition));
    const auto stats0 = SystemLP::output_plan_stats();
    const auto kept = opl_write(OplMode::kept, partition);
    const auto rebuilt = opl_write(OplMode::rebuild, partition);
    const auto captured = opl_write(OplMode::capture, partition);
    CHECK_FALSE(kept.had_plan);
    CHECK_FALSE(rebuilt.had_plan);
    CHECK(captured.had_plan);
    CHECK_FALSE(captured.plan_compressed);
    CHECK(captured.plan_freed);
    // Bus / Demand replay; Line (signed flow from primal reads) is live.
    CHECK(captured.planned_types > 0);
    CHECK(captured.live_types > 0);
    const auto stats1 = SystemLP::output_plan_stats();
    CHECK(stats1.captured == stats0.captured + 1);
    CHECK(stats1.replayed == stats0.replayed + 1);
    CHECK(stats1.fallback == stats0.fallback);
    CHECK(stats1.bytes > stats0.bytes);

    opl_compare_dirs(kept.dir, rebuilt.dir);
    opl_compare_dirs(kept.dir, captured.dir);
    fs::remove_all(kept.dir);
    fs::remove_all(rebuilt.dir);
    fs::remove_all(captured.dir);
  }
}

TEST_CASE(
    "output plan: every planned type replays exactly its live streams")  // NOLINT
{
  // Per element type: the replay of a planned type must produce the SAME
  // set of (class, field, kind) streams, element by element, as its live
  // `add_to_output` visit — a stream the capture misses (or adds) fails
  // here instead of silently vanishing from the output.
  const auto dir = gtopt::test::unique_test_dir("output_plan_types");
  OplCell cell(opl_options(dir, OutputPartition::per_phase));
  auto& sys = cell.system_lp;
  REQUIRE(sys.linear_interface().resolve().has_value());

  const auto plan = sys.build_output_plan();
  REQUIRE(plan != nullptr);
  REQUIRE(plan->usable);

  auto live = opl_context(sys);
  auto rep = opl_context(sys);
  const auto& colls = sys.collections();
  using Colls = std::remove_cvref_t<decltype(colls)>;
  std::size_t planned = 0;
  std::size_t kept_live = 0;
  [&]<std::size_t... I>(std::index_sequence<I...> /*seq*/)
  {
    const auto one =
        [&]<std::size_t J>(std::integral_constant<std::size_t, J> /*j*/)
    {
      const auto& seg = plan->types[J];
      if (!seg.planned) {
        // A type visited live records nothing.
        CHECK(seg.stream_begin == seg.stream_end);
        kept_live += std::get<J>(colls).size() > 0 ? 1 : 0;
        return;
      }
      planned += std::get<J>(colls).size() > 0 ? 1 : 0;
      for (const auto& e : std::get<J>(colls).elements()) {
        using T = std::remove_cvref_t<decltype(e)>;
        if constexpr (HasAddToOutput<T>) {
          (void)e.add_to_output(live);
        }
      }
      rep.replay(*plan, J);
    };
    (one(std::integral_constant<std::size_t, I> {}), ...);
  }(std::make_index_sequence<std::tuple_size_v<Colls>> {});

  CHECK(planned > 0);
  CHECK(kept_live > 0);  // the line
  // Same keys both ways, same entries.
  opl_check_same(live, rep);
 // The constant streams of a planned type are there (review:
  // `Generator/srmc_sol` went missing when the plan was freed early).
  const OutputContext::ClassFieldName srmc {"Generator", "srmc", "sol"};
  CHECK(live.fields().contains(srmc));
  CHECK(rep.fields().contains(srmc));
  fs::remove_all(dir);
}

TEST_CASE("output plan: low_memory compress, eviction and reload")  // NOLINT
{
  for (const auto partition :
       {OutputPartition::per_phase, OutputPartition::per_scene})
  {
    CAPTURE(static_cast<int>(partition));
    const auto kept = opl_write(OplMode::kept, partition);

    SUBCASE("compressed plan replays")
    {
      const auto s0 = SystemLP::output_plan_stats();
      const auto got = opl_write(OplMode::compress, partition);
      CHECK(got.had_plan);
      CHECK(got.plan_compressed);
      CHECK(SystemLP::output_plan_stats().replayed == s0.replayed + 1);
      opl_compare_dirs(kept.dir, got.dir);
      fs::remove_all(got.dir);
    }
    SUBCASE("evicted cell falls back to the rebuild")
    {
      const auto s0 = SystemLP::output_plan_stats();
      const auto got = opl_write(OplMode::evicted, partition);
      CHECK(got.had_plan);
      CHECK(SystemLP::output_plan_stats().fallback == s0.fallback + 1);
      opl_compare_dirs(kept.dir, got.dir);
      fs::remove_all(got.dir);
    }
    SUBCASE("evicted, rehydrated and dropped cell replays")
    {
      const auto s0 = SystemLP::output_plan_stats();
      const auto got = opl_write(OplMode::rehydrated, partition);
      CHECK(SystemLP::output_plan_stats().replayed == s0.replayed + 1);
      opl_compare_dirs(kept.dir, got.dir);
      fs::remove_all(got.dir);
    }
    fs::remove_all(kept.dir);
  }
}

TEST_CASE("output plan: option parses and defaults to capture")  // NOLINT
{
  PlanningOptions popts;
  CHECK(PlanningOptionsLP(popts).output_plan() == OutputPlanMode::capture);
  popts.lp_matrix_options.output_plan = OutputPlanMode::rebuild;
  CHECK(PlanningOptionsLP(popts).output_plan() == OutputPlanMode::rebuild);
  CHECK(enum_from_name<OutputPlanMode>("rebuild").value_or(
            OutputPlanMode::capture)
        == OutputPlanMode::rebuild);
  CHECK(enum_from_name<OutputPlanMode>("capture").value_or(
            OutputPlanMode::rebuild)
        == OutputPlanMode::capture);
  CHECK(enum_name(OutputPlanMode::rebuild) == "rebuild");
  CHECK(enum_name(OutputPlanMode::capture) == "capture");
  LpMatrixOptions a;
  LpMatrixOptions b;
  b.output_plan = OutputPlanMode::rebuild;
  a.merge(b);
  CHECK(a.output_plan.value_or(OutputPlanMode::capture)
        == OutputPlanMode::rebuild);
}

TEST_CASE(
    "output plan: a dropping cell captures unless rebuild is set")  // NOLINT
{
  // LpMatrixOptions.output_plan unset: the planning option decides
  // (default capture); `rebuild` at either level keeps the old path.
  for (const auto planning_mode : {std::optional<OutputPlanMode> {},
                                   std::optional {OutputPlanMode::rebuild}})
  {
    for (const auto cell_mode : {std::optional<OutputPlanMode> {},
                                 std::optional {OutputPlanMode::rebuild},
                                 std::optional {OutputPlanMode::capture}})
    {
      const auto dir = gtopt::test::unique_test_dir("output_plan_default");
      auto popts = opl_options(dir, OutputPartition::per_phase);
      popts.lp_matrix_options.output_plan = planning_mode;
      const PlanningOptionsLP options(popts);
      const auto simulation = opl_simulation();
      SimulationLP simulation_lp(simulation, options);
      LpMatrixOptions flat_opts;
      flat_opts.drop_disposable_collections = true;
      flat_opts.output_plan = cell_mode;
      const auto system = opl_system();
      const SystemLP sys(system, simulation_lp, flat_opts);
      const auto mode =
          cell_mode.value_or(planning_mode.value_or(OutputPlanMode::capture));
      CHECK((sys.output_plan() != nullptr)
            == (mode == OutputPlanMode::capture));
      fs::remove_all(dir);
    }
  }
  // A cell that keeps its collections records no plan.
  const auto dir = gtopt::test::unique_test_dir("output_plan_default");
  const PlanningOptionsLP options(opl_options(dir, OutputPartition::per_phase));
  const auto simulation = opl_simulation();
  SimulationLP simulation_lp(simulation, options);
  const auto system = opl_system();
  const SystemLP sys(system, simulation_lp);
  CHECK(sys.output_plan() == nullptr);
  fs::remove_all(dir);
}

//: `SystemLP` / `SimulationLP` keep references to the
// caller's `System` / `Simulation` / `PlanningOptionsLP`; binding a
// temporary must not compile (the collection rebuild re-reads them).
static_assert(!std::is_constructible_v<SystemLP, System&&, SimulationLP&>);
static_assert(!std::is_constructible_v<SystemLP,
                                       System&&,
                                       SimulationLP&,
                                       const LpMatrixOptions&>);
static_assert(!std::is_constructible_v<SystemLP,
                                       System&&,
                                       SimulationLP&,
                                       PhaseLP,
                                       SceneLP,
                                       LpMatrixOptions>);
static_assert(std::is_constructible_v<SystemLP, const System&, SimulationLP&>);
static_assert(std::is_constructible_v<SystemLP, System&, SimulationLP&>);
static_assert(!std::is_constructible_v<SimulationLP,
                                       const Simulation&,
                                       PlanningOptionsLP&&>);
static_assert(
    !std::is_constructible_v<SimulationLP, Simulation&&, PlanningOptionsLP&&>);
static_assert(!std::is_constructible_v<SimulationLP,
                                       Simulation&&,
                                       const PlanningOptionsLP&>);
static_assert(std::is_constructible_v<SimulationLP,
                                      const Simulation&,
                                      const PlanningOptionsLP&>);

TEST_CASE("SystemLP and SimulationLP reject temporaries")  // NOLINT
{
  // The static_asserts above are the test; keep one runtime check so the
  // case shows up in the report.
  CHECK_FALSE(std::is_constructible_v<SystemLP, System&&, SimulationLP&>);
}

TEST_CASE(  // NOLINT
    "output plan storage: memory, compressed and disk write identical tables")
{
  for (const auto partition :
       {OutputPartition::per_phase, OutputPartition::per_scene})
  {
    CAPTURE(static_cast<int>(partition));
    const auto kept = opl_write(OplMode::kept, partition);
    // capture = low_memory off + drop; compress / rehydrated = compress.
    for (const auto mode :
         {OplMode::capture, OplMode::compress, OplMode::rehydrated})
    {
      CAPTURE(static_cast<int>(mode));
      const auto memory =
          opl_write(mode, partition, ResidentStorage::memory, nullptr);
      opl_compare_dirs(kept.dir, memory.dir);
      // `memory` = the legacy behaviour: entry arrays packed only under
      // low_memory compress, never the whole plan, never on disk.
      CHECK_FALSE(memory.plan_fully_packed);
      CHECK_FALSE(memory.plan_spilled);
      CHECK(memory.plan_compressed == (mode != OplMode::capture));

      const auto compressed =
          opl_write(mode, partition, ResidentStorage::compressed, nullptr);
      opl_compare_dirs(kept.dir, compressed.dir);
      CHECK(compressed.had_plan);
      CHECK(compressed.plan_fully_packed);
      CHECK_FALSE(compressed.plan_spilled);
      CHECK(compressed.plan_freed);

      const auto spill_dir = gtopt::test::unique_test_dir("opl_spill");
      {
        SpillStore store(spill_dir);
        const auto disk =
            opl_write(mode, partition, ResidentStorage::disk, &store);
        opl_compare_dirs(kept.dir, disk.dir);
        CHECK(disk.plan_spilled);
        CHECK(disk.plan_compressed);
        CHECK(disk.spill_files_before_write == 1);
        // The plan served its write: its blob is erased with it.
        CHECK(disk.plan_freed);
        CHECK(disk.spill_files_after_write == 0);
        fs::remove_all(disk.dir);
      }
      CHECK_FALSE(fs::exists(spill_dir));

      // `disk` without a store falls back to `compressed`.
      const auto no_store =
          opl_write(mode, partition, ResidentStorage::disk, nullptr);
      opl_compare_dirs(kept.dir, no_store.dir);
      CHECK(no_store.plan_fully_packed);
      CHECK_FALSE(no_store.plan_spilled);
      fs::remove_all(memory.dir);
      fs::remove_all(compressed.dir);
      fs::remove_all(no_store.dir);
    }
    fs::remove_all(kept.dir);
  }
}
