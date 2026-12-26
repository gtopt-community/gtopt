// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_aperture_shell_release.cpp
 * @brief     Packed aperture state drops the element objects too
 * @date      2026-12-22
 *
 * Under `aperture_resident_storage = compressed | disk` (the default
 * under `low_memory = compress`) a cell keeps only the packed index state
 * of its aperture-updatable types (`FlowLP`, the profiles) between visits;
 * the element objects are dropped and rebuilt from the `System` input for
 * the visit.  On CEN 3y the shells alone were 760 MiB "live" (895 flows x
 * 824 B x 1080 cells) next to 8.7 MiB packed.
 *
 * Invariants:
 *  - after the build every packed cell holds no element of those types,
 *    its live aperture bytes are 0 and the process counters say so;
 *  - `memory` (explicit) keeps the objects live, as before;
 *  - restore rebuilds the same elements (uids, order, schedules) with
 *    the same index state, bit for bit, as a `memory` build; the packed
 *    copy round-trips through its checksum; restore / release cycle;
 *  - restore is a no-op when not freed, release a no-op when not packed;
 *  - SDDP with apertures and a generator profile: bounds and cuts are
 *    bit-identical between the packed default, `disk` and `memory`, and
 *    every packed cell is freed again after the solve;
 *  - the resident breakdown counts the packed bytes only.
 * Helpers are prefixed `asr_` for unity builds.
 */

#include <bit>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/capacity_profile_lp.hpp>
#include <gtopt/flow_lp.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/state_codec.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

using AsrStorage = std::optional<ResidentStorage>;

/// The 4-aperture two-reservoir fixture plus a solar unit whose profile
/// differs per scenario, so the apertures rewrite flows AND a profile.
/// The `GeneratorProfile` input is folded into a `CapacityProfile` at
/// build (`System::fold_legacy_profiles`): the cells hold it as a
/// `CapacityProfileLP`, never as a `GeneratorProfileLP`.
[[nodiscard]] auto asr_planning(AsrStorage storage, const fs::path& out_dir)
    -> Planning
{
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
  planning.options.method = MethodType::sddp;
  planning.options.output_directory = out_dir.string();
  planning.options.lp_matrix_options.solver_name = pick_non_mindopt_solver();
  planning.options.sddp_options.low_memory_mode = LowMemoryMode::compress;
  planning.options.lp_matrix_options.aperture_resident_storage = storage;

  planning.system.generator_array.push_back(Generator {
      .uid = Uid {9},
      .name = "solar",
      .bus = Uid {1},
      .gcost = 0.0,
      .capacity = 20.0,
  });
  constexpr int num_phases = 10;
  std::vector<std::vector<std::vector<double>>> profile;
  profile.reserve(4);
  for (int sc = 0; sc < 4; ++sc) {
    std::vector<std::vector<double>> per_stage;
    per_stage.reserve(num_phases);
    for (int st = 0; st < num_phases; ++st) {
      per_stage.push_back({0.2 * static_cast<double>(sc + 1)});
    }
    profile.push_back(std::move(per_stage));
  }
  planning.system.generator_profile_array = {
      GeneratorProfile {
          .uid = Uid {1},
          .name = "solar_profile",
          .generator = Uid {9},
          .profile = std::move(profile),
      },
  };
  return planning;
}

[[nodiscard]] auto asr_cells(PlanningLP& plp) -> std::vector<SystemLP*>
{
  std::vector<SystemLP*> out;
  for (auto& phase_systems : plp.systems()) {
    for (auto& sys : phase_systems) {
      out.push_back(&sys);
    }
  }
  return out;
}

template<typename T>
[[nodiscard]] auto asr_state_bytes(SystemLP& sys) -> std::vector<char>
{
  StateWriter w;
  for (const auto& e : sys.elements<T>()) {
    e.write_aperture_state(w);
  }
  return w.take();
}

template<typename T>
[[nodiscard]] auto asr_uids(SystemLP& sys) -> std::vector<Uid>
{
  std::vector<Uid> out;
  for (const auto& e : sys.elements<T>()) {
    out.push_back(Uid {e.uid()});
  }
  return out;
}

struct AsrRun
{
  std::uint64_t lower {0};
  std::uint64_t upper {0};
  std::vector<std::tuple<int, int, std::uint64_t, std::vector<std::uint64_t>>>
      cuts;
  std::size_t cells {0};
  std::size_t freed_after {0};
  std::size_t live_flows_after {0};
};

[[nodiscard]] auto asr_sddp(AsrStorage storage, const fs::path& out_dir)
    -> AsrRun
{
  PlanningLP plp(asr_planning(storage, out_dir));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 4;
  opts.min_iterations = 4;
  opts.convergence_tol = 0.0;
  opts.enable_api = false;
  opts.apertures = std::nullopt;  // per-phase apertures
  // Simplex vertices for bit identity (see test_resident_storage.cpp).
  opts.basis_cross_mode = BasisCrossMode::full_cross;
  opts.low_memory_mode = LowMemoryMode::compress;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  AsrRun run;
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
  for (auto* sys : asr_cells(plp)) {
    ++run.cells;
    run.freed_after += sys->aperture_state_freed() ? 1 : 0;
    // A cell rebuilt whole (write-out of the simulation pass) holds every
    // type live until it retires; only the cells between visits count.
    if (!sys->disposable_collections_resident()) {
      run.live_flows_after += sys->elements<FlowLP>().size();
    }
  }
  return run;
}

[[nodiscard]] bool asr_have_solver()
{
  if (pick_non_mindopt_solver().empty()) {
    MESSAGE("Skipping: only MindOpt available (see pick_non_mindopt_solver)");
    return false;
  }
  return true;
}

}  // namespace

TEST_CASE(  // NOLINT
    "aperture shells - packed cells hold no aperture element after the build")
{
  if (!asr_have_solver()) {
    return;
  }
  for (const auto storage : {AsrStorage {},
                             AsrStorage {ResidentStorage::compressed},
                             AsrStorage {ResidentStorage::disk}})
  {
    CAPTURE(storage.has_value());
    const auto dir = gtopt::test::unique_test_dir("asr_build");
    {
      const auto stats0 = SystemLP::collection_stats();
      PlanningLP plp(asr_planning(storage, dir));
      const auto stats1 = SystemLP::collection_stats();
      const auto cells = asr_cells(plp);
      REQUIRE_FALSE(cells.empty());
      std::uint64_t packed_ram = 0;
      for (auto* sys : cells) {
        CHECK(sys->aperture_state_freed());
        CHECK(sys->elements<FlowLP>().empty());
        CHECK(sys->elements<CapacityProfileLP>().empty());
        CHECK(sys->aperture_resident_bytes() == 0);
        CHECK_FALSE(sys->aperture_state().empty());
        // The aperture-updatable types still count as resident: the
        // aperture pass restores, it never rebuilds the whole tuple.
        CHECK(sys->aperture_collections_resident());
        packed_ram += sys->aperture_state().ram_bytes;
        if (storage == ResidentStorage::disk) {
          CHECK_FALSE(sys->aperture_state().spilled.empty());
          CHECK(sys->aperture_state().ram_bytes == 0);
        } else {
          CHECK(sys->aperture_state().spilled.empty());
          CHECK(sys->aperture_state().ram_bytes > 0);
          CHECK(sys->aperture_state().packed.checksum.has_value());
        }
      }
      // The process counters: every cell accounted, 0 live bytes.
      CHECK(stats1.aperture_resident_cells - stats0.aperture_resident_cells
            == cells.size());
      CHECK(stats1.aperture_resident_bytes == stats0.aperture_resident_bytes);
      CHECK(stats1.aperture_state_ram_bytes - stats0.aperture_state_ram_bytes
            == packed_ram);
      // The breakdown counts the packed bytes, nothing live.
      const auto b = plp.lp_memory_breakdown();
      CHECK(b.cells_aperture_packed == cells.size());
      CHECK(b.aperture_state == packed_ram);
    }
    fs::remove_all(dir);
  }
}

TEST_CASE(  // NOLINT
    "aperture shells - explicit memory keeps the elements live")
{
  if (!asr_have_solver()) {
    return;
  }
  const auto dir = gtopt::test::unique_test_dir("asr_mem");
  {
    const auto stats0 = SystemLP::collection_stats();
    PlanningLP plp(asr_planning(ResidentStorage::memory, dir));
    const auto stats1 = SystemLP::collection_stats();
    const auto& flows = asr_cells(plp).front()->system().flow_array;
    std::uint64_t live = 0;
    for (auto* sys : asr_cells(plp)) {
      CHECK_FALSE(sys->aperture_state_freed());
      CHECK(sys->aperture_state().empty());
      CHECK(sys->elements<FlowLP>().size() == flows.size());
      CHECK(sys->elements<CapacityProfileLP>().size() == 1);
      // At least the objects themselves.
      CHECK(sys->aperture_resident_bytes()
            >= (flows.size() * sizeof(FlowLP)) + sizeof(CapacityProfileLP));
      live += sys->aperture_resident_bytes();
      // No packed copy: both calls are no-ops.
      sys->release_aperture_state();
      CHECK_FALSE(sys->aperture_state_freed());
      CHECK(sys->elements<FlowLP>().size() == flows.size());
      sys->restore_aperture_state();
      CHECK(sys->elements<FlowLP>().size() == flows.size());
    }
    CHECK(stats1.aperture_resident_bytes - stats0.aperture_resident_bytes
          == live);
    CHECK(plp.lp_memory_breakdown().cells_aperture_packed == 0);
    CHECK(plp.lp_memory_breakdown().aperture_state == live);
  }
  fs::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "aperture shells - restore rebuilds the memory-build elements bit for bit")
{
  if (!asr_have_solver()) {
    return;
  }
  const auto ref_dir = gtopt::test::unique_test_dir("asr_ref");
  PlanningLP ref(asr_planning(ResidentStorage::memory, ref_dir));
  const auto ref_cells = asr_cells(ref);
  for (const auto storage :
       {ResidentStorage::compressed, ResidentStorage::disk})
  {
    CAPTURE(static_cast<int>(storage));
    const auto dir = gtopt::test::unique_test_dir("asr_restore");
    {
      PlanningLP got(asr_planning(storage, dir));
      const auto cells = asr_cells(got);
      REQUIRE(cells.size() == ref_cells.size());
      for (std::size_t i = 0; i < cells.size(); ++i) {
        auto& sys = *cells[i];
        auto& ref_sys = *ref_cells[i];
        CAPTURE(i);
        const auto want_flows = asr_state_bytes<FlowLP>(ref_sys);
        const auto want_profiles = asr_state_bytes<CapacityProfileLP>(ref_sys);
        // The packed copy is the concatenated element state (checksum
        // verified on read).
        CHECK(sys.aperture_state().bytes().size()
              == want_flows.size() + want_profiles.size());
        for (int round = 0; round < 3; ++round) {
          CAPTURE(round);
          // A second restore is a no-op.
          sys.restore_aperture_state();
          sys.restore_aperture_state();
          CHECK_FALSE(sys.aperture_state_freed());
          CHECK(asr_uids<FlowLP>(sys) == asr_uids<FlowLP>(ref_sys));
          CHECK(asr_uids<CapacityProfileLP>(sys)
                == asr_uids<CapacityProfileLP>(ref_sys));
          CHECK(asr_state_bytes<FlowLP>(sys) == want_flows);
          CHECK(asr_state_bytes<CapacityProfileLP>(sys) == want_profiles);
          CHECK(sys.aperture_resident_bytes()
                == ref_sys.aperture_resident_bytes());
          // The rebuilt schedules read the same inflows.
          const auto& flows = sys.elements<FlowLP>();
          const auto& ref_flows = ref_sys.elements<FlowLP>();
          for (std::size_t f = 0; f < flows.size(); ++f) {
            for (const auto& scen : got.simulation().scenarios()) {
              for (const auto& stage : sys.phase().stages()) {
                for (const auto& block : stage.blocks()) {
                  const auto a = flows[f].aperture_value(
                      scen.uid(), stage.uid(), block.uid());
                  const auto b = ref_flows[f].aperture_value(
                      scen.uid(), stage.uid(), block.uid());
                  CHECK(a.has_value() == b.has_value());
                  CHECK(std::bit_cast<std::uint64_t>(a.value_or(-1.0))
                        == std::bit_cast<std::uint64_t>(b.value_or(-1.0)));
                }
              }
            }
          }
          sys.release_aperture_state();
          CHECK(sys.aperture_state_freed());
          CHECK(sys.elements<FlowLP>().empty());
          CHECK(sys.elements<CapacityProfileLP>().empty());
          CHECK(sys.aperture_resident_bytes() == 0);
          // A second release is a no-op.
          sys.release_aperture_state();
          CHECK(sys.aperture_state_freed());
        }
      }
    }
    fs::remove_all(dir);
  }
  fs::remove_all(ref_dir);
}

TEST_CASE(  // NOLINT
    "aperture shells - eviction forgets the packed copy, rebuild repacks")
{
  if (!asr_have_solver()) {
    return;
  }
  const auto dir = gtopt::test::unique_test_dir("asr_evict");
  {
    PlanningLP plp(asr_planning(std::nullopt, dir));
    auto& sys = *asr_cells(plp).front();
    REQUIRE(sys.aperture_state_freed());
    sys.clear_collections_for_eviction();
    CHECK_FALSE(sys.aperture_state_freed());
    CHECK(sys.aperture_state().empty());
    CHECK_FALSE(sys.aperture_collections_resident());
    // Rebuilding brings every type back live (write-out path) ...
    sys.rebuild_collections_if_needed();
    CHECK(sys.elements<FlowLP>().size() == sys.system().flow_array.size());
    CHECK_FALSE(sys.aperture_state_freed());
    // ... and dropping the disposable types packs and frees again.
    sys.clear_disposable_collections();
    CHECK(sys.aperture_state_freed());
    CHECK(sys.elements<FlowLP>().empty());
    CHECK_FALSE(sys.aperture_state().empty());
    sys.restore_aperture_state();
    CHECK(sys.elements<FlowLP>().size() == sys.system().flow_array.size());
    sys.release_aperture_state();
    CHECK(sys.elements<FlowLP>().empty());
  }
  fs::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "aperture shells - SDDP bounds and cuts identical to live elements")
{
  if (!asr_have_solver()) {
    return;
  }
  const auto ref_dir = gtopt::test::unique_test_dir("asr_sddp_ref");
  const auto ref = asr_sddp(ResidentStorage::memory, ref_dir);
  REQUIRE_FALSE(ref.cuts.empty());
  CHECK(ref.freed_after == 0);
  for (const auto storage : {AsrStorage {},
                             AsrStorage {ResidentStorage::compressed},
                             AsrStorage {ResidentStorage::disk}})
  {
    CAPTURE(storage.has_value());
    const auto dir = gtopt::test::unique_test_dir("asr_sddp");
    const auto got = asr_sddp(storage, dir);
    CHECK(got.lower == ref.lower);
    CHECK(got.upper == ref.upper);
    CHECK(got.cuts == ref.cuts);
    // Between visits nothing of the aperture types stays live.
    CHECK(got.live_flows_after == 0);
    fs::remove_all(dir);
  }
  fs::remove_all(ref_dir);
}
