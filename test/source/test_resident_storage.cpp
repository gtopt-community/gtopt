// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_resident_storage.cpp
 * @brief     `output_plan_storage` / `aperture_resident_storage`:
 *            memory | compressed | disk
 * @date      2026-12-05
 *
 * Invariants:
 *  - options: defaults, JSON round trip, merge;
 *  - the state codec and `pack_state` round-trip bit for bit; a corrupted
 *    buffer or blob raises `MemoryChecksumError`;
 *  - an output plan packed (`compressed`) or spilled (`disk`) expands to
 *    the same plan, the empty plan included; `memory` keeps the legacy
 *    packing (entry arrays, under low_memory compress only);
 *  - SDDP with apertures: identical bounds, cuts and Parquet output for
 *    every (plan storage x aperture storage x low_memory) combination,
 *    per_scene and per_phase output layouts;
 *  - aperture state: freed after the build, restored bit for bit;
 *  - the run's spill directory exists only while the PlanningLP lives
 *    (removed on success and when the run throws).
 * Helpers are prefixed `rst_` for unity builds.
 */

#include <bit>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/flow_lp.hpp>
#include <gtopt/json/json_lp_matrix_options.hpp>
#include <gtopt/output_plan.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/spill_store.hpp>
#include <gtopt/state_codec.hpp>
#include <parquet/arrow/reader.h>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] auto rst_plan(std::size_t n_streams) -> OutputPlan
{
  OutputPlan plan;
  plan.keys.push_back({"Generator", "generation", "sol"});
  plan.keys.push_back({"Bus", "balance", "dual"});
  plan.names = {"g1", "", "a longer element label"};
  plan.types.resize(3);
  plan.types[0] = {.stream_begin = 0,
                   .stream_end = static_cast<std::uint32_t>(n_streams),
                   .count = 2,
                   .planned = true};
  for (std::size_t i = 0; i < n_streams; ++i) {
    plan.streams.push_back(OutputPlan::Stream {
        .key = static_cast<std::uint32_t>(i % 2),
        .uid = Uid {static_cast<int>(i)},
        .begin = static_cast<std::uint32_t>(i * 3),
        .end = static_cast<std::uint32_t>((i * 3) + 3),
        .scale_ref = static_cast<std::int32_t>(i),
        .source = OutputPlan::Source::col_sol,
        .snap = (i % 5) == 0,
    });
    for (int k = 0; k < 3; ++k) {
      plan.slots.push_back(static_cast<std::uint32_t>((i * 3) + k));
      plan.refs.push_back(static_cast<std::int32_t>((i * 7) + k));
      plan.values.push_back((1.0 / 3.0) * static_cast<double>(i + k));
    }
    plan.sum_cols.push_back(static_cast<std::int32_t>(i));
  }
  return plan;
}

/// Field-wise equality of the resident parts of two plans.
void rst_check_same(const OutputPlan& a, const OutputPlan& b)
{
  REQUIRE(a.keys.size() == b.keys.size());
  for (std::size_t i = 0; i < a.keys.size(); ++i) {
    CHECK(a.keys[i] == b.keys[i]);
  }
  CHECK(a.names == b.names);
  CHECK(a.slots == b.slots);
  CHECK(a.refs == b.refs);
  CHECK(a.sum_cols == b.sum_cols);
  REQUIRE(a.values.size() == b.values.size());
  for (std::size_t i = 0; i < a.values.size(); ++i) {
    CHECK(std::bit_cast<std::uint64_t>(a.values[i])
          == std::bit_cast<std::uint64_t>(b.values[i]));
  }
  REQUIRE(a.streams.size() == b.streams.size());
  for (std::size_t i = 0; i < a.streams.size(); ++i) {
    const auto& x = a.streams[i];
    const auto& y = b.streams[i];
    CHECK(x.key == y.key);
    CHECK(x.name == y.name);
    CHECK(x.uid == y.uid);
    CHECK(x.begin == y.begin);
    CHECK(x.end == y.end);
    CHECK(x.aux_begin == y.aux_begin);
    CHECK(x.sum_end == y.sum_end);
    CHECK(x.scale_ref == y.scale_ref);
    CHECK(x.dense_ref == y.dense_ref);
    CHECK(x.source == y.source);
    CHECK(x.prelude == y.prelude);
    CHECK(x.factor_mode == y.factor_mode);
    CHECK(x.scale_ref_is_col == y.scale_ref_is_col);
    CHECK(x.binary_domain == y.binary_domain);
    CHECK(x.snap == y.snap);
    CHECK(x.sum == y.sum);
  }
  REQUIRE(a.types.size() == b.types.size());
  for (std::size_t i = 0; i < a.types.size(); ++i) {
    CHECK(a.types[i].planned == b.types[i].planned);
    CHECK(a.types[i].count == b.types[i].count);
  }
}

[[nodiscard]] auto rst_count_files(const fs::path& dir) -> std::size_t
{
  std::size_t n = 0;
  if (fs::exists(dir)) {
    for (const auto& e : fs::recursive_directory_iterator(dir)) {
      n += e.is_regular_file() ? 1 : 0;
    }
  }
  return n;
}

[[nodiscard]] auto rst_spill_dirs(const fs::path& out_dir)
    -> std::vector<fs::path>
{
  std::vector<fs::path> dirs;
  if (fs::exists(out_dir)) {
    for (const auto& e : fs::directory_iterator(out_dir)) {
      if (e.is_directory()
          && e.path().filename().string().starts_with(".gtopt-spill"))
      {
        dirs.push_back(e.path());
      }
    }
  }
  return dirs;
}

[[nodiscard]] auto rst_read(const fs::path& file)
    -> std::shared_ptr<arrow::Table>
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

void rst_compare_parquet(const fs::path& ref, const fs::path& got)
{
  std::size_t files = 0;
  for (const auto& e : fs::recursive_directory_iterator(ref)) {
    if (!e.is_regular_file() || e.path().extension() != ".parquet") {
      continue;
    }
    const auto rel = fs::relative(e.path(), ref);
    CAPTURE(rel.string());
    REQUIRE(fs::exists(got / rel));
    CHECK(rst_read(e.path())->Equals(*rst_read(got / rel)));
    ++files;
  }
  std::size_t got_files = 0;
  for (const auto& e : fs::recursive_directory_iterator(got)) {
    got_files +=
        (e.is_regular_file() && e.path().extension() == ".parquet") ? 1 : 0;
  }
  CHECK(got_files == files);
  CHECK(files > 0);
}

struct RstRun
{
  std::uint64_t lower {0};
  std::uint64_t upper {0};
  std::vector<std::tuple<int, int, std::uint64_t, std::vector<std::uint64_t>>>
      cuts;
  bool spill_dir_seen {false};
  std::size_t aperture_freed_cells {0};
};

[[nodiscard]] auto rst_sddp(ResidentStorage plan_storage,
                            ResidentStorage aperture_storage,
                            LowMemoryMode low_memory,
                            OutputPartition partition,
                            const fs::path& out_dir) -> RstRun
{
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
  planning.options.method = MethodType::sddp;
  planning.options.output_directory = out_dir.string();
  planning.options.output_partition = partition;
  planning.options.output_format = DataFormat::parquet;
  planning.options.lp_matrix_options.solver_name = pick_non_mindopt_solver();
  planning.options.sddp_options.low_memory_mode = low_memory;
  planning.options.lp_matrix_options.output_plan_storage = plan_storage;
  // `output_plan_storage` only acts on a captured plan; unset, the plan
  // is `rebuild` under `compress` (`PlanningOptionsLP::output_plan`).
  planning.options.lp_matrix_options.output_plan = OutputPlanMode::capture;
  planning.options.lp_matrix_options.aperture_resident_storage =
      aperture_storage;
  RstRun run;
  {
    PlanningLP planning_lp(std::move(planning));
    run.spill_dir_seen = !rst_spill_dirs(out_dir).empty();
    for (const auto& phase_systems : planning_lp.systems()) {
      for (const auto& sys : phase_systems) {
        run.aperture_freed_cells += sys.aperture_state_freed() ? 1 : 0;
      }
    }
    SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
    sddp_opts.max_iterations = 4;
    sddp_opts.min_iterations = 4;
    sddp_opts.convergence_tol = 0.0;
    sddp_opts.enable_api = false;
    sddp_opts.apertures = std::nullopt;  // per-phase apertures
    // Bit identity needs a vertex forward solve: under the default
    // `basis_cross_mode = off` the forward pass runs barrier without
    // crossover, whose interior solutions may differ bit-wise between
    // runs and after a reconstruct.  `full_cross` keeps simplex vertices.
    sddp_opts.basis_cross_mode = BasisCrossMode::full_cross;
    SDDPMethod sddp(planning_lp, sddp_opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    run.lower = std::bit_cast<std::uint64_t>(results->back().lower_bound);
    run.upper = std::bit_cast<std::uint64_t>(results->back().upper_bound);
    for (const auto& c : sddp.stored_cuts()) {
      std::vector<std::uint64_t> coeffs;
      for (const auto& [col, v] : c.coefficients) {
        coeffs.push_back(static_cast<std::uint64_t>(col));
        coeffs.push_back(std::bit_cast<std::uint64_t>(v));
      }
      run.cuts.emplace_back(static_cast<int>(c.scene_uid),
                            static_cast<int>(c.phase_uid),
                            std::bit_cast<std::uint64_t>(c.rhs),
                            std::move(coeffs));
    }
    planning_lp.write_out();
  }
  // Success: the run's spill directory is gone with the PlanningLP.
  CHECK(rst_spill_dirs(out_dir).empty());
  return run;
}

}  // namespace

TEST_CASE("resident storage - options")  // NOLINT
{
  PlanningOptions popts;
  const PlanningOptionsLP defaults(popts);
  CHECK(defaults.output_plan_storage()
        == PlanningOptionsLP::default_output_plan_storage);
  CHECK(defaults.aperture_resident_storage()
        == PlanningOptionsLP::default_aperture_resident_storage);
  popts.lp_matrix_options.output_plan_storage = ResidentStorage::disk;
  popts.lp_matrix_options.aperture_resident_storage =
      ResidentStorage::compressed;
  CHECK(PlanningOptionsLP(popts).output_plan_storage()
        == ResidentStorage::disk);
  CHECK(PlanningOptionsLP(popts).aperture_resident_storage()
        == ResidentStorage::compressed);

  const auto opts = daw::json::from_json<LpMatrixOptions>(
      R"({"output_plan_storage": "disk", "aperture_resident_storage": "memory"})");
  CHECK(opts.output_plan_storage == ResidentStorage::disk);
  CHECK(opts.aperture_resident_storage == ResidentStorage::memory);
  const auto text = daw::json::to_json(opts);
  CHECK(text.find(R"("output_plan_storage":"disk")") != std::string::npos);
  const auto back = daw::json::from_json<LpMatrixOptions>(text);
  CHECK(back.output_plan_storage == ResidentStorage::disk);
  CHECK(back.aperture_resident_storage == ResidentStorage::memory);
  CHECK_THROWS(std::ignore = daw::json::from_json<LpMatrixOptions>(
                   R"({"output_plan_storage": "tape"})"));

  LpMatrixOptions a;
  LpMatrixOptions b;
  b.output_plan_storage = ResidentStorage::compressed;
  a.merge(b);
  CHECK(a.output_plan_storage == ResidentStorage::compressed);
  CHECK_FALSE(a.aperture_resident_storage.has_value());
}

TEST_CASE("resident storage - state codec round trip")  // NOLINT
{
  STBIndexHolder<ColIndex> cols;
  for (int s = 1; s <= 2; ++s) {
    for (int t = 1; t <= 3; ++t) {
      BIndexHolder<ColIndex> inner;
      for (int b = 1; b <= 4; ++b) {
        inner.emplace(make_uid<Block>(b), ColIndex {(s * 100) + (t * 10) + b});
      }
      cols.emplace(std::tuple {make_uid<Scenario>(s), make_uid<Stage>(t)},
                   std::move(inner));
    }
  }
  const std::optional<ColIndex> some {ColIndex {42}};
  const std::optional<ColIndex> none {};
  const std::vector<double> vec {1.5, -2.25, 1e300};

  StateWriter w;
  w.put(cols);
  w.put(some);
  w.put(none);
  w.put(vec);
  const auto bytes = w.take();

  STBIndexHolder<ColIndex> cols2;
  std::optional<ColIndex> some2;
  std::optional<ColIndex> none2 {ColIndex {7}};
  std::vector<double> vec2;
  StateReader r {bytes};
  r.get(cols2);
  r.get(some2);
  r.get(none2);
  r.get(vec2);
  CHECK(r.done());
  CHECK(cols2 == cols);
  CHECK(some2 == some);
  CHECK_FALSE(none2.has_value());
  CHECK(vec2 == vec);

  // Truncated buffer: an error, never a silent partial state.
  StateReader short_r {std::span<const char> {bytes}.first(bytes.size() / 2)};
  STBIndexHolder<ColIndex> partial;
  std::optional<ColIndex> p1;
  std::optional<ColIndex> p2;
  std::vector<double> p3;
  CHECK_THROWS_AS(
      {
        short_r.get(partial);
        short_r.get(p1);
        short_r.get(p2);
        short_r.get(p3);
      },
      std::runtime_error);
}

TEST_CASE("resident storage - pack_state compressed and disk")  // NOLINT
{
  std::vector<char> raw(100000);
  for (std::size_t i = 0; i < raw.size(); ++i) {
    raw[i] = static_cast<char>((i * 31) % 7);
  }
  const auto dir = gtopt::test::unique_test_dir("rst_pack");
  SpillStore store(dir);

  CHECK_THROWS_AS(std::ignore = pack_state(raw,
                                           ResidentStorage::memory,
                                           CompressionCodec::zstd,
                                           /*checksum=*/true,
                                           nullptr,
                                           "m"),
                  std::invalid_argument);

  const auto ram = pack_state(raw,
                              ResidentStorage::compressed,
                              CompressionCodec::auto_select,
                              /*checksum=*/true,
                              &store,
                              "c");
  CHECK(ram.spilled.empty());
  CHECK(ram.ram_bytes > 0);
  CHECK(ram.ram_bytes < raw.size());
  CHECK(ram.packed.checksum.has_value());
  CHECK(ram.bytes() == raw);

  {
    const auto disk = pack_state(raw,
                                 ResidentStorage::disk,
                                 CompressionCodec::zstd,
                                 /*checksum=*/true,
                                 &store,
                                 "d");
    CHECK(disk.packed.empty());
    CHECK_FALSE(disk.spilled.empty());
    CHECK(disk.disk_bytes > 0);
    CHECK(disk.ram_bytes == 0);
    CHECK(disk.bytes() == raw);
    CHECK(disk.bytes() == raw);  // read again after the first read
    CHECK(rst_count_files(dir) == 1);
  }
  // Dropping the state erases its blob.
  CHECK(rst_count_files(dir) == 0);

  // `uncompressed` is never used for a packed storage.
  const auto forced = pack_state(raw,
                                 ResidentStorage::compressed,
                                 CompressionCodec::uncompressed,
                                 /*checksum=*/true,
                                 nullptr,
                                 "u");
  CHECK(forced.packed.codec != CompressionCodec::uncompressed);
  // `disk` without a store packs in RAM.
  const auto fallback = pack_state(raw,
                                   ResidentStorage::disk,
                                   CompressionCodec::zstd,
                                   /*checksum=*/true,
                                   nullptr,
                                   "f");
  CHECK(fallback.spilled.empty());
  CHECK(fallback.bytes() == raw);

  SUBCASE("corruption raises MemoryChecksumError, RAM and disk")
  {
    const auto disk = pack_state(raw,
                                 ResidentStorage::disk,
                                 CompressionCodec::zstd,
                                 /*checksum=*/true,
                                 &store,
                                 "x");
    if (test_hooks_enabled()) {
      set_test_corrupt_decompressed(/*enable=*/true);
      CHECK_THROWS_AS(std::ignore = ram.bytes(), MemoryChecksumError);
      CHECK_THROWS_AS(std::ignore = disk.bytes(), MemoryChecksumError);
      set_test_corrupt_decompressed(/*enable=*/false);
    } else {
      MESSAGE("GTOPT_TEST_HOOKS compiled out (Release): hook skipped");
    }
    CHECK(disk.bytes() == raw);
  }
}

TEST_CASE("resident storage - output plan pack, spill, expand")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("rst_plan");
  SpillStore store(dir);
  for (const std::size_t n :
       {std::size_t {0}, std::size_t {1}, std::size_t {5000}})
  {
    CAPTURE(n);
    const auto reference = rst_plan(n);

    SUBCASE("memory, low_memory off: untouched")
    {
      auto plan = rst_plan(n);
      store_output_plan(plan,
                        ResidentStorage::memory,
                        /*low_memory_compress=*/false,
                        CompressionCodec::zstd,
                        /*checksum=*/true,
                        &store,
                        "p");
      CHECK_FALSE(plan.compressed());
      rst_check_same(plan, reference);
    }

    SUBCASE("memory, low_memory compress: entry arrays packed (legacy)")
    {
      auto plan = rst_plan(n);
      store_output_plan(plan,
                        ResidentStorage::memory,
                        /*low_memory_compress=*/true,
                        CompressionCodec::zstd,
                        /*checksum=*/true,
                        &store,
                        "p");
      CHECK(plan.compressed());
      CHECK_FALSE(plan.fully_packed);
      CHECK(plan.streams.size() == n);  // only the entry arrays packed
      // The raw entry arrays are released, not just emptied.
      CHECK(plan.slots.capacity() == 0);
      CHECK(plan.refs.capacity() == 0);
      CHECK(plan.values.capacity() == 0);
      CHECK(plan.sum_cols.capacity() == 0);
      plan.expand();
      rst_check_same(plan, reference);
    }

    SUBCASE("compressed: whole plan packed in RAM")
    {
      auto plan = rst_plan(n);
      store_output_plan(plan,
                        ResidentStorage::compressed,
                        /*low_memory_compress=*/false,
                        CompressionCodec::zstd,
                        /*checksum=*/true,
                        &store,
                        "p");
      CHECK(plan.fully_packed);
      CHECK(plan.streams.empty());
      CHECK(plan.keys.empty());
      CHECK(plan.names.empty());
      CHECK(plan.types.size() == 3);  // the drop reads them
      // Released, not just emptied: RAM = struct + type table + blob.
      CHECK(plan.streams.capacity() == 0);
      CHECK(plan.names.capacity() == 0);
      CHECK(plan.slots.capacity() == 0);
      CHECK(plan.values.capacity() == 0);
      CHECK(plan.bytes()
            == sizeof(OutputPlan)
                + (plan.types.capacity() * sizeof(OutputPlan::TypeSegment))
                + plan.packed.data.capacity());
      CHECK(rst_count_files(dir) == 0);
      plan.expand();
      CHECK_FALSE(plan.compressed());
      rst_check_same(plan, reference);
    }

    SUBCASE("disk: spilled, read back, blob erased")
    {
      auto plan = rst_plan(n);
      store_output_plan(plan,
                        ResidentStorage::disk,
                        /*low_memory_compress=*/true,
                        CompressionCodec::zstd,
                        /*checksum=*/true,
                        &store,
                        "p");
      CHECK(plan.compressed());
      CHECK(plan.packed.empty());
      CHECK_FALSE(plan.spilled.empty());
      CHECK(plan.spilled_bytes > 0);
      // Nothing of the plan body left in RAM.
      CHECK(plan.bytes()
            == sizeof(OutputPlan)
                + (plan.types.capacity() * sizeof(OutputPlan::TypeSegment)));
      store.drain();
      CHECK(rst_count_files(dir) == 1);
      plan.expand();
      CHECK(rst_count_files(dir) == 0);
      rst_check_same(plan, reference);
    }

    SUBCASE("disk, plan dropped unwritten: blob erased")
    {
      {
        auto plan = rst_plan(n);
        store_output_plan(plan,
                          ResidentStorage::disk,
                          /*low_memory_compress=*/false,
                          CompressionCodec::zstd,
                          /*checksum=*/true,
                          &store,
                          "p");
        store.drain();
        CHECK(rst_count_files(dir) == 1);
      }
      CHECK(rst_count_files(dir) == 0);
    }

    SUBCASE("corrupted plan: MemoryChecksumError, compressed and disk")
    {
      for (const auto storage :
           {ResidentStorage::compressed, ResidentStorage::disk})
      {
        auto plan = rst_plan(n);
        store_output_plan(plan,
                          storage,
                          /*low_memory_compress=*/false,
                          CompressionCodec::zstd,
                          /*checksum=*/true,
                          &store,
                          "p");
        if (!test_hooks_enabled()) {
          MESSAGE("GTOPT_TEST_HOOKS compiled out (Release): hook skipped");
          continue;
        }
        set_test_corrupt_decompressed(/*enable=*/true);
        CHECK_THROWS_AS(plan.expand(), MemoryChecksumError);
        set_test_corrupt_decompressed(/*enable=*/false);
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "resident storage - SDDP bounds, cuts and output identical across "
    "storages")
{
  const auto pinned = pick_non_mindopt_solver();
  if (pinned.empty()) {
    MESSAGE("Skipping: only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  for (const auto partition :
       {OutputPartition::per_phase, OutputPartition::per_scene})
  {
    for (const auto low_memory : {LowMemoryMode::off, LowMemoryMode::compress})
    {
      CAPTURE(static_cast<int>(partition));
      CAPTURE(static_cast<int>(low_memory));
      const auto ref_dir = gtopt::test::unique_test_dir("rst_ref");
      const auto ref = rst_sddp(ResidentStorage::memory,
                                ResidentStorage::memory,
                                low_memory,
                                partition,
                                ref_dir);
      CHECK_FALSE(ref.spill_dir_seen);
      CHECK(ref.aperture_freed_cells == 0);
      REQUIRE_FALSE(ref.cuts.empty());
      for (const auto& [plan_s, ap_s] :
           {
               std::pair {ResidentStorage::compressed,
                          ResidentStorage::compressed},
               std::pair {ResidentStorage::disk, ResidentStorage::disk},
               std::pair {ResidentStorage::memory, ResidentStorage::disk},
               std::pair {ResidentStorage::disk, ResidentStorage::memory},
           })
      {
        CAPTURE(static_cast<int>(plan_s));
        CAPTURE(static_cast<int>(ap_s));
        const auto dir = gtopt::test::unique_test_dir("rst_got");
        const auto got = rst_sddp(plan_s, ap_s, low_memory, partition, dir);
        CHECK(got.lower == ref.lower);
        CHECK(got.upper == ref.upper);
        CHECK(got.cuts == ref.cuts);
        CHECK(got.spill_dir_seen
              == (plan_s == ResidentStorage::disk
                  || ap_s == ResidentStorage::disk));
        if (ap_s != ResidentStorage::memory) {
          // Every cell keeps Flow (aperture-updated) with its state packed.
          CHECK(got.aperture_freed_cells > 0);
        }
        rst_compare_parquet(ref_dir, dir);
        fs::remove_all(dir);
      }
      fs::remove_all(ref_dir);
    }
  }
}

TEST_CASE(  // NOLINT
    "resident storage - aperture state restores bit for bit")
{
  const auto build = [](ResidentStorage storage, const fs::path& out)
  {
    auto planning =
        make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
    planning.options.method = MethodType::sddp;
    planning.options.output_directory = out.string();
    planning.options.sddp_options.low_memory_mode = LowMemoryMode::compress;
    planning.options.lp_matrix_options.aperture_resident_storage = storage;
    planning.options.lp_matrix_options.solver_name = pick_non_mindopt_solver();
    return std::make_unique<PlanningLP>(std::move(planning));
  };
  const auto flow_bytes = [](SystemLP& sys)
  {
    StateWriter w;
    for (const auto& f : sys.elements<FlowLP>()) {
      f.write_aperture_state(w);
    }
    return w.take();
  };
  const auto ref_dir = gtopt::test::unique_test_dir("rst_ap_ref");
  const auto ref = build(ResidentStorage::memory, ref_dir);
  for (const auto storage :
       {ResidentStorage::compressed, ResidentStorage::disk})
  {
    CAPTURE(static_cast<int>(storage));
    const auto dir = gtopt::test::unique_test_dir("rst_ap");
    const auto got = build(storage, dir);
    std::vector<SystemLP*> got_cells;
    std::vector<SystemLP*> ref_cells;
    for (auto& phase_systems : got->systems()) {
      for (auto& sys : phase_systems) {
        got_cells.push_back(&sys);
      }
    }
    for (auto& phase_systems : ref->systems()) {
      for (auto& sys : phase_systems) {
        ref_cells.push_back(&sys);
      }
    }
    REQUIRE(got_cells.size() == ref_cells.size());
    REQUIRE_FALSE(got_cells.empty());
    for (std::size_t i = 0; i < got_cells.size(); ++i) {
      {
        auto& sys = *got_cells[i];
        auto& ref_sys = *ref_cells[i];
        CHECK(sys.aperture_state_freed());
        CHECK(sys.aperture_state().empty() == false);
        CHECK((storage == ResidentStorage::disk)
              == !sys.aperture_state().spilled.empty());
        // Freed: the element objects themselves are dropped.
        CHECK(sys.elements<FlowLP>().empty());
        CHECK_FALSE(ref_sys.elements<FlowLP>().empty());
        sys.restore_aperture_state();
        CHECK_FALSE(sys.aperture_state_freed());
        REQUIRE(sys.elements<FlowLP>().size()
                == ref_sys.elements<FlowLP>().size());
        CHECK(flow_bytes(sys) == flow_bytes(ref_sys));
        sys.release_aperture_state();
        CHECK(sys.aperture_state_freed());
        // Restore twice (read-after-evict of the same packed copy).
        sys.restore_aperture_state();
        CHECK(flow_bytes(sys) == flow_bytes(ref_sys));
        sys.release_aperture_state();
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "resident storage - disk spill directory removed when the run throws")
{
  const auto out = gtopt::test::unique_test_dir("rst_throw");
  CHECK_THROWS_AS(
      [&]
      {
        auto planning =
            make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
        planning.options.method = MethodType::sddp;
        planning.options.output_directory = out.string();
        planning.options.lp_matrix_options.output_plan_storage =
            ResidentStorage::disk;
        planning.options.lp_matrix_options.aperture_resident_storage =
            ResidentStorage::disk;
        planning.options.lp_matrix_options.solver_name =
            pick_non_mindopt_solver();
        PlanningLP planning_lp(std::move(planning));
        REQUIRE(rst_spill_dirs(out).size() == 1);
        // Reading one cell's state back waits for its (async) blob write.
        auto& cell = planning_lp.systems().front().front();
        REQUIRE_FALSE(cell.aperture_state().spilled.empty());
        cell.restore_aperture_state();
        CHECK(rst_count_files(rst_spill_dirs(out).front()) > 0);
        throw std::runtime_error("solve failed (test)");
      }(),
      std::runtime_error);
  CHECK(rst_spill_dirs(out).empty());
  fs::remove_all(out);
}
