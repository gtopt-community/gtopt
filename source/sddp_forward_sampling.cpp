/**
 * @file      sddp_forward_sampling.cpp
 * @brief     SDDP forward-pass sampling: realization draws and forward aperture
 * draws
 * @date      2026-12-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Split out of sddp_forward_pass.cpp (pure move):
 * forward_draw_unrewritten_data, apply_sampled_realization,
 * apply_realization_scenario, apply_forward_sampling, the forward
 * aperture draw table (deterministic / sampled) and its preparation.
 * SDDPMethod::forward_pass itself stays in sddp_forward_pass.cpp.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/as_label.hpp>
#include <gtopt/benders_cut.hpp>
#include <gtopt/fcut_log.hpp>
#include <gtopt/future_cost_lp.hpp>
#include <gtopt/iteration.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_common.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

auto forward_draw_unrewritten_data(const PlanningLP& planning_lp)
    -> std::vector<std::string>
{
  const auto& scenarios = planning_lp.planning().simulation.scenario_array;
  const auto& sys = planning_lp.planning().system;
  // Position in `scenario_array` of each scene's realization (its first
  // scenario): positions index the inline [scenario] axis of STB arrays.
  std::vector<std::size_t> positions;
  for (const auto& scene : planning_lp.simulation().scenes()) {
    if (scene.scenarios().empty()) {
      continue;
    }
    const auto uid = scene.scenarios().front().uid();
    const auto it =
        std::ranges::find_if(scenarios,
                             [uid](const Scenario& sc)
                             { return make_uid<Scenario>(sc.uid) == uid; });
    if (it != scenarios.end()) {
      positions.push_back(static_cast<std::size_t>(
          std::ranges::distance(scenarios.begin(), it)));
    }
  }
  std::vector<std::string> out;
  if (positions.size() < 2) {
    return out;
  }
  using Vec3D = std::vector<std::vector<std::vector<Real>>>;
  const auto differs = [&positions](const Vec3D& data)
  {
    const auto row = [&data](std::size_t pos) -> const auto*
    { return pos < data.size() ? &data[pos] : nullptr; };
    const auto* first = row(positions.front());
    return std::ranges::any_of(positions,
                               [&](std::size_t pos)
                               {
                                 const auto* other = row(pos);
                                 return (first == nullptr || other == nullptr)
                                     ? first != other
                                     : *first != *other;
                               });
  };
  const auto check = [&](const auto& sched,
                         std::string_view cls,
                         std::string_view name,
                         std::string_view field)
  {
    if (!sched.has_value()) {
      return;
    }
    if (const auto* data = std::get_if<Vec3D>(&*sched);
        data != nullptr && differs(*data))
    {
      out.push_back(std::format("{} '{}' {}", cls, name, field));
    }
  };
  for (const auto& gen : sys.generator_array) {
    check(gen.gcost, "Generator", gen.name, "gcost");
  }
  for (const auto& lc : sys.line_commitment_array) {
    check(lc.status_cost, "LineCommitment", lc.name, "status_cost");
  }
  for (const auto& line : sys.line_array) {
    if (!line.dlr.has_value()) {
      continue;
    }
    for (const auto& span : line.dlr->critical_spans) {
      const auto label = std::format(
          "{}/{}", line.name, span.name.value_or(std::string {"span"}));
      check(span.ambient_temperature, "Line DLR", label, "ambient_temperature");
      check(span.wind_speed, "Line DLR", label, "wind_speed");
      check(span.wind_direction, "Line DLR", label, "wind_direction");
      check(span.solar_irradiance, "Line DLR", label, "solar_irradiance");
      check(span.rating, "Line DLR", label, "rating");
      check(span.rating_emergency, "Line DLR", label, "rating_emergency");
    }
  }
  return out;
}

void SDDPMethod::apply_sampled_realization(SceneIndex scene_index,
                                           PhaseIndex phase_index,
                                           SceneIndex realization)
{
  const auto& real_scenarios =
      planning_lp().simulation().scenes()[realization].scenarios();
  if (real_scenarios.empty()) {
    return;  // no scenario data to read — leave the LP untouched
  }
  // v1 convention: ONE sampled path per scene-driver per iteration — the
  // realization is the drawn scene's FIRST scenario, mirroring the
  // aperture backward pass's `scene_scenarios.front()` base-scenario
  // convention (`backward_pass_with_apertures`).
  apply_realization_scenario(
      scene_index, phase_index, real_scenarios.front().uid());
}

void SDDPMethod::apply_realization_scenario(SceneIndex scene_index,
                                            PhaseIndex phase_index,
                                            ScenarioUid realization_uid)
{
  const auto& sim = planning_lp().simulation();
  const auto& scene_scenarios = sim.scenes()[scene_index].scenarios();
  if (scene_scenarios.empty()) {
    return;  // no scenario data to write — leave the LP untouched
  }
  const auto& base_scenario = scene_scenarios.front();

  auto& sys = planning_lp().system(scene_index, phase_index);
  sys.ensure_lp_built();
  auto& li = sys.linear_interface();
  const auto& phase_lp = sim.phases()[phase_index];
  // An aperture backed by `aperture_directory` only (its source is not a
  // simulation scenario) reads the cache, as the backward pass does; a
  // value the cache lacks keeps the scene's OWN data, never a value an
  // earlier draw left on the cell.
  const bool from_cache =
      std::ranges::none_of(sim.scenarios(),
                           [realization_uid](const auto& scenario)
                           { return scenario.uid() == realization_uid; });

  // Same per-element visitor shape as the aperture backward pass
  // (`solve_apertures_for_phase`): every HasUpdateAperture element
  // (FlowLP + the profile elements) overwrites its (scenario, stage,
  // block) entries with the realization's values — column-bound pins
  // for plain flows/profiles, the AR equality-row RHS for an AR-mode
  // FlowLP (`Flow.inflow_model`); `nullopt` lookups keep the current
  // value.  Writes are DENSE per registered column/row, so successive
  // draws fully overwrite each other — no snapshot/restore needed —
  // and each write is replay-recorded (`set_col_bounds_raw`; equality
  // RHS via the `pending_rhs` channel of `set_row_bounds_raw`), so a
  // `LowMemoryMode::compress` release/reload cycle preserves the
  // sampled data for the backward pass.  Both delta kinds (bounds and
  // equality-row RHS) keep any resident simplex basis dual-repairable,
  // so the forward warm-start chain (`basis_cross_mode`) stays
  // effective under resampling.
  const auto visitor = [&](auto& e) -> bool
  {
    using E = std::remove_cvref_t<decltype(e)>;
    if constexpr (HasUpdateAperture<E>) {
      for (const auto& stage : phase_lp.stages()) {
        std::ignore = e.update_aperture(
            li,
            base_scenario,
            [this, &e, &base_scenario, realization_uid, from_cache](
                StageUid st, BlockUid bl) -> std::optional<double>
            {
              if (!from_cache) {
                return e.aperture_value(realization_uid, st, bl);
              }
              const auto cached = aperture_data_cache().lookup(
                  E::Element::class_name.full_name(),
                  e.id().second,
                  realization_uid,
                  st,
                  bl);
              return cached.has_value()
                  ? cached
                  : e.aperture_value(base_scenario.uid(), st, bl);
            },
            stage);
      }
    }
    return true;
  };
  // The aperture-updatable types (FlowLP, profiles) may have been dropped
  // after the build: `aperture_resident_collections = false`, or an evicted
  // cell.  Visiting the empty collections then applied nothing and the
  // forward pass silently kept the scene's own data.
  // Rehydrate as the aperture backward step does, and drop the transient
  // copy afterwards so a forward visit does not leave one collection set
  // resident per cell.
  const bool rehydrate = !sys.aperture_collections_resident();
  if (rehydrate) {
    sys.rebuild_collections_if_needed();
  }
  // `aperture_resident_storage = compressed | disk`: the profile / flow
  // index state is read back for the realization and freed again.
  sys.restore_aperture_state();
  visit_elements(sys.collections(), visitor);
  // Inflow-driven bound rules (`fmin_rule`, axis = inflow) follow the
  // realization's inflow just written to the Flow columns.
  std::ignore =
      apply_inflow_bound_rules(sys.collections(), li, base_scenario, phase_lp);
  if (const auto* const operations = sys.operation_runner()) {
    std::ignore = operations->apply_inflows(li);
  }
  sys.release_aperture_state();
  if (rehydrate) {
    sys.clear_disposable_collections();
  }
}

void SDDPMethod::apply_forward_sampling(SceneIndex scene_index,
                                        PhaseIndex phase_index,
                                        IterationIndex iteration_index,
                                        bool in_simulation,
                                        PhaseStateInfo& state)
{
  // ── Forward sampling (`ForwardSamplingMode::resampled` / `apertures`)
  //
  // Stagewise re-draw: overwrite this phase's stochastic bounds with a
  // probability-weighted realization drawn at the phase boundary — a
  // scene (`resampled`) or one aperture of the phase's effective
  // aperture list (`apertures`).
  // The draw is a pure function of (iteration, scene, phase)
  // (`sample_forward_realization` / `sample_forward_aperture`), so a
  // BACKTRACKING re-entry of the same phase re-draws the SAME
  // realization and thread scheduling is irrelevant.  Phase 0 keeps the
  // scene-driver's own data (the initial scene IS the draw — the
  // multicut LB `Σ_s V_s(0)` sums over initial scenes s, theorem doc
  // §8).  Training iterations cache the draw on the phase state (the
  // pure-Benders backward re-solve reads it, `resampled_cut_route`);
  // the simulation pass restores the persistent per-scene data (and
  // clears the cache) so final outputs keep per-scene semantics.  Fully
  // gated: `persistent` (default) never enters this block —
  // byte-identical legacy forward pass, including the basis capture
  // below.
  //
  // Snowmelt rule (`Stage.dependent_hydrology`, PLP `FDesh = T`): a
  // phase that keeps the scene's own hydrology
  // (`phase_keeps_scene_hydrology`) is NOT re-drawn — its dependent
  // apertures keep the forward inflow and the cut lands on the solving
  // scene's own column, and under `persistent` the class carries over
  // the identity transition out of a dependent phase.  It restores the
  // scene's own data when an earlier draw left a foreign realization.
  const bool keep_scene_hydrology =
      phase_keeps_scene_hydrology(planning_lp().simulation(),
                                  phase_index,
                                  m_options_.dependent_hydrology_mode);
  if (forward_sampling_draws_phase(phase_index)) {
    const bool foreign_data =
        state.sampled_scene.value_or(scene_index) != scene_index
        || state.sampled_aperture_scenario.has_value();
    std::optional<ScenarioUid> aperture_source;
    if (!keep_scene_hydrology
        && m_options_.forward_sampling == ForwardSamplingMode::apertures)
    {
      // The simulation pass evaluates the model that was iterated: a
      // phase whose draw table holds one aperture (a deterministic,
      // one-scenario Benders level) keeps that aperture's hydrology;
      // a stochastic draw restores the scene's own data (below).
      aperture_source = in_simulation
          ? deterministic_forward_aperture(phase_index)
          : sample_forward_aperture(iteration_index, scene_index, phase_index);
    }
    if (!in_simulation && !keep_scene_hydrology
        && m_options_.forward_sampling == ForwardSamplingMode::resampled)
    {
      const auto realization =
          sample_forward_realization(planning_lp().simulation(),
                                     iteration_index,
                                     scene_index,
                                     phase_index);
      apply_sampled_realization(scene_index, phase_index, realization);
      state.sampled_scene = realization;
      SPDLOG_TRACE(
          "SDDP Forward [i{} s{} p{}]: resampled realization -> scene {}",
          gtopt::uid_of(iteration_index),
          uid_of(scene_index),
          uid_of(phase_index),
          uid_of(realization));
    } else if (aperture_source.has_value()) {
      apply_realization_scenario(scene_index, phase_index, *aperture_source);
      state.sampled_aperture_scenario = aperture_source;
      SPDLOG_TRACE("SDDP Forward [i{} s{} p{}]: aperture draw -> scenario {}",
                   gtopt::uid_of(iteration_index),
                   uid_of(scene_index),
                   uid_of(phase_index),
                   *aperture_source);
    } else if (foreign_data) {
      // Simulation pass of a stochastic draw evaluates the PERSISTENT
      // per-scene policy (and
      // a snowmelt phase, or a phase without a drawable aperture, keeps
      // the scene's own hydrology): restore the scene-driver's own data
      // if a training iteration left a foreign realization pinned on
      // this cell.
      apply_sampled_realization(scene_index, phase_index, scene_index);
      state.sampled_scene.reset();
      state.sampled_aperture_scenario.reset();
    }
  }
}

std::optional<ScenarioUid> SDDPMethod::deterministic_forward_aperture(
    PhaseIndex phase_index) const
{
  const auto phase_pos = to_size(phase_index);
  const auto table = phase_pos < m_forward_aperture_draws_.size()
      ? std::optional<ForwardApertureDraw> {}
      : std::optional {forward_aperture_draw_table(
            phase_index, aperture_data_cache().scenario_uids())};
  const auto& draw =
      table.has_value() ? *table : m_forward_aperture_draws_[phase_pos];
  std::optional<ScenarioUid> only;
  for (std::size_t i = 0; i < draw.weights.size(); ++i) {
    if (draw.weights[i] > 0.0) {
      if (only.has_value()) {
        return std::nullopt;  // a stochastic draw
      }
      only = draw.sources[i];
    }
  }
  return only;
}

auto SDDPMethod::forward_aperture_draw_table(
    PhaseIndex phase_index, std::span<const ScenarioUid> cache_uids) const
    -> ForwardApertureDraw
{
  ForwardApertureDraw table;
  if (!m_options_.apertures_requested()) {
    return table;
  }
  const auto& sim = planning_lp().simulation();
  Array<Aperture> owned;
  const auto defs = resolve_effective_apertures(sim.apertures(),
                                                sim.scenarios(),
                                                m_options_.apertures,
                                                owned,
                                                "SDDP Forward aperture draw");
  if (!defs.has_value()) {
    return table;
  }
  // The list and the weights of the aperture backward pass of this phase
  // (`backward_pass_aperture_phase_impl`); the solve order is irrelevant.
  const auto& phase_lp = sim.phases()[phase_index];
  // Selected through the wetness index (the same set as the backward
  // pass), drawn in the list order (a seeded draw walks the same order
  // whatever the index).
  const auto list = in_phase_list_order(
      ordered_phase_aperture_list(phase_lp.apertures(),
                                  phase_lp.aperture_probabilities(),
                                  m_options_.num_apertures,
                                  m_options_.aperture_selection_mode,
                                  ApertureSolveOrder::given,
                                  *defs,
                                  m_options_.aperture_quantile,
                                  phase_lp.aperture_wet_order(),
                                  phase_lp.aperture_wet_energy()),
      phase_lp.apertures());
  const auto entries =
      build_effective_apertures(*defs, list.uids, list.probabilities);
  table.weights.reserve(entries.size());
  table.sources.reserve(entries.size());
  for (const auto& entry : entries) {
    const auto source =
        make_uid<Scenario>(entry.aperture.get().source_scenario);
    // Drawable when its data exists: a simulation scenario, or the
    // aperture cache (`aperture_directory`), which the backward pass of
    // the same aperture reads too.
    const bool has_data =
        std::ranges::any_of(sim.scenarios(),
                            [source](const auto& scenario)
                            { return scenario.uid() == source; })
        || std::ranges::contains(cache_uids, source);
    table.weights.push_back(has_data ? std::max(entry.weight(), 0.0) : 0.0);
    table.sources.push_back(source);
  }
  return table;
}

void SDDPMethod::prepare_forward_aperture_draws()
{
  m_forward_aperture_draws_.clear();
  if (m_options_.forward_sampling != ForwardSamplingMode::apertures) {
    return;
  }
  const auto num_phases = planning_lp().simulation().phase_count();
  const auto cache_uids = aperture_data_cache().scenario_uids();
  m_forward_aperture_draws_.reserve(static_cast<std::size_t>(num_phases));
  std::size_t undrawable = 0;
  for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
    auto table = forward_aperture_draw_table(phase_index, cache_uids);
    // Phase 0 is never re-drawn; a later phase whose apertures all lack
    // data keeps the scene's own path.
    if (phase_index && !table.weights.empty()
        && std::ranges::none_of(table.weights,
                                [](double w) { return w > 0.0; }))
    {
      ++undrawable;
    }
    m_forward_aperture_draws_.push_back(std::move(table));
  }
  if (undrawable > 0) {
    SPDLOG_WARN(
        "SDDP: forward_sampling_mode=apertures: in {} phase(s) no aperture "
        "has data to draw (its source scenario is neither a simulation "
        "scenario nor in the aperture_directory cache): the forward pass "
        "keeps each scene's own path there (persistent)",
        undrawable);
  }
}

std::optional<ScenarioUid> SDDPMethod::sample_forward_aperture(
    IterationIndex iteration_index,
    SceneIndex scene_index,
    PhaseIndex phase_index) const
{
  // The per-phase table is built once per solve
  // (`prepare_forward_aperture_draws`); a call outside a solve builds it.
  const auto phase_pos = to_size(phase_index);
  const auto table = phase_pos < m_forward_aperture_draws_.size()
      ? std::optional<ForwardApertureDraw> {}
      : std::optional {forward_aperture_draw_table(
            phase_index, aperture_data_cache().scenario_uids())};
  const auto& draw =
      table.has_value() ? *table : m_forward_aperture_draws_[phase_pos];
  const auto& weights = draw.weights;
  const double total = std::ranges::fold_left(weights, 0.0, std::plus {});
  if (!(total > 0.0)) {
    return std::nullopt;
  }
  const auto drawn = sample_weighted_index(
      weights,
      static_cast<std::uint64_t>(gtopt::uid_of(iteration_index)),
      static_cast<std::uint64_t>(to_size(scene_index)),
      static_cast<std::uint64_t>(phase_pos));
  if (weights[drawn] > 0.0) {
    return draw.sources[drawn];
  }
  // The inverse-CDF walk's last index absorbs FP residue: never return a
  // zero-weight aperture (its data is not in the simulation).
  for (std::size_t i = weights.size(); i > 0; --i) {
    if (weights[i - 1] > 0.0) {
      return draw.sources[i - 1];
    }
  }
  return std::nullopt;
}

}  // namespace gtopt
