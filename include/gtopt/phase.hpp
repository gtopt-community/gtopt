/**
 * @file      phase.hpp
 * @brief     Defines the Phase structure for multi-phase optimization problems
 * @date      Wed Mar 26 12:11:10 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A Phase groups a consecutive set of planning stages. Phases allow
 * modelling problems with distinct investment or operational windows,
 * e.g. a 5-year construction phase followed by a 20-year operational phase.
 *
 * ### JSON Example
 * ```json
 * {"uid": 1, "first_stage": 0, "count_stage": 5}
 * ```
 *
 * @see Stage for the stages contained within a phase
 */

#pragma once

#include <span>

#include <gtopt/basic_types.hpp>
#include <gtopt/uid.hpp>

namespace gtopt
{

/**
 * @struct Phase
 * @brief Groups consecutive planning stages into a higher-level period
 *
 * When only one phase is needed (the common case) it is created
 * automatically with default values that cover all stages.
 */
struct Phase
{
  /// Unique identifier for the phase
  [[no_unique_address]] Uid uid {unknown_uid};

  /// Optional human-readable label
  [[no_unique_address]] OptName name {};

  /// Activation status (default: active)
  [[no_unique_address]] OptBool active {};

  /// 0-based index of the first stage in this phase [dimensionless]
  Size first_stage {0};

  /**
   * @brief Number of stages in this phase [dimensionless]
   * @note `std::dynamic_extent` means "all remaining stages".
   */
  Size count_stage {std::dynamic_extent};

  /// When true, all integer/binary variables in this phase become
  /// continuous (LP relaxation).  Can be set per-phase in JSON or
  /// globally via `model_options.continuous_phases`.
  OptBool continuous {};

  /// Optional aperture UIDs to use in this phase's SDDP backward pass.
  /// When empty, all apertures from the global `aperture_array` are used
  /// (iterated in `aperture_array` order).
  /// When non-empty, only the listed aperture UIDs participate in the
  /// backward-pass cut computation for this phase.  The list is emitted
  /// by `plp2gtopt` sorted **wettest → driest** so that
  /// `SddpOptions::num_apertures = N` picks the N wettest per phase via
  /// `truncate_apertures` (see `sddp_aperture_pass.cpp`).
  Array<Uid> apertures {};

  /// Optional per-phase aperture probabilities, parallel to `apertures`
  /// (same length, one weight per entry) [p.u.].  When set, the weight of
  /// an aperture in THIS phase's backward expectation is the sum of the
  /// values given for its uid, normalised over the phase's (selected)
  /// entries; the aperture's global `probability_factor` and the number of
  /// times its uid is listed no longer enter.  When empty (default) the
  /// weight is `probability_factor × multiplicity`, as before.  Values must
  /// be finite and non-negative with a positive sum; an entry with weight
  /// 0 is not solved.  `num_apertures = N` keeps the first N entries (per
  /// `aperture_selection_mode`) with their weights and renormalises.
  Array<Real> aperture_probabilities {};

  /// Optional per-phase override of the SDDP backward-pass **aperture
  /// system**: a path to a Planning JSON whose `.system` (and its
  /// `.options.model_options`) replaces the regular forward system when
  /// solving this phase's apertures in the backward pass.  Highest
  /// priority in the resolution chain
  /// (`Phase` → `CascadeLevel` → `sddp_options` → regular system).
  /// The parent `simulation` is reused unchanged and the reduced system
  /// must keep the same reservoir/storage/α inter-phase state elements
  /// (matched by `uid`).  When unset, the global resolution applies.
  OptName aperture_system_file {};

  /// Snowmelt (hydro-dependent) phase, PLP `FDesh = T` on the phase's LAST
  /// stage.  Phase-level spelling of `Stage.dependent_hydrology`: it flags
  /// the last active stage of the phase (an explicit flag on that stage
  /// wins).  With `sddp_options.dependent_hydrology_mode = persistent` and
  /// `cut_sharing_mode = multicut` the phase LP of scene s prices only its
  /// own future-cost column (identity transition out of the phase, PLP
  /// `FijaVar`); in every active mode the backward apertures of that stage
  /// re-draw only the flows marked `Flow.independent_hydrology`, and the
  /// resampled forward keeps the scene's own hydrology.  Default: false.
  OptBool hydro_dependent {};

  /// True when the phase carries explicit per-phase aperture weights.
  [[nodiscard]] constexpr auto has_aperture_probabilities() const noexcept
  {
    return !aperture_probabilities.empty();
  }

  /// Class name constant used for serialisation/deserialisation
  static constexpr std::string_view class_name = "phase";

  [[nodiscard]] constexpr auto is_active() const noexcept
  {
    return active.value_or(true);
  }

  [[nodiscard]] constexpr auto is_continuous() const noexcept
  {
    return continuous.value_or(false);
  }

  [[nodiscard]] constexpr auto is_hydro_dependent() const noexcept
  {
    return hydro_dependent.value_or(false);
  }
};

/// Strongly-typed unique identifier for Phase objects
using PhaseUid = UidOf<Phase>;

/// Strongly-typed index for Phase objects in collections
using PhaseIndex = StrongPositionIndexType<Phase>;

/// @brief First phase index — the root of the planning horizon.
[[nodiscard]] constexpr auto first_phase_index() noexcept -> PhaseIndex
{
  return PhaseIndex {0};
}

/// @brief Next phase index (phase_index + 1), preserving strong type.
[[nodiscard]] constexpr auto next(PhaseIndex phase_index) noexcept -> PhaseIndex
{
  return ++phase_index;
}

/// @brief Previous phase index (phase_index - 1), preserving strong type.
[[nodiscard]] constexpr auto previous(PhaseIndex phase_index) noexcept
    -> PhaseIndex
{
  return --phase_index;
}

}  // namespace gtopt
