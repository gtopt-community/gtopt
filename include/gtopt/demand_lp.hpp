#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/block_lp.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/capacity_object_lp.hpp>
#include <gtopt/demand.hpp>
#include <gtopt/demand_loss_estimate.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/linear_interface.hpp>  // ScaledView

namespace gtopt
{

class DemandLP : public CapacityObjectLP<Demand>
{
public:
  static constexpr std::string_view LoadName {"load"};
  static constexpr std::string_view FailName {"fail"};
  static constexpr std::string_view BalanceName {"balance"};
  static constexpr std::string_view CapacityName {"capacity"};
  static constexpr std::string_view EminName {"emin"};
  static constexpr std::string_view LmanName {"lman"};
  /// Per-period energy row on the served load (`emin_period`), keyed
  /// by the first block of the period, and its shortfall column.
  static constexpr std::string_view EminPeriodName {"emin_period"};
  static constexpr std::string_view EshortName {"eshort"};
  /// LP variable name of the served-load tranche columns k ≥ 2 of a
  /// stepwise failure curve (`fail_segments`).  Tranche 1 keeps the
  /// `load` name so a single-segment curve is LP-identical to `fcost`.
  static constexpr std::string_view LoadSegName {"lseg"};
  /// Per-segment failure output field names (`Demand/fail_seg<k>_sol`).
  static constexpr std::array<std::string_view, max_fail_segments>
      FailSegNames {
          "fail_seg1",
          "fail_seg2",
          "fail_seg3",
          "fail_seg4",
          "fail_seg5",
          "fail_seg6",
          "fail_seg7",
          "fail_seg8",
          "fail_seg9",
          "fail_seg10",
          "fail_seg11",
          "fail_seg12",
          "fail_seg13",
          "fail_seg14",
          "fail_seg15",
          "fail_seg16",
      };
  /// Filter metadata keys published by `add_to_lp` for `sum(...)`
  /// predicate matching.
  static constexpr std::string_view TypeKey {"type"};
  static constexpr std::string_view BusKey {"bus"};

  using CapacityBase = CapacityObjectLP<Demand>;

  [[nodiscard]]
  explicit DemandLP(const Demand& pdemand, const InputContext& ic);

  [[nodiscard]] constexpr auto&& demand(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]]
  constexpr auto bus_sid() const noexcept -> const ObjectSingleId<BusLP>&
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
  constexpr const auto& load_cols_at(const ScenarioLP& scenario,
                                     const StageLP& stage) const
  {
    return load_cols.at({scenario.uid(), stage.uid()});
  }

  /// Tolerant inner-map lookup over `load_cols`.  When every block of
  /// `(scenario, stage)` is skipped by the P1 zero-lmax optimization,
  /// the outer key is absent and `load_cols_at` would throw.  Returns a
  /// reference to an empty block holder instead, so callers such as
  /// `CapacityProfileLP` can skip the stage safely.
  [[nodiscard]]
  const auto& lookup_load_cols(const ScenarioLP& scenario,
                               const StageLP& stage) const noexcept
  {
    return find_or_empty_inner(load_cols, scenario, stage);
  }

  /// True when some block's failure (`lmax − load`) carries a positive
  /// cost — a real demand whose curtailment is penalised, as opposed to an
  /// unpenalised dispatchable load such as a battery-charge `<name>_dem`.
  /// Valid after `add_to_lp`.  Read by the MIP-start unserved-energy guard.
  [[nodiscard]] bool fail_penalized() const noexcept { return fail_penalized_; }

  /// True when `lmax − load` is unserved energy, whatever its price: it is
  /// written to `Demand/fail_sol` and counted in `unserved_demand`.  False
  /// for a battery's charge demand (`DemandRole::battery_charge`), for the
  /// unpriced input of a Converter or a Pump (idle capacity), and for a
  /// sink or forced demand (no failure).  Valid after `add_to_lp`.
  [[nodiscard]] bool reports_fail() const noexcept
  {
    return demand().role != DemandRole::battery_charge
        && (fail_penalized_ || unpriced_load_);
  }

  /// True when the served load is split into K ≥ 2 tranche columns
  /// (stepwise failure curve active).  Consumers that reference the
  /// demand's load column must then use `load_segment_cols`.
  [[nodiscard]] bool has_fail_segments() const noexcept
  {
    return !seg_cols_.empty();
  }

  /// All K tranche columns of (scenario, stage, block) when the demand
  /// uses a stepwise failure curve (K ≥ 2); empty span otherwise (the
  /// single `load_cols` column then carries the whole served load).
  /// The physical served load is the plain sum of these columns
  /// (Option A) — every row that references `load` must stamp each.
  [[nodiscard]] std::span<const ColIndex> load_segment_cols(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    const auto it = seg_cols_.find({scenario.uid(), stage.uid()});
    if (it == seg_cols_.end()) {
      return {};
    }
    const auto bit = it->second.find(buid);
    if (bit == it->second.end()) {
      return {};
    }
    return bit->second;
  }

  /// Reconstructed failure quantity at (scenario, stage, block).
  ///
  /// After the P0 demand-failure substitution (`fail = lmax − load`)
  /// the `fail` LP variable no longer exists.  The value is derived
  /// at read time from the surviving `load_cols` primal solution and
  /// the cached `block_lmax_values_` (post-capacity-clamp `lmax`).
  /// Returns `0.0` when no `load_cols` entry exists for the (s, t, b)
  /// — semantically "no failure because there is no demand to serve
  /// here".  `col_sol` is the LP's primal-solution view (the same
  /// span that `OutputContext::col_sol_span` wraps); callers pass it
  /// in to avoid per-call re-fetch.  Used by
  /// `SystemLP::accumulate_convergence_indicators` to track
  /// `unserved_demand`.  A profiled block reads its `fail` column.
  [[nodiscard]] double fail_sol_at(const ScenarioLP& scenario,
                                   const StageLP& stage,
                                   const BlockLP& block,
                                   const ScaledView& col_sol) const noexcept;

  /// Post-capacity-clamp `lmax` [MW] of (scenario, stage, block), i.e.
  /// the exogenous demand the LP must serve; nullopt when the block has
  /// no load path (zero lmax).  Read by `ReserveZoneLP` to build the
  /// exogenous system demand of a plane-based reserve requirement.
  [[nodiscard]] std::optional<double> block_lmax_at(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    return lookup_inner(block_lmax_values_, scenario, stage, buid);
  }

  /// Load [MW] asked for in (scenario, stage, block): `lmax`, and under
  /// a load profile no more than `profile × capacity` (at the upper bound
  /// of an expandable capacity).  nullopt when the block has no load path.
  [[nodiscard]] std::optional<double> requested_load_at(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    if (const auto profiled =
            lookup_inner(profiled_load_values_, scenario, stage, buid))
    {
      return profiled;
    }
    return block_lmax_at(scenario, stage, buid);
  }

  /// The profile that sets the load asked for in @p stage: the first
  /// active `DemandProfile`, else the first active `CapacityProfile` of
  /// this demand; `profile` is null without one.
  struct LoadProfile
  {
    const void* profile {nullptr};  ///< identity of the profile element
    std::function<std::optional<double>(BlockUid)> value {};
  };
  [[nodiscard]] LoadProfile load_profile(const SystemContext& sc,
                                         const ScenarioLP& scenario,
                                         const StageLP& stage) const;

  /// Unserved-load columns `fail` [MW] of a profiled demand, priced at the
  /// failure cost; empty when the failure is substituted
  /// (`fail = lmax − load`).  `add_to_lp` leaves them unbounded and in no
  /// row: the profile (`ProfileObjectLP::add_profile_to_lp`), which also
  /// rewrites them for every aperture, ties them to the load.
  [[nodiscard]] const BIndexHolder<ColIndex>& lookup_fail_cols(
      const ScenarioLP& scenario, const StageLP& stage) const noexcept
  {
    return find_or_empty_inner(fail_cols_, scenario, stage);
  }

  /// Constant offset of the served load over its LP column:
  /// `load = col + offset`.  Non-zero only under the Option C failure
  /// substitution (the column then carries `load − lmax`).
  [[nodiscard]] double load_col_offset(const ScenarioLP& scenario,
                                       const StageLP& stage,
                                       BlockUid buid) const noexcept
  {
    return lookup_inner(block_offset_values_, scenario, stage, buid)
        .value_or(0.0);
  }

  /// Served-load floor [MW] of (scenario, stage, block):
  /// `max(lmin, firm × lmax, forced ? lmax : 0)`, the least load the
  /// LP may serve there (0 when the block has no load path).  The
  /// curtailment a demand can offer as up reserve is `served − floor`.
  [[nodiscard]] double served_floor_at(const ScenarioLP& scenario,
                                       const StageLP& stage,
                                       BlockUid buid) const noexcept
  {
    return lookup_inner(block_floor_values_, scenario, stage, buid)
        .value_or(0.0);
  }

  /// Physical served load of (scenario, stage, block) as LP terms:
  /// `served = Σ col_k + offset` — every tranche column of a stepwise
  /// failure curve (K ≥ 2, else the single `load` column) plus the
  /// Option C offset (`lmax`, else 0).  Empty `cols` when the block has
  /// no load column.  Rows that stamp the served load must use this,
  /// never the bare `load_cols` entry (tranche 1 only, and `load − lmax`
  /// under Option C).
  struct ServedLoadTerms
  {
    std::vector<ColIndex> cols;
    double offset {0.0};
  };
  [[nodiscard]] ServedLoadTerms served_load_terms(const ScenarioLP& scenario,
                                                  const StageLP& stage,
                                                  BlockUid buid) const
  {
    ServedLoadTerms out;
    const auto& lcols = lookup_load_cols(scenario, stage);
    const auto it = lcols.find(buid);
    if (it == lcols.end()) {
      return out;
    }
    out.offset = load_col_offset(scenario, stage, buid);
    if (const auto segs = load_segment_cols(scenario, stage, buid);
        !segs.empty())
    {
      out.cols.assign(segs.begin(), segs.end());
    } else {
      out.cols.push_back(it->second);
    }
    return out;
  }

  /// @name Parameter accessors for user constraint resolution
  /// @{
  [[nodiscard]] auto param_lmax(StageUid s, BlockUid b) const
  {
    return lmax.at(s, b);
  }
  /// Customers served [customers] (`Demand.customers`; 0 when unset).
  [[nodiscard]] double param_customers(StageUid s) const
  {
    return customers.at(s).value_or(0.0);
  }
  /// Reactive load at full lmax [MVAr] (`Demand::qload`).
  [[nodiscard]] auto param_qload(StageUid s, BlockUid b) const
  {
    return qload.at(s, b);
  }
  [[nodiscard]] auto param_fcost(StageUid s, BlockUid b) const
  {
    return fcost.at(s, b);
  }
  /// Loss factor of the withdrawal: the demand's own `lossfactor` plus,
  /// on a cascade level with `demand_loss_estimate`, the analytic network
  /// loss factor of the block.
  [[nodiscard]] std::optional<double> param_lossfactor(StageUid s,
                                                       BlockUid b) const
  {
    const auto own = lossfactor.at(s, b);
    if (!m_loss_estimate_) {
      return own;
    }
    return own.value_or(0.0) + m_loss_estimate_->factor(s, b);
  }
  /// @}

  /// Every `capacity` row (`capainst − load ≥ 0`) of this demand, keyed
  /// (scenario, stage) → block.  Empty when the demand has no capacity
  /// column.  See `GeneratorLP::all_capacity_rows`.
  [[nodiscard]] constexpr const auto& all_capacity_rows() const noexcept
  {
    return capacity_rows;
  }

  /// True when a Converter or Pump writes rows on this demand's load
  /// column (cached on first use): a battery-charge or pump load, not a
  /// consumer.  Such loads never use Option C and never get the
  /// `demand_loss_estimate` factor.
  [[nodiscard]] bool is_coupled_load(const SystemContext& sc);

  /// Load [MW] this demand withdraws as LP terms, its loss factor
  /// excluded: `served_load_terms` plus the `emin_mode = "lman"` extra load.
  [[nodiscard]] ServedLoadTerms withdrawn_load_terms(const ScenarioLP& scenario,
                                                     const StageLP& stage,
                                                     BlockUid buid) const;

private:
  // The bus reference, built once: `ObjectSingleId<BusLP> {demand().bus}`
  // per call copied the `SingleId` (a `Name` string for name-referenced
  // buses) on every `sc.element<BusLP>(bus_sid())` of the build.
  // (`object()`, not `demand()`: a deduced-return member cannot be used
  // in a default member initializer of its own class.)
  ObjectSingleId<BusLP> m_bus_sid_ {object().bus};

  /// Window of the served-load `emin` rows: `none` under
  /// `emin_mode = "lman"`, else `Demand.emin_period` (unset = `stage`).
  /// Fails the build on an unknown `emin_mode` / `emin_period`, or an
  /// `emin_period` under `lman`.
  enum class EminPeriod : std::uint8_t
  {
    none,
    stage,
    day,
  };
  [[nodiscard]] EminPeriod emin_period_mode(const SystemContext& sc,
                                            const ScenarioLP& scenario,
                                            const StageLP& stage) const;

  /// Served-load columns of one block for the `emin_period` rows.
  struct PeriodTerms
  {
    std::vector<ColIndex> cols;
    double offset {0.0};  ///< Option C: served = Σ col + lmax
  };
  void add_emin_period_rows(const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp,
                            EminPeriod mode,
                            double energy,
                            std::optional<double> shortfall_cost,
                            std::span<const PeriodTerms> terms);
  std::optional<bool> m_coupled_load_ {};

  OptTBRealSched lmax;
  OptTBRealSched lmin;
  OptTBRealSched lossfactor;
  /// Network loss factor of the cascade level (`demand_loss_estimate`),
  /// set by `add_to_lp`; null without one and for a coupled load.
  std::shared_ptr<const DemandLossEstimate> m_loss_estimate_ {};
  OptTBRealSched fcost;
  OptTBRealSched qload;  ///< reactive load at full lmax [MVAr]
  /// `Demand.sink_price`: set → optional sink, no failure variable.
  OptTBRealSched sink_price;

  OptTRealSched emin;
  OptTRealSched ecost;
  OptTRealSched customers;  ///< `Demand.customers` (reliability indices)

  /// Own stepwise failure curve (`Demand.fail_segments`): resolved
  /// widths (fractions of lmax) + firm remainder, and the per-segment
  /// per-stage cost schedules.  Empty when the demand has no own curve.
  FailSegmentWidths own_seg_widths_ {};
  std::vector<OptTRealSched> seg_costs_ {};

  /// Tranche columns per (scenario, stage, block) when K ≥ 2 (index 0
  /// is the `load_cols` column).  Empty for unsegmented demands.
  STBIndexHolder<std::vector<ColIndex>> seg_cols_;
  /// Tranche upper bounds `u_k` [MW] per (scenario, stage, block),
  /// parallel to `seg_cols_`; used to reconstruct per-segment failure
  /// `fail_k = u_k − served_k` (Option A).
  STBIndexHolder<std::vector<double>> seg_caps_;

  STBIndexHolder<ColIndex> load_cols;
  STBIndexHolder<RowIndex> capacity_rows;

  /// Explicit unserved load and load asked for, profiled blocks only.
  STBIndexHolder<ColIndex> fail_cols_;
  STBIndexHolder<double> profiled_load_values_;

  /// Stage-level emin-balance constraint row index (one per
  /// (scenario, stage) when emin is active).  Post-collapse this
  /// is `sum_b bdur*mcol ≤ stage_emin` (soft, ecost set) or
  /// `sum_b bdur*mcol = stage_emin` (hard, no ecost) — direct on
  /// the surviving `mcol` (`lman`) per-block columns; the
  /// pre-collapse stage-aggregator `emin_col` is gone.  Kept for
  /// potential dual-value diagnostics.
  STIndexHolder<RowIndex> emin_rows;

  STBIndexHolder<ColIndex> lman_cols;

  /// `emin_period` rows / shortfall columns, keyed by the period's
  /// first block.
  STBIndexHolder<RowIndex> emin_period_rows_;
  STBIndexHolder<ColIndex> eshort_cols_;

  /// Cached `block_lmax` post-capacity-clamp values populated during
  /// `add_to_lp` and consumed by `fail_sol_at` / `add_to_output` to
  /// reconstruct `Demand/fail_sol.csv` after the P0 demand-failure
  /// substitution removed the `fail` LP column.  One entry per
  /// (scenario, stage, block) that participates in the load path.
  STBIndexHolder<double> block_lmax_values_;
  /// Blocks with lmax = 0 and no load column (`lp_reduction`).
  ZeroCells zero_cells_;

  /// Cached AMPL offset values for Option C blocks.  Only populated
  /// for (scenario, stage, block) cells where the column represents
  /// `neg_fail = load − lmax` (i.e. `fail_substituted == true` in
  /// `add_to_lp`).  Used by `add_to_output` to distinguish Option C
  /// reconstruction (`load = col_primal + offset`,
  /// `fail = −col_primal`) from the forced/non-substituted path where
  /// the column already represents `load` directly.
  STBIndexHolder<double> block_offset_values_;

  /// Served-load floor `max(lmin, firm × lmax, forced ? lmax : 0)` per
  /// (scenario, stage, block) of the load path (see `served_floor_at`).
  STBIndexHolder<double> block_floor_values_;

  /// True once any (scenario, stage, block) cell carries a strictly
  /// positive failure cost (effective `fcost` after the global
  /// `demand_fail_cost` fallback).  Set in `add_to_lp`.
  bool fail_penalized_ {false};

  /// True once a cell of a curtailable load has no positive failure cost
  /// and the demand is not the input of a Converter or a Pump.  Set in
  /// `add_to_lp`; see `reports_fail`.
  bool unpriced_load_ {false};

  /// Tranches (>= 2) of the failure curve in the stages with blocks that
  /// `lp_reduction` left without a column; 0 without them.
  std::size_t zero_tranches_ {0};
};

using DemandLPId = ObjectId<DemandLP>;
using DemandLPSId = ObjectSingleId<DemandLP>;

// Pin the data-struct constant value so an accidental rename of the
// `Demand::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"Demand"`).
static_assert(DemandLP::Element::class_name == LPClassName {"Demand"},
              "Demand::class_name must remain \"Demand\"");

}  // namespace gtopt
