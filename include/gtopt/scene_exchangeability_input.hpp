/**
 * @file      scene_exchangeability_input.hpp
 * @brief     SDDP scene exchangeability decided from the INPUT data
 * @date      2026-12-10
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `cut_sharing_mode = one_phi | exchangeable` installs a cut built by one
 * scene on the future-cost column of another.  That is valid only when the
 * scenes face the same future from every phase t >= 1 on: the folded
 * cost-to-go functions are then `V_s(x) = p_s V(x)` with one common `V`.
 *
 * The phase LPs are built deterministically from the input, and the only
 * scene-dependent inputs are:
 *
 *   - the scenarios of the scene (`Scene.first_scenario` /
 *     `count_scenario`) and their probabilities,
 *   - every scenario-indexed field: the inline `[scenario][stage][block]`
 *     arrays (`Flow.discharge`, `GeneratorProfile.profile`,
 *     `DemandProfile.profile`, `CapacityProfile.profile`,
 *     `Generator.gcost`, `Line.scenario_in_service`,
 *     `LineCommitment.status_cost`, the DLR span weather / ratings) and
 *     every input table of those fields with a `scenario` column,
 *   - the user constraints' scenario domains (`for(scenario in ...)`,
 *     `if scenario ...`),
 *   - the per-scene terminal boundary cuts (`FutureCost.cuts_file` under
 *     `mode = separated`, `sharing = per_scene`).
 *
 * A backward aperture overwrites the aperture-updated fields
 * (`Flow.discharge` and the three profiles) in every phase that has
 * apertures, so those cells are compared only where no aperture writes
 * them: in a dependent-hydrology (snowmelt, PLP `FDesh`) stage under
 * `dependent_hydrology_mode != off`, a Flow not marked
 * `independent_hydrology` keeps the scene's own inflow.  The aperture
 * lists and weights (`Phase.apertures`, `Phase.aperture_probabilities`,
 * `Aperture.probability_factor`) and the initial state (`eini`, ...) are
 * not scene-indexed in gtopt's input: they are common to every scene by
 * construction.  Loaded hot-start cuts do not define the model (they
 * approximate the same `V`), so they do not enter the comparison.
 *
 * The check is O(input data) and runs before any LP is built
 * (`gtopt_main`, right after the bound-consistency check).
 */

#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include <gtopt/planning.hpp>
#include <gtopt/validation/diagnostic.hpp>

namespace gtopt
{

/// Outcome of `compute_scene_exchange_groups`.
struct SceneExchangeInput
{
  /// Uid of each active scene, in order (the SDDP scene order).
  std::vector<Uid> scene_uids {};
  /// Group of each active scene (0-based, by first appearance): scenes of
  /// one group share the same future from phase 1 on.
  std::vector<int> group {};
  /// One line per scene that does not join group 0: the first difference
  /// with the first scene of each earlier group (field, scene, phase,
  /// stage, block).  "phases 20-37: snowmelt, ..." style reasons.
  std::vector<std::string> reasons {};
  /// What could not be compared (unreadable table, PAMPL file, ...).
  std::vector<std::string> notes {};
  /// Uids of the phases with dependent-hydrology (deshielo) stages that
  /// keep the scene's own inflow in the backward apertures.
  std::vector<Uid> dependent_phases {};
  /// Values compared and tables read (cost report).
  std::size_t comparisons {0};
  std::size_t tables_read {0};
  double seconds {0.0};

  [[nodiscard]] int num_groups() const noexcept;
};

/// Options of `compute_scene_exchange_groups`.
struct SceneExchangeInputOptions
{
  /// Read the file-backed scenario tables (false: inline data only, as in
  /// `validate_planning_bytes`).
  bool read_files {true};
};

/**
 * @brief Groups of exchangeable scenes, computed from the input data.
 *
 * Every active scene is compared with the first scene of each group found
 * so far, in order; it joins the first group it does not differ from.
 * Scenes are equal when they hold the same number of active scenarios with
 * the same relative probabilities, the same value (bit for bit; NaN equal
 * to NaN) of every scenario-indexed cell of phase t >= 1 that no backward
 * aperture overwrites, the same user-constraint scenario domains and the
 * same per-scene boundary cuts.
 */
[[nodiscard]] SceneExchangeInput compute_scene_exchange_groups(
    const Planning& planning, const SceneExchangeInputOptions& options = {});

/// Relabel @p labels 0, 1, ... by first appearance.
[[nodiscard]] std::vector<int> normalize_exchange_groups(
    std::span<const int> labels);

/// Groups of the pairs `(a[i], b[i])`: two scenes share a group only when
/// they share it in @p a AND in @p b.  Normalised.  Sizes must match
/// (the shorter one wins otherwise).
[[nodiscard]] std::vector<int> intersect_exchange_groups(
    std::span<const int> a, std::span<const int> b);

/// Elements whose LP coefficients `update_lp` re-linearises at the
/// reservoir volume of each scene's own trial state: a volume-dependent
/// production factor curve (`production_factor_mode` not `fixed`) and
/// seepage / discharge-limit curves of two or more segments.  Scenes with
/// such elements never stay exchangeable during an SDDP run, whatever
/// their input.  One "Class 'name'" label per active element.
[[nodiscard]] std::vector<std::string> exch_state_dependent_elements(
    const Planning& planning);

/// Uids of the phases of @p planning with a dependent-hydrology stage
/// (`Stage.dependent_hydrology`, or `Phase.hydro_dependent` on its last
/// active stage), when `dependent_hydrology_mode` is not `off`.
[[nodiscard]] std::vector<Uid> dependent_hydrology_phases(
    const Planning& planning);

/**
 * @brief Input-data exchangeability check of `validate_planning`'s caller
 *
 * Under `method = sddp | cascade`:
 *   - dependent-hydrology (deshielo) phases → one WARNING naming them
 *     (incorrect stochastic model; rebuild with the converter default);
 *   - with `cut_sharing_mode = one_phi | exchangeable`, more than one
 *     active scene and `exchangeability_check = input | both` (default
 *     `input`): the groups are computed from the input.  Scenes that
 *     declare `Scene.exchange_group` are verified (two scenes declared in
 *     one group that the data separate → error naming the field, scene and
 *     phase); without declared groups the computed ones are written to
 *     `Scene.exchange_group`, where the SDDP method reads them.
 *     `one_phi` with more than one group → warning (kept: the cuts are
 *     shared across all scenes, an approximation, PLP-like).
 *   - the same runs with a volume-dependent coefficient that `update_lp`
 *     re-linearises at each scene's trial state (production factor curve,
 *     multi-segment seepage / discharge limit, #1006): `one_phi` →
 *     warning (kept, approximation), `exchangeable` → one group per scene
 *     with a warning.
 *
 * Reads `options.input_directory`, so it runs once that path is final
 * (`gtopt_main`, after `check_bound_consistency`).
 *
 * @return the number of groups (0 when the check did not run).
 */
int check_scene_exchangeability_input(ValidationResult& result,
                                      Planning& planning);

}  // namespace gtopt
