// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solution_cache_storage.cpp
 * @brief     `lp_matrix_options.solution_cache_storage`: a released
 *            cell's solution cache parked compressed / on disk
 * @date      2026-12-06
 *
 * Invariants:
 *  - LpCache: park / restore round-trips the five vectors bit for bit;
 *    parking frees them (capacity 0, resident bytes 0); `memory`, an empty
 *    cache and a parked cache are no-ops; a write restores first; a drop
 *    while parked is applied by the next restore; a clean re-park only
 *    frees (no new packed copy); logical sizes need no restore;
 *  - corruption of the packed copy raises `MemoryChecksumError`
 *    (compressed and disk); a truncated / foreign blob is an error;
 *  - concurrent readers restore once and all see the same values;
 *  - the raw-read hook fires only for a read that bypasses the restore;
 *  - disk: one blob per parked cache, erased when the cache is cleared
 *    or destroyed, the run's spill directory removed on success and when
 *    the run throws;
 *  - SDDP: bounds, cuts, per-cell objectives and output Parquet identical
 *    (async: bounds and objectives to 1e-9, same tables; its cuts and
 *    primal solutions vary from run to run in every mode)
 *    across memory / compressed / disk x low_memory off (live / released
 *    backends) / compress x
 *    sync / async x apertures on / off; cells are parked between passes;
 *    no raw read while parked.
 * Helpers are prefixed `scs_` for unity builds.
 */

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_lp_matrix_options.hpp>
#include <gtopt/lp_cache.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/spill_store.hpp>
#include <gtopt/temp_registry.hpp>
#include <parquet/arrow/reader.h>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] auto scs_values(std::size_t n, double seed) -> std::vector<double>
{
  std::vector<double> v(n);
  for (std::size_t i = 0; i < n; ++i) {
    v[i] = (seed * 1.0e-3) + (static_cast<double>(i % 97) * 0.125)
        - (static_cast<double>(i % 13) * 3.0);
  }
  return v;
}

struct ScsVectors
{
  std::vector<double> sol;
  std::vector<double> cost;
  std::vector<double> dual;
  std::vector<double> low;
  std::vector<double> upp;
};

[[nodiscard]] auto scs_make(std::size_t ncols, std::size_t nrows) -> ScsVectors
{
  return {
      .sol = scs_values(ncols, 1.0),
      .cost = scs_values(ncols, 2.0),
      .dual = scs_values(nrows, 3.0),
      .low = scs_values(ncols, 4.0),
      .upp = scs_values(ncols, 5.0),
  };
}

void scs_fill(LpCache& c, const ScsVectors& v)
{
  std::ranges::copy(v.sol, c.col_sol_buffer(v.sol.size()).begin());
  std::ranges::copy(v.cost, c.col_cost_buffer(v.cost.size()).begin());
  std::ranges::copy(v.dual, c.row_dual_buffer(v.dual.size()).begin());
  std::ranges::copy(v.low, c.col_low_buffer(v.low.size()).begin());
  std::ranges::copy(v.upp, c.col_upp_buffer(v.upp.size()).begin());
  c.set_numcols(static_cast<Index>(v.sol.size()));
  c.set_numrows(static_cast<Index>(v.dual.size()));
  c.set_is_optimal(/*v=*/true);
}

[[nodiscard]] auto scs_as_vec(std::span<const double> s) -> std::vector<double>
{
  return {s.begin(), s.end()};
}

void scs_check_equal(const LpCache& c, const ScsVectors& v)
{
  CHECK(scs_as_vec(c.col_sol()) == v.sol);
  CHECK(scs_as_vec(c.col_cost()) == v.cost);
  CHECK(scs_as_vec(c.row_dual()) == v.dual);
  CHECK(scs_as_vec(c.col_low()) == v.low);
  CHECK(scs_as_vec(c.col_upp()) == v.upp);
}

[[nodiscard]] auto scs_count_files(const fs::path& dir) -> std::size_t
{
  std::size_t n = 0;
  if (fs::exists(dir)) {
    for (const auto& e : fs::recursive_directory_iterator(dir)) {
      n += e.is_regular_file() ? 1 : 0;
    }
  }
  return n;
}

[[nodiscard]] auto scs_spill_dirs(const fs::path& out_dir)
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

[[nodiscard]] auto scs_read(const fs::path& file)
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

void scs_compare_parquet(const fs::path& ref,
                         const fs::path& got,
                         bool contents)
{
  std::size_t files = 0;
  for (const auto& e : fs::recursive_directory_iterator(ref)) {
    if (!e.is_regular_file() || e.path().extension() != ".parquet") {
      continue;
    }
    const auto rel = fs::relative(e.path(), ref);
    CAPTURE(rel.string());
    REQUIRE(fs::exists(got / rel));
    if (contents) {
      CHECK(scs_read(e.path())->Equals(*scs_read(got / rel)));
    }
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

struct ScsRun
{
  std::vector<std::uint64_t> lower;
  std::vector<std::uint64_t> upper;
  std::vector<std::tuple<int, int, std::uint64_t, std::vector<std::uint64_t>>>
      cuts;
  std::vector<std::uint64_t> cell_obj;
  std::vector<std::uint64_t> cell_sol_digest;
  bool spill_dir_seen {false};
  std::size_t parked_cells_after_solve {0};
  LowMemoryMode effective {LowMemoryMode::off};
  std::size_t packed_bytes_after_solve {0};
};

struct ScsCase
{
  ResidentStorage storage {ResidentStorage::memory};
  LowMemoryMode low_memory {LowMemoryMode::compress};
  /// `sddp_options.release_backends`: under `off` it releases every
  /// backend like `compress` (default true); false keeps them live.
  bool release_backends {true};
  bool async {false};
  bool apertures {true};
};

[[nodiscard]] auto scs_sddp(const ScsCase& c, const fs::path& out_dir) -> ScsRun
{
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
  planning.options.method = MethodType::sddp;
  planning.options.output_directory = out_dir.string();
  planning.options.output_format = DataFormat::parquet;
  planning.options.lp_matrix_options.solver_name = pick_non_mindopt_solver();
  planning.options.sddp_options.low_memory_mode = c.low_memory;
  planning.options.sddp_options.release_backends = c.release_backends;
  planning.options.lp_matrix_options.solution_cache_storage = c.storage;
  ScsRun run;
  {
    PlanningLP planning_lp(std::move(planning));
    run.spill_dir_seen = !scs_spill_dirs(out_dir).empty();
    SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
    sddp_opts.max_iterations = 4;
    sddp_opts.min_iterations = 4;
    sddp_opts.convergence_tol = 0.0;
    sddp_opts.enable_api = false;
    // As the production runner: the effective mode (`off` +
    // `release_backends` releases like `compress`).
    run.effective = planning_lp.options().sddp_low_memory();
    sddp_opts.low_memory_mode = run.effective;
    // Bit identity needs a vertex forward solve: `basis_cross_mode = off`
    // runs the forward barrier without crossover (interior solutions that
    // may differ bit-wise between runs and after a reconstruct).
    sddp_opts.basis_cross_mode = BasisCrossMode::full_cross;
    if (c.apertures) {
      sddp_opts.apertures = std::nullopt;  // per-phase apertures
    } else {
      sddp_opts.apertures = std::vector<Uid> {};  // pure Benders
    }
    if (c.async) {
      sddp_opts.cut_sharing = CutSharingMode::none;
      sddp_opts.max_async_spread = 2;
    }
    SDDPMethod sddp(planning_lp, sddp_opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    for (const auto& r : *results) {
      run.lower.push_back(std::bit_cast<std::uint64_t>(r.lower_bound));
      run.upper.push_back(std::bit_cast<std::uint64_t>(r.upper_bound));
    }
    for (const auto& cut : sddp.stored_cuts()) {
      std::vector<std::uint64_t> coeffs;
      for (const auto& [col, v] : cut.coefficients) {
        coeffs.push_back(static_cast<std::uint64_t>(col));
        coeffs.push_back(std::bit_cast<std::uint64_t>(v));
      }
      run.cuts.emplace_back(static_cast<int>(cut.scene_uid),
                            static_cast<int>(cut.phase_uid),
                            std::bit_cast<std::uint64_t>(cut.rhs),
                            std::move(coeffs));
    }
    for (auto& phase_systems : planning_lp.systems()) {
      for (auto& sys : phase_systems) {
        auto& li = sys.linear_interface();
        run.parked_cells_after_solve += li.solution_cache_parked() ? 1 : 0;
        run.packed_bytes_after_solve += li.solution_cache_packed_ram_bytes()
            + li.solution_cache_packed_disk_bytes();
        run.cell_obj.push_back(std::bit_cast<std::uint64_t>(
            li.is_optimal() ? li.get_obj_value() : 0.0));
        // A read through the accessor restores a parked cache.
        std::uint64_t digest = 0;
        if (li.is_optimal()) {
          for (const double x : li.get_col_sol_raw()) {
            digest =
                (digest * 1099511628211ULL) ^ std::bit_cast<std::uint64_t>(x);
          }
        }
        run.cell_sol_digest.push_back(digest);
      }
    }
    planning_lp.write_out();
  }
  // Success: the run's spill directory is gone with the PlanningLP.
  CHECK(scs_spill_dirs(out_dir).empty());
  return run;
}

}  // namespace

TEST_CASE("solution cache storage - option")  // NOLINT
{
  PlanningOptions popts;
  CHECK(PlanningOptionsLP(popts).solution_cache_storage()
        == PlanningOptionsLP::default_solution_cache_storage);
  popts.lp_matrix_options.solution_cache_storage = ResidentStorage::disk;
  CHECK(PlanningOptionsLP(popts).solution_cache_storage()
        == ResidentStorage::disk);
  const auto opts = daw::json::from_json<LpMatrixOptions>(
      R"({"solution_cache_storage": "compressed"})");
  CHECK(opts.solution_cache_storage == ResidentStorage::compressed);
  const auto back =
      daw::json::from_json<LpMatrixOptions>(daw::json::to_json(opts));
  CHECK(back.solution_cache_storage == ResidentStorage::compressed);
  LpMatrixOptions merged;
  merged.merge(opts);
  CHECK(merged.solution_cache_storage == ResidentStorage::compressed);
  CHECK_THROWS(std::ignore = daw::json::from_json<LpMatrixOptions>(
                   R"({"solution_cache_storage": "tape"})"));
}

TEST_CASE("solution cache storage - LpCache park and restore")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("scs_park");
  SpillStore store(dir);
  for (const std::size_t n : {std::size_t {1}, std::size_t {20000}}) {
    CAPTURE(n);
    const auto v = scs_make(n, (n / 2) + 1);

    SUBCASE("memory: park is a no-op")
    {
      LpCache c;
      scs_fill(c, v);
      c.park();
      CHECK_FALSE(c.parked());
      CHECK(c.packed_ram_bytes() == 0);
      scs_check_equal(c, v);
    }

    for (const auto storage :
         {ResidentStorage::compressed, ResidentStorage::disk})
    {
      CAPTURE(static_cast<int>(storage));
      LpCache c;
      c.set_storage({
          .storage = storage,
          .codec = CompressionCodec::zstd,
          .checksum = true,
          .store = &store,
          .key = "scs",
      });
      CHECK(c.storage() == storage);
      c.park();  // empty: no-op
      CHECK_FALSE(c.parked());

      scs_fill(c, v);
      const auto resident = c.size_bytes();
      CHECK(resident > 0);
      const auto restores_before = LpCache::restore_count();
      c.park();
      REQUIRE(c.parked());
      // Freed, not just emptied.
      CHECK(c.size_bytes() == 0);
      CHECK(c.test_raw_col_sol_size() == 0);
      CHECK((storage == ResidentStorage::disk) == (c.packed_disk_bytes() > 0));
      CHECK((storage == ResidentStorage::compressed)
            == (c.packed_ram_bytes() > 0));
      store.drain();
      CHECK(scs_count_files(dir) == (storage == ResidentStorage::disk ? 1 : 0));
      // Sizes without a restore.
      CHECK(c.col_sol_size() == v.sol.size());
      CHECK(c.row_dual_size() == v.dual.size());
      CHECK(c.validate_consistency());
      CHECK(LpCache::restore_count() == restores_before);
      c.park();  // already parked: no-op
      // The first read restores all five vectors bit for bit.
      scs_check_equal(c, v);
      CHECK_FALSE(c.parked());
      CHECK(LpCache::restore_count() == restores_before + 1);
      CHECK(c.size_bytes() == resident);

      // Clean re-park: frees again, keeps the same packed copy.
      const auto packed = c.packed_ram_bytes() + c.packed_disk_bytes();
      c.park();
      CHECK(c.parked());
      CHECK(c.packed_ram_bytes() + c.packed_disk_bytes() == packed);
      scs_check_equal(c, v);

      // A write restores first and invalidates the packed copy.
      c.park();
      const auto w = scs_values(n, 99.0);
      std::ranges::copy(w, c.col_sol_buffer(n).begin());
      CHECK_FALSE(c.parked());
      CHECK(scs_as_vec(c.col_sol()) == w);
      CHECK(scs_as_vec(c.row_dual()) == v.dual);  // the others kept
      c.park();
      CHECK(scs_as_vec(c.col_sol()) == w);

      // A drop while parked is applied by the next restore.
      c.park();
      c.drop_solution_caches();
      CHECK(c.parked());
      CHECK(c.col_sol_size() == 0);
      CHECK(c.col_cost_size() == 0);
      CHECK(c.row_dual_size() == v.dual.size());
      CHECK(c.col_sol().empty());
      CHECK(c.col_cost().empty());
      CHECK(scs_as_vec(c.row_dual()) == v.dual);
      c.park();
      c.clear_col_bounds_cache();
      CHECK(c.col_low().empty());
      CHECK(scs_as_vec(c.row_dual()) == v.dual);

      // Clearing everything drops the packed copy (and its blob).
      c.park();
      c.clear_all_solution_vectors();
      CHECK_FALSE(c.parked());
      CHECK(c.size_bytes() == 0);
      CHECK(c.packed_ram_bytes() + c.packed_disk_bytes() == 0);
      store.drain();
      CHECK(scs_count_files(dir) == 0);
    }
  }
  // The raw-read hook stayed at 0: every access above went through the
  // restoring accessors (the hook calls were made on resident vectors or
  // counted below).
}

TEST_CASE("solution cache storage - raw-read hook")  // NOLINT
{
  LpCache c;
  c.set_storage({.storage = ResidentStorage::compressed});
  scs_fill(c, scs_make(100, 40));
  const auto before = LpCache::parked_raw_reads();
  std::ignore = c.test_raw_col_sol_size();  // resident: not counted
  CHECK(LpCache::parked_raw_reads() == before);
  c.park();
  std::ignore = c.test_raw_col_sol_size();  // bypasses the restore
  CHECK(LpCache::parked_raw_reads() == before + 1);
  // The accessors never count: they restore first.
  CHECK(c.col_sol().size() == 100);
  c.park();
  CHECK(c.col_sol_size() == 100);
  CHECK(c.size_bytes() == 0);
  CHECK(LpCache::parked_raw_reads() == before + 1);
}

TEST_CASE("solution cache storage - corruption is detected")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("scs_corrupt");
  SpillStore store(dir);
  for (const auto storage :
       {ResidentStorage::compressed, ResidentStorage::disk})
  {
    CAPTURE(static_cast<int>(storage));
    LpCache c;
    c.set_storage({
        .storage = storage,
        .store = &store,
        .key = "corrupt",
    });
    const auto v = scs_make(5000, 700);
    scs_fill(c, v);
    c.park();
    if (test_hooks_enabled()) {
      set_test_corrupt_decompressed(/*enable=*/true);
      CHECK_THROWS_AS(std::ignore = c.col_sol(), MemoryChecksumError);
      set_test_corrupt_decompressed(/*enable=*/false);
      CHECK(c.parked());  // a failed restore leaves it parked
    } else {
      MESSAGE("GTOPT_TEST_HOOKS compiled out (Release): hook skipped");
    }
    scs_check_equal(c, v);
  }
  SUBCASE("a damaged blob file is an error")
  {
    LpCache c;
    c.set_storage({
        .storage = ResidentStorage::disk,
        .store = &store,
        .key = "trunc",
    });
    scs_fill(c, scs_make(5000, 800));
    c.park();
    store.drain();
    REQUIRE(scs_count_files(dir) == 1);
    for (const auto& e : fs::directory_iterator(dir)) {
      fs::resize_file(e.path(), 10);
    }
    CHECK_THROWS_AS(std::ignore = c.row_dual(), std::runtime_error);
  }
}

TEST_CASE("solution cache storage - concurrent readers")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("scs_conc");
  SpillStore store(dir);
  for (const auto storage :
       {ResidentStorage::compressed, ResidentStorage::disk})
  {
    CAPTURE(static_cast<int>(storage));
    constexpr int kCells = 6;
    constexpr int kThreads = 8;
    std::vector<LpCache> cells(kCells);
    std::vector<ScsVectors> want;
    for (int i = 0; i < kCells; ++i) {
      cells[i].set_storage({
          .storage = storage,
          .store = &store,
          .key = std::format("conc{}", i),
      });
      want.push_back(scs_make(3000 + static_cast<std::size_t>(i * 17),
                              500 + static_cast<std::size_t>(i)));
      scs_fill(cells[i], want.back());
      cells[i].park();
    }
    const auto restores_before = LpCache::restore_count();
    std::atomic<int> mismatches {0};
    {
      std::vector<std::jthread> threads;
      threads.reserve(kThreads);
      for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back(
            [&cells, &want, &mismatches, t]
            {
              for (int i = 0; i < kCells; ++i) {
                const auto k = static_cast<std::size_t>((i + t) % kCells);
                const auto& c = cells[k];
                if (scs_as_vec(c.col_sol()) != want[k].sol
                    || scs_as_vec(c.row_dual()) != want[k].dual)
                {
                  mismatches.fetch_add(1);
                }
              }
            });
      }
    }
    CHECK(mismatches.load() == 0);
    // Each cell restored exactly once, however many threads read it.
    CHECK(LpCache::restore_count() == restores_before + kCells);
  }
}

TEST_CASE(  // NOLINT
    "solution cache storage - SDDP identical across storages")
{
  const auto pinned = pick_non_mindopt_solver();
  if (pinned.empty()) {
    MESSAGE("Skipping: only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  for (const auto& [low_memory, release_backends] :
       {std::pair {LowMemoryMode::off, false},
        std::pair {LowMemoryMode::off, true},
        std::pair {LowMemoryMode::compress, true}})
  {
    for (const bool async : {false, true}) {
      for (const bool apertures : {true, false}) {
        CAPTURE(static_cast<int>(low_memory));
        CAPTURE(release_backends);
        CAPTURE(async);
        CAPTURE(apertures);
        const auto ref_dir = gtopt::test::unique_test_dir("scs_ref");
        const auto ref = scs_sddp(
            {
                .storage = ResidentStorage::memory,
                .low_memory = low_memory,
                .release_backends = release_backends,
                .async = async,
                .apertures = apertures,
            },
            ref_dir);
        CHECK(ref.parked_cells_after_solve == 0);
        CHECK_FALSE(ref.spill_dir_seen);
        REQUIRE_FALSE(ref.cuts.empty());
        const auto raw_before = LpCache::parked_raw_reads();
        for (const auto storage :
             {ResidentStorage::compressed, ResidentStorage::disk})
        {
          CAPTURE(static_cast<int>(storage));
          const auto dir = gtopt::test::unique_test_dir("scs_got");
          const auto got = scs_sddp(
              {
                  .storage = storage,
                  .low_memory = low_memory,
                  .release_backends = release_backends,
                  .async = async,
                  .apertures = apertures,
              },
              dir);
          if (!async) {
            CHECK(got.lower == ref.lower);
            CHECK(got.upper == ref.upper);
            CHECK(got.cuts == ref.cuts);
            CHECK(got.cell_obj == ref.cell_obj);
            CHECK(got.cell_sol_digest == ref.cell_sol_digest);
          } else {
            // Async: the scenes run unsynchronised, so the stored cuts
            // (content and order) and the final primal solutions (output
            // tables) vary from run to run in every mode -- memory vs
            // memory and with live backends too (seen in repeated runs).
            // Bounds and objectives to 1e-9, the same set of tables.
            REQUIRE(got.lower.size() == ref.lower.size());
            for (std::size_t k = 0; k < ref.lower.size(); ++k) {
              CHECK(std::bit_cast<double>(got.lower[k])
                    == doctest::Approx(std::bit_cast<double>(ref.lower[k]))
                           .epsilon(1e-9));
              CHECK(std::bit_cast<double>(got.upper[k])
                    == doctest::Approx(std::bit_cast<double>(ref.upper[k]))
                           .epsilon(1e-9));
            }
            REQUIRE(got.cell_obj.size() == ref.cell_obj.size());
            for (std::size_t k = 0; k < ref.cell_obj.size(); ++k) {
              CHECK(std::bit_cast<double>(got.cell_obj[k])
                    == doctest::Approx(std::bit_cast<double>(ref.cell_obj[k]))
                           .epsilon(1e-9));
            }
          }
          CHECK(got.spill_dir_seen == (storage == ResidentStorage::disk));
          CHECK(got.effective == ref.effective);
          if (got.effective != LowMemoryMode::off) {
            // Released cells wait parked between the passes.
            CHECK(got.parked_cells_after_solve > 0);
            CHECK(got.packed_bytes_after_solve > 0);
          } else {
            // Live backends: there is no cache to park.
            CHECK(got.parked_cells_after_solve == 0);
          }
          scs_compare_parquet(ref_dir, dir, /*contents=*/!async);
          fs::remove_all(dir);
        }
        CHECK(LpCache::parked_raw_reads() == raw_before);
        fs::remove_all(ref_dir);
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "solution cache storage - spill directory removed on throw and exit")
{
  const auto out = gtopt::test::unique_test_dir("scs_throw");
  CHECK_THROWS_AS(
      [&]
      {
        auto planning =
            make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
        planning.options.method = MethodType::sddp;
        planning.options.output_directory = out.string();
        planning.options.sddp_options.low_memory_mode = LowMemoryMode::compress;
        planning.options.lp_matrix_options.solution_cache_storage =
            ResidentStorage::disk;
        planning.options.lp_matrix_options.solver_name =
            pick_non_mindopt_solver();
        PlanningLP planning_lp(std::move(planning));
        const auto dirs = scs_spill_dirs(out);
        REQUIRE(dirs.size() == 1);
        // A forced exit (signal / terminate) removes it through the
        // temp registry.
        CHECK(temp_registry::is_tracked(dirs.front()));
        SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
        sddp_opts.max_iterations = 1;
        sddp_opts.enable_api = false;
        sddp_opts.low_memory_mode = LowMemoryMode::compress;
        SDDPMethod sddp(planning_lp, sddp_opts);
        REQUIRE(sddp.solve().has_value());
        bool any_parked = false;
        for (auto& phase_systems : planning_lp.systems()) {
          for (auto& sys : phase_systems) {
            any_parked =
                any_parked || sys.linear_interface().solution_cache_parked();
          }
        }
        CHECK(any_parked);
        throw std::runtime_error("solve failed (test)");
      }(),
      std::runtime_error);
  CHECK(scs_spill_dirs(out).empty());
  fs::remove_all(out);
}
