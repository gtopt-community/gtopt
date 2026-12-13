/**
 * @file      volume_right_lp.hpp
 * @brief     LP representation of volume-based water rights
 * @date      Tue Apr  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements the VolumeRightLP class which provides methods to:
 * - Represent volume-based water rights in LP problems as storage elements
 * - Track accumulated right volumes via SDDP state variables
 *   (Tilmant's "dummy reservoir" approach)
 * - Penalize unmet volume demands in the objective
 *
 * The volume right is NOT part of the hydrological topology.
 * It creates its own storage balance (rights ledger) without modifying
 * reservoir or junction balance rows.
 */

#pragma once

#include <span>
#include <tuple>
#include <vector>

#include <gtopt/right_bound_rule.hpp>
#include <gtopt/storage_lp.hpp>
#include <gtopt/update_context.hpp>
#include <gtopt/volume_right.hpp>

namespace gtopt
{

// Forward declaration to avoid circular includes
class SystemLP;
class SimulationLP;
using VolumeRightLPId = ObjectId<class VolumeRightLP>;
using VolumeRightLPSId = ObjectSingleId<class VolumeRightLP>;

/**
 * @brief LP representation of a volume-based water right
 *
 * Extends StorageLP to provide storage-like LP behaviour for water
 * rights accounting.  The "energy" balance tracks accumulated
 * right volume (hm³), not physical water.
 *
 * State variable coupling via SDDP propagates accumulated right volumes
 * across phases, following Tilmant et al. (2008).
 */
class VolumeRightLP : public StorageLP<ObjectLP<VolumeRight>>
{
public:
  static constexpr std::string_view ExtractionName {"extraction"};
  static constexpr std::string_view SavingName {"saving"};
  static constexpr std::string_view ForfeitName {"forfeit"};
  static constexpr std::string_view FailName {"fail"};
  // PAMPL attribute alias: extraction is also exposed as `flow`, matching
  // waterway/flow_right so constraint expressions can spell it either way.
  static constexpr std::string_view FlowName {"flow"};
  static constexpr std::string_view DemandName {"demand"};
  static constexpr std::string_view ResetDebitName {"reset_debit"};

  using StorageBase = StorageLP<ObjectLP<VolumeRight>>;

  explicit VolumeRightLP(const VolumeRight& pvol, const InputContext& ic);

  [[nodiscard]] constexpr auto&& volume_right(this auto&& self) noexcept
  {
    return self.object();
  }

  /// Extraction RATE cap [m³/s] equivalent to a bound-rule VOLUME
  /// [hm³] spent over the whole stage: `volume / (fcr × duration_h)`.
  [[nodiscard]] Real rule_rate_cap(Real rule_volume,
                                   const StageLP& stage) const noexcept;

  [[nodiscard]] constexpr auto flow_conversion_rate() const noexcept
  {
    return volume_right().flow_conversion_rate.value_or(
        VolumeRight::default_flow_conversion_rate);
  }

  /// Energy (hm³) column scale of this right, resolved from the input data
  /// only: the VolumeRight scale-map entry, else the source reservoir's,
  /// else the parent right's (recursively).  Never reads a per-cell
  /// scalar written by another element's add_to_lp.
  [[nodiscard]] double resolve_energy_scale(const SystemContext& sc,
                                            int depth = 0) const;

  [[nodiscard]] bool add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// True when `stage`'s calendar month matches this bucket's
  /// `reset_month` (fails loudly when the stage carries no month —
  /// see `require_stage_month`).  Shared by the add_to_lp and
  /// update_lp reset paths; `what` labels the caller in the error.
  [[nodiscard]] bool matches_reset_month(const StageLP& stage,
                                         std::string_view what) const;

  /// Update volume-dependent column bounds when bound_rule is set.
  /// @return Number of LP column bounds modified (0 if unchanged)
  [[nodiscard]] int update_lp(SystemLP& sys,
                              const ScenarioLP& scenario,
                              const StageLP& stage);

  /// Return the extraction flow column indices for (scenario, stage).
  /// These are the decision variables for how much right volume is
  /// extracted per block.  External entities can reference these
  /// to couple into this VolumeRight's balance.
  [[nodiscard]] const auto& extraction_cols_at(const ScenarioLP& scenario,
                                               const StageLP& stage) const
  {
    return extraction_cols_.at({scenario.uid(), stage.uid()});
  }

  /// Return the saving (inflow) column indices for (scenario, stage).
  /// These are the decision variables for how much savings are deposited
  /// per block.  Only populated when saving_rate is set.
  [[nodiscard]] const auto& saving_cols_at(const ScenarioLP& scenario,
                                           const StageLP& stage) const
  {
    return saving_cols_.at({scenario.uid(), stage.uid()});
  }

  /// Objective contribution [physical $] of this right's reward
  /// terms at (scenario, stage): extraction / saving columns priced
  /// with a negative objective coefficient.  Always <= 0.  Requires a
  /// live, optimal backend.  See `FlowRightLP::reward_objective`.
  [[nodiscard]] double reward_objective(const ScenarioLP& scenario,
                                        const StageLP& stage,
                                        const LinearInterface& li) const;

  /// @name Parameter accessors for user constraint resolution
  /// @{
  [[nodiscard]] auto param_fmax(StageUid s, BlockUid b) const
  {
    return fmax.at(s, b);
  }
  [[nodiscard]] auto param_saving_rate(StageUid s, BlockUid b) const
  {
    return saving_rate.at(s, b);
  }
  [[nodiscard]] auto param_demand(StageUid s) const { return demand.at(s); }
  [[nodiscard]] auto param_fail_cost() const { return fail_cost; }
  /// @}

private:
  OptTRealSched demand;
  OptTBRealSched fmax;
  OptTBRealSched saving_rate;
  double fail_cost {0.0};
  STBIndexHolder<ColIndex> extraction_cols_;
  STBIndexHolder<ColIndex> saving_cols_;
  /// Free-disposal (`forfeit`) columns per (scenario, stage, block);
  /// present only when `VolumeRight::forfeit` is set.  Kept so the
  /// output closes the ledger balance (`forfeit_sol`).
  STBIndexHolder<ColIndex> forfeit_cols_;
  /// Stage demand-deficit column and demand-satisfaction row per
  /// (scenario, stage); present only where `demand > 0`.
  STIndexHolder<ColIndex> fail_cols_;
  STIndexHolder<RowIndex> demand_rows_;

  /// Cached bound rule evaluation per (scenario, stage).
  ///
  /// `reservoir_cache` is populated only when the bound rule's axis
  /// consumes reservoir state (`axis_uses_reservoir(rule.axis)`).
  using BoundState = RuleBoundState;
  IndexHolder2<ScenarioUid, StageUid, BoundState> m_bound_states_;
  /// Further reservoirs of a `bound_rule.reservoirs` sum (all but the
  /// first, whose cache is `BoundState::reservoir_cache`); empty / absent
  /// for single-reservoir rules.
  STIndexHolder<std::vector<ReservoirRefCache>> m_bound_extra_caches_;

  [[nodiscard]] auto extra_bound_caches(
      const std::tuple<ScenarioUid, StageUid>& st_key) const noexcept
      -> std::span<const ReservoirRefCache>
  {
    const auto it = m_bound_extra_caches_.find(st_key);
    return it != m_bound_extra_caches_.end()
        ? std::span<const ReservoirRefCache> {it->second}
        : std::span<const ReservoirRefCache> {};
  }

  /// Reset-debit rows (``eini + debit_eini = provision``) per
  /// (scenario, stage) — present only when ``reset_debit_right`` is
  /// set and the stage is a reset stage.  ``update_lp`` refreshes the
  /// row RHS when the bound_rule re-evaluates the provision.
  IndexHolder2<ScenarioUid, StageUid, RowIndex> reset_debit_rows_;
};

// Pin the data-struct constant value so an accidental rename of the
// `VolumeRight::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"VolumeRight"`).
static_assert(VolumeRightLP::Element::class_name == LPClassName {"VolumeRight"},
              "VolumeRight::class_name must remain \"VolumeRight\"");

}  // namespace gtopt
