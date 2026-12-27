/**
 * @file      simulation_lp.cpp
 * @brief     Implementation of linear programming simulation
 * @date      Sun Apr  6 22:05:37 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements power system planning through linear programming
 * techniques, supporting multi-phase, multi-scene scenarios. It handles the
 * full planning workflow from model creation through solution and result
 * extraction.
 *
 * @details The simulation framework supports complex modeling structures with:
 * - Multiple phases (time horizon segments)
 * - Multiple scenes (system states or operating conditions)
 * - Multiple scenarios (stochastic representations)
 * - Multiple stages (time steps within phases)
 */

#include <cstddef>
#include <format>
#include <map>
#include <string>

#include <gtopt/annual_discount_rate.hpp>
#include <gtopt/arrow_index_cache.hpp>
#include <gtopt/scene.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/stage_lp.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

namespace
{
auto create_block_array(const Simulation& simulation)
{
  auto index = first_block_index();

  return std::ranges::to<std::vector>(
      simulation.stage_array | std::views::filter(&Stage::is_active)
      | std::views::transform(
          [&](const Stage& stage)
          {
            return std::ranges::to<std::vector>(
                stage_block_span(simulation.block_array, stage)
                | std::views::transform([&](const Block& block)
                                        { return BlockLP {block, index++}; }));
          })
      | std::views::join);
}

auto create_stage_array(const Simulation& simulation,
                        const PlanningOptionsLP& options)
{
  const auto rate = effective_annual_discount_rate(simulation, options);

  return std::ranges::to<std::vector>(
      enumerate_active<StageIndex>(simulation.stage_array)
      | std::ranges::views::transform(
          [&](auto&& is)
          {
            const auto& [index, stage] = is;
            return StageLP {
                stage,
                simulation.block_array,
                rate,
                index,
            };
          }));
}

auto create_scenario_array(const Simulation& simulation)
{
  auto&& scenarios = simulation.scenario_array;

  return std::ranges::to<std::vector>(enumerate_active<ScenarioIndex>(scenarios)
                                      | std::ranges::views::transform(
                                          [](const auto& is)
                                          {
                                            const auto& [index, scenario] = is;
                                            return ScenarioLP {scenario, index};
                                          }));
}

auto create_phase_array(const Simulation& simulation,
                        const PlanningOptionsLP& options)
{
  // When phase_array is empty, use a single default Phase with uid=0 so that
  // file names produced by write_lp() are always based on valid UIDs.
  static const Array<Phase> default_phases {
      Phase {
          .uid = 0,
          .active = {},
          .first_stage = 0,
          .count_stage = std::dynamic_extent,
          .apertures = {},
      },
  };
  const auto& phases =
      simulation.phase_array.empty() ? default_phases : simulation.phase_array;

  return std::ranges::to<std::vector>(
      enumerate_active<PhaseIndex>(phases)
      | std::ranges::views::transform(
          [&](auto&& is)
          {
            const auto& [index, phase] = is;
            auto p = phase;
            if (!p.continuous.has_value()
                && options.is_phase_continuous(index)) {
              p.continuous = true;
            }
            return PhaseLP {
                std::move(p),
                options,
                simulation,
                index,
            };
          }));
}

auto create_scene_array(const Simulation& simulation,
                        const std::optional<SceneMerge>& scene_merge)
{
  // Nonanticipative merge: ONE LP scene spanning every original active
  // scene (see scene_merge.hpp).
  if (scene_merge.has_value()) {
    return std::vector<SceneLP> {
        SceneLP {scene_merge->merged_scene, simulation, SceneIndex {0}},
    };
  }

  // When scene_array is empty, use a single default Scene with uid=0 so that
  // file names produced by write_lp() are always based on valid UIDs.
  static const Array<Scene> default_scenes {
      Scene {
          .uid = 0,
          .name = {},
          .active = {},
          .first_scenario = 0,
          .count_scenario = std::dynamic_extent,
      },
  };
  const auto& scenes =
      simulation.scene_array.empty() ? default_scenes : simulation.scene_array;

  return std::ranges::to<std::vector>(enumerate_active<SceneIndex>(scenes)
                                      | std::ranges::views::transform(
                                          [&](const auto& si)
                                          {
                                            auto&& [index, scene] = si;
                                            return SceneLP {
                                                scene,
                                                simulation,
                                                index,
                                            };
                                          }));
}

}  // namespace

ArrowIndexCache& SimulationLP::arrow_index_cache() const
{
  // Lazily created on first use.  Callers hold array_index_mutex()
  // (make_array_index does), so this creation is serialised — no extra lock
  // here.  Shared across every per-cell SystemLP build (see header docs).
  if (!m_arrow_index_cache_) {
    m_arrow_index_cache_ = std::make_shared<ArrowIndexCache>();
  }
  return *m_arrow_index_cache_;
}

std::shared_ptr<ArrowIndexCache> SimulationLP::arrow_index_cache_ptr() const
{
  // Ensure the cache exists (mirrors arrow_index_cache()'s lazy create), then
  // hand out the shared owner so the cascade can propagate one warm cache
  // across every per-level PlanningLP.  No lock here: called from the
  // single-threaded cascade level loop between builds, not from the concurrent
  // per-cell build path (which uses arrow_index_cache() under
  // array_index_mutex()).
  if (!m_arrow_index_cache_) {
    m_arrow_index_cache_ = std::make_shared<ArrowIndexCache>();
  }
  return m_arrow_index_cache_;
}

SimulationLP::SimulationLP(const Simulation& simulation,
                           const PlanningOptionsLP& options,
                           std::shared_ptr<ArrowIndexCache> shared_index_cache,
                           std::optional<SceneMerge> scene_merge)
    : m_simulation_(simulation)
    , m_options_(options)
    , m_block_array_(create_block_array(simulation))
    , m_stage_array_(create_stage_array(simulation, options))
    , m_phase_array_(create_phase_array(simulation, options))
    , m_scenario_array_(create_scenario_array(simulation))
    , m_scene_array_(create_scene_array(simulation, scene_merge))
    , m_global_variable_map_(std::ranges::to<global_variable_map_t>(
          iota_range<Size>(0, m_scene_array_.size())
          | std::views::transform(
              [&](const auto&)
              {
                return StrongIndexVector<PhaseIndex, state_variable_map_t>(
                    m_phase_array_.size());
              })))
    , m_aperture_variable_map_(std::ranges::to<global_variable_map_t>(
          iota_range<Size>(0, m_scene_array_.size())
          | std::views::transform(
              [&](const auto&)
              {
                return StrongIndexVector<PhaseIndex, state_variable_map_t>(
                    m_phase_array_.size());
              })))
    , m_global_integer_map_(std::ranges::to<global_integer_variable_map_t>(
          iota_range<Size>(0, m_scene_array_.size())
          | std::views::transform(
              [&](const auto&)
              {
                return StrongIndexVector<PhaseIndex, integer_variable_map_t>(
                    m_phase_array_.size());
              })))
    , m_aperture_integer_map_(std::ranges::to<global_integer_variable_map_t>(
          iota_range<Size>(0, m_scene_array_.size())
          | std::views::transform(
              [&](const auto&)
              {
                return StrongIndexVector<PhaseIndex, integer_variable_map_t>(
                    m_phase_array_.size());
              })))
    , m_global_integer_pending_(
          std::ranges::to<global_integer_variable_pending_t>(
              iota_range<Size>(0, m_scene_array_.size())
              | std::views::transform(
                  [&](const auto&)
                  {
                    return StrongIndexVector<PhaseIndex,
                                             integer_variable_pending_t>(
                        m_phase_array_.size());
                  })))
    , m_aperture_integer_pending_(
          std::ranges::to<global_integer_variable_pending_t>(
              iota_range<Size>(0, m_scene_array_.size())
              | std::views::transform(
                  [&](const auto&)
                  {
                    return StrongIndexVector<PhaseIndex,
                                             integer_variable_pending_t>(
                        m_phase_array_.size());
                  })))
    , m_integer_cell_sync_(2 * m_scene_array_.size() * m_phase_array_.size())
    , m_ampl_lp_cells_(std::ranges::to<ampl_lp_registry_t>(
          iota_range<Size>(0, m_scene_array_.size())
          | std::views::transform(
              [&](const auto&)
              {
                return StrongIndexVector<PhaseIndex, AmplLpCell>(
                    m_phase_array_.size());
              })))
    , m_scene_merge_(std::move(scene_merge))
{
  // Adopt a shared, run-lived arrow-index cache when the caller supplies one
  // (the cascade passes the same cache to every per-level PlanningLP so the
  // (Stage, Block) index stays warm across levels instead of being rebuilt
  // cold each level).  When null, arrow_index_cache() lazily creates a
  // per-instance cache as before.  Set here — before PlanningLP's
  // create_systems() runs the per-cell builds that consult the cache.
  if (shared_index_cache) {
    m_arrow_index_cache_ = std::move(shared_index_cache);
  }

  m_terminal_alpha_scenarios_.resize(m_scene_array_.size(), 1);

  // Populate the (scenario_uid → scene_index) lookup by iterating each
  // scene's scenario list.  Scenes partition scenarios by construction
  // (see Simulation/Scene.first_scenario / count_scenario), so every
  // active scenario belongs to exactly one scene.
  map_reserve(m_scene_of_scenario_, m_scenario_array_.size());
  for (const auto& scene : m_scene_array_) {
    for (const auto& scenario : scene.scenarios()) {
      if (scenario.is_active()) {
        m_scene_of_scenario_.insert_or_assign(scenario.uid(), scene.index());
      }
    }
  }

  // Populate the (stage_uid → phase_index) lookup by iterating each
  // phase's stage list.  Note that the flat `m_stage_array_` is built
  // by `create_stage_array` *without* a phase index (it defaults to
  // unknown), so the authoritative `phase_index()` lives on the per-
  // phase StageLP copies inside `m_phase_array_`.
  map_reserve(m_phase_of_stage_, m_stage_array_.size());
  for (const auto& phase : m_phase_array_) {
    for (const auto& stage : phase.stages()) {
      if (stage.is_active()) {
        m_phase_of_stage_.insert_or_assign(stage.uid(), phase.index());
      }
    }
  }
}

void SimulationLP::log_dropped_term_summary() const
{
  const auto drops = dropped_term_counts();
  for (const auto& [name, reasons] : drops) {
    std::size_t total = 0;
    std::string detail;
    for (const auto& [reason, count] : reasons) {
      total += count;
      detail +=
          std::format("{}{}: {}", detail.empty() ? "" : ", ", reason, count);
    }
    SPDLOG_INFO(
        "user_constraint '{}': {} term occurrence(s) contribute 0 — the "
        "element has no LP column there by design ({})",
        name,
        total,
        detail);
  }

  const auto prev_starts = prev_at_phase_start_counts();
  for (const auto& [name, terms] : prev_starts) {
    std::size_t total = 0;
    std::string detail;
    for (const auto& [term, count] : terms) {
      total += count;
      detail +=
          std::format("{}{}: {}", detail.empty() ? "" : ", ", term, count);
    }
    SPDLOG_WARN(
        "user_constraint '{}': {} `_prev` term(s) at the first block of a "
        "later phase have no previous-block value — the previous phase's "
        "value is not carried across phases, so the row is not emitted at "
        "that block (a ramp is not enforced across the phase boundary) "
        "({})",
        name,
        total,
        detail);
  }

  const auto skipped = skipped_constraint_counts();
  for (const auto& [name, reasons] : skipped) {
    std::size_t total = 0;
    std::string detail;
    for (const auto& [reason, count] : reasons) {
      total += count;
      detail +=
          std::format("{}{}: {}", detail.empty() ? "" : ", ", reason, count);
    }
    SPDLOG_WARN(
        "user_constraint '{}': not emitted in {} cell(s) — it references "
        "elements this level does not build, and a row without those terms "
        "would constrain the rest on its own ({})",
        name,
        total,
        detail);
  }
}

}  // namespace gtopt
