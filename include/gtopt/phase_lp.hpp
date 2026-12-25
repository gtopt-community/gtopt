/**
 * @file      phase_lp.hpp
 * @brief     Linear programming phase representation
 * @date      Wed Apr  9 22:04:04 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defines the PhaseLP class which represents a time phase in linear programming
 * planning problems. A phase contains multiple stages and provides aggregate
 * calculations across them.
 */

#pragma once

#include <cstddef>
#include <functional>
#include <span>
#include <utility>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/phase.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/position_vector.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/stage.hpp>
#include <gtopt/stage_lp.hpp>

namespace gtopt
{

/**
 * @class PhaseLP
 * @brief Linear programming phase containing multiple stages
 *
 * Represents a contiguous time period (phase) in the planning problem,
 * composed of multiple StageLP objects. Provides:
 * - Access to contained stages
 * - Phase duration calculation
 * - Phase indexing and identification
 * - Active/inactive status checks
 */

namespace detail
{

[[nodiscard]] constexpr auto create_stage_array(
    const Phase& phase,
    PhaseIndex phase_index,
    double annual_discount_rate,
    std::span<const Stage> stage_array,
    std::span<const Block> all_blocks)
{
  auto stages = stage_array.subspan(phase.first_stage, phase.count_stage);
  // Global position = active stages before this phase + local position
  // (`SimulationLP::stages()` holds the active stages only).
  const auto global_offset = static_cast<Index>(std::ranges::count_if(
      stage_array.first(phase.first_stage), &Stage::is_active));
  // `Phase.hydro_dependent` (PLP `FDesh` of the phase's last stage) is
  // the phase-level spelling of `Stage.dependent_hydrology`: it flags the
  // LAST active stage of the phase, unless that stage sets its own flag.
  const auto num_active =
      static_cast<Index>(std::ranges::count_if(stages, &Stage::is_active));
  const bool phase_dependent = phase.is_hydro_dependent();

  return std::ranges::to<PositionVector<PhaseStageIndex, StageLP>>(
      enumerate_active<PhaseStageIndex>(stages)
      | std::ranges::views::transform(
          [&](auto&& is)
          {
            const auto& [phase_stage_index, stage] = is;
            Stage stage_copy = stage;
            if (phase_dependent && !stage_copy.dependent_hydrology.has_value()
                && Index {phase_stage_index} + 1 == num_active)
            {
              stage_copy.dependent_hydrology = true;
            }
            return StageLP {
                std::move(stage_copy),
                all_blocks,
                annual_discount_rate,
                StageIndex {global_offset + Index {phase_stage_index}},
                phase_index,
                phase_stage_index,
            };
          }));
}
}  // namespace detail

class PhaseLP
{
public:
  /**
   * @brief Default constructor
   */
  PhaseLP() noexcept = default;

  /**
   * @brief Construct a PhaseLP from phase definition and stages
   *
   * @param phase        Phase definition containing first_stage/count_stage
   * @param options      Planning options (provides annual_discount_rate)
   * @param stages       Complete collection of all available stages
   * @param blocks       Complete collection of all available blocks
   * @param phase_index  Index of this phase in parent container
   *
   * @note The phase will contain stages[first_stage..first_stage+count_stage-1]
   */
  explicit PhaseLP(Phase phase,
                   const PlanningOptionsLP& options,
                   std::span<const Stage> stages = {},
                   std::span<const Block> blocks = {},
                   PhaseIndex phase_index = PhaseIndex {unknown_index})
      : m_phase_(std::move(phase))
      , m_index_(phase_index)
      , m_stages_(detail::create_stage_array(
            m_phase_, m_index_, options.annual_discount_rate(), stages, blocks))
      , m_duration_(std::ranges::fold_left(
            m_stages_ | std::ranges::views::transform(&StageLP::duration),
            0.0,
            std::plus<>()))
  {
  }

  explicit PhaseLP(Phase phase,
                   const PlanningOptionsLP& options,
                   const Simulation& simulation,
                   PhaseIndex phase_index = PhaseIndex {unknown_index})
      : m_phase_(std::move(phase))
      , m_index_(phase_index)
      , m_stages_(
            detail::create_stage_array(m_phase_,
                                       m_index_,
                                       simulation.annual_discount_rate.value_or(
                                           options.annual_discount_rate()),
                                       simulation.stage_array,
                                       simulation.block_array))
      , m_duration_(std::ranges::fold_left(
            m_stages_ | std::ranges::views::transform(&StageLP::duration),
            0.0,
            std::plus<>()))
  {
  }

  /// @return Total duration of all stages in this phase (hours)
  [[nodiscard]] constexpr auto duration() const noexcept { return m_duration_; }

  /// @return Whether this phase is active in the planning
  [[nodiscard]] constexpr auto is_active() const noexcept
  {
    return m_phase_.is_active();
  }

  /// @return Whether this phase uses continuous LP relaxation
  [[nodiscard]] constexpr auto is_continuous() const noexcept
  {
    return m_phase_.is_continuous();
  }

  /// @return Unique identifier for this phase
  [[nodiscard]] constexpr auto uid() const noexcept
  {
    return make_uid<Phase>(m_phase_.uid);
  }

  /// @return Index of this phase in parent container
  [[nodiscard]] constexpr auto index() const noexcept { return m_index_; }

  /// @return Span of all StageLP objects in this phase
  [[nodiscard]] constexpr const auto& stages() const noexcept
  {
    return m_stages_;
  }

  /// @return Index of first stage in this phase
  [[nodiscard]] constexpr auto first_stage() const noexcept
  {
    return StageIndex {static_cast<Index>(m_phase_.first_stage)};
  }

  /// @return Number of stages in this phase
  [[nodiscard]] constexpr auto count_stage() const noexcept
  {
    return static_cast<Index>(m_phase_.count_stage);
  }

  /// @return Per-phase aperture UIDs (empty = use all global apertures)
  [[nodiscard]] constexpr const auto& apertures() const noexcept
  {
    return m_phase_.apertures;
  }

  /// @return Per-phase aperture probabilities, parallel to `apertures()`
  /// (empty = weight by `probability_factor × multiplicity`)
  [[nodiscard]] constexpr const auto& aperture_probabilities() const noexcept
  {
    return m_phase_.aperture_probabilities;
  }

  /// @return Per-phase aperture-system file override (the simplified
  /// backward-pass system for this phase).  Empty optional = fall back to
  /// the global / cascade-level setting.  See `aperture_system_file`.
  [[nodiscard]] constexpr const auto& aperture_system_file() const noexcept
  {
    return m_phase_.aperture_system_file;
  }

  /// @return The phase's wetness index over `apertures()`
  /// (`sddp_options.aperture_order = auto`): rank r — wettest first — is
  /// the entry `apertures()[aperture_wet_order()[r]]`.  Empty = the list
  /// order (identity: `aperture_order = given`, a phase gtopt could not
  /// rank, or one whose ranking equals its list).  The list itself is
  /// never reordered.
  [[nodiscard]] constexpr auto aperture_wet_order() const noexcept
      -> std::span<const std::size_t>
  {
    return m_aperture_wet_order_;
  }

  /// Set the wetness index (once, at `PlanningLP` setup).  Must be empty
  /// or a permutation of the positions of `apertures()`.
  void set_aperture_wet_order(std::vector<std::size_t> order) noexcept
  {
    m_aperture_wet_order_ = std::move(order);
  }

  /// @return The inflow energy of each entry of `apertures()` (parallel
  /// to the list), for `aperture_selection_mode = strata`; empty when the
  /// phase was not ranked (`aperture_order = given`, no spread, data
  /// gtopt could not score).
  [[nodiscard]] constexpr auto aperture_wet_energy() const noexcept
      -> std::span<const double>
  {
    return m_aperture_wet_energy_;
  }

  /// Set the inflow energies (once, at `PlanningLP` setup).  Must be
  /// empty or parallel to `apertures()`.
  void set_aperture_wet_energy(std::vector<double> energy) noexcept
  {
    m_aperture_wet_energy_ = std::move(energy);
  }

private:
  Phase m_phase_ {};  ///< The underlying Phase object
  /// Wetness index over `m_phase_.apertures` (empty = identity).
  std::vector<std::size_t> m_aperture_wet_order_ {};
  /// Inflow energy of each entry of `m_phase_.apertures` (empty = none).
  std::vector<double> m_aperture_wet_energy_ {};
  PhaseIndex m_index_ {unknown_index};
  /// StageLPs of this phase, addressed by phase-LOCAL position.
  PositionVector<PhaseStageIndex, StageLP> m_stages_;
  double m_duration_ {0.0};  ///< Total duration of all stages in this phase
};

}  // namespace gtopt
