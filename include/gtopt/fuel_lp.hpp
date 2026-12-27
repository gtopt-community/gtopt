/**
 * @file      fuel_lp.hpp
 * @brief     LP wrapper for the Fuel data struct
 * @date      2026-05-16
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `FuelLP` resolves the time-schedulable fuel price + emission factors
 * that `GeneratorLP` consumes via `system_context.element<FuelLP>`.
 *
 * ## LP-active constraints (only when explicitly configured)
 *
 * When `Fuel.max_offtake` is set the FuelLP creates a per-(scenario,
 * stage) cap row enforcing
 *
 *   Σ_{g : Generator(g).fuel = this_fuel}
 *       (heat_rate_g(s, b) · generation_g(s, t, b) · duration_b)
 *     ≤  max_offtake(s)
 *
 * with an optional slack column priced at `max_offtake_cost` when the
 * cap is soft.  Mirrors PLEXOS's `FueMaxOffWeek_<fuel>` /
 * `FueMaxOffDay_<fuel>` Constraint pattern.  Symmetrically, when
 * `Fuel.min_offtake` is set FuelLP creates a per-(scenario, stage)
 * FLOOR row.
 *
 * The cap/floor coefficients are stamped DIRECTLY on the consuming
 * generators' dispatch columns: the LHS is the linear combination
 * `Σ heat_rate · dur · generation_g` evaluated on the existing
 * `Generator/generation` columns — no auxiliary LP column is created.
 *
 * ## PAMPL `fuel("X").offtake` accessor
 *
 * The user-constraint expression `fuel("X").offtake` resolves at
 * constraint-build time to the same weighted sum
 * `Σ_g heat_rate_g · dur_b · generation_g[b]`.  This is registered as
 * an AMPL **weighted sum-of-cols** attribute (see
 * `AmplVariable::block_cols_weighted_sum`); no aggregator LP column
 * is created.  The previous design carried a per-(scenario, stage,
 * block) `Y_f[b]` LP column plus an equality binding row
 * `Y_f[b] − Σ hr·dur·gen = 0`; both have been substituted out (mirror
 * of the `EmissionZone.production` removal).  Reporting is unaffected
 * — gtopt never emitted a `Fuel/offtake_sol.parquet` stream; only
 * cap/floor row duals + slack columns are written.
 */

#pragma once

#include <gtopt/day_cap_lp.hpp>
#include <gtopt/fuel.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/object_lp.hpp>
#include <gtopt/scenario_lp.hpp>
#include <gtopt/schedule.hpp>
#include <gtopt/stage_lp.hpp>

namespace gtopt
{

// Forward declarations
class InputContext;
class LinearProblem;
class OutputContext;
class SystemContext;

class FuelLP : public ObjectLP<Fuel>
{
public:
  using Base = ObjectLP<Fuel>;

  /// LP row / col name constants (snake_case for output filenames).
  static constexpr std::string_view MaxOfftakeName {"max_offtake"};
  static constexpr std::string_view MaxOfftakeSlackName {"max_offtake_slack"};
  /// Symmetric min-side floor names — see ``Fuel::min_offtake``.  When
  /// both ``min_offtake`` and ``max_offtake`` are populated FuelLP
  /// emits two separate rows sharing the same weighted generator-side
  /// LHS (`Σ heat_rate · dur · gen_g`).  Each side gets its own dual
  /// stream + slack column when softened by a positive ``*_cost``.
  static constexpr std::string_view MinOfftakeName {"min_offtake"};
  static constexpr std::string_view MinOfftakeSlackName {"min_offtake_slack"};
  /// Daily cap (`Fuel::max_offtake_day`): one row per day window, stored
  /// under the last block of the day.
  static constexpr std::string_view MaxOfftakeDayName {"max_offtake_day"};
  static constexpr std::string_view MaxOfftakeDaySlackName {
      "max_offtake_day_slack"};
  /// PAMPL accessor for the fuel offtake expression.  Resolves to the
  /// weighted sum ``Σ_g heat_rate_g · dur_b · generation_g[b]`` of
  /// every active consumer's dispatch column — registered as an AMPL
  /// `block_cols_weighted_sum` attribute, so no aggregator LP column
  /// is created.  Lets PLEXOS `Offtake Coefficient` UCs
  /// (`Gas_MaxOpDay*`, `FueMaxOff*`) translate as the single LHS
  /// term `α × fuel("X").offtake`.
  static constexpr std::string_view OfftakeName {"offtake"};

  explicit FuelLP(const Fuel& fuel, const InputContext& ic);

  [[nodiscard]] constexpr auto&& fuel(this auto&& self) noexcept
  {
    return self.object();
  }

  /// LP-active hooks.  When `max_offtake` is unset on every stage these
  /// are effectively no-ops — FuelLP retains its passive-parameter
  /// behaviour for downstream consumers (`GeneratorLP`, `EmissionLP`).
  [[nodiscard]] bool add_to_lp(const SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// Burn of every active generator on this fuel, block by block
  /// [fuel unit]: dispatch at the heat rate, the segments of a heat-rate
  /// curve and the no-load burn.  Read by the caps of this fuel and by the
  /// fuel groups it belongs to; needs the generator columns.
  [[nodiscard]] BurnLegs burn_legs(const SystemContext& sc,
                                   const ScenarioLP& scenario,
                                   const StageLP& stage) const;

  /// @name Parameter accessors (resolved schedules)
  /// @{
  /// Per-(stage, block) fuel price.  Back-compat: a scalar or
  /// per-stage `Fuel.price` broadcasts to every block, so callers that
  /// previously read a per-stage price keep getting the same value.
  [[nodiscard]] auto param_price(StageUid s, BlockUid b) const
  {
    return price_.optval(s, b);
  }
  [[nodiscard]] auto param_heat_content(StageUid s) const
  {
    return heat_content_.at(s);
  }
  [[nodiscard]] auto param_combustion_emission_factor(StageUid s) const
  {
    return combustion_ef_.at(s);
  }
  [[nodiscard]] auto param_upstream_emission_factor(StageUid s) const
  {
    return upstream_ef_.at(s);
  }
  [[nodiscard]] auto param_max_offtake(StageUid s) const
  {
    return max_offtake_.at(s);
  }
  [[nodiscard]] auto param_max_offtake_cost(StageUid s) const
  {
    return max_offtake_cost_.at(s);
  }
  [[nodiscard]] auto param_min_offtake(StageUid s) const
  {
    return min_offtake_.at(s);
  }
  [[nodiscard]] auto param_min_offtake_cost(StageUid s) const
  {
    return min_offtake_cost_.at(s);
  }
  /// Daily cap of the block [fuel unit/day]; nullopt = no daily cap.
  [[nodiscard]] auto param_max_offtake_day(StageUid s, BlockUid b) const
  {
    return max_offtake_day_.optval(s, b);
  }
  [[nodiscard]] auto param_max_offtake_day_cost(StageUid s) const
  {
    return max_offtake_day_cost_.at(s);
  }
  /// @}

  /// Rows and slacks of the daily cap, keyed by the last block of each
  /// day; empty when `max_offtake_day` is unset.
  [[nodiscard]] constexpr const auto& max_offtake_day_rows() const noexcept
  {
    return max_offtake_day_rows_;
  }
  [[nodiscard]] constexpr const auto& max_offtake_day_slack_cols()
      const noexcept
  {
    return max_offtake_day_slack_cols_;
  }

private:
  /// Rows of `max_offtake_day` for one (scenario, stage).
  void add_day_cap(const ScenarioLP& scenario,
                   const StageLP& stage,
                   const BurnLegs& burn,
                   LinearProblem& lp);

  OptTBRealSched price_;
  OptTRealSched heat_content_;
  OptTRealSched combustion_ef_;
  OptTRealSched upstream_ef_;
  OptTRealSched max_offtake_;
  OptTRealSched max_offtake_cost_;
  OptTRealSched min_offtake_;
  OptTRealSched min_offtake_cost_;
  OptTBRealSched max_offtake_day_;
  OptTRealSched max_offtake_day_cost_;

  /// Per-(scenario, stage) cap row + optional slack column.  Empty
  /// when `max_offtake` is unset for every (scenario, stage), or
  /// when the per-block path is selected via
  /// `Fuel.max_offtake_per_block = true`.
  STIndexHolder<RowIndex> max_offtake_rows_;
  STIndexHolder<ColIndex> max_offtake_slack_cols_;

  /// Per-(scenario, stage, block) cap rows + optional slack columns.
  /// Populated only when `Fuel.max_offtake_per_block = true` —
  /// mirrors PLEXOS's per-period `FueMaxOffWeek_<fuel>` semantics
  /// by pro-rating the stage cap by each block's share of total
  /// stage duration.
  STBIndexHolder<RowIndex> max_offtake_block_rows_;
  STBIndexHolder<ColIndex> max_offtake_block_slack_cols_;

  /// Per-(scenario, stage) FLOOR row + optional shortfall-slack column
  /// (``Σ_b Y_f[b] + slack ≥ min_offtake``).  Empty when
  /// `min_offtake` is unset for every (scenario, stage), or when the
  /// per-block path is selected via `Fuel.min_offtake_per_block`.
  /// Symmetric to ``max_offtake_rows_`` / ``max_offtake_slack_cols_``.
  STIndexHolder<RowIndex> min_offtake_rows_;
  STIndexHolder<ColIndex> min_offtake_slack_cols_;

  /// Per-(scenario, stage, block) FLOOR rows + optional shortfall
  /// slack columns.  Populated only when
  /// `Fuel.min_offtake_per_block = true` — pro-rates the stage floor
  /// by each block's share of total stage duration.
  STBIndexHolder<RowIndex> min_offtake_block_rows_;
  STBIndexHolder<ColIndex> min_offtake_block_slack_cols_;

  /// Rows and optional slacks of `max_offtake_day`.
  STBIndexHolder<RowIndex> max_offtake_day_rows_;
  STBIndexHolder<ColIndex> max_offtake_day_slack_cols_;
};

/// SingleId-style reference into `Collection<FuelLP>`.  Used by
/// downstream consumers (e.g. `Generator.fuel`, `Commitment.fuel`)
/// that resolve the Fuel at LP-build time via
/// `sc.element<FuelLP>(FuelLPSId{...})`.
using FuelLPSId = ObjectSingleId<FuelLP>;

// Pin the data-struct constant value so an accidental rename of the
// `Fuel::class_name` literal fails the build (LP row labels and CSV
// outputs depend on the exact string `"Fuel"`).
static_assert(FuelLP::Element::class_name == LPClassName {"Fuel"},
              "Fuel::class_name must remain \"Fuel\"");

}  // namespace gtopt
