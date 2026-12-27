/**
 * @file      reserve_provision_lp.hpp
 * @brief     LP formulation for reserve provisions
 * @date      Mon Apr 21 22:23:43 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the ReserveProvisionLP class, which builds LP variables
 * and constraints for generator reserve provision commitments.
 */

#pragma once

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <optional>
#include <span>

#include <gtopt/capacitor_lp.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/reserve_provision.hpp>
#include <gtopt/reserve_zone_lp.hpp>
#include <gtopt/schedule.hpp>

namespace gtopt
{

class ReserveProvisionLP : public ObjectLP<ReserveProvision>
{
public:
  static constexpr std::string_view UprovisionName {"uprovision"};
  static constexpr std::string_view DprovisionName {"dprovision"};
  static constexpr std::string_view UcapacityName {"ucapacity"};
  static constexpr std::string_view DcapacityName {"dcapacity"};
  /// Symmetry row `r_up − r_dn = 0` (`symmetric: true`).
  static constexpr std::string_view SymmetryName {"symmetry"};
  /// Up reserve of a profiled generator (wind, solar, run-of-river) is
  /// held from the resource it does not use: `r_up − s ≤ 0`, `s` the
  /// spillover of its GeneratorProfile (`s = p·C − g`).
  static constexpr std::string_view UprofileName {"uprofile"};
  /// Rows written by CommitmentLP into this provision's LP (u-gated
  /// reserve limits): offline (cold) up reserve cap and the reserve
  /// headroom under min-up / min-down time.
  static constexpr std::string_view OfflineUpProvisionName {
      "offline_up_provision"};
  static constexpr std::string_view MinUpProvisionName {"min_up_provision"};
  static constexpr std::string_view MinDnProvisionName {"min_dn_provision"};
  static constexpr std::string_view CommitUpProvisionName {
      "commit_up_provision"};
  /// Output range (`output_min` / `output_max`): the selector z of the
  /// range (1 = the unit may give the reserve) and its rows, all in
  /// `reserve_output_range.cpp`.
  static constexpr std::string_view InRangeName {"in_range"};
  /// `z - u <= 0`
  static constexpr std::string_view RangeStatusName {"range_status"};
  /// `p + sum r_up <= Pmax*u - (Pmax - output_max)*z`
  static constexpr std::string_view RangeUpperName {"range_upper"};
  /// `p - sum r_dn >= Pmin*u + (output_min - Pmin)*z`
  static constexpr std::string_view RangeLowerName {"range_lower"};
  /// `r_up <= R*z`, `r_dn <= R*z`
  static constexpr std::string_view RangeUpProvisionName {"range_up_provision"};
  static constexpr std::string_view RangeDnProvisionName {"range_dn_provision"};
  /// PAMPL-visible aliases for the up/down provision columns.
  /// Exposed under canonical short names so user constraints can write
  /// `reserve_provision("P").up` instead of the verbose `uprovision`.
  static constexpr std::string_view UpName {"up"};
  static constexpr std::string_view DnName {"dn"};
  /// SSCC known variable-cost output streams [$/h] (`<dir>_<term>_cost`).
  static constexpr std::string_view UpPartloadCostName {"up_partload_cost"};
  static constexpr std::string_view DnPartloadCostName {"dn_partload_cost"};
  static constexpr std::string_view UpActivationCostName {"up_activation_cost"};
  static constexpr std::string_view DnActivationCostName {"dn_activation_cost"};
  static constexpr std::string_view UpDegradationCostName {
      "up_degradation_cost"};
  static constexpr std::string_view DnDegradationCostName {
      "dn_degradation_cost"};

  using Base = ObjectLP<ReserveProvision>;

  explicit ReserveProvisionLP(const ReserveProvision& preserve_provision,
                              const InputContext& ic);

  [[nodiscard]] constexpr auto&& reserve_provision(this auto&& self) noexcept
  {
    // Forward the object() call with same value category as self
    return self.object();
  }

  [[nodiscard]] constexpr auto generator_sid() const noexcept
  {
    return GeneratorLPSId {reserve_provision().generator_id()};
  }

  [[nodiscard]] constexpr auto demand_sid() const noexcept
  {
    return DemandLPSId {
        reserve_provision().demand.value_or(SingleId {unknown_uid})};
  }

  /// True for an active-power demand reserve provision
  /// (`ReserveProvision.demand`).
  [[nodiscard]] bool has_demand() const noexcept { return has_demand_; }

  /// Resolved demand index when `has_demand()` is true.
  [[nodiscard]] std::optional<ElementIndex<DemandLP>> demand_index()
      const noexcept
  {
    return demand_index_;
  }

  [[nodiscard]] bool add_to_lp(const SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);
  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// Look up the up-provision column for (scenario, stage, block).
  /// Returns std::nullopt when the column has not been created yet
  /// (e.g. reserve is inactive or not configured for this period).
  [[nodiscard]] std::optional<ColIndex> lookup_up_provision_col(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    const auto mit = up.provision_cols.find({scenario.uid(), stage.uid()});
    if (mit == up.provision_cols.end()) {
      return std::nullopt;
    }
    const auto it = mit->second.find(buid);
    if (it == mit->second.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  /// Look up the down-provision column for (scenario, stage, block).
  /// Returns std::nullopt when the column has not been created yet.
  [[nodiscard]] std::optional<ColIndex> lookup_dn_provision_col(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    const auto mit = dp.provision_cols.find({scenario.uid(), stage.uid()});
    if (mit == dp.provision_cols.end()) {
      return std::nullopt;
    }
    const auto it = mit->second.find(buid);
    if (it == mit->second.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  /// True when the direction was built at (scenario, stage): it has a
  /// provision factor and, if it names zones, one of them has requirement
  /// rows there.  A block without a column then provides 0 (no generation
  /// column, or a maximum or factor of 0).
  [[nodiscard]] bool built_at(bool upward,
                              const ScenarioLP& scenario,
                              const StageLP& stage) const noexcept
  {
    return (upward ? up : dp)
        .provision_cols.contains({scenario.uid(), stage.uid()});
  }

  /// Look up the up-provision row for (scenario, stage, block).
  [[nodiscard]] std::optional<RowIndex> lookup_up_provision_row(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    const auto mit = up.provision_rows.find({scenario.uid(), stage.uid()});
    if (mit == up.provision_rows.end()) {
      return std::nullopt;
    }
    const auto it = mit->second.find(buid);
    if (it == mit->second.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  /// Look up the up-reserve availability row `r_up − s ≤ 0` (`s` the
  /// spillover of the generator's profile) for (scenario, stage, block).
  [[nodiscard]] std::optional<RowIndex> lookup_up_profile_row(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    const auto mit = up_profile_rows_.find({scenario.uid(), stage.uid()});
    if (mit == up_profile_rows_.end()) {
      return std::nullopt;
    }
    const auto it = mit->second.find(buid);
    if (it == mit->second.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  /// True when this provision offers UP reserve from generator @p gen
  /// (a generator provision, not a demand / capacitor one, with the up
  /// direction wired).  Read by GeneratorProfileLP, which then keeps the
  /// profile's spillover column so the up reserve can be bounded by the
  /// unused resource (`UprofileName`).
  [[nodiscard]] bool offers_up_from(
      const ElementIndex<GeneratorLP>& gen) const noexcept
  {
    return has_generator_ && !has_demand_ && up.provision_factor.has_value()
        && generator_index == gen;
  }

  /// Expected up-reserve deployment priced at the generator SRMC: the
  /// up `activation_factor` γ at (stage, block) when `ur_activation_cost`
  /// is unset there, else 0 (also 0 for demand / capacitor provisions).
  /// A carrier-fuelled unit (diesel / fuel-oil / firewood link, LNG
  /// terminal, gas turbine) has no fuel in its SRMC — its fuel is priced
  /// in the carrier network — so its fuel link burns γ·heat_rate·r_up
  /// from the fuel node instead (`reserve_activation_burn_legs`, #1214).
  [[nodiscard]] double up_srmc_activation_factor(StageUid suid,
                                                 BlockUid buid) const;

  /// Look up the down-provision row for (scenario, stage, block).
  [[nodiscard]] std::optional<RowIndex> lookup_dn_provision_row(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    const auto mit = dp.provision_rows.find({scenario.uid(), stage.uid()});
    if (mit == dp.provision_rows.end()) {
      return std::nullopt;
    }
    const auto it = mit->second.find(buid);
    if (it == mit->second.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  struct Provision
  {
    Provision(const InputContext& ic,
              std::string_view cname,
              const Id& id,
              auto&& rmax,
              auto&& rmin,
              auto&& rcost,
              auto&& rcapf,
              auto&& rprof);

    OptTBRealSched max;
    OptTBRealSched min;  ///< PLEXOS Min Provision floor — when set,
                         ///< clamps the provision col's lower bound to
                         ///< the per-block value (always-on floor;
                         ///< gen-status conditional behaviour is a
                         ///< future refinement).
    OptTBRealSched cost;
    OptTBRealSched capacity_factor;
    OptTBRealSched provision_factor;
    std::vector<double> zone_factors;  ///< per-zone effectiveness factors
    /// SSCC known variable-cost adders (unset = off); see
    /// `ReserveProvision::ur_partload_cost` & co.
    OptTBRealSched partload_cost;
    OptTBRealSched activation_factor;
    OptTBRealSched activation_cost;
    OptTBRealSched degradation_cost;
    /// Unset `activation_cost` with γ set reads the generator SRMC (up
    /// reserve) instead of 0 (down reserve).
    bool activation_cost_is_srmc {false};
    /// `ReserveProvision::allow_negative_cost`: a negative `cost` is
    /// accepted (needs a finite explicit `max`).
    bool allow_negative_cost {false};
    /// Per-block objective adders [$/MW·h] actually applied, by term —
    /// written ×r as `<dir>_<term>_cost` (only when the term is set).
    STBIndexHolder<double> partload_coefs;
    STBIndexHolder<double> activation_coefs;
    STBIndexHolder<double> degradation_coefs;
    STBIndexHolder<ColIndex> provision_cols;
    /// Blocks with a provision of 0 and no column (`lp_reduction`).
    ZeroCells zero_cells;
    STBIndexHolder<RowIndex> provision_rows;
    STBIndexHolder<RowIndex> capacity_rows;
    /// `r - rmin*u >= 0`, kept only with an output range (mutable: see
    /// `note_min_provision_row`).
    mutable STBIndexHolder<RowIndex> min_provision_rows;
  };

  /// True when `output_min` or `output_max` is given.
  [[nodiscard]] bool has_output_range() const noexcept
  {
    return output_min_.has_value() || output_max_.has_value();
  }
  /// Selector z of the output range at (scenario, stage, block); nullopt
  /// when no range limits the unit there.
  [[nodiscard]] std::optional<ColIndex> lookup_in_range_col(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    return lookup_inner(in_range_cols_, scenario, stage, buid);
  }
  /// Keep the row `r - rmin*u >= 0` written by
  /// `gate_reserve_provisions_by_status`: with an output range the floor
  /// follows z instead of u.  Const as every cross-element access is.
  void note_min_provision_row(bool upward,
                              const ScenarioLP& scenario,
                              const StageLP& stage,
                              BlockUid buid,
                              RowIndex row) const
  {
    if (has_output_range()) {
      (upward ? up : dp)
          .min_provision_rows[{scenario.uid(), stage.uid()}][buid] = row;
    }
  }
  /// Add the output ranges of every provision to one (scenario, stage).
  /// Runs once after all the elements, when the commitment status columns
  /// and the status-gated reserve rows exist.
  static void add_output_ranges(std::span<ReserveProvisionLP> provisions,
                                SystemContext& sc,
                                const ScenarioLP& scenario,
                                const StageLP& stage,
                                LinearProblem& lp);

  /// Shared-headroom provision (minuta (A.23)–(A.24)).
  [[nodiscard]] bool shared_headroom() const noexcept
  {
    return shared_headroom_;
  }
  /// Offline (cold) up reserve, gated `r_up ≤ urmax·(1 − u)`.
  [[nodiscard]] bool offline() const noexcept { return offline_; }
  /// Symmetric provision `r_up = r_dn` (minuta (A.13)).
  [[nodiscard]] bool symmetric() const noexcept { return symmetric_; }

  /// Native BESS per-side caps of one block [MW] (nullopt = uncapped).
  struct ResponseCaps
  {
    std::optional<double> discharge;
    std::optional<double> charge;
  };
  /// Per-side response caps (`urmax_response` / `urmax_charge_response`
  /// or the down analogues) for (stage, block).
  [[nodiscard]] ResponseCaps response_caps(bool upward,
                                           StageUid suid,
                                           BlockUid buid) const
  {
    const auto& [dis, chg] = upward ? up_response_caps_ : dn_response_caps_;
    return {
        .discharge = dis.optval(suid, buid),
        .charge = chg.optval(suid, buid),
    };
  }
  /// Provision-level deployment energy [MWh/MW/h] (nullopt = use the
  /// battery default).
  [[nodiscard]] std::optional<double> energy_usage(bool upward,
                                                   StageUid suid,
                                                   BlockUid buid) const
  {
    return (upward ? up_energy_usage_ : dn_energy_usage_).optval(suid, buid);
  }
  [[nodiscard]] bool has_energy_usage() const noexcept
  {
    return up_energy_usage_.has_value() || dn_energy_usage_.has_value();
  }
  /// True when any per-side cap schedule is set for the direction.
  [[nodiscard]] bool has_response_caps(bool upward) const noexcept
  {
    const auto& [dis, chg] = upward ? up_response_caps_ : dn_response_caps_;
    return dis.has_value() || chg.has_value();
  }

  /// @name Reactive / fault-level provision (zones with a
  /// `reactive_req` / `reactive_absorb_req` / `fault_level_req`)
  /// @{
  static constexpr std::string_view QprovisionName {"qprovision"};
  static constexpr std::string_view QaprovisionName {"qaprovision"};
  static constexpr std::string_view FlprovisionName {"flprovision"};
  static constexpr std::array<std::string_view, num_ac_quantities>
      AcProvisionNames {
          QprovisionName,
          QaprovisionName,
          FlprovisionName,
      };
  /// `q − κ·capainst ≤ 0` (expandable generator / capacitor)
  static constexpr std::string_view AcCapacityName {"accapacity"};
  /// `p − (pmin/S)·q ≥ 0` (uncommitted unit with pmin > 0)
  static constexpr std::string_view AcOnlineName {"aconline"};
  /// `q − S·u ≤ 0` (committed unit; added by CommitmentLP)
  static constexpr std::string_view AcCommitName {"accommit"};

  /// False for a capacitor provision.
  [[nodiscard]] constexpr bool has_generator() const noexcept
  {
    return has_generator_;
  }
  [[nodiscard]] const auto& capacitor_index() const noexcept
  {
    return capacitor_index_;
  }
  [[nodiscard]] const auto& reserve_zone_indexes_of() const noexcept
  {
    return reserve_zone_indexes;
  }
  /// Provision column of quantity `q` at (scenario, stage, block).
  [[nodiscard]] std::optional<ColIndex> lookup_ac_col(
      AcQuantity q,
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    return lookup_inner(
        ac_[static_cast<std::size_t>(q)].cols, scenario, stage, buid);
  }
  /// Same, by uids (calibration).
  [[nodiscard]] std::optional<ColIndex> lookup_ac_col(AcQuantity q,
                                                      ScenarioUid su,
                                                      StageUid tu,
                                                      BlockUid bu) const
  {
    const auto& h = ac_[static_cast<std::size_t>(q)].cols;
    const auto it = h.find({su, tu});
    if (it == h.end() || !it->second.contains(bu)) {
      return std::nullopt;
    }
    return it->second.at(bu);
  }
  /// Capability [MVAr / MVA] of the quantity-`q` column at the solution
  /// `sol` when no investment or commitment column limits it: its column
  /// bound S, times min(1, p/pmin) under an online-share row.  nullopt
  /// otherwise (capacity or commitment row).
  [[nodiscard]] std::optional<double> ac_fixed_capability(
      AcQuantity q,
      ScenarioUid su,
      StageUid tu,
      BlockUid bu,
      std::span<const double> sol) const
  {
    const auto& h = ac_[static_cast<std::size_t>(q)].fixed;
    const auto it = h.find({su, tu});
    if (it == h.end() || !it->second.contains(bu)) {
      return std::nullopt;
    }
    const auto& f = it->second.at(bu);
    if (!f.pcol) {
      return f.smax;
    }
    const auto pi = static_cast<std::size_t>(f.pcol->value_of());
    if (pi >= sol.size()) {
      return std::nullopt;
    }
    return f.smax * std::clamp(sol[pi] / f.pmin, 0.0, 1.0);
  }
  /// True when the user gave the effectiveness factor of quantity `q`
  /// (`reactive_factor` / `fault_level_factor`): calibration keeps it.
  [[nodiscard]] bool ac_factor_given(AcQuantity q) const noexcept
  {
    return ac_[static_cast<std::size_t>(q)].factor.has_value();
  }
  /// Source admittance multiplier of the fault-level provision per MVA
  /// online: 1/xdpp (generator) or the grid-forming factor (battery).
  [[nodiscard]] double fault_source_factor() const noexcept
  {
    return fault_source_factor_;
  }
  /// Fault-level capability S [MVA] of the provision used by the
  /// calibration Z-bus (0 when the provision has no fault column).
  [[nodiscard]] double fault_level_rating(StageUid tu, BlockUid bu) const
  {
    const auto it = fl_rating_.find(tu);
    if (it == fl_rating_.end() || !it->second.contains(bu)) {
      return 0.0;
    }
    return it->second.at(bu);
  }

  [[nodiscard]] bool add_ac_to_lp(const SystemContext& sc,
                                  const ScenarioLP& scenario,
                                  const StageLP& stage,
                                  LinearProblem& lp);
  /// Gate the reactive / fault-level columns by the commitment status:
  /// `q − cap·u ≤ 0` (called from gate_reserve_provisions_by_status).
  void gate_ac_by_status(const ScenarioLP& scenario,
                         const StageLP& stage,
                         BlockUid buid,
                         ColIndex ucol,
                         LinearProblem& lp) const;
  /// @}

private:
  /// One unit in one block, as `add_output_range_block` sees it.
  struct RangeUnit
  {
    ColIndex gcol;  ///< output p
    std::optional<ColIndex> ucol {};  ///< status u of the block
    double pmin {0.0};  ///< least output of a running unit [MW]
    double pmax {0.0};  ///< largest output [MW]
    /// `p = 0` with `u = 0` holds block by block (energy-block commitment):
    /// the limits of p are multiplied by u.
    bool gated {false};
    bool integer {true};  ///< z is binary (else in [0, 1])
    bool fast_start {false};  ///< z is free in the fast-start pricing LP
  };
  /// Range rows of @p members (one unit, one block, one range [lo, hi]).
  static void add_output_range_block(
      std::span<ReserveProvisionLP* const> members,
      const RangeUnit& unit,
      std::pair<double, double> range,
      SystemContext& sc,
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid,
      LinearProblem& lp);

  OptTBRealSched output_min_;
  OptTBRealSched output_max_;
  STBIndexHolder<ColIndex> in_range_cols_;
  STBIndexHolder<RowIndex> range_upper_rows_;
  STBIndexHolder<RowIndex> range_lower_rows_;

  void init_ac(const InputContext& ic);
  void add_ac_output(OutputContext& out) const;

  struct AcProvision
  {
    OptTBRealSched max;
    OptTBRealSched factor;
    OptTBRealSched cost;
    STBIndexHolder<ColIndex> cols;
    /// see ac_fixed_capability
    struct Fixed
    {
      double smax {0.0};
      std::optional<ColIndex> pcol {};  ///< online-share generation column
      double pmin {1.0};
    };
    STBIndexHolder<Fixed> fixed;
  };
  std::array<AcProvision, num_ac_quantities> ac_ {};
  STBIndexHolder<RowIndex> ac_rows_;
  /// per (stage, block): S used by the fault-level column
  std::map<StageUid, std::map<BlockUid, double>> fl_rating_;
  [[nodiscard]] bool add_demand_active_to_lp(const SystemContext& sc,
                                             const ScenarioLP& scenario,
                                             const StageLP& stage,
                                             LinearProblem& lp);

  std::optional<ElementIndex<CapacitorLP>> capacitor_index_;
  std::optional<ElementIndex<DemandLP>> demand_index_;
  bool has_generator_ {true};
  bool has_demand_ {false};
  bool battery_source_ {false};
  double fault_source_factor_ {5.0};

  Provision up;
  Provision dp;
  ElementIndex<GeneratorLP> generator_index;
  std::vector<ElementIndex<ReserveZoneLP>> reserve_zone_indexes;
  bool shared_headroom_ {false};
  bool offline_ {false};
  bool symmetric_ {false};
  STBIndexHolder<RowIndex> symmetry_rows_;
  /// `r_up − s ≤ 0` rows (`UprofileName`) per (scenario, stage, block).
  STBIndexHolder<RowIndex> up_profile_rows_;
  /// {discharge side, charge side} cap schedules per direction.
  std::pair<OptTBRealSched, OptTBRealSched> up_response_caps_;
  std::pair<OptTBRealSched, OptTBRealSched> dn_response_caps_;
  OptTBRealSched up_energy_usage_;
  OptTBRealSched dn_energy_usage_;
};

// Pin the data-struct constant value so an accidental rename of the
// `ReserveProvision::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"ReserveProvision"`).
static_assert(ReserveProvisionLP::Element::class_name
                  == LPClassName {"ReserveProvision"},
              "ReserveProvision::class_name must remain \"ReserveProvision\"");

/// Gate the online reserve headroom of every ReserveProvision of
/// generator @p gen_index with the unit's commitment status u (per block
/// in @p status_cols).  Called by CommitmentLP (chronological and block
/// formulations alike), which runs after ReserveProvisionLP and so finds
/// the rows built with the generator's plain bounds:
///  - up:      ``g + r_up ≤ Pmax``  →  ``g + r_up − Pmax·u ≤ 0`` (an
///    expandable generator keeps its capacity row and gets a u-gated
///    copy ``commit_up_provision``);
///  - down:    ``g − r_dn ≥ lowb``  →  ``g − r_dn − floor·u ≥ 0`` with
///    ``floor = committed_floor(buid, lowb)`` (the committed minimum);
///  - offline (cold) up reserve: ``r_up ≤ urmax·(1 − u)``;
///  - PLEXOS Min Provision: the ``urmin`` / ``drmin`` column floors
///    become ``r − rmin·u ≥ 0``.
/// A member of a configuration commitment passes its share u_k in
/// @p status_cols and the unit's status y in @p unit_status_cols: the
/// cold up reserve needs the whole unit off (``r_up ≤ urmax·(1 − y)``),
/// not just this fuel.  nullptr = the unit's status is @p status_cols.
void gate_reserve_provisions_by_status(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    ElementIndex<GeneratorLP> gen_index,
    const BIndexHolder<ColIndex>& status_cols,
    const BIndexHolder<ColIndex>& generation_cols,
    std::optional<ColIndex> gen_capacity_col,
    const std::function<double(BlockUid, double)>& committed_floor,
    const BIndexHolder<ColIndex>* unit_status_cols = nullptr);

}  // namespace gtopt
