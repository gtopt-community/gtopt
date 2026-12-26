// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_forward_sampling.cpp
 * @brief     ForwardSamplingMode wiring + deterministic-draw unit tests
 * @date      2026-07-08
 *
 * Covers the `forward_sampling_mode` option (persistent | resampled |
 * apertures), including the simulation pass of a deterministic
 * one-aperture level (it keeps that aperture's hydrology):
 *
 *  * `sample_weighted_index` — the deterministic splitmix64-based
 *    probability-weighted draw: pure function of the key, empirical
 *    frequencies track the weights, degenerate weights fall back to a
 *    uniform draw, single-entry always returns 0.
 *  * persistent ≡ resampled on IDENTICAL scenes — with identical
 *    dynamics every drawn realization carries the same data, so the
 *    resampled forward pass must reproduce the persistent LB/UB
 *    sequences (the hard byte-identity requirement on the default
 *    path, observed through the bounds).
 *  * JSON round-trip + enum parsing for the new option.
 *
 * The oracle-tier validity cases (strict on identical dynamics,
 * WARN-only on heterogeneous) live in `test_sddp_cut_oracle.cpp`.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/sddp_types.hpp>

#include "aperture_data_cache.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

TEST_CASE("sample_weighted_index — deterministic weighted draw")  // NOLINT
{
  const std::vector<double> probs = {0.7, 0.3};

  SUBCASE("pure function of the key")
  {
    for (uint64_t it = 0; it < 16; ++it) {
      const auto a = sample_weighted_index(probs, it, 1, 2);
      const auto b = sample_weighted_index(probs, it, 1, 2);
      CHECK(a == b);
      CHECK(a < probs.size());
    }
  }

  SUBCASE("empirical frequency tracks the probabilities")
  {
    constexpr uint64_t kDraws = 4000;
    uint64_t n0 = 0;
    for (uint64_t it = 0; it < kDraws; ++it) {
      if (sample_weighted_index(probs, it, 0, 1) == 0) {
        ++n0;
      }
    }
    const double f0 = static_cast<double>(n0) / static_cast<double>(kDraws);
    CHECK(f0 == doctest::Approx(0.7).epsilon(0.06));
  }

  SUBCASE("unnormalized weights draw like their normalization")
  {
    // 6/4 must draw exactly like 0.6/0.4 for every key (the walk
    // normalizes internally).
    const std::vector<double> raw = {6.0, 4.0};
    const std::vector<double> norm = {0.6, 0.4};
    for (uint64_t it = 0; it < 64; ++it) {
      CHECK(sample_weighted_index(raw, it, 3, 7)
            == sample_weighted_index(norm, it, 3, 7));
    }
  }

  SUBCASE("degenerate weights fall back to a uniform draw")
  {
    const std::vector<double> zeros = {0.0, 0.0, 0.0};
    std::array<uint64_t, 3> counts {};
    constexpr uint64_t kDraws = 3000;
    for (uint64_t it = 0; it < kDraws; ++it) {
      const auto k = sample_weighted_index(zeros, it, 0, 1);
      REQUIRE(k < counts.size());
      ++counts[k];
    }
    for (const auto c : counts) {
      CHECK(static_cast<double>(c) / static_cast<double>(kDraws)
            == doctest::Approx(1.0 / 3.0).epsilon(0.15));
    }
  }

  SUBCASE("single entry / empty span always draw 0")
  {
    const std::vector<double> one = {1.0};
    const std::vector<double> none;
    for (uint64_t it = 0; it < 4; ++it) {
      CHECK(sample_weighted_index(one, it, 3, 5) == 0);
      CHECK(sample_weighted_index(none, it, 3, 5) == 0);
    }
  }

  SUBCASE("phase decorrelates the draw")
  {
    // Not every phase may flip the outcome, but SOME phase within a
    // small window must — otherwise the key ignores the phase.
    bool any_diff = false;
    const auto base = sample_weighted_index(probs, 7, 0, 1);
    for (uint64_t ph = 2; ph < 64 && !any_diff; ++ph) {
      any_diff = sample_weighted_index(probs, 7, 0, ph) != base;
    }
    CHECK(any_diff);
  }
}

TEST_CASE(  // NOLINT
    "SDDP forward sampling — resampled reproduces persistent bounds on "
    "identical scenes")
{
  const auto run = [](ForwardSamplingMode mode)
  {
    auto planning = make_2scene_3phase_hydro_planning(0.6, 0.4);
    PlanningLP plp(std::move(planning));

    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 6;
    opts.convergence_tol = 1.0e-9;  // keep iterating — no early exit
    opts.stationary_tol = 0.0;
    opts.cut_sharing = CutSharingMode::multicut;
    opts.forward_sampling = mode;
    opts.apertures = std::vector<Uid> {};  // pure Benders backward
    opts.enable_api = false;

    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    return *results;
  };

  const auto persistent = run(ForwardSamplingMode::persistent);
  const auto resampled = run(ForwardSamplingMode::resampled);

  // Identical dynamics: every drawn realization pins the SAME bound
  // values, so the resampled run must track the persistent one
  // iteration by iteration (both LB and UB).
  const auto n = std::min(persistent.size(), resampled.size());
  REQUIRE(n >= 2);
  for (std::size_t i = 0; i < n; ++i) {
    INFO("pos=",
         i,
         " persistent UB=",
         persistent[i].upper_bound,
         " resampled UB=",
         resampled[i].upper_bound);
    CHECK(resampled[i].upper_bound
          == doctest::Approx(persistent[i].upper_bound).epsilon(1.0e-6));
    CHECK(resampled[i].lower_bound
          == doctest::Approx(persistent[i].lower_bound).epsilon(1.0e-6));
  }
}

namespace
{

/// One forward trial of a resampled run: (iteration, scene, phase,
/// drawn scene or -1, outgoing-link trial values).
struct FsTrial
{
  std::size_t iteration {};
  std::size_t scene {};
  std::size_t phase {};
  int drawn {-1};
  /// Phase objective including α (`forward_full_obj_physical`: the
  /// forward solve, refreshed by the backward target re-solve at the
  /// same trial state).
  double obj {};
  std::vector<double> trials;
};

struct FsRun
{
  std::vector<double> lower;
  std::vector<double> upper;
  std::vector<FsTrial> trials;
};

/// resampled forward pass on HETEROGENEOUS scenes (wet /
/// dry inflow), so the drawn realization changes the forward LP data.
[[nodiscard]] auto fs_run_resampled(LowMemoryMode low_memory,
                                    bool aperture_resident) -> FsRun
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  {
    constexpr std::size_t fs_phases = 3;
    constexpr std::size_t fs_blocks = 4;
    std::vector<std::vector<std::vector<double>>> sched;
    for (const double q : {11.0, 5.0}) {
      sched.emplace_back(fs_phases, std::vector<double>(fs_blocks, q));
    }
    planning.system.flow_array[0].discharge = STBRealFieldSched {sched};
  }
  planning.options.method = MethodType::sddp;
  planning.options.sddp_options.low_memory_mode = low_memory;
  planning.options.lp_matrix_options.aperture_resident_collections =
      aperture_resident;
  PlanningLP plp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 6;
  opts.convergence_tol = 1.0e-9;  // keep iterating — no early exit
  opts.stationary_tol = 0.0;
  opts.cut_sharing = CutSharingMode::multicut;
  opts.forward_sampling = ForwardSamplingMode::resampled;
  opts.apertures = std::vector<Uid> {};  // pure Benders backward
  opts.enable_api = false;
  opts.low_memory_mode = low_memory;
  // Bit identity needs a vertex forward solve (`basis_cross_mode = off`
  // runs the forward barrier without crossover: interior solutions).
  opts.basis_cross_mode = BasisCrossMode::full_cross;

  FsRun run;
  std::size_t iteration = 0;
  SDDPMethod sddp(plp, opts);
  sddp.set_iteration_callback(
      [&run, &sddp, &iteration](const SDDPIterationResult& /*ir*/)
      {
        std::size_t s = 0;
        for (const auto& scene_states : sddp.all_scene_phase_states()) {
          std::size_t p = 0;
          for (const auto& st : scene_states) {
            FsTrial t {
                .iteration = iteration,
                .scene = s,
                .phase = p,
                .drawn =
                    st.sampled_scene ? static_cast<int>(*st.sampled_scene) : -1,
                .obj = st.forward_full_obj_physical,
                .trials = {},
            };
            for (const auto& link : st.outgoing_links) {
              t.trials.push_back(link.trial_value);
            }
            run.trials.push_back(std::move(t));
            ++p;
          }
          ++s;
        }
        ++iteration;
        return false;
      });
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  for (const auto& r : *results) {
    run.lower.push_back(r.lower_bound);
    run.upper.push_back(r.upper_bound);
  }
  return run;
}

/// Compress and off must run the same process: equal bounds every
/// iteration, equal draws, and along each forward path the same LPs.
///
/// A phase whose incoming state agrees in both runs solves the same LP,
/// so its optimal objective must agree too.  Its trial values (the
/// optimal vertex) need not: on a degenerate LP the live solver object
/// (off) and a rebuilt one (compress) can stop at different optimal
/// vertices of equal cost (HiGHS keeps the scale and solver data of
/// the live object; internal #1128).  A trial-value difference at an
/// equal objective is such an alternative optimum; the later phases of
/// that path then start from different states and are compared only
/// through the bounds.
void fs_check_same(const FsRun& ref, const FsRun& got)
{
  REQUIRE(got.lower.size() == ref.lower.size());
  REQUIRE(got.upper.size() == ref.upper.size());
  for (std::size_t i = 0; i < ref.lower.size(); ++i) {
    CAPTURE(i);
    CHECK(got.lower[i] == doctest::Approx(ref.lower[i]).epsilon(1.0e-9));
    CHECK(got.upper[i] == doctest::Approx(ref.upper[i]).epsilon(1.0e-9));
  }
  REQUIRE(got.trials.size() == ref.trials.size());
  // Entries come per (iteration, scene) in phase order: a path whose
  // trial values parted at an alternative optimum stays parted until
  // the next (iteration, scene).
  bool in_sync = true;
  for (std::size_t i = 0; i < ref.trials.size(); ++i) {
    const auto& a = ref.trials[i];
    const auto& b = got.trials[i];
    CAPTURE(a.iteration);
    CAPTURE(a.scene);
    CAPTURE(a.phase);
    REQUIRE(b.iteration == a.iteration);
    REQUIRE(b.scene == a.scene);
    REQUIRE(b.phase == a.phase);
    if (a.phase == 0) {
      in_sync = true;
    }
    CHECK(b.drawn == a.drawn);
    REQUIRE(b.trials.size() == a.trials.size());
    if (!in_sync) {
      continue;
    }
    CHECK(b.obj == doctest::Approx(a.obj).epsilon(1.0e-9));
    const bool same_vertex =
        std::ranges::equal(a.trials,
                           b.trials,
                           [](double x, double y)
                           { return x == doctest::Approx(y).epsilon(1.0e-9); });
    if (!same_vertex) {
      MESSAGE("alternative optimum at iteration ",
              a.iteration,
              " scene ",
              a.scene,
              " phase ",
              a.phase,
              " (equal objective, different trial values)");
      in_sync = false;
    }
  }
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP forward sampling — resampled realization applied under compress "
    "without resident aperture types ")
{
  const auto ref =
      fs_run_resampled(LowMemoryMode::off, /*aperture_resident=*/true);
  // The draw must leave a trace: some (scene, phase) drew the other scene.
  bool foreign_draw = false;
  for (const auto& t : ref.trials) {
    foreign_draw =
        foreign_draw || (t.drawn >= 0 && std::cmp_not_equal(t.drawn, t.scene));
  }
  REQUIRE(foreign_draw);

  SUBCASE("compress, aperture types resident")
  {
    fs_check_same(
        ref,
        fs_run_resampled(LowMemoryMode::compress, /*aperture_resident=*/true));
  }
  SUBCASE("compress, aperture types dropped: rehydrated for the draw")
  {
    fs_check_same(
        ref,
        fs_run_resampled(LowMemoryMode::compress, /*aperture_resident=*/false));
  }
  SUBCASE("off, aperture types dropped")
  {
    fs_check_same(
        ref, fs_run_resampled(LowMemoryMode::off, /*aperture_resident=*/false));
  }
}

// `forward_sampling_mode = apertures` with apertures whose data live only
// in `aperture_directory` (source scenarios 101 / 102 are not simulation
// scenarios): the backward pass reads them from the cache, so the
// forward draw must too.  Before, they were given weight 0 and the
// forward pass stayed persistent without a word.
TEST_CASE(  // NOLINT
    "SDDP forward sampling — apertures draws the aperture_directory "
    "apertures")
{
  const aperture_test_helpers::TmpDir tmp("test_fs_cache_apertures");
  {
    std::vector<int32_t> stages;
    std::vector<int32_t> blocks;
    for (int32_t st = 1; st <= 3; ++st) {
      for (int32_t b = 1; b <= 4; ++b) {
        stages.push_back(st);
        blocks.push_back(((st - 1) * 4) + b);
      }
    }
    aperture_test_helpers::write_test_parquet(
        tmp.path / "Flow" / "inflow.parquet",
        stages,
        blocks,
        {
            {101, std::vector<double>(stages.size(), 12.0)},
            {102, std::vector<double>(stages.size(), 3.0)},
        });
  }

  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  planning.simulation.aperture_array = Array<Aperture> {
      Aperture {
          .uid = Uid {1},
          .source_scenario = Uid {101},
          .probability_factor = 0.5,
      },
      Aperture {
          .uid = Uid {2},
          .source_scenario = Uid {102},
          .probability_factor = 0.5,
      },
  };
  for (auto& phase : planning.simulation.phase_array) {
    phase.apertures = {
        Uid {1},
        Uid {2},
    };
  }
  planning.options.sddp_options.aperture_directory =
      OptName {tmp.path.string()};
  PlanningLP plp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 2;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.forward_sampling = ForwardSamplingMode::apertures;
  opts.enable_api = false;

  int drawn = 0;
  int foreign_uid = 0;
  SDDPMethod sddp(plp, opts);
  sddp.set_iteration_callback(
      [&](const SDDPIterationResult& /*ir*/)
      {
        for (const auto& scene_states : sddp.all_scene_phase_states()) {
          for (const auto& st : scene_states) {
            if (!st.sampled_aperture_scenario.has_value()) {
              continue;
            }
            ++drawn;
            const auto uid = static_cast<int>(*st.sampled_aperture_scenario);
            if (uid != 101 && uid != 102) {
              ++foreign_uid;
            }
          }
        }
        return false;
      });
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  // Phases 1 and 2 of both scenes draw one of the two cache apertures.
  CHECK(drawn > 0);
  CHECK(foreign_uid == 0);
}

// The simulation pass evaluates the model that was iterated.  A level
// whose `apertures` draw table holds one aperture per phase is a
// deterministic, one-scenario Benders on that aperture's hydrology: its
// simulation keeps that hydrology (aperture 1, source 101, inflow 12)
// instead of the scene's own (inflow 8).  With two drawable apertures
// the draw is stochastic and the simulation keeps each scene's own data.
TEST_CASE(  // NOLINT
    "SDDP forward sampling — the simulation keeps a deterministic "
    "aperture's hydrology")
{
  const aperture_test_helpers::TmpDir tmp("test_fs_sim_det_aperture");
  {
    std::vector<int32_t> stages;
    std::vector<int32_t> blocks;
    for (int32_t st = 1; st <= 3; ++st) {
      for (int32_t b = 1; b <= 4; ++b) {
        stages.push_back(st);
        blocks.push_back(((st - 1) * 4) + b);
      }
    }
    aperture_test_helpers::write_test_parquet(
        tmp.path / "Flow" / "inflow.parquet",
        stages,
        blocks,
        {
            {101, std::vector<double>(stages.size(), 12.0)},
            {102, std::vector<double>(stages.size(), 3.0)},
        });
  }

  // Runs training + simulation and returns, per scene, the aperture
  // source left on phases 1 and 2 by the simulation pass (0 = the
  // scene's own data).
  const auto run = [&](const std::vector<Uid>& phase_apertures)
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.simulation.aperture_array = Array<Aperture> {
        Aperture {
            .uid = Uid {1},
            .source_scenario = Uid {101},
            .probability_factor = 0.5,
        },
        Aperture {
            .uid = Uid {2},
            .source_scenario = Uid {102},
            .probability_factor = 0.5,
        },
    };
    for (auto& phase : planning.simulation.phase_array) {
      phase.apertures = phase_apertures;
    }
    planning.options.sddp_options.aperture_directory =
        OptName {tmp.path.string()};
    PlanningLP plp(std::move(planning));

    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 3;
    opts.convergence_tol = 1.0e-9;
    opts.stationary_tol = 0.0;
    opts.forward_sampling = ForwardSamplingMode::apertures;
    opts.enable_api = false;

    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());

    std::vector<std::vector<int>> left;
    for (const auto& scene_states : sddp.all_scene_phase_states()) {
      auto& row = left.emplace_back();
      // Phase 0 is never re-drawn: only phases 1 and 2 are compared.
      for (const auto& st : scene_states | std::views::drop(1)) {
        row.push_back(st.sampled_aperture_scenario.has_value()
                          ? static_cast<int>(*st.sampled_aperture_scenario)
                          : 0);
      }
    }
    return left;
  };

  SUBCASE("one aperture per phase: the simulation stays on it")
  {
    const auto left = run({
        Uid {1},
    });
    REQUIRE(left.size() == 2);
    for (const auto& row : left) {
      REQUIRE(row.size() == 2);
      CHECK(row[0] == 101);
      CHECK(row[1] == 101);
    }
  }

  SUBCASE("two apertures: the simulation restores the scene's own data")
  {
    const auto left = run({
        Uid {1},
        Uid {2},
    });
    REQUIRE(left.size() == 2);
    for (const auto& row : left) {
      REQUIRE(row.size() == 2);
      CHECK(row[0] == 0);
      CHECK(row[1] == 0);
    }
  }
}

TEST_CASE("ForwardSamplingMode — enum + JSON wiring")  // NOLINT
{
  SUBCASE("enum entries")
  {
    CHECK(enum_from_name<ForwardSamplingMode>("persistent")
          == ForwardSamplingMode::persistent);
    CHECK(enum_from_name<ForwardSamplingMode>("resampled")
          == ForwardSamplingMode::resampled);
    CHECK_FALSE(enum_from_name<ForwardSamplingMode>("bogus").has_value());
    CHECK(enum_name(ForwardSamplingMode::persistent) == "persistent");
    CHECK(enum_name(ForwardSamplingMode::resampled) == "resampled");
  }

  SUBCASE("SddpOptions default is unset")
  {
    const SddpOptions opts {};
    CHECK_FALSE(opts.forward_sampling_mode.has_value());
  }

  SUBCASE("JSON parse + round-trip")
  {
    const std::string_view js = R"({"forward_sampling_mode": "resampled"})";
    const auto so = daw::json::from_json<SddpOptions>(js);
    CHECK((so.forward_sampling_mode
           && *so.forward_sampling_mode == ForwardSamplingMode::resampled));

    const std::string round = daw::json::to_json(so);
    const auto rt = daw::json::from_json<SddpOptions>(std::string_view {round});
    CHECK((rt.forward_sampling_mode
           && *rt.forward_sampling_mode == ForwardSamplingMode::resampled));
  }

  SUBCASE("JSON without the field stays unset")
  {
    const std::string_view js = R"({"max_iterations": 3})";
    const auto so = daw::json::from_json<SddpOptions>(js);
    CHECK_FALSE(so.forward_sampling_mode.has_value());
  }

  SUBCASE("merge: incoming wins")
  {
    SddpOptions base {};
    SddpOptions over {};
    over.forward_sampling_mode = ForwardSamplingMode::resampled;
    base.merge(std::move(over));
    CHECK((base.forward_sampling_mode
           && *base.forward_sampling_mode == ForwardSamplingMode::resampled));
  }
}
