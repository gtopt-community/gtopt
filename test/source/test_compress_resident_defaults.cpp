// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_compress_resident_defaults.cpp
 * @brief     Per-cell resident storages follow `low_memory = compress`
 * @date      2026-12-22
 *
 * Invariants:
 *  - unset `aperture_resident_storage` / `solution_cache_storage` resolve
 *    to `compressed` under the resolved `low_memory = compress` and to
 *    `memory` under `off`;
 *  - an explicit setting (`memory` included) always wins over the
 *    low_memory-driven default;
 *  - the built cells carry the resolved storage (SystemLP and its
 *    LinearInterface), monolithic stays `memory`;
 *  - SDDP with apertures: lower / upper bounds and every stored cut are
 *    bit-identical between the new defaults and an explicit `memory`;
 *  - the same holds for packed (`basis_storage = compressed`, the default
 *    under compress) vs plain warm-start bases, with and without the
 *    first-aperture basis seed (`aperture_seed_basis`).
 * Helpers are prefixed `crd_` for unity builds.
 */

#include <algorithm>
#include <bit>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_method.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

using OptStorage = std::optional<ResidentStorage>;

/// Resolved storages of every built cell of a PlanningLP.
struct CrdCells
{
  std::vector<ResidentStorage> aperture;
  std::vector<ResidentStorage> cache;
};

[[nodiscard]] auto crd_planning(LowMemoryMode low_memory,
                                OptStorage aperture,
                                OptStorage cache,
                                const fs::path& out_dir) -> Planning
{
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
  planning.options.method = MethodType::sddp;
  planning.options.output_directory = out_dir.string();
  planning.options.lp_matrix_options.solver_name = pick_non_mindopt_solver();
  planning.options.sddp_options.low_memory_mode = low_memory;
  planning.options.lp_matrix_options.aperture_resident_storage = aperture;
  planning.options.lp_matrix_options.solution_cache_storage = cache;
  return planning;
}

[[nodiscard]] auto crd_cells(PlanningLP& planning_lp) -> CrdCells
{
  CrdCells out;
  for (auto& phase_systems : planning_lp.systems()) {
    for (auto& sys : phase_systems) {
      out.aperture.push_back(sys.aperture_storage());
      out.cache.push_back(sys.linear_interface().solution_cache_storage());
    }
  }
  return out;
}

[[nodiscard]] bool crd_all(const std::vector<ResidentStorage>& v,
                           ResidentStorage s)
{
  return !v.empty() && std::ranges::all_of(v, [s](auto x) { return x == s; });
}

struct CrdRun
{
  std::uint64_t lower {0};
  std::uint64_t upper {0};
  std::vector<std::tuple<int, int, std::uint64_t, std::vector<std::uint64_t>>>
      cuts;
};

[[nodiscard]] auto crd_sddp(LowMemoryMode low_memory,
                            OptStorage aperture,
                            OptStorage cache,
                            const fs::path& out_dir,
                            OptStorage basis = std::nullopt,
                            bool aperture_seed_basis = false) -> CrdRun
{
  PlanningLP planning_lp(crd_planning(low_memory, aperture, cache, out_dir));
  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 4;
  sddp_opts.min_iterations = 4;
  sddp_opts.convergence_tol = 0.0;
  sddp_opts.enable_api = false;
  sddp_opts.apertures = std::nullopt;  // per-phase apertures
  // Simplex vertices for bit identity (see test_resident_storage.cpp).
  sddp_opts.basis_cross_mode = BasisCrossMode::full_cross;
  sddp_opts.low_memory_mode = low_memory;
  sddp_opts.basis_storage = basis;
  sddp_opts.aperture_seed_basis = aperture_seed_basis;
  SDDPMethod sddp(planning_lp, sddp_opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  CrdRun run;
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
  return run;
}

}  // namespace

TEST_CASE("compress resident defaults - resident_storage_default")  // NOLINT
{
  using P = PlanningOptionsLP;
  static_assert(P::resident_storage_default(LowMemoryMode::compress,
                                            ResidentStorage::memory)
                == ResidentStorage::compressed);
  static_assert(
      P::resident_storage_default(LowMemoryMode::off, ResidentStorage::memory)
      == ResidentStorage::memory);
  static_assert(
      P::resident_storage_default(LowMemoryMode::off, ResidentStorage::disk)
      == ResidentStorage::disk);
  static_assert(P::default_compress_resident_storage
                == ResidentStorage::compressed);
  // `off` + `release_backends` resolves to compress with an uncompressed
  // snapshot: still `off` for the user, the off default stays.
  static_assert(P::resident_storage_default(LowMemoryMode::compress,
                                            ResidentStorage::memory,
                                            CompressionCodec::uncompressed)
                == ResidentStorage::memory);
  static_assert(P::resident_storage_default(LowMemoryMode::compress,
                                            ResidentStorage::memory,
                                            CompressionCodec::zstd)
                == ResidentStorage::compressed);
  static_assert(P::resident_storage_default(LowMemoryMode::compress,
                                            ResidentStorage::memory,
                                            CompressionCodec::lz4)
                == ResidentStorage::compressed);
  // The `off` defaults are unchanged (the previous behaviour).
  static_assert(P::default_aperture_resident_storage
                == ResidentStorage::memory);
  static_assert(P::default_solution_cache_storage == ResidentStorage::memory);
  CHECK(P::resident_storage_default(LowMemoryMode::compress,
                                    ResidentStorage::disk)
        == ResidentStorage::compressed);
}

TEST_CASE("compress resident defaults - option resolution")  // NOLINT
{
  SUBCASE("unset: follows low_memory")
  {
    const PlanningOptions popts;
    const PlanningOptionsLP o(popts);
    CHECK(o.aperture_resident_storage(LowMemoryMode::compress)
          == ResidentStorage::compressed);
    CHECK(o.solution_cache_storage(LowMemoryMode::compress)
          == ResidentStorage::compressed);
    CHECK(o.aperture_resident_storage(LowMemoryMode::off)
          == ResidentStorage::memory);
    CHECK(o.solution_cache_storage(LowMemoryMode::off)
          == ResidentStorage::memory);
    // An uncompressed snapshot (`off` + release_backends) keeps memory.
    CHECK(o.aperture_resident_storage(LowMemoryMode::compress,
                                      CompressionCodec::uncompressed)
          == ResidentStorage::memory);
    CHECK(o.solution_cache_storage(LowMemoryMode::compress,
                                   CompressionCodec::uncompressed)
          == ResidentStorage::memory);
    CHECK(
        o.basis_storage(LowMemoryMode::compress, CompressionCodec::uncompressed)
        == ResidentStorage::memory);
    // The no-argument accessors keep the `off` default.
    CHECK(o.aperture_resident_storage() == ResidentStorage::memory);
    CHECK(o.solution_cache_storage() == ResidentStorage::memory);
  }

  for (const auto explicit_s : {ResidentStorage::memory,
                                ResidentStorage::compressed,
                                ResidentStorage::disk})
  {
    CAPTURE(static_cast<int>(explicit_s));
    PlanningOptions popts;
    popts.lp_matrix_options.aperture_resident_storage = explicit_s;
    popts.lp_matrix_options.solution_cache_storage = explicit_s;
    const PlanningOptionsLP o(popts);
    for (const auto lm : {LowMemoryMode::off, LowMemoryMode::compress}) {
      CAPTURE(static_cast<int>(lm));
      // An explicit value always wins, `memory` under compress included.
      CHECK(o.aperture_resident_storage(lm) == explicit_s);
      CHECK(o.solution_cache_storage(lm) == explicit_s);
    }
  }

  SUBCASE("one explicit, the other follows low_memory")
  {
    PlanningOptions popts;
    popts.lp_matrix_options.aperture_resident_storage = ResidentStorage::memory;
    const PlanningOptionsLP o(popts);
    CHECK(o.aperture_resident_storage(LowMemoryMode::compress)
          == ResidentStorage::memory);
    CHECK(o.solution_cache_storage(LowMemoryMode::compress)
          == ResidentStorage::compressed);
  }
}

TEST_CASE(  // NOLINT
    "compress resident defaults - built cells carry the resolved storage")
{
  if (pick_non_mindopt_solver().empty()) {
    MESSAGE("Skipping: only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  struct Case
  {
    LowMemoryMode low_memory {LowMemoryMode::off};
    OptStorage aperture {};
    OptStorage cache {};
    ResidentStorage want_aperture {ResidentStorage::memory};
    ResidentStorage want_cache {ResidentStorage::memory};
  };
  for (const auto& c :
       {
           Case {
               .low_memory = LowMemoryMode::compress,
               .aperture = std::nullopt,
               .cache = std::nullopt,
               .want_aperture = ResidentStorage::compressed,
               .want_cache = ResidentStorage::compressed,
           },
           // `off` (release_backends default true) resolves to compress
           // with an uncompressed snapshot: the memory defaults stay.
           Case {
               .low_memory = LowMemoryMode::off,
               .aperture = std::nullopt,
               .cache = std::nullopt,
               .want_aperture = ResidentStorage::memory,
               .want_cache = ResidentStorage::memory,
           },
           Case {
               .low_memory = LowMemoryMode::compress,
               .aperture = ResidentStorage::memory,
               .cache = ResidentStorage::memory,
               .want_aperture = ResidentStorage::memory,
               .want_cache = ResidentStorage::memory,
           },
           Case {
               .low_memory = LowMemoryMode::compress,
               .aperture = ResidentStorage::memory,
               .cache = std::nullopt,
               .want_aperture = ResidentStorage::memory,
               .want_cache = ResidentStorage::compressed,
           },
           Case {
               .low_memory = LowMemoryMode::off,
               .aperture = ResidentStorage::compressed,
               .cache = ResidentStorage::compressed,
               .want_aperture = ResidentStorage::compressed,
               .want_cache = ResidentStorage::compressed,
           },
       })
  {
    CAPTURE(static_cast<int>(c.low_memory));
    CAPTURE(static_cast<int>(c.want_aperture));
    CAPTURE(static_cast<int>(c.want_cache));
    const auto dir = gtopt::test::unique_test_dir("crd_cells");
    {
      PlanningLP planning_lp(
          crd_planning(c.low_memory, c.aperture, c.cache, dir));
      const auto cells = crd_cells(planning_lp);
      CHECK(crd_all(cells.aperture, c.want_aperture));
      CHECK(crd_all(cells.cache, c.want_cache));
    }
    fs::remove_all(dir);
  }
}

TEST_CASE(  // NOLINT
    "compress resident defaults - monolithic keeps memory")
{
  if (pick_non_mindopt_solver().empty()) {
    MESSAGE("Skipping: only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto dir = gtopt::test::unique_test_dir("crd_mono");
  {
    auto planning =
        crd_planning(LowMemoryMode::compress, std::nullopt, std::nullopt, dir);
    planning.options.method = MethodType::monolithic;
    PlanningLP planning_lp(std::move(planning));
    const auto cells = crd_cells(planning_lp);
    // Monolithic forces low_memory off, so the off default applies.
    CHECK(crd_all(cells.aperture, ResidentStorage::memory));
    CHECK(crd_all(cells.cache, ResidentStorage::memory));
  }
  fs::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "compress resident defaults - SDDP bounds and cuts identical to memory")
{
  if (pick_non_mindopt_solver().empty()) {
    MESSAGE("Skipping: only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto ref_dir = gtopt::test::unique_test_dir("crd_ref");
  const auto ref = crd_sddp(LowMemoryMode::compress,
                            ResidentStorage::memory,
                            ResidentStorage::memory,
                            ref_dir);
  REQUIRE_FALSE(ref.cuts.empty());
  const auto dir = gtopt::test::unique_test_dir("crd_def");
  const auto got =
      crd_sddp(LowMemoryMode::compress, std::nullopt, std::nullopt, dir);
  CHECK(got.lower == ref.lower);
  CHECK(got.upper == ref.upper);
  CHECK(got.cuts == ref.cuts);
  // Explicit `compressed` == the default under compress, bit for bit.
  const auto exp_dir = gtopt::test::unique_test_dir("crd_exp");
  const auto exp = crd_sddp(LowMemoryMode::compress,
                            ResidentStorage::compressed,
                            ResidentStorage::compressed,
                            exp_dir);
  CHECK(exp.lower == got.lower);
  CHECK(exp.upper == got.upper);
  CHECK(exp.cuts == got.cuts);
  fs::remove_all(ref_dir);
  fs::remove_all(dir);
  fs::remove_all(exp_dir);
}

TEST_CASE(  // NOLINT
    "compress resident defaults - packed bases give identical SDDP runs")
{
  if (pick_non_mindopt_solver().empty()) {
    MESSAGE("Skipping: only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  for (const bool seed : {false, true}) {
    for (const auto low_memory : {LowMemoryMode::off, LowMemoryMode::compress})
    {
      CAPTURE(seed);
      CAPTURE(static_cast<int>(low_memory));
      const auto ref_dir = gtopt::test::unique_test_dir("crd_bref");
      const auto ref = crd_sddp(low_memory,
                                std::nullopt,
                                std::nullopt,
                                ref_dir,
                                ResidentStorage::memory,
                                seed);
      REQUIRE_FALSE(ref.cuts.empty());
      for (const OptStorage basis : {OptStorage {ResidentStorage::compressed},
                                     OptStorage {ResidentStorage::disk},
                                     OptStorage {}})
      {
        CAPTURE(basis.has_value());
        const auto dir = gtopt::test::unique_test_dir("crd_bgot");
        const auto got =
            crd_sddp(low_memory, std::nullopt, std::nullopt, dir, basis, seed);
        CHECK(got.lower == ref.lower);
        CHECK(got.upper == ref.upper);
        CHECK(got.cuts == ref.cuts);
        fs::remove_all(dir);
      }
      fs::remove_all(ref_dir);
    }
  }
}

TEST_CASE(  // NOLINT
    "compress resident defaults - resident-bytes accounting")
{
  if (pick_non_mindopt_solver().empty()) {
    MESSAGE("Skipping: only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  for (const auto basis : {OptStorage {ResidentStorage::memory},
                           OptStorage {ResidentStorage::compressed}})
  {
    CAPTURE(static_cast<int>(*basis));
    const auto dir = gtopt::test::unique_test_dir("crd_acct");
    {
      PlanningLP planning_lp(crd_planning(
          LowMemoryMode::compress, std::nullopt, std::nullopt, dir));
      const auto b0 = planning_lp.lp_memory_breakdown();
      CHECK(b0.cells > 0);
      CHECK(b0.bases == 0);
      CHECK(b0.aperture_data == 0);
      // The total is the sum of the byte items, each within it.
      CHECK(b0.accounted()
            == b0.compressed_lp + b0.solution_cache + b0.cache_bounds
                + b0.scales + b0.labels + b0.aperture_state + b0.flat_lp
                + b0.replay + b0.collections + b0.state_vars + b0.fingerprint);
      for (const auto item : {b0.compressed_lp,
                              b0.solution_cache,
                              b0.cache_bounds,
                              b0.scales,
                              b0.labels,
                              b0.aperture_state,
                              b0.flat_lp,
                              b0.replay,
                              b0.collections,
                              b0.state_vars,
                              b0.fingerprint})
      {
        CHECK(item <= b0.accounted());
      }
      // Reservoir states are registered per cell.
      CHECK(b0.state_vars > 0);
      // Released after the build: no backend, no decompressed arrays.
      CHECK(b0.cells_backend_live == 0);
      CHECK(b0.cells_flat_resident == 0);
      // Every cell keeps a compressed snapshot under compress.
      CHECK(b0.compressed_lp > 0);
      // Aperture state packed by default under compress.
      CHECK(b0.cells_aperture_packed > 0);

      SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
      sddp_opts.max_iterations = 2;
      sddp_opts.min_iterations = 2;
      sddp_opts.convergence_tol = 0.0;
      sddp_opts.enable_api = false;
      sddp_opts.apertures = std::nullopt;
      sddp_opts.basis_cross_mode = BasisCrossMode::full_cross;
      sddp_opts.low_memory_mode = LowMemoryMode::compress;
      sddp_opts.basis_storage = basis;
      SDDPMethod sddp(planning_lp, sddp_opts);
      REQUIRE(sddp.solve().has_value());

      const auto extras = sddp.memory_extras();
      // full_cross keeps forward / backward bases of every cell.
      CHECK(extras.bases > 0);
      CHECK(extras.bases_raw > 0);
      const auto b1 = planning_lp.lp_memory_breakdown(extras);
      CHECK(b1.cells == b0.cells);
      CHECK(b1.bases == extras.bases);
      CHECK(b1.bases_raw == extras.bases_raw);
      // Monotone: cuts only accumulate, and the extras only add.
      CHECK(b1.active_cuts >= b0.active_cuts);
      // The journal holds the installed cuts.
      if (b1.active_cuts > 0) {
        CHECK(b1.replay > 0);
      }
      CHECK(b1.accounted() >= planning_lp.lp_memory_breakdown().accounted());
      CHECK(b1.accounted()
            == planning_lp.lp_memory_breakdown().accounted() + extras.bases
                + extras.aperture_data);
      // The env-gated printer never throws (logging may be off).
      CHECK_NOTHROW(sddp.log_memory_breakdown("test"));
    }
    fs::remove_all(dir);
  }
}

TEST_CASE(  // NOLINT
    "compress resident defaults - collection breakdown per element class")
{
  if (pick_non_mindopt_solver().empty()) {
    MESSAGE("Skipping: only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto dir = gtopt::test::unique_test_dir("crd_types");
  {
    // Monolithic keeps every collection live: a non-empty breakdown.
    auto planning =
        crd_planning(LowMemoryMode::off, std::nullopt, std::nullopt, dir);
    planning.options.method = MethodType::monolithic;
    PlanningLP planning_lp(std::move(planning));
    const auto b = planning_lp.lp_memory_breakdown();
    REQUIRE_FALSE(b.collection_types.empty());
    CHECK(b.collections > 0);
    std::uint64_t sum = 0;
    for (const auto& t : b.collection_types) {
      CHECK_FALSE(t.name.empty());
      CHECK(t.count > 0);
      CHECK(t.bytes > 0);
      sum += t.bytes;
    }
    CHECK(sum == b.collections);
    // Largest first.
    CHECK(std::ranges::is_sorted(b.collection_types,
                                 std::ranges::greater {},
                                 &SystemLP::CollectionBytes::bytes));
    // One entry per class (summed over cells).
    for (std::size_t i = 0; i < b.collection_types.size(); ++i) {
      for (std::size_t j = i + 1; j < b.collection_types.size(); ++j) {
        CHECK(b.collection_types[i].name != b.collection_types[j].name);
      }
    }
    // The aperture-updatable types are the aperture_state item, never a
    // collection entry.
    for (const auto& t : b.collection_types) {
      CHECK(t.name != "Flow");
      CHECK(t.name != "GeneratorProfile");
    }
    // Per cell: the items sum to the whole.
    std::uint64_t cells_sum = 0;
    std::uint64_t fp_sum = 0;
    for (auto& phase_systems : planning_lp.systems()) {
      for (auto& sys : phase_systems) {
        for (const auto& item : sys.resident_collection_bytes()) {
          cells_sum += item.bytes;
        }
        fp_sum += sys.fingerprint_bytes();
        const auto d = sys.linear_interface().diag_resident_bytes();
        CHECK(d.total_bytes()
              == d.cache_bytes + d.cache_bounds_bytes + d.compressed_bytes
                  + d.scale_bytes + d.label_bytes + d.flat_bytes
                  + d.replay_bytes);
        // Monolithic keeps the flat LP and the backend live.
        CHECK(d.backend_live);
      }
    }
    CHECK(cells_sum == b.collections);
    CHECK(fp_sum == b.fingerprint);
    CHECK(b.flat_lp > 0);
    CHECK_NOTHROW(planning_lp.log_lp_memory_breakdown("test"));
  }
  fs::remove_all(dir);
}
