/**
 * @file      commitment_lp.hpp
 * @brief     LP formulation for unit commitment (three-bin u/v/w model)
 * @date      Tue Apr  8 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defines CommitmentLP which creates binary (or relaxed) status/startup/
 * shutdown variables for a generator and adds the three core UC constraints:
 * - C1 (logic): u[t] − u[t−1] = v[t] − w[t]
 * - C2 (generation limits): Pmin·u ≤ p ≤ Pmax·u
 * - C3 (exclusion): v[t] + w[t] ≤ 1
 *
 * Also u-gates the generator's piecewise heat-rate kink rows.  Emission
 * prices and caps are not handled here: they are wired by
 * EmissionSourceLP / EmissionZoneLP (see emission_source_lp.cpp).
 */

#pragma once

#include <array>
#include <cstddef>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/commitment.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/integer_variable.hpp>
#include <gtopt/schedule.hpp>

namespace gtopt
{

/// `commitment_cross_stage`: one commitment period a stage leaves to the
/// next stage of the same phase (one LP).
struct CommitmentCrossPeriod
{
  ColIndex ucol;
  ColIndex vcol;
  ColIndex wcol;
  double hours {0.0};  ///< real period length [h]
  StageUid stage_uid;  ///< stage of the period (row labels)
  BlockUid buid;  ///< its representative block (row labels)
  /// Hot / warm / cold start columns of the period; set only with
  /// minimum up times by start type.
  std::optional<std::array<ColIndex, 3>> start_type_cols {};
};
/// What a (scenario, stage) of a commitment leaves to the next stage of
/// the phase: written by the stage's `add_to_lp`, read by the next one's.
struct CommitmentCrossTail
{
  /// The commitment built nothing at the stage because its target had
  /// no dispatch column (pmax = 0 over the stage): the unit ends OFF.
  bool off {false};
  /// Trailing periods (this stage and linked earlier ones) whose min
  /// up / down window can still reach the next stage, in time order.
  std::vector<CommitmentCrossPeriod> history;
  std::optional<ColIndex> last_gcol;  ///< dispatch of the last block
  ColIndex last_ucol;  ///< status of the last block
  /// Real hours from the last restart point (the horizon start, or a
  /// stage that started from `initial_status`, e.g. after a phase
  /// boundary) to this stage's end, through linked stages only: prices a
  /// start whose tier look-back window reaches that restart point with
  /// the initial offline time (`initial_hours`).  Unset after a stage the
  /// unit spent OFF (`off`), where the offline time is not known.
  std::optional<double> since_restart {};
  /// Hours of the min up / down carry-over window from before the
  /// horizon (`Commitment.initial_hours`) still to enforce past this
  /// stage's end [h]; 0 once served or cut.
  double carry_left {0.0};
};

class CommitmentLP : public ObjectLP<Commitment>
{
public:
  static constexpr std::string_view StatusName {"status"};
  /// Fixed start / shutdown between consecutive stages declared
  /// `long_transition` off → on / on → off.
  static constexpr std::string_view StartupTransitionName {
      "startup_transition"};
  static constexpr std::string_view ShutdownTransitionName {
      "shutdown_transition"};
  static constexpr std::string_view StartupName {"startup"};
  static constexpr std::string_view ShutdownName {"shutdown"};
  static constexpr std::string_view GenUpperName {"gen_upper"};
  static constexpr std::string_view GenLowerName {"gen_lower"};
  /// Prohibited operating zones (`Commitment.prohibited_zones`): band
  /// selector row Σ_k y_k − u = 0, band envelope rows
  /// p − Σ_k U_k·y_k ≤ 0 / p − Σ_k L_k·y_k ≥ 0, and the reserve headroom
  /// rows inside the selected band (class ReserveProvision, provision uid).
  static constexpr std::string_view ZoneSelectName {"zone_select"};
  static constexpr std::string_view ZoneUpperName {"zone_upper"};
  static constexpr std::string_view ZoneLowerName {"zone_lower"};
  static constexpr std::string_view ZoneUpProvisionName {"zone_up_provision"};
  static constexpr std::string_view ZoneDnProvisionName {"zone_dn_provision"};
  /// Band binary y_k of band k (column label and integer registry name).
  static constexpr std::array<std::string_view, max_prohibited_zones + 1>
      ZoneBandNames {
          "zone_band_0",
          "zone_band_1",
          "zone_band_2",
          "zone_band_3",
          "zone_band_4",
          "zone_band_5",
          "zone_band_6",
          "zone_band_7",
          "zone_band_8",
          "zone_band_9",
          "zone_band_10",
          "zone_band_11",
          "zone_band_12",
          "zone_band_13",
          "zone_band_14",
          "zone_band_15",
      };
  static constexpr std::string_view LogicName {"logic"};
  static constexpr std::string_view ExclusionName {"exclusion"};
  static constexpr std::string_view RampUpName {"ramp_up"};
  static constexpr std::string_view RampDownName {"ramp_down"};
  static constexpr std::string_view ReserveRampUpName {"reserve_ramp_up"};
  static constexpr std::string_view ReserveRampDownName {"reserve_ramp_down"};
  static constexpr std::string_view SegmentName {"segment"};
  static constexpr std::string_view MinUpTimeName {"min_up_time"};
  static constexpr std::string_view MinDownTimeName {"min_down_time"};
  /// Min up / down windows continued across a stage boundary
  /// (`commitment_cross_stage`), labelled by the start period.
  static constexpr std::string_view MinUpCrossName {"min_up_time_cross"};
  static constexpr std::string_view MinDownCrossName {"min_down_time_cross"};
  static constexpr std::string_view HotStartName {"hot_start"};
  static constexpr std::string_view WarmStartName {"warm_start"};
  static constexpr std::string_view ColdStartName {"cold_start"};
  static constexpr std::string_view StartupTypeName {"startup_type"};
  /// Rows that forbid a start type warmer data rule out (minimum up times
  /// by start type only): no cold start after a stop less than
  /// `cold_start_time` hours before, no warm one after a stop less than
  /// `hot_start_time` hours before.
  static constexpr std::string_view StartupTypeGuardName {"startup_type_guard"};
  static constexpr std::string_view MaxStartsName {"max_starts"};
  static constexpr std::string_view MinStartsName {"min_starts"};
  /// power_based: total power at the end of each block [MW]
  static constexpr std::string_view PowerName {"power"};
  /// Usage-accounting output streams (`options.output_usage_metrics`).
  static constexpr std::string_view UsagePminName {"usage_pmin"};
  static constexpr std::string_view UsageAtPminName {"usage_at_pmin"};
  /// Wear cost outputs ($ per start event, $/h per block).
  static constexpr std::string_view StartupWearCostName {"startup_wear_cost"};
  static constexpr std::string_view OperationWearCostName {
      "operation_wear_cost"};
  /// Configuration commitment: aggregate output column Σ_k p_k and its
  /// defining row, the share row Σ_k u_k = y, and the fuel-weighted
  /// member start columns / rows (`startup_cost_mode = "member"`).
  static constexpr std::string_view GenerationName {"generation"};
  static constexpr std::string_view AggregateName {"aggregate"};
  static constexpr std::string_view MemberShareName {"member_share"};
  /// `Commitment.status_sum`: sum_c coefficient_c * u_c - u = 0.
  static constexpr std::string_view StatusSumName {"status_sum"};
  static constexpr std::string_view MemberStartupName {"member_startup"};
  /// McCormick upper rows of the member start: s_k <= u_k, s_k <= v.
  static constexpr std::string_view MemberStartupUName {"member_startup_u"};
  static constexpr std::string_view MemberStartupVName {"member_startup_v"};
  /// "At pmin" tolerance: p ≤ Pmin·u + abs + rel·Pmin [MW].
  static constexpr double usage_at_pmin_abs_tol = 1e-6;
  static constexpr double usage_at_pmin_rel_tol = 1e-3;
  /// Status above which a (relaxed) unit counts as committed.
  static constexpr double usage_on_status = 1e-6;

  using Base = ObjectLP<Commitment>;

  explicit CommitmentLP(const Commitment& commitment, const InputContext& ic);

  [[nodiscard]] constexpr auto&& commitment(this auto&& self) noexcept
  {
    return self.object();
  }

  /// FK of the gated Generator.  Only meaningful when
  /// `targets_generator()`; consumers that pair commitments with
  /// generators must skip the other targets first.
  [[nodiscard]] constexpr auto generator_sid() const noexcept
  {
    return GeneratorLPSId {commitment().generator};
  }

  /// True when this commitment gates a single Generator (false: a
  /// Demand, e.g. a battery charge mode, a configuration commitment or a
  /// machine commitment).
  /// The member status elements of a configuration
  /// (`expand_commitment_members`) do gate their generator.
  [[nodiscard]] constexpr bool targets_generator() const noexcept
  {
    return !targets_demand_ && !is_configuration_ && !is_machine_;
  }

  /// True for a machine commitment (`status_sum` without a target): it
  /// has a status, starts and shutdowns but gates no output.
  [[nodiscard]] constexpr bool is_machine() const noexcept
  {
    return is_machine_;
  }

  /// True when the commitment gates a Demand (a battery charge mode).
  [[nodiscard]] constexpr bool targets_demand() const noexcept
  {
    return targets_demand_;
  }

  /// Row `sum_c coefficient_c * u_c - u = 0` (`Commitment.status_sum`) of
  /// block @p buid; a run of blocks with the same status columns has one
  /// row, at its first block.
  [[nodiscard]] std::optional<RowIndex> lookup_status_sum_row(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    return lookup_inner(status_sum_rows_, scenario, stage, buid);
  }

  /// True for a configuration commitment (`Commitment.members`): its
  /// status y gates the configuration output Σ_k p_k (one aggregate
  /// column per block) and couples the member shares Σ_k u_k = y.
  [[nodiscard]] constexpr bool is_configuration() const noexcept
  {
    return is_configuration_;
  }

  /// True for a member status element of a configuration commitment:
  /// only its continuous share u_k and committed band are built.
  [[nodiscard]] bool is_member() const noexcept
  {
    return commitment().configuration.has_value();
  }

  /// Configuration aggregate output column Σ_k p_k of (scenario, stage,
  /// block) — configuration commitments only.
  [[nodiscard]] std::optional<ColIndex> lookup_aggregate_col(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    return lookup_inner(aggregate_cols_, scenario, stage, buid);
  }

  /// Member start cost at (stage, block) (member elements; the member's
  /// `CommitmentMember.startup_cost`, carried as its `startup_cost`).
  [[nodiscard]] std::optional<double> member_startup_cost_at(
      StageUid stage_uid, BlockUid block_uid) const
  {
    return startup_cost_.optval(stage_uid, block_uid);
  }

  /// Index of the gated Demand (only with `!targets_generator()`).
  [[nodiscard]] constexpr auto demand_index() const noexcept
  {
    return demand_index_;
  }

  /// Tolerant lookup of the per-block status (u) columns for a given
  /// (scenario, stage).  Returns nullptr when the commitment is
  /// inactive for that cell or has no status columns yet (e.g.,
  /// add_to_lp not yet called on this scenario/stage).  Used by
  /// ``ReserveProvisionLP::add_to_lp`` to inject the
  /// ``provision_col - urmin × u_commit ≥ 0`` linkage row that
  /// gates PLEXOS-style ``Min Provision`` by the commit binary.
  [[nodiscard]] const BIndexHolder<ColIndex>* find_status_cols(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    const auto it = status_cols_.find({scenario.uid(), stage.uid()});
    return it != status_cols_.end() ? &it->second : nullptr;
  }

  /// Status (u) column of block @p buid — every block of a commitment
  /// period maps to the period's column — or nullopt when the element
  /// built none there.
  [[nodiscard]] std::optional<ColIndex> lookup_status_col(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    return lookup_inner(block_status_cols_, scenario, stage, buid);
  }

  /// Prohibited-zone band envelope rows of block @p buid
  /// (`p − Σ U_k·y_k ≤ 0` / `p − Σ L_k·y_k ≥ 0`), or nullopt when no
  /// zone was emitted there (no zones, `use_prohibited_zones = false`,
  /// relaxed / non-chronological / SDDP stage, or zones outside the
  /// operating range).
  [[nodiscard]] std::optional<RowIndex> lookup_zone_upper_row(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    return lookup_inner(zone_upper_rows_, scenario, stage, buid);
  }
  [[nodiscard]] std::optional<RowIndex> lookup_zone_lower_row(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    return lookup_inner(zone_lower_rows_, scenario, stage, buid);
  }

  /// No-load fuel burn leg ``(u_col, noload_fuel)`` [fuel-unit / h per
  /// unit of status] for block @p buid, or ``std::nullopt`` when
  /// ``noload_fuel`` is unset / zero or the status column does not exist.
  [[nodiscard]] std::optional<std::pair<ColIndex, double>> noload_fuel_leg(
      const ScenarioLP& scenario, const StageLP& stage, BlockUid buid) const
  {
    const auto burn = commitment().noload_fuel.value_or(0.0);
    // Both formulations burn no-load fuel while committed (u per block on
    // a non-chronological stage, per period on a chronological one).
    if (burn == 0.0) {
      return std::nullopt;
    }
    const auto* ucols = find_status_cols(scenario, stage);
    if (ucols == nullptr) {
      return std::nullopt;
    }
    const auto it = ucols->find(buid);
    if (it == ucols->end()) {
      return std::nullopt;
    }
    return std::pair {it->second, burn};
  }

  /// Per-block startup (v) columns for a (scenario, stage); nullptr when the
  /// commitment is inactive there.  Used by the MIP-start `CommitmentLogicRule`
  /// to derive v from the repaired status (u) transitions so the C1 logic rows
  /// (`u[p] - u[p-1] - v[p] + w[p] = 0`) hold for the injected integer start.
  /// power_based: P̂ (total power at the end of each block), or null.
  [[nodiscard]] const BIndexHolder<ColIndex>* find_power_cols(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    const auto it = power_cols_.find({scenario.uid(), stage.uid()});
    return it != power_cols_.end() ? &it->second : nullptr;
  }

  [[nodiscard]] const BIndexHolder<ColIndex>* find_startup_cols(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    const auto it = startup_cols_.find({scenario.uid(), stage.uid()});
    return it != startup_cols_.end() ? &it->second : nullptr;
  }

  /// Per-block shutdown (w) columns for a (scenario, stage); nullptr when the
  /// commitment is inactive there.  Companion to `find_startup_cols`.
  [[nodiscard]] const BIndexHolder<ColIndex>* find_shutdown_cols(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    const auto it = shutdown_cols_.find({scenario.uid(), stage.uid()});
    return it != shutdown_cols_.end() ? &it->second : nullptr;
  }

  /// Hot / warm / cold start columns (in this order) of the commitment
  /// period whose first block is @p buid; nullopt when the unit has no
  /// start types there (no tier costs, no minimum up time by type).
  [[nodiscard]] std::optional<std::array<ColIndex, 3>> lookup_start_type_cols(
      const ScenarioLP& scenario, const StageLP& stage, BlockUid buid) const
  {
    const auto st_key = std::tuple {scenario.uid(), stage.uid()};
    std::array<ColIndex, 3> out {};
    std::size_t k = 0;
    for (const auto* cols :
         {&hot_start_cols_, &warm_start_cols_, &cold_start_cols_})
    {
      const auto it = cols->find(st_key);
      if (it == cols->end()) {
        return std::nullopt;
      }
      const auto col = it->second.find(buid);
      if (col == it->second.end()) {
        return std::nullopt;
      }
      out.at(k++) = col->second;
    }
    return out;
  }

  /// Per-node ramp-up (C4) rows for a (scenario, stage), keyed by block
  /// uid; nullptr when the commitment has no ramp rows there.
  [[nodiscard]] const BIndexHolder<RowIndex>* find_ramp_up_rows(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    const auto it = ramp_up_rows_.find({scenario.uid(), stage.uid()});
    return it != ramp_up_rows_.end() ? &it->second : nullptr;
  }

  /// Scheduled ``Commitment.pmin`` [MW] at (stage, block), or nullopt
  /// when unset (the LP then uses ``Generator.pmin``).  See the free
  /// function ``committed_pmin``.
  [[nodiscard]] std::optional<double> committed_pmin(StageUid stage_uid,
                                                     BlockUid block_uid) const
  {
    return pmin_.optval(stage_uid, block_uid);
  }

  /// Online ramp-up / ramp-down limit [MW/h] at (stage, block), or
  /// nullopt when unset (no ramp limit in the LP).
  [[nodiscard]] std::optional<double> ramp_up_at(StageUid stage_uid,
                                                 BlockUid block_uid) const
  {
    return ramp_up_.optval(stage_uid, block_uid);
  }

  [[nodiscard]] std::optional<double> ramp_down_at(StageUid stage_uid,
                                                   BlockUid block_uid) const
  {
    return ramp_down_.optval(stage_uid, block_uid);
  }

  /// Startup envelope [MW] at (stage, block) (`Commitment.startup_ramp`,
  /// the most a unit started from off can produce in its start-up
  /// block), or nullopt when unset.
  [[nodiscard]] std::optional<double> startup_ramp_at(StageUid stage_uid,
                                                      BlockUid block_uid) const
  {
    return startup_ramp_.optval(stage_uid, block_uid);
  }

  [[nodiscard]] bool add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// Times, in this process, a Commitment with chronological-only data
  /// was built on a non-chronological stage (#1200).  Only the first is
  /// logged (INFO); later ones are counted, and the count is logged at
  /// 1000, 10000, ...  LPs rebuilt per cell / iteration used to repeat
  /// the per-instance note millions of times.
  [[nodiscard]] static std::size_t block_note_count() noexcept;

  // ── `transition_integrality = selective` ──────────────────────────
  //
  // The unit's startup / shutdown columns are built continuous; after the
  // whole (scene, phase) LP is assembled, the free function
  // `promote_selective_transitions` reads the finished LP and calls
  // `promote_transitions` for every unit whose v / w need integrality
  // (see transition_integrality.hpp for the rule and its proof).

  /// The continuous v / w columns of this unit awaiting the selective
  /// decision, over every (scenario, stage) of the LP (empty unless the
  /// unit resolved `transition_integrality = selective` on a MIP build).
  [[nodiscard]] std::vector<ColIndex> selective_transition_cols() const;

  /// Declare every pending selective v / w column of this unit binary
  /// (and register it in the integer-variable map, and in the fast-start
  /// set when the unit is fast start).  Idempotent.
  void promote_transitions(SystemContext& sc, LinearProblem& lp);

  /// True when some v / w of this unit are continuous in the built LP
  /// (`continuous`, or `selective` not promoted) on a MIP build: the
  /// output then removes v = w ties before snapping.
  [[nodiscard]] constexpr bool has_continuous_transitions() const noexcept
  {
    return m_continuous_transitions_;
  }

private:
  /// One selective v / w column with what the integer registration needs.
  struct SelectiveTransition
  {
    ColIndex col {};
    IntegerVariable::Key key {};
    IntegerScope scope {IntegerScope::Block};
    BlockUid group {};
    std::vector<BlockUid> blocks {};
    bool fast_start {false};
  };
  std::map<std::tuple<ScenarioUid, StageUid>, std::vector<SelectiveTransition>>
      m_selective_pending_;
  bool m_continuous_transitions_ {false};

  /// `options.output_usage_metrics` streams (see `add_to_output`).
  void add_usage_to_output(OutputContext& out) const;
  /// Gated dispatch column (generation or served load) of a block.
  [[nodiscard]] std::optional<ColIndex> gated_col(const SystemContext& sc,
                                                  const ScenarioLP& scenario,
                                                  const StageLP& stage,
                                                  BlockUid buid) const;
  void add_wear_to_output(OutputContext& out) const;
  /// Endpoints of one block's operation wear terms.
  struct WearBlock
  {
    ColIndex ucol;
    ColIndex gcol;
    double pmin;
    double pmax;
  };
  /// Upper bound of the gated column @p gcol (generation, or served load
  /// for a Demand target) at @p buid: the big-M of the C2 ``gen_upper``
  /// row, the ramp / startup-ramp defaults, the operation wear span and
  /// the power-based rows.  Fails the LP build (``fail_lp``, field
  /// ``pmax``) naming @p target when the bound is the unbounded sentinel
  /// or non-finite, instead of stamping it into a matrix coefficient.
  /// Upper bound of the gated column, or nullopt when it is the
  /// unbounded sentinel (DblMax / solver infinity).
  [[nodiscard]] static std::optional<double> gated_pmax_if_finite(
      const LinearProblem& lp, ColIndex gcol);
  /// True when a field of this commitment uses Pmax (ramps, wear, start
  /// / no-load costs): an unbounded gated column is then an error.
  [[nodiscard]] bool gate_needs_finite_pmax() const noexcept;
  /// Finite Pmax of the gated column, or nullopt when it is unbounded
  /// and nothing uses the gate (vacuous `p <= inf*u`: the gen_upper row
  /// is omitted).  Unbounded but used (@p block_needs_pmax: power-based
  /// rows or a conditional pmin > 0; or gate_needs_finite_pmax()):
  /// fails the build via finite_gated_pmax.
  [[nodiscard]] std::optional<double> gate_pmax_or_vacuous(
      const LinearProblem& lp,
      const ScenarioLP& scenario,
      const StageLP& stage,
      ColIndex gcol,
      BlockUid buid,
      std::string_view target,
      bool block_needs_pmax) const;
  [[nodiscard]] double finite_gated_pmax(const LinearProblem& lp,
                                         const ScenarioLP& scenario,
                                         const StageLP& stage,
                                         ColIndex gcol,
                                         BlockUid buid,
                                         std::string_view target) const;
  /// `startup_wear_cost` at @p rep_buid, validated (>= 0); recorded in
  /// @p coefs when non-zero.
  [[nodiscard]] double resolve_start_wear(const ScenarioLP& scenario,
                                          const StageLP& stage,
                                          BlockUid rep_buid,
                                          BIndexHolder<double>& coefs) const;
  /// Adds `a·u + b·(p − Pmin·u)` of one block to the u / p costs.
  void add_operation_wear(LinearProblem& lp,
                          const ScenarioLP& scenario,
                          const StageLP& stage,
                          const BlockLP& block,
                          const WearBlock& wb,
                          BIndexHolder<double>& wear_a,
                          BIndexHolder<double>& wear_b,
                          BIndexHolder<double>& wear_pmin) const;

  bool targets_demand_ {false};
  bool is_configuration_ {false};
  bool is_machine_ {false};
  /// `Commitment.status_sum`: the commitments of the terms and their
  /// coefficients, resolved at the first add_to_lp.
  std::vector<std::pair<ElementIndex<CommitmentLP>, double>> status_terms_;
  STBIndexHolder<RowIndex> status_sum_rows_;
  /// Rows `sum_c coefficient_c * u_c - u = 0` of one stage.  A block
  /// without a status in @p block_ucol (the unit is out of service) keeps
  /// the terms at 0.
  void add_status_sum_rows(const SystemContext& sc,
                           const ScenarioLP& scenario,
                           const StageLP& stage,
                           LinearProblem& lp,
                           const BIndexHolder<ColIndex>& block_ucol);
  /// Configuration commitment: positions of its member status elements
  /// in the CommitmentLP collection, resolved at the first add_to_lp.
  std::vector<std::size_t> member_pos_;
  bool members_resolved_ {false};
  /// Member status elements of this configuration (resolved once).
  [[nodiscard]] std::span<const std::size_t> member_positions(
      const SystemContext& sc);
  STBIndexHolder<ColIndex> aggregate_cols_;
  STBIndexHolder<RowIndex> aggregate_rows_;
  STBIndexHolder<RowIndex> member_share_rows_;

  /// Configuration commitment: one aggregate column P_b = Σ_k p_{k,b}
  /// per block where some member dispatches (bounds [0, max_k pmax_k]).
  [[nodiscard]] BIndexHolder<ColIndex> add_aggregate_cols(
      SystemContext& sc,
      const ScenarioLP& scenario,
      const StageLP& stage,
      LinearProblem& lp);
  /// Member element: continuous share u_k ∈ [0, 1] per block and the
  /// committed band pmin_k·u_k ≤ p_k ≤ pmax_k·u_k.
  bool add_member_to_lp(SystemContext& sc,
                        const ScenarioLP& scenario,
                        const StageLP& stage,
                        LinearProblem& lp,
                        const BIndexHolder<ColIndex>& generation_cols,
                        std::string_view target_name);
  /// Prohibited operating zones of one block (see
  /// `Commitment::prohibited_zones`): the band selectors and their bounds.
  struct ZoneBlock
  {
    ColIndex ucol;  ///< status u of the block's period
    std::vector<ColIndex> ycols;  ///< band binaries (empty: one band on u)
    std::vector<double> lower;  ///< band lower ends L_k [MW]
    std::vector<double> upper;  ///< band upper ends U_k [MW]
    RowIndex upper_row;  ///< p − Σ U_k·y_k ≤ 0
    RowIndex lower_row;  ///< p − Σ L_k·y_k ≥ 0
  };
  /// Whether this element emits its prohibited zones on @p stage: zones
  /// set, `use_prohibited_zones`, a generator target, and an integer
  /// energy-block commitment of a chronological stage under
  /// `method = monolithic`.  Logs (INFO, once per reason and run) why not.
  [[nodiscard]] bool zones_apply(const SystemContext& sc,
                                 const StageLP& stage,
                                 bool chronological,
                                 bool is_relax,
                                 bool power_based,
                                 bool has_generator) const;
  /// Band selectors and envelope rows of one block (committed range
  /// [@p pmin, @p pmax]); stores the block's bands in @p zones.
  void add_zone_block(SystemContext& sc,
                      const ScenarioLP& scenario,
                      const StageLP& stage,
                      LinearProblem& lp,
                      BlockUid buid,
                      std::pair<ColIndex, ColIndex> gen_and_status,
                      std::pair<double, double> range,
                      std::map<BlockUid, ZoneBlock>& zones);
  /// Reserve headroom inside the selected band (after
  /// `gate_reserve_provisions_by_status`): for every provision row of
  /// this generator, `p + Σ r_up − Σ U_k·y_k ≤ 0` and
  /// `p − Σ r_dn − Σ L_k·y_k ≥ 0`.  Also stores the envelope rows.
  void add_zone_reserve_rows(const SystemContext& sc,
                             const ScenarioLP& scenario,
                             const StageLP& stage,
                             LinearProblem& lp,
                             std::optional<ColIndex> capacity_col,
                             const std::map<BlockUid, ZoneBlock>& zones);
  /// Gate the reserve provisions of every member generator with its
  /// share u_k (see `gate_reserve_provisions_by_status`): an off member
  /// offers no online reserve.  Down-reserve floor: the largest of
  /// Generator.pmin, the member pmin and this configuration's pmin.
  /// Cold up reserve needs the unit off (status y, @p block_ucol).
  void gate_member_reserves(SystemContext& sc,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp,
                            const BIndexHolder<ColIndex>& block_ucol);
  /// Configuration commitment: Σ_k u_{k,b} = y_b per block, and the
  /// fuel-weighted member start s_k ≥ u_k + v − 1 at period starts.
  void add_member_coupling(SystemContext& sc,
                           const ScenarioLP& scenario,
                           const StageLP& stage,
                           LinearProblem& lp,
                           const BIndexHolder<ColIndex>& block_ucol,
                           std::span<const std::size_t> period_starts,
                           std::span<const ColIndex> period_vcol,
                           double cycle_weight,
                           bool chronological);
  ElementIndex<GeneratorLP> generator_index_;  ///< unset for a Demand target
  ElementIndex<DemandLP> demand_index_;  ///< unset for a Generator target
  /// Per-(stage, block) startup / shutdown costs applied to the v / w
  /// columns in the objective.  Back-compat: a scalar or per-stage JSON
  /// value broadcasts to every block, reproducing the legacy per-stage
  /// cost byte-for-byte.  Resolved block-by-block in ``add_to_lp``.
  OptTBRealSched startup_cost_;
  OptTBRealSched shutdown_cost_;
  /// One warning per element for an unusable startup-tier set.
  bool tier_warned_ {false};
  /// One warning per element for a cut min up / down carry-over window.
  bool carry_warned_ {false};

  /// True when the element carries data only the chronological
  /// formulation uses (startup / shutdown costs, ramps, min up / down
  /// times, start tiers or counts, commitment_period).  No-load cost and
  /// fuel apply in both formulations.
  [[nodiscard]] bool has_chronological_data() const noexcept;
  /// Per-(stage, block) forced commitment schedule.  When set at a
  /// given block, the u column's bounds are pinned to that value
  /// (interpreted as 0 = off, 1 = on); blocks where the schedule has
  /// no entry leave u free (or governed by ``must_run``).
  OptTBRealSched fixed_status_;
  /// Per-(stage, block) minimum stable level when committed [MW]
  /// (PLEXOS ``Min Stable Level`` time series).  Resolved block-by-
  /// block; unset blocks fall back to the gen column lower bound.
  OptTBRealSched pmin_;
  /// Wear coefficients by (scenario, stage) → block: start wear [$/start]
  /// at the period's representative block; a [$/h], b [$/MWh] and the
  /// committed floor Pmin [MW] per block (outputs only).
  STBIndexHolder<double> startup_wear_coefs_;
  STBIndexHolder<double> wear_a_;
  STBIndexHolder<double> wear_b_;
  STBIndexHolder<double> wear_pmin_;
  /// Per-(stage, block) ramp limits / startup-shutdown output envelopes,
  /// resolved block-by-block exactly like ``pmin_``.  A scalar JSON input
  /// resolves to the same constant on every block (back-compat with the
  /// legacy scalar ``OptReal`` fields); unset blocks fall back to
  /// ``gen_pmax`` ("no limit") in the ramp rows.
  OptTBRealSched ramp_up_;  ///< Ramp-up limit [MW/hr] while online
  OptTBRealSched ramp_down_;  ///< Ramp-down limit [MW/hr] while online
  OptTBRealSched startup_ramp_;  ///< Max output in startup block [MW]
  OptTBRealSched shutdown_ramp_;  ///< Max output in shutdown block [MW]
  OptTBRealSched startup_wear_cost_;
  OptTBRealSched wear_hour_cost_;
  OptTBRealSched wear_load_cost_;

  STBIndexHolder<ColIndex> status_cols_;
  /// Blocks of a unit without dispatch columns (`lp_reduction`): off.
  ZeroCells zero_status_;
  ZeroCells zero_transitions_;
  STBIndexHolder<ColIndex> block_status_cols_;  ///< every block → its u
  /// Prohibited-zone band envelope rows (see `lookup_zone_upper_row`).
  STBIndexHolder<RowIndex> zone_upper_rows_;
  STBIndexHolder<RowIndex> zone_lower_rows_;
  STBIndexHolder<ColIndex> startup_cols_;
  STBIndexHolder<ColIndex> shutdown_cols_;
  STBIndexHolder<RowIndex> logic_rows_;
  STBIndexHolder<RowIndex> gen_upper_rows_;
  STBIndexHolder<RowIndex> gen_lower_rows_;
  STBIndexHolder<RowIndex> exclusion_rows_;
  STBIndexHolder<RowIndex> ramp_up_rows_;
  STBIndexHolder<RowIndex> ramp_down_rows_;
  /// Reserve + ramp rows of `Commitment.reserve_ramp_minutes`.
  STBIndexHolder<RowIndex> reserve_ramp_up_rows_;
  STBIndexHolder<RowIndex> reserve_ramp_down_rows_;

  // Piecewise-heat-rate cols and linking rows were removed from
  // CommitmentLP on 2026-05-20 — that responsibility lives in
  // GeneratorLP (Generator.pmax_segments + heat_rate_segments +
  // fuel) as a pure-LP convex-slack formulation.
  STBIndexHolder<RowIndex> min_up_time_rows_;
  STBIndexHolder<RowIndex> min_down_time_rows_;

  /// Hot/warm/cold startup type variables and constraints
  STBIndexHolder<ColIndex> hot_start_cols_;
  STBIndexHolder<ColIndex> warm_start_cols_;
  STBIndexHolder<ColIndex> cold_start_cols_;
  STBIndexHolder<RowIndex> startup_type_rows_;
  STBIndexHolder<RowIndex> hot_start_rows_;
  STBIndexHolder<RowIndex> warm_start_rows_;

  /// Per-(stage, block) ``Σ startup ≤ max_starts`` cap rows — one row
  /// per scope window (hour / day / week / horizon).  Indexed by the
  /// window-ending block uid so the dual on each row is recoverable.
  STBIndexHolder<RowIndex> max_starts_rows_;

  /// `commitment_cross_stage`: what each (scenario, stage) leaves to the
  /// next stage of the same phase (one LP).
  std::map<std::tuple<ScenarioUid, StageUid>, CommitmentCrossTail> cross_tails_;
  /// The tail of the previous stage when it is in the same phase (this
  /// LP) and chronological; nullptr otherwise.
  void add_min_up_down_rows(const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp,
                            std::span<const size_t> period_starts,
                            std::span<const double> period_real,
                            const BIndexHolder<ColIndex>& ucols,
                            const BIndexHolder<ColIndex>& vcols,
                            const BIndexHolder<ColIndex>& wcols,
                            bool cyclic,
                            double min_up_hours,
                            double min_down_hours);
  /// One look-back period of a start: its real length and stop column.
  struct StartLookBack
  {
    double hours {0.0};
    std::optional<ColIndex> wcol {};
  };
  /// Minimum up times by start type: the rows that make the type of the
  /// start in period @p rep_buid exact.  @p back holds the periods before
  /// it (nearest first) that end up less than `cold_start_time` hours
  /// before the start, the first @p hot_periods of them less than
  /// `hot_start_time`.
  void add_startup_type_guards(const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp,
                               BlockUid rep_buid,
                               const std::array<ColIndex, 3>& type_cols,
                               std::span<const StartLookBack> back,
                               std::size_t hot_periods);
  /// Minimum up times by start type (C6 by type): for every period p, the
  /// starts of type k in the last `min_up_times()[k]` hours <= u_p.
  /// @p history = the earlier linked stages' periods (may be empty).
  /// Also hands this stage's type columns to its cross-stage tail.
  void add_min_up_by_type_rows(const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp,
                               std::span<const size_t> period_starts,
                               std::span<const double> period_real,
                               const BIndexHolder<ColIndex>& ucols,
                               std::span<const CommitmentCrossPeriod> history,
                               bool cyclic);
  /// Min up / down carry-over window [h] still to enforce from the start
  /// of @p stage (`Commitment::initial_carry_hours` at the horizon start,
  /// the linked predecessor's `carry_left` after it, 0 otherwise).
  [[nodiscard]] double carry_in_hours(const SystemContext& sc,
                                      const StageLP& stage,
                                      const CommitmentCrossTail* prev) const;
  /// `carry_left` of an out-of-service stage: an OFF window elapses, an
  /// ON window is cut (warned).
  [[nodiscard]] double carry_left_out_of_service(
      const SystemContext& sc,
      const StageLP& stage,
      const CommitmentCrossTail* prev);
  /// Warns (once per element) that the carry-over window is cut at
  /// block index @p first of @p blocks with @p hours_left [h] to go.
  void warn_carry_cut(const StageLP& stage,
                      std::span<const BlockLP> blocks,
                      std::size_t first,
                      double hours_left,
                      std::string_view why);
  [[nodiscard]] const CommitmentCrossTail* cross_stage_prev(
      const SystemContext& sc,
      const ScenarioLP& scenario,
      const StageLP& stage) const;

  /// Declared `long_transition` mode of a cyclic unit whose time
  /// constraints @p long_list exceed the typical period (empty when none
  /// apply); warns once per unit and adds the fixed start / shutdown of a
  /// declared off ↔ on change from the previous stage.
  [[nodiscard]] std::string_view setup_long_transition(
      SystemContext& sc,
      const ScenarioLP& scenario,
      const StageLP& stage,
      LinearProblem& lp,
      double cycle_len,
      std::span<const std::pair<std::string_view, double>> long_list);

  /// One warning per unit for dropped long-transition constraints.
  bool m_long_warned_ {false};

  // ── power_based (docs/unit-commitment.md §4.6) ──
  bool power_based_warned_ {false};
  STBIndexHolder<ColIndex> power_cols_;  ///< P̂ at the end of each block
  /// False (warned once) on a point stage or an expandable generator,
  /// which keep the energy-block rows.
  [[nodiscard]] bool power_based_applies(const StageLP& stage,
                                         bool point,
                                         bool expandable);
  /// Ramp rows of one block, as read by `add_reserve_ramp_rows`.
  struct RampBlock
  {
    BlockUid buid {};
    std::optional<RowIndex> up {};  ///< ramp-up row (C4 / PB5)
    std::optional<RowIndex> down {};  ///< ramp-down row (C5 / PB6)
    double step {0.0};  ///< time the ramp row spans [h]
    /// Start-up column when the row holds a start in this block (C4).
    std::optional<ColIndex> start_col {};
  };
  /// `Commitment.reserve_ramp_minutes`: for every ramp row, the same row
  /// over tau plus the online reserve of the generator (paper form:
  /// Morales-España et al. 2016, eqs. 15-16, with the ramp shared).
  void add_reserve_ramp_rows(const SystemContext& sc,
                             const ScenarioLP& scenario,
                             const StageLP& stage,
                             LinearProblem& lp,
                             std::span<const RampBlock> ramp_blocks);
  void add_power_based(SystemContext& sc,
                       const ScenarioLP& scenario,
                       const StageLP& stage,
                       LinearProblem& lp,
                       const BIndexHolder<ColIndex>& generation_cols,
                       std::span<const std::size_t> block_period,
                       std::span<const std::size_t> period_starts,
                       std::span<const double> period_real,
                       const BIndexHolder<ColIndex>& ucols,
                       std::span<const ColIndex> period_vcol,
                       std::span<const ColIndex> period_wcol,
                       bool cyclic,
                       double initial_u,
                       bool horizon_start);
};

// Pin the data-struct constant value so an accidental rename of the
// `Commitment::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"Commitment"`).
static_assert(CommitmentLP::Element::class_name == LPClassName {"Commitment"},
              "Commitment::class_name must remain \"Commitment\"");

/// `transition_integrality = selective`: after the whole (scene, phase)
/// LP @p lp is assembled (every element and user constraint), declare
/// binary the startup / shutdown columns of every unit in @p commitments
/// whose pending continuous v / w enter a row other than the unit's own
/// logic, exclusion, min up / down (incl. cross-stage) and max-starts
/// rows, or carry a negative cost.  Reading the finished LP makes the
/// decision independent of the assembly order.  Returns the number of
/// units promoted.
std::size_t promote_selective_transitions(std::span<CommitmentLP> commitments,
                                          SystemContext& sc,
                                          LinearProblem& lp);

/// Whether a row of class Commitment named @p constraint_name is one of
/// the rows a v = w tie can be lowered out of (logic, exclusion, min up /
/// down incl. cross-stage, max starts): see transition_integrality.hpp.
[[nodiscard]] bool transition_tie_safe_row(std::string_view constraint_name);

/// The Commitment of generator @p gen_index active at @p stage, or
/// nullptr.
[[nodiscard]] const CommitmentLP* find_unit_commitment(
    const SystemContext& sc,
    ElementIndex<GeneratorLP> gen_index,
    const StageLP& stage);

/// Committed minimum stable output of @p gen at (stage, block) [MW]: the
/// floor the unit holds while ON, ``max(Generator.pmin,
/// Commitment.pmin)``, or ``Generator.pmin`` without a commitment
/// (@p cmt null).  Read from the input parameters, never from the
/// generation column's lower bound: with the documented UC pattern
/// ``Generator.pmin = 0`` that bound carries no committed minimum.
/// Unset values read 0.  Same value on chronological and block stages.
[[nodiscard]] double committed_pmin(const CommitmentLP* cmt,
                                    const GeneratorLP& gen,
                                    StageUid stage_uid,
                                    BlockUid block_uid);

/// The CommitmentLP of @p gen that carries a no-load fuel burn
/// (``Commitment.noload_fuel > 0``), or nullptr.  CommitmentLP is built
/// before FuelLP / EmissionSourceLP, so its status columns exist when
/// they collect fuel-burn legs.
[[nodiscard]] const CommitmentLP* find_noload_fuel_commitment(
    const SystemContext& sc, const GeneratorLP& gen);

/// Every fuel-burn leg of @p gen in block @p buid [fuel-unit / h per unit
/// of column]: ``GeneratorLP::fuel_burn_legs`` (dispatch column and
/// heat-rate slack columns) plus the no-load burn ``noload_fuel · u`` of
/// @p cmt when non-null.  Shared by FuelLP offtake rows and fuel-basis
/// EmissionSourceLP rows so both see the same fuel.
[[nodiscard]] std::vector<std::pair<ColIndex, double>> generator_fuel_burn_legs(
    const GeneratorLP& gen,
    const CommitmentLP* cmt,
    const ScenarioLP& scenario,
    const StageLP& stage,
    BlockUid buid);

}  // namespace gtopt
