/**
 * @file      generator_lp.hpp
 * @brief     Linear Programming representation of a Generator for optimization
 * @date      Sat Mar 29 00:53:51 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * @details
 * The GeneratorLP class provides a linear programming (LP) compatible
 * representation of a Generator, which is a fundamental component for power
 * system optimization. It maintains the generator's operational constraints
 * and provides methods for LP formulation.
 *
 * @note Uses C++23 features including deducing this and structured bindings
 */

#pragma once

#include <utility>
#include <vector>

#include <gtopt/bound_fold.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/capacity_object_lp.hpp>
#include <gtopt/generator.hpp>
#include <gtopt/system_context.hpp>

namespace gtopt
{

class GeneratorLP : public CapacityObjectLP<Generator>
{
public:
  static constexpr std::string_view GenerationName {"generation"};
  static constexpr std::string_view CapacityName {"capacity"};
  /// LinDistFlow reactive output column (`qmin`/`qmax` set).
  static constexpr std::string_view QgenName {"qgen"};
  /// LinDistFlow capability polygon of `Generator::smax`
  /// (`model_options.ldf_use_smax`).
  static constexpr std::string_view SmaxName {"smax"};
  /// Inverter capability rows (`q_capability_pu` with an expansion
  /// column): `±Q − q·C ≤ 0`.
  static constexpr std::string_view QcapName {"qcap"};
  /// Inverter apparent-power polygon (`s_rating_pu`).
  static constexpr std::string_view SratingName {"srating"};
  /// Volt-var droop row `Q = −slope·C·d` (`volt_var`).
  static constexpr std::string_view VoltVarName {"volt_var"};
  /// Volt-var dead-band split columns / rows (`volt_var.deadband`).
  static constexpr std::string_view VvDevName {"vv_dev"};
  static constexpr std::string_view VvSelName {"vv_sel"};
  /// PAMPL-visible slack column name for the convex piecewise heat-rate
  /// encoding.  Disambiguated by segment index via the outer vector
  /// `heat_rate_slack_cols_` (one holder per segment k = 1..K-1).
  static constexpr std::string_view HeatRateSlackName {"heat_rate_slack"};
  /// PAMPL-visible row name for piecewise kink rows
  /// `p − s_k ≤ pmax_segments[k-1]`.
  static constexpr std::string_view HeatRateKinkName {"heat_rate_kink"};
  /// PAMPL-visible slack column name for the soft-`pmin` encoding: the
  /// non-negative shortfall `unserved ≥ pmin − generation`, priced at
  /// `pmin_fcost`.  Present only on blocks where `pmin_fcost > 0`.
  static constexpr std::string_view UnservedName {"unserved"};
  /// PAMPL-visible row name for the soft-`pmin` floor
  /// `generation + unserved ≥ pmin`.
  static constexpr std::string_view PminSoftName {"pmin_soft"};
  /// Usage-accounting output streams (`options.output_usage_metrics`).
  static constexpr std::string_view UsageOnName {"usage_on"};
  static constexpr std::string_view UsageRampName {"usage_ramp"};
  /// Applied maintenance outage fraction output (`outage_fraction_sol`).
  static constexpr std::string_view OutageFractionName {"outage_fraction"};
  /// Dispatch above which a block counts as an operating hour [MW].
  static constexpr double usage_on_threshold = 1e-6;
  /// Filter metadata keys published by `add_to_lp` for `sum(...)`
  /// predicate matching.
  static constexpr std::string_view TypeKey {"type"};
  static constexpr std::string_view BusKey {"bus"};
  /// Filter key of the generator's static `fuel` reference: the Fuel's
  /// name (string predicates) and uid (numeric predicates).
  static constexpr std::string_view FuelKey {"fuel"};

  using CapacityBase = CapacityObjectLP<Generator>;

  [[nodiscard]]
  explicit GeneratorLP(const Generator& generator, const InputContext& ic);

  [[nodiscard]] constexpr auto&& generator(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]]
  constexpr auto bus_sid() const noexcept -> const BusLPSId&
  {
    return m_bus_sid_;
  }

  [[nodiscard]]
  /// Active in @p stage AND every part the element needs to build is
  /// active (its bus / junction / node ends).  `add_to_lp` builds
  /// nothing when this is false, and the UserConstraint resolver's
  /// activity probe reads it, so a term on such an element is an
  /// implicit 0 (active audit; ).
  [[nodiscard]] bool is_built(const SystemContext& sc,
                              const StageLP& stage) const;

  bool add_to_lp(SystemContext& sc,
                 const ScenarioLP& scenario,
                 const StageLP& stage,
                 LinearProblem& lp);

  [[nodiscard]]
  bool add_to_output(OutputContext& out) const;

  [[nodiscard]]
  const auto& generation_cols_at(const ScenarioLP& scenario,
                                 const StageLP& stage) const
  {
    return generation_cols.at({scenario.uid(), stage.uid()});
  }

  /// LinDistFlow reactive-output columns (empty unless `qmin`/`qmax`).
  [[nodiscard]] constexpr const auto& qgen_cols_at(const ScenarioLP& scenario,
                                                   const StageLP& stage) const
  {
    return find_or_empty_inner(qgen_cols, scenario, stage);
  }

  /// Per-(scenario, stage) map of `unserved` soft-`pmin` slack columns,
  /// keyed by block uid.  Only populated for blocks where the soft-pmin
  /// branch fired (`pmin_fcost > 0` and `pmin > 0`); tolerant lookup —
  /// returns an empty inner map when the outer key is absent.
  [[nodiscard]]
  const auto& lookup_unserved_cols(const ScenarioLP& scenario,
                                   const StageLP& stage) const noexcept
  {
    return find_or_empty_inner(unserved_cols, scenario, stage);
  }

  /// Tolerant inner-map lookup over `generation_cols`.  When every
  /// block of `(scenario, stage)` was skipped by the P1 zero-pmax
  /// optimization, the outer key is absent and `generation_cols_at`
  /// would throw.  Mirrors `WaterwayLP::flow_cols_at`'s tolerant
  /// behaviour via `find_or_empty_inner`.
  [[nodiscard]]
  const auto& lookup_generation_cols(const ScenarioLP& scenario,
                                     const StageLP& stage) const noexcept
  {
    return find_or_empty_inner(generation_cols, scenario, stage);
  }

  /// Tolerant block-level lookup over `generation_cols` — see
  /// `lookup_inner` (`index_holder.hpp`).  Consumers (turbines, etc.)
  /// use this to handle blocks where the P1 zero-pmax skip elided
  /// the gen column, instead of `flat_map::at`-throwing.
  [[nodiscard]]
  std::optional<ColIndex> lookup_generation_col(const ScenarioLP& scenario,
                                                const StageLP& stage,
                                                BlockUid buid) const noexcept
  {
    return lookup_inner(generation_cols, scenario, stage, buid);
  }

  /// `lp_reduction`: take the single-variable row `generation ≤ value` of
  /// a profile or of a flow-fed turbine as the upper bound of the
  /// generation column.  The caller keeps the returned record to write the
  /// dual of its row; this element keeps a copy so that the reduced cost
  /// it writes does not contain that dual.
  ///
  /// nullopt: the caller adds the row.  That is the case when the
  /// reduction does not apply, when the column already took another row in
  /// the block, and when `value` is below the column's lower bound (the
  /// solver then reports an infeasible row, not crossed bounds).
  ///
  /// `const` because the elements that call it hold a const reference;
  /// each (scene, phase) LP is built by one thread on its own elements.
  [[nodiscard]] std::optional<BoundFold> fold_upper_bound(
      const SystemContext& sc,
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid,
      double value,
      LinearProblem& lp) const;

  /// True when `lp_reduction` built no generation column in the block
  /// because the profile of the unit is 0 there.
  [[nodiscard]] bool is_zero_profile_block(const ScenarioLP& scenario,
                                           const StageLP& stage,
                                           BlockUid buid) const noexcept
  {
    return lookup_inner(zero_profile_blocks_, scenario, stage, buid)
        .has_value();
  }

  [[nodiscard]]
  const auto& capacity_rows_at(const ScenarioLP& scenario,
                               const StageLP& stage) const
  {
    return capacity_rows.at({scenario.uid(), stage.uid()});
  }

  /// @name Parameter accessors for user constraint resolution
  /// @{
  [[nodiscard]] auto param_pmax(StageUid s, BlockUid b) const
  {
    return pmax.at(s, b);
  }
  [[nodiscard]] auto param_pmin(StageUid s, BlockUid b) const
  {
    return pmin.at(s, b);
  }
  [[nodiscard]] auto param_gcost(ScenarioUid sc, StageUid s, BlockUid b) const
  {
    return gcost.at(sc, s, b);
  }
  /// Short-run marginal cost (VOM + active-segment fuel, $/MWh) of the
  /// generation column at (scenario, stage, block), as built by
  /// `add_to_lp`; nullopt when the block has no generation column.
  [[nodiscard]] std::optional<double> srmc_at(const ScenarioLP& scenario,
                                              const StageLP& stage,
                                              BlockUid buid) const noexcept
  {
    return lookup_inner(srmc_values_, scenario, stage, buid);
  }
  /// Available fraction `1 − outage_fraction` of the unit applied at
  /// (scenario, stage, block); 1 when no outage is scheduled there.
  [[nodiscard]] double available_fraction_at(const ScenarioLP& scenario,
                                             const StageLP& stage,
                                             BlockUid buid) const noexcept
  {
    return lookup_inner(available_fraction_, scenario, stage, buid)
        .value_or(1.0);
  }
  /// True when the generator carries an `outage_fraction` schedule.
  [[nodiscard]] bool has_outage_schedule() const noexcept
  {
    return outage_fraction.has_value();
  }
  [[nodiscard]] auto param_heat_rate(StageUid s, BlockUid b) const
  {
    return heat_rate.at(s, b);
  }
  [[nodiscard]] auto param_lossfactor(StageUid s, BlockUid b) const
  {
    return lossfactor.at(s, b);
  }
  [[nodiscard]] auto param_emission_rate(StageUid s, BlockUid b) const
  {
    return emission_rate.at(s, b);
  }
  /// @}

  /// True iff this generator carries a per-(stage, block) fuel override
  /// schedule (`Generator.fuel_per_block`).  When true, callers should
  /// consult `param_fuel_per_block(stage, block)` to obtain the resolved
  /// uid for each block and fall back to `Generator.fuel` only when the
  /// per-block value is the sentinel uid 0 (or absent from `fuel_array`).
  [[nodiscard]] bool has_fuel_per_block() const noexcept
  {
    return fuel_per_block_.has_value();
  }

  /// Resolved per-(stage, block) fuel-uid override.  Returns `nullopt`
  /// only when `has_fuel_per_block()` is false; when the schedule is
  /// set but the cell is unspecified, the OptSchedule layer returns
  /// the schedule's default (`Uid {0}` by convention), which callers
  /// interpret as "no override, use the static `Generator.fuel`".
  [[nodiscard]] std::optional<Uid> param_fuel_per_block(StageUid s,
                                                        BlockUid b) const
  {
    return fuel_per_block_.optval(s, b);
  }

  /// True iff this generator has piecewise-linear heat-rate segments
  /// (both `pmax_segments` and `heat_rate_segments` non-empty + same
  /// length).  When true, `add_to_lp` installs K−1 slack columns +
  /// K−1 kink rows on top of the single primary generation column to
  /// express the convex piecewise cost.
  [[nodiscard]] bool has_heat_rate_segments() const noexcept
  {
    return !object().pmax_segments.empty()
        && object().pmax_segments.size() == object().heat_rate_segments.size();
  }

  /// Resolved per-segment piecewise slack columns, ordered as
  /// `[s_1, s_2, ..., s_{K-1}]` matching breakpoints
  /// `[pmax_segments[0], ..., pmax_segments[K-2]]`.  Empty when
  /// `has_heat_rate_segments()` is false.  Used by
  /// `add_emission_cap` (in `system_lp.cpp`) to inject per-segment
  /// emission coefficients alongside the primary `generation_cols`
  /// entry.
  [[nodiscard]] const auto& heat_rate_slack_cols() const noexcept
  {
    return heat_rate_slack_cols_;
  }

  /// Fuel burn of this generator at one (scenario, stage, block) as
  /// LP legs `{(col, coef)}` in fuel-units per hour: `Σ coef · col`
  /// is the fuel burn rate, so `dur_b · Σ coef · col` is the block's
  /// fuel use.
  ///   - scalar / per-(stage, block) `heat_rate`: `{(gen, hr_b)}`
  ///   - piecewise `heat_rate_segments`: `{(gen, h_1)}` plus
  ///     `{(s_k, h_{k+1} − h_k)}` for every heat-rate slack column —
  ///     the convex PWL burn `h₁·p + Σₖ Δhₖ · max(0, p − P̄ₖ)`.
  /// Empty when the block has no generation column or no heat rate.
  /// Must be called after this generator's `add_to_lp` for the cell.
  [[nodiscard]] auto fuel_burn_legs(const ScenarioLP& scenario,
                                    const StageLP& stage,
                                    BlockUid buid) const
      -> std::vector<std::pair<ColIndex, double>>;

  /// `[segment_index] -> STBIndexHolder<RowIndex>` of piecewise kink
  /// rows.  Same shape as ``heat_rate_slack_cols_``.  Exposed so
  /// ``CommitmentLP::add_to_lp`` can retro-fit the rows with the
  /// ``-pmax_segs[k-1] · u`` term that gates the segment by the
  /// commitment binary — the refactor that moved piecewise off
  /// Commitment dropped that u-link, producing an over-loose LP-relax
  /// (fractional ``u`` could dispatch full piecewise capacity).  See
  /// ``commitment_lp.cpp`` "u-gate piecewise heat-rate kink rows".
  [[nodiscard]] const auto& heat_rate_kink_rows() const noexcept
  {
    return heat_rate_kink_rows_;
  }

  /// Per-segment cumulative breakpoints (cumulative MW) used by the
  /// u-gating retro-fit in ``CommitmentLP::add_to_lp``.  Mirrors
  /// ``Generator.pmax_segments[0..K-2]`` (the kink RHS values) — the
  /// generator-side accessor avoids forcing CommitmentLP to re-read
  /// the OptTBRealSched and re-resolve the per-block sample.  Empty
  /// when no segments are configured.
  [[nodiscard]] const auto& heat_rate_kink_breakpoints() const noexcept
  {
    return heat_rate_kink_breakpoints_;
  }

  /// Every `capacity` row (`capainst · avail − generation ≥ 0`) of this
  /// generator, keyed (scenario, stage) → block.  Empty when the unit
  /// has no capacity column.  Read by the SDDP investment master to sum
  /// the capacity duals without relying on row label metadata (which
  /// `release_backend()` drops under `low_memory = compress`).
  [[nodiscard]] constexpr const auto& all_capacity_rows() const noexcept
  {
    return capacity_rows;
  }

private:
  // The bus reference(s), built once: `BusLPSId {object().bus}` per call
  // copied the `SingleId` (a `Name` string for name-referenced buses) on
  // every `sc.element<BusLP>(bus_sid())` of the per-stage build.
  // (`object()`, not `generator()`: a deduced-return member cannot be
  // used in a default member initializer of its own class.)
  BusLPSId m_bus_sid_ {object().bus};

  /// Profiles of this unit that may close a block (`lp_reduction`):
  /// positions in the `GeneratorProfileLP` / `CapacityProfileLP`
  /// collections.  Empty for a unit with a commitment, a reserve or an
  /// inertia provision: their rows need the generation column.
  struct ClosingProfiles
  {
    std::vector<std::size_t> generator_profiles {};
    std::vector<std::size_t> capacity_profiles {};
  };
  [[nodiscard]] ClosingProfiles find_closing_profiles(
      const SystemContext& sc) const;
  /// A closing profile is 0 at the block.
  [[nodiscard]] bool has_zero_profile(const SystemContext& sc,
                                      const ScenarioLP& scenario,
                                      const StageLP& stage,
                                      BlockUid buid) const;

  /// `options.output_usage_metrics` streams (see `add_to_output`).
  void add_usage_to_output(OutputContext& out) const;

  /// Validate the inverter fields (`q_capability_pu`, `s_rating_pu`,
  /// `volt_var`); fails the LP build on a bad value.
  void check_inverter(const ScenarioLP& scenario,
                      const StageLP& stage,
                      std::optional<double> capacity,
                      bool has_capacity_col) const;

  /// Inverter reactive capability, apparent-power polygon and volt-var
  /// droop of one block; returns the `qgen` column (none under a fixed
  /// `power_factor` with only `s_rating_pu`).
  std::optional<ColIndex> add_inverter(const SystemContext& sc,
                                       const ScenarioLP& scenario,
                                       const StageLP& stage,
                                       const BlockLP& block,
                                       LinearProblem& lp,
                                       ColIndex gcol,
                                       RowIndex qbalance_row,
                                       std::optional<double> capacity,
                                       std::optional<ColIndex> capacity_col,
                                       double avail);

  OptTBRealSched pmin;
  OptTBRealSched pmax;
  OptTBRealSched lossfactor;
  /// Per-(stage, block) cost, optionally per scenario (see
  /// `OptTBSTBRealSched`).
  OptTBSTBRealSched gcost;
  OptTBRealSched pmin_fcost;
  OptTBRealSched heat_rate;
  OptTBRealSched emission_rate;
  /// Maintenance outage fraction `f` (see `Generator::outage_fraction`).
  OptTBRealSched outage_fraction;
  /// Available fraction `1 − f` applied per block (only blocks whose
  /// `outage_fraction` is set; absent = 1).  Read by ReserveProvisionLP
  /// (`available_fraction_at`) and written as `outage_fraction`.
  STBIndexHolder<double> available_fraction_;
  /// Resolved per-(stage, block) fuel-uid override; backs
  /// `param_fuel_per_block` / `has_fuel_per_block`.  Mirrors
  /// `Generator.fuel_per_block` after `InputContext` array-index
  /// resolution.  When the parent `Generator.fuel_per_block` is
  /// unset, this stays empty and the LP wiring falls back to the
  /// static `Generator.fuel` exactly as before — byte-for-byte.
  OptTBUidSchedRT fuel_per_block_;

  STBIndexHolder<ColIndex> generation_cols;
  /// Rows of other elements taken as the upper bound of the column (see
  /// `fold_upper_bound`).
  mutable STBIndexHolder<BoundFold> upper_folds_;
  /// Resolved once, at the first cell built with `lp_reduction`.
  std::optional<ClosingProfiles> m_closing_profiles_ {};
  /// Blocks without a column because of a zero profile (value 0: the
  /// generation written for them).
  STBIndexHolder<double> zero_profile_blocks_;
  /// Blocks with pmax = pmin = 0 and no column (`lp_reduction`).
  ZeroCells zero_cells_;
  /// `unserved` soft-`pmin` slack columns (see `lookup_unserved_cols`).
  STBIndexHolder<ColIndex> unserved_cols;
  STBIndexHolder<ColIndex> qgen_cols;  ///< LinDistFlow reactive output
  STBIndexHolder<RowIndex> capacity_rows;
  /// `[segment_index] -> STBIndexHolder<ColIndex>` of piecewise slack
  /// columns.  Outer vector has size `K - 1` where `K` is the number
  /// of heat-rate segments.  Empty when no segments are configured.
  std::vector<STBIndexHolder<ColIndex>> heat_rate_slack_cols_;
  /// Companion to ``heat_rate_slack_cols_``: the row indices of the
  /// kink rows ``p - δ_k ≤ pmax_segs[k-1]``.  CommitmentLP retrieves
  /// these to add the ``- pmax_segs[k-1] · u`` term that gates the
  /// segment by the commit binary.
  std::vector<STBIndexHolder<RowIndex>> heat_rate_kink_rows_;
  /// Per-segment breakpoint values used as the RHS of the kink rows
  /// at emission time.  CommitmentLP reads this to compute the
  /// retro-fit coefficient ``- pmax_segs[k-1]`` on ``ucol``.
  std::vector<double> heat_rate_kink_breakpoints_;

  /// Cached per-block cost-stack components (physical $/MWh, source-
  /// schedule path — Path A in the design doc).  Populated during
  /// `add_to_lp` and emitted as
  /// `Generator/{vom_cost,fuel_cost,srmc}_sol.parquet` by `add_to_output`.
  /// PLEXOS-aligned naming:
  ///   - VOM Cost: `Generator.gcost(scenario, stage, block)`.
  ///   - Fuel Cost: `heat_rate · fuel.price` (primary segment for piecewise).
  ///   - SRMC: VOM + Fuel (Short-Run Marginal Cost; matches the
  ///     coefficient on the primary generation column).  Emission
  ///     tax adds in via EmissionZone.price on a separate column.
  STBIndexHolder<double> vom_cost_values_;
  STBIndexHolder<double> fuel_cost_values_;
  STBIndexHolder<double> srmc_values_;
  /// Per-block resolved fuel uid (Issue #510 Phase 1) for emission of
  /// `Generator/fuel_sol.parquet`.  Stored as `double` so it can ride
  /// the existing per-block value-output infrastructure; the value is
  /// always an integer Uid in [0, INT32_MAX] so the conversion is exact.
  /// Populated by `add_to_lp` ONLY when `has_fuel_per_block()` — leaving
  /// it empty for the legacy single-fuel case (the static `Generator.fuel`
  /// uid is already in the input JSON, so a constant per-block parquet
  /// would be pure redundancy — see Issue #510 acceptance criterion #4).
  STBIndexHolder<double> fuel_uid_values_;
};

using GeneratorLPId = ObjectId<GeneratorLP>;
using GeneratorLPSId = ObjectSingleId<GeneratorLP>;

// Pin the data-struct constant value so an accidental rename of the
// `Generator::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"Generator"`).
static_assert(GeneratorLP::Element::class_name == LPClassName {"Generator"},
              "Generator::class_name must remain \"Generator\"");

}  // namespace gtopt
