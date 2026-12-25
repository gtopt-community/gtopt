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

#include <optional>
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
  static constexpr std::string_view StartName {"start"};
  static constexpr std::string_view FailName {"fail"};
  // PAMPL attribute alias: extraction is also exposed as `flow`, matching
  // waterway/flow_right so constraint expressions can spell it either way.
  static constexpr std::string_view FlowName {"flow"};
  static constexpr std::string_view DemandName {"demand"};
  static constexpr std::string_view ResetDebitName {"reset_debit"};
  static constexpr std::string_view RuleCapName {"rule_cap"};

  using StorageBase = StorageLP<ObjectLP<VolumeRight>>;

  explicit VolumeRightLP(const VolumeRight& pvol, const InputContext& ic);

  [[nodiscard]] constexpr auto&& volume_right(this auto&& self) noexcept
  {
    return self.object();
  }

  /// Stage-level bound-rule cap row of (scenario, stage):
  ///   `Σ_b fcr × Δ_b × extraction_b ≤ max(rule(V), 0)`  [hm³].
  /// The rule yields a VOLUME for the whole stage; neither PLP nor the
  /// agreements cap the extraction of a single block, so the per-block
  /// columns keep only `fmax`.  `std::nullopt` when the right has no
  /// `bound_rule`, the rule evaluated unbounded at build time, or the
  /// cell was not built.
  [[nodiscard]] std::optional<RowIndex> find_rule_cap_row(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    const auto it = rule_cap_rows_.find({scenario.uid(), stage.uid()});
    return it != rule_cap_rows_.end() ? std::optional {it->second}
                                      : std::nullopt;
  }

  /// Reset-debit row of (scenario, stage) (`reset_debit`, present only
  /// at a reset stage of a right with an active `reset_debit_right`):
  ///   spent:     `eini + debit.eini = provision`
  ///   remaining: `eini − debit.eini = provision − A_debit`
  [[nodiscard]] std::optional<RowIndex> find_reset_debit_row(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    const auto it = reset_debit_rows_.find({scenario.uid(), stage.uid()});
    return it != reset_debit_rows_.end() ? std::optional {it->second}
                                         : std::nullopt;
  }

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

  /// True when `stage` STARTS this bucket's `reset_month`: its calendar
  /// month matches and its predecessor `prev` is not a stage of that same
  /// month.  At the horizon start (`prev` null) `reset_at_start` decides;
  /// unset, a given `eini` is kept.  With weekly stages only the first
  /// one of the month re-provisions, as PLP stamps INICIOTEMP / INICIOANO
  /// on one stage (TipoEtaGM, genpdlajam.f:624-661).  A predecessor longer
  /// than a month belongs to another year.  Fails loudly when a stage
  /// carries no month — see `require_stage_month`.  Shared by the
  /// add_to_lp and update_lp reset paths; `what` labels the caller.
  [[nodiscard]] bool starts_reset_month(const StageLP& stage,
                                        const StageLP* prev,
                                        std::string_view what) const;

  /// True when the balance is renewed at the start of `stage`, by
  /// `reset_month` or `reset_monthly`: its initial volume is then the new
  /// provision, not what the previous stage left.  Same argument contract
  /// as `starts_reset_month`.
  [[nodiscard]] bool renews_at(const StageLP& stage,
                               const StageLP* prev,
                               std::string_view what) const;

  /// Update the volume-dependent bounds when bound_rule is set: the
  /// stage-level rule cap row and, at reset, the provision.
  /// @return Number of LP rows / column bounds rewritten
  [[nodiscard]] int update_lp(SystemLP& sys,
                              const ScenarioLP& scenario,
                              const StageLP& stage);

  /// Return the extraction flow column indices for (scenario, stage).
  /// These are the decision variables for how much right volume is
  /// extracted per block.  External entities can reference these
  /// to couple into this VolumeRight's balance.
  /// Column added to the stage's first balance by `start_set` /
  /// `start_add`; nullopt without an operation table.
  [[nodiscard]] std::optional<ColIndex> find_start_col(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    const auto it = start_cols_.find({scenario.uid(), stage.uid()});
    return it != start_cols_.end() ? std::optional {it->second} : std::nullopt;
  }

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
  /// Balance added at the start of the stage (`start_set` / `start_add`),
  /// fixed by the OperationRunner; present only with an operation table.
  STIndexHolder<ColIndex> start_cols_;
  /// Stage-level bound-rule cap rows per (scenario, stage); see
  /// `find_rule_cap_row`.  `update_lp` refreshes their upper bound.
  STIndexHolder<RowIndex> rule_cap_rows_;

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
  /// RHS offset A (the debit right's `emax`) of each reset-debit row
  /// built with `reset_debit_mode = remaining`; absent for `spent`
  /// rows (offset 0).  ``update_lp`` subtracts it from the refreshed
  /// provision.
  IndexHolder2<ScenarioUid, StageUid, Real> reset_debit_offsets_;
};

// Pin the data-struct constant value so an accidental rename of the
// `VolumeRight::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"VolumeRight"`).
static_assert(VolumeRightLP::Element::class_name == LPClassName {"VolumeRight"},
              "VolumeRight::class_name must remain \"VolumeRight\"");

}  // namespace gtopt
