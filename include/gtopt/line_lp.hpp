/**
 * @file      line_lp.hpp
 * @brief     LP formulation for transmission lines
 * @date      Sat Mar 29 19:02:33 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the LineLP class which formulates transmission line
 * constraints for the LP model.  Loss modeling is delegated to the modular
 * losses engine in line_losses.hpp, which supports multiple modes:
 * none, linear, piecewise, bidirectional, adaptive, and dynamic.
 *
 * @see line_losses.hpp for the loss model implementations.
 * @see line_enums.hpp  for LineLossesMode enum documentation.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <span>
#include <tuple>
#include <vector>

#include <gtopt/bus_lp.hpp>
#include <gtopt/capacity_object_lp.hpp>
#include <gtopt/generator.hpp>
#include <gtopt/line.hpp>
#include <gtopt/line_direction.hpp>
#include <gtopt/line_dlr_lp.hpp>
#include <gtopt/line_losses.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/system_context.hpp>

namespace gtopt
{

class LineLP;

/// SingleId-style FK alias for ``LineLP``.  Used by elements that
/// reference a Line through ``ElementIndex`` (e.g. ``LineCommitmentLP``
/// per issue #509).
using LineLPSId = ObjectSingleId<LineLP>;

class LineLP : public CapacityObjectLP<Line>
{
public:
  static constexpr std::string_view FlowName {
      "flow"};  ///< compound signed primal: `flowp − flown`
  /// Excluded-direction stems (extras gate): ``flown_sol`` is the raw
  /// negative-direction primal (always ≥ 0; only when the LP has two
  /// directional columns), and ``flowe_cost`` is the EXCLUDED reduced
  /// cost — the rc that the sign-based ``flow_cost`` rule did NOT
  /// pick.  ``flowe`` (not ``flown``) for the rc so the naming
  /// signals "excluded", not "negative direction".
  static constexpr std::string_view FlownName {"flown"};
  /// LinDistFlow reactive flow A→B [MVAr].
  static constexpr std::string_view QflowName {"qflow"};
  /// LinDistFlow tapped sending voltage `y = w_a/t²` (optimised taps).
  static constexpr std::string_view VsqTapName {"vsqtap"};
  static constexpr std::string_view IacName {"iac"};
  static constexpr std::string_view LossAcName {"lossac"};
  /// AC check (`model_options.ac_check`): the larger terminal apparent
  /// power [MVA].
  static constexpr std::string_view SacName {"sac"};
  /// LinDistFlow voltage-drop row.
  static constexpr std::string_view VdropName {"vdrop"};
  static constexpr std::string_view VdropCapName {"vdropcap"};
  static constexpr std::string_view ReplaceName {"replace"};
  static constexpr std::string_view SwitchName {"switch"};
  /// LinDistFlow MVA-polygon rows.
  static constexpr std::string_view MvaName {"mva"};
  /// LinDistFlow tap-range rows.
  static constexpr std::string_view TapName {"tap"};
  /// Mixed per-zone model: power-factor band and |Q| of a boundary branch.
  static constexpr std::string_view BoundaryQName {"bndq"};
  static constexpr std::string_view BoundaryQAbsName {"bndqabs"};
  /// Import / export split of a boundary branch's flow into the
  /// LinDistFlow zone (p⁺ / p⁻ columns of a signed flow, split row).
  static constexpr std::string_view BoundaryPinName {"bndpin"};
  /// Import / export binary of a boundary branch and its guard rows.
  static constexpr std::string_view BoundaryDirName {"bnddir"};
  static constexpr std::string_view QLossDirName {"qlossdir"};
  static constexpr std::string_view QLossSegName {"qlossseg"};
  static constexpr std::string_view TapSelName {"tapsel"};
  static constexpr std::string_view TapStepName {"tapstep"};
  static constexpr std::string_view FloweName {"flowe"};
  /// Internal-only LP variable names used during ``add_to_lp`` (not
  /// emitted in default output stems; consumers read ``flow_sol`` /
  /// ``flow_cost`` / ``flown_sol`` / ``flowe_cost`` instead).
  static constexpr std::string_view FlowpName {"flowp"};
  /// Signed flow column emitted by `LineLossesMode::tangent_signed_flow`
  /// (Coffrin outer approximation; one column per (line, block) covering
  /// `[−tmax_ba, +tmax_ab]`).  Distinct from `FlowpName` / `FlownName`
  /// so AMPL / output consumers can opt in to the signed shape when
  /// they want it; existing tools keep reading `flowp_sol` / `flown_sol`
  /// (derived `max(0, f)` / `max(0, −f)` are emitted for back-compat).
  static constexpr std::string_view FlowsName {"flows"};
  /// Auxiliary `|f|`-envelope column emitted by
  /// `LineLossesMode::tangent_signed_flow` to tighten the upper bound on
  /// the loss column.  Bounded `[0, fmax]` and tied to the signed flow
  /// column `f` via two rows `v ≥ +f` and `v ≥ −f` (so `v ≥ |f|` at the
  /// optimum).  Replaces the loose constant loss UB `ℓ ≤ R·fmax²/V²`
  /// with the linear-in-`v` chord `ℓ ≤ (R·fmax/V²)·v`, which is the
  /// secant chord of the convex quadratic `R·v²/V²` on `[0, fmax]`.
  /// See `add_tangent_signed_flow` for the math + derivation.
  static constexpr std::string_view FlowAbsName {"flow_abs"};
  /// Lambda-form SOS2 L-secant breakpoint weight col (issue #504 SOS2
  /// path).  ``2L+1`` cols per (line, block) emitted when
  /// ``tangent_signed_flow`` is paired with ``loss_use_sos2 = true``
  /// and ``loss_secant_segments > 1``.  Indexed ``0..2L`` so each
  /// label encodes the breakpoint position ``b_l = (l − L) · w``
  /// on ``[−fmax, +fmax]``.
  static constexpr std::string_view FlowLambdaName {"flow_lambda"};
  /// Binary segment selector ``z_s`` of the λ ladder, emitted instead
  /// of the native SOS2 set under ``sos2_fallback = binary`` (backend
  /// without SOS2) / ``binary_always``.  ``n−1`` cols per (line,
  /// block), indexed ``0..n−2`` (segment ``[b_s, b_{s+1}]``).
  static constexpr std::string_view FlowLambdaSegName {"flow_lambda_seg"};
  static constexpr std::string_view LosspName {"lossp"};
  static constexpr std::string_view LossnName {"lossn"};
  /// Consolidated per-(line, block) loss output emitted as
  /// ``Line/loss_sol.parquet`` under the ``solution`` write-out gate
  /// (NOT ``extras`` — a previous version of this note was stale; the
  /// emitter is the ``solution``-gated ``add_col_sol`` /
  /// ``add_col_sol_values`` path).  For the PWL modes
  /// (``piecewise`` / ``bidirectional`` / ``adaptive``) it equals
  /// ``LP(lossp) + LP(lossn)`` per cell — at most one of the two
  /// direction-specific cols is populated on any given block, so the
  /// sum is the total dissipated energy on that line that block.  For
  /// ``piecewise_direct`` (no explicit loss column) it is reconstructed
  /// as ``Σ_k lf_k · seg_k_sol`` summed over both directional segment
  /// sets (see ``add_to_output``).  Replaces the paired ``lossp_sol`` /
  /// ``lossn_sol`` emission so downstream consumers see a single,
  /// schema-stable loss stream regardless of which direction the LP
  /// routed flow.
  static constexpr std::string_view LossName {"loss"};
  static constexpr std::string_view CapacitypName {"capacityp"};
  static constexpr std::string_view CapacitynName {"capacityn"};
  /// Thermal-limit rows ``f_dir + a·ℓ_dir ≤ T_dir`` emitted only under
  /// ``line_thermal_limit_mode = sending | full`` (see
  /// ``LineThermalLimitMode``).
  static constexpr std::string_view ThermalpName {"thermalp"};
  static constexpr std::string_view ThermalnName {"thermaln"};
  /// Binding part of the line limit (lines with rating / classified
  /// limits).  The effective limit per direction and block is the min
  /// over the SET parts; one flow bound / thermal row carries it, and its
  /// dual is attributed to the binding part (ties: earliest in this
  /// order) as ``<part>{p,n}_dual``: ``conductor`` (static conductor
  /// rating or DLR), ``rating`` (max/min rating, or the overload rating
  /// under the band), ``outage``, ``equipment``, ``security``,
  /// ``flowlimit`` (max/min flow, ``tmax``).
  enum class LimitPart : uint8_t
  {
    conductor = 0,
    rating,
    outage,
    equipment,
    security,
    flowlimit,
  };
  static constexpr std::array<std::string_view, 6> LimitPartpNames {
      "conductorp",
      "ratingp",
      "outagep",
      "equipmentp",
      "securityp",
      "flowlimitp",
  };
  static constexpr std::array<std::string_view, 6> LimitPartnNames {
      "conductorn",
      "ratingn",
      "outagen",
      "equipmentn",
      "securityn",
      "flowlimitn",
  };
  /// One direction's binding limit in a block: the part and the bound /
  /// row carrying it.  ``span_sum``: the DLR binds (conductor) — the dual
  /// is the sum of the block's span duals.
  struct LimitRef
  {
    LimitPart part {LimitPart::flowlimit};
    bool span_sum {false};
    bool is_row {true};
    Index index {};
    double coef {1.0};
    double bound {0.0};
  };
  static constexpr std::string_view ThetaName {"theta"};
  /// Controllable PST angle α [degrees] per block
  /// (`Line.phase_shift_mode = "controllable"`); its reduced cost is the
  /// marginal value of the angle range.
  static constexpr std::string_view PhaseShiftAngleName {"phase_shift_angle"};
  /// |α| auxiliary column of the optional `Line.phase_shift_cost`
  /// tie-breaker, and its two defining rows `|α| ∓ α ≥ 0`.
  static constexpr std::string_view PhaseShiftAbsName {"phase_shift_abs"};
  static constexpr std::string_view PhaseShiftAbsPName {"phase_shift_absp"};
  static constexpr std::string_view PhaseShiftAbsNName {"phase_shift_absn"};
  /// `Line.angle_max_deg` row on the net flow, where the limit is not a
  /// bound of one direction (`add_angle_max_rows`).
  static constexpr std::string_view AngleMaxName {"angle_max"};
  /// ``≥`` half of the disjunctive KVL pair of a candidate line
  /// (``model_options.candidate_line_kvl_disjunctive``).
  static constexpr std::string_view ThetaMinusName {"theta_minus"};
  /// Binary build indicator of a candidate line with integer modules
  /// (column) and its link ``capainst ≤ C_max·u`` (row).
  static constexpr std::string_view KvlBuildName {"kvlbuild"};
  /// Overload-slack column emitted only when ``Line.tmax_normal_ab`` and
  /// ``Line.overload_penalty`` are configured.  Equals ``max(0, flowp −
  /// tmax_normal_ab)`` and is bounded by ``tmax_ab − tmax_normal_ab``.
  static constexpr std::string_view OverloadpName {"overloadp"};
  /// B→A counterpart of ``overloadp``.
  static constexpr std::string_view OverloadnName {"overloadn"};
  /// The ONE overload column of a signed flow (``tangent_signed_flow``,
  /// lossless lines): ``max(0, f − N_ab, −f − N_ba)``, with the rows
  /// ``overloadp`` / ``overloadn``.
  static constexpr std::string_view OverloadName {"overload"};
  /// Own cap ``f_dir + a·ℓ_dir ≤ soft + ratio·soft`` of the direction with
  /// the lower ratio bound (asymmetric ``tmax_normal`` on a signed flow).
  static constexpr std::string_view OverloadCappName {"overload_capp"};
  static constexpr std::string_view OverloadCapnName {"overload_capn"};
  /// Dynamic line rating (``Line.dlr``) names.  ``span_thermalp`` /
  /// ``span_thermaln`` label the per-span rows of ``span_mode = rows``
  /// (block context carries the span position).  The output stems are
  /// ``dlr_rating_sol`` (effective normal rating [MW]),
  /// ``dlr_rating_emergency_sol`` (emergency tier), ``critical_span_sol``
  /// (uid of the binding span, ``-1`` when the static ``tmax`` is lower)
  /// and ``span_thermal_dual`` (per-span rating dual, keyed by SPAN uid).
  static constexpr std::string_view SpanThermalpName {"span_thermalp"};
  static constexpr std::string_view SpanThermalnName {"span_thermaln"};
  static constexpr std::string_view SpanThermalName {"span_thermal"};
  static constexpr std::string_view DlrRatingName {"dlr_rating"};
  static constexpr std::string_view DlrRatingEmergencyName {
      "dlr_rating_emergency"};
  static constexpr std::string_view CriticalSpanName {"critical_span"};

  /// One contribution to a span's rating dual: either a row whose dual
  /// is ``∂obj/∂T`` directly, or a flow column bounded at ``T/coef``
  /// whose reduced cost divided by ``coef`` is ``∂obj/∂T`` while the
  /// column sits at that bound.  ``span < 0`` means the static ``tmax``
  /// (not a span) is the binding cap.
  struct DlrDualRef
  {
    int span {-1};
    bool is_row {true};
    Index index {};
    double coef {1.0};
    double bound {0.0};
  };

  /// Filter metadata keys published by `add_to_lp` for `sum(...)`
  /// predicate matching.
  static constexpr std::string_view TypeKey {"type"};
  static constexpr std::string_view BusAKey {"bus_a"};
  static constexpr std::string_view BusBKey {"bus_b"};

  using CapacityBase = CapacityObjectLP<Line>;

  /**
   * @brief Returns the underlying Line object with proper forwarding semantics
   * @param self The calling object (implicit)
   * @return Reference to the Line object with same value category and
   * const-ness as self
   */
  [[nodiscard]] constexpr auto&& line(this auto&& self) noexcept
  {
    // Forward the object() call with same value category as self
    return self.object();
  }

  [[nodiscard]] constexpr auto bus_a_sid() const noexcept -> const BusLPSId&
  {
    return m_bus_a_sid_;
  }

  [[nodiscard]] constexpr auto bus_b_sid() const noexcept -> const BusLPSId&
  {
    return m_bus_b_sid_;
  }

  [[nodiscard]] constexpr bool is_loop() const
  {
    return line().bus_a == line().bus_b;
  }

  /// True unless ``in_service`` (stage, block) or ``scenario_in_service``
  /// (scenario, stage, block) resolves to ``0`` for this block: an open
  /// line emits no flow column, loss, balance, KVL or LinDistFlow row.
  [[nodiscard]] bool is_in_service(const ScenarioLP& scenario,
                                   const StageLP& stage,
                                   BlockUid buid) const
  {
    if (in_service.at(stage.uid(), buid).value_or(True) == False) {
      return false;
    }
    return scenario_in_service.at(scenario.uid(), stage.uid(), buid)
               .value_or(True)
        != False;
  }

  /// Effective flow direction of this line: an explicit
  /// `flow_direction = "ab" | "ba" | "both"` wins; otherwise (unset or
  /// `"auto"`) the structural decision computed by `SystemLP` from
  /// `model_options.line_direction_mode` (`both` when detection is off).
  [[nodiscard]] line_direction::Verdict effective_flow_direction(
      const SystemContext& sc) const;

  explicit LineLP(const Line& pline, const InputContext& ic);

  /// Finite bound [MW] of an expansion line with `capacity` unset whose
  /// `capainst` column has no finite upper bound
  /// (`model_options.expansion_capacity_bound_mode`): sets that bound on
  /// the column of @p stage and warns once per line, naming @p reason.
  /// Returns the bound, or nullopt when the line does not qualify (or
  /// the mode is `off`).  Call only where the formulation needs a
  /// finite number.
  std::optional<double> bound_unset_expansion(SystemContext& sc,
                                              const StageLP& stage,
                                              LinearProblem& lp,
                                              std::string_view reason) const;

  /// Active in @p stage AND every part the element needs to build is
  /// active (its bus / junction / node ends).  `add_to_lp` builds
  /// nothing when this is false, and the UserConstraint resolver's
  /// activity probe reads it, so a term on such an element is an
  /// implicit 0 (active audit; extends internal #937).
  [[nodiscard]] bool is_built(const SystemContext& sc,
                              const StageLP& stage) const;

  bool add_to_lp(SystemContext& sc,
                 const ScenarioLP& scenario,
                 const StageLP& stage,
                 LinearProblem& lp);

  bool add_to_output(OutputContext& out) const;

  /// All four flow-col accessors below tolerate a missing
  /// `(scenario, stage)` outer key by returning a reference to a
  /// static empty BIndexHolder via `find_or_empty_inner`.
  /// Pre-2026-05-14 the assignment in ``add_to_lp`` was unconditional
  /// even when the inner map was empty (e.g. `flowp_seg_cols` for
  /// non-direct modes, `flowp_cols` for `piecewise_direct`), keeping
  /// the outer key present.  The new conditional-assignment pattern
  /// only inserts the outer key when at least one block populated
  /// the inner map, so callers must handle the missing-key case —
  /// these helpers centralise it.
  /// LinDistFlow reactive-flow / tapped-voltage columns (empty when
  /// the model is off or the line has fixed taps).
  [[nodiscard]] constexpr const auto& qflow_cols_at(const ScenarioLP& scenario,
                                                    const StageLP& stage) const
  {
    return find_or_empty_inner(qflow_cols, scenario, stage);
  }
  /// LinDistFlow voltage-drop rows (`Line.vdrop`, per block; empty when
  /// the model is off; a hull-form alternative has none of its own).
  [[nodiscard]] constexpr const auto& vdrop_rows_at(const ScenarioLP& scenario,
                                                    const StageLP& stage) const
  {
    return find_or_empty_inner(vdrop_rows, scenario, stage);
  }
  /// In-service status of the line in the LinDistFlow radiality rows:
  /// `constant + Σ coef·col` ∈ [0, 1] (1 for a fixed line, the switch
  /// column, α = C/C_max for a candidate, 1 − Σα for a replaced line).
  struct LdfStatus
  {
    double constant {0.0};
    std::vector<std::pair<ColIndex, double>> terms {};
  };
  /// nullopt when the line has no LinDistFlow rows in (scenario, stage).
  [[nodiscard]] std::optional<LdfStatus> ldf_status(
      const ScenarioLP& scenario,
      const StageLP& stage,
      const LinearProblem& lp) const;
  /// Linearised angle drop of one block, `θ_a − θ_b ≈ Σ coef·col + φ`
  /// with `Σ coef·col = (x·P − r·Q)/(V²·v0²)`, for the LinDistFlow loop rows
  /// (`model_options.ldf_loop_rows`).  `bound` caps `|Σ coef·col|`
  /// [rad] from the line rating (π/2 for an unrated line).
  struct LdfAngle
  {
    std::vector<std::pair<ColIndex, double>> terms {};
    double phi_rad {0.0};
    double bound {0.0};
  };
  /// nullptr when the line recorded no angle drop for the block.
  [[nodiscard]] const LdfAngle* ldf_angle(const ScenarioLP& scenario,
                                          const StageLP& stage,
                                          BlockUid buid) const
  {
    const auto it = m_ldf_angle_.find({scenario.uid(), stage.uid(), buid});
    return it == m_ldf_angle_.end() ? nullptr : &it->second;
  }
  /// Switch status column of a `switchable` line (nullopt otherwise).
  [[nodiscard]] std::optional<ColIndex> ldf_switch_col(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    const auto it = m_ldf_switch_cols_.find({scenario.uid(), stage.uid()});
    if (it == m_ldf_switch_cols_.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  /// Flow terms of one block for the three-phase coupling
  /// (`ldf_phase_model = coupled`; recorded only for lines with
  /// `ldf_phase`): the signed active-flow columns, the reactive-flow
  /// column, and the line's `1/V²` and `1/v0²` factors.
  struct LdfPhaseTerms
  {
    std::vector<std::pair<ColIndex, double>> pterms {};
    ColIndex qcol {};
    double inv_v2 {1.0};
    double inv_v02 {1.0};
    double rx_abs {0.0};  ///< |r| + |x| of the line [Ω]
    bool tie {false};
  };
  /// nullptr when the line recorded no phase terms for the block.
  [[nodiscard]] const LdfPhaseTerms* ldf_phase_terms(const ScenarioLP& scenario,
                                                     const StageLP& stage,
                                                     BlockUid buid) const
  {
    const auto it = m_ldf_phase_.find({scenario.uid(), stage.uid(), buid});
    return it == m_ldf_phase_.end() ? nullptr : &it->second;
  }
  /// Three-phase LinDistFlow (`ldf_phase_model = coupled`): add the
  /// partner phases' flows of `Line.ldf_mutual_lines` to this line's
  /// drop rows (and loop-row angle drops) of every block.  Runs after
  /// every line of the (scenario, stage) has its rows.  Returns the
  /// number of drop rows changed.
  std::size_t add_ldf_phase_coupling(const SystemContext& sc,
                                     const ScenarioLP& scenario,
                                     const StageLP& stage,
                                     LinearProblem& lp);

  /// Data of one block for the in-process AC check (recorded only when
  /// `model_options.ldf_ac_check` is on; see `lindistflow_ac.hpp`).
  struct LdfAcRec
  {
    Uid bus_a {unknown_uid};
    Uid bus_b {unknown_uid};
    /// line columns in the active / reactive balance of bus A and B:
    /// (column, coefficient at A, coefficient at B)
    std::vector<std::tuple<ColIndex, double, double>> pterms {};
    std::vector<std::tuple<ColIndex, double, double>> qterms {};
    /// active draw of the reactive-loss secants (`ldf_q_loss_segments`),
    /// same layout: power that leaves the bus into the line and part of
    /// the line's own LP loss, which the SLP replaces by the AC loss
    /// (the sending-end half moved to the receiving end)
    std::vector<std::tuple<ColIndex, double, double>> lossterms {};
    std::optional<ColIndex> ycol {};  ///< y = w_a/t² (optimised tap)
    double tap {1.0};  ///< fixed tap
    double r_pu {0.0};  ///< r/V² [p.u. on 1 MVA]
    double x_pu {0.0};
    double cap_max {0.0};  ///< candidate: C_max (α = C/C_max)
    double offset {0.0};  ///< the `ldf_drop_offset` already in the rows
    std::vector<RowIndex> drop_rows {};  ///< rows holding the drop law
    /// active-flow columns of the drop row (column, sign of P) and the
    /// reactive-flow column (coefficients −kr·sign, −kx)
    std::vector<std::pair<ColIndex, double>> drop_p {};
    std::optional<ColIndex> drop_q {};
    /// constant withdrawals booked by the `ldf_*loss_*` fields
    double booked_pa {0.0};
    double booked_pb {0.0};
    double booked_qa {0.0};
    double booked_qb {0.0};
    /// line charging `shunt_q` [MVAr at 1 p.u.] in the reactive rows
    double charging {0.0};
  };
  [[nodiscard]] const LdfAcRec* ldf_ac_rec(const ScenarioLP& scenario,
                                           const StageLP& stage,
                                           BlockUid block) const
  {
    const auto it = m_ldf_ac_.find({scenario.uid(), stage.uid(), block});
    return it == m_ldf_ac_.end() ? nullptr : &it->second;
  }
  /// Every row holding the drop law of the block (the row itself, the
  /// relaxed pair of a candidate / switch / replaced line).
  [[nodiscard]] std::vector<RowIndex> ldf_ac_drop_rows(
      const ScenarioLP& scenario, const StageLP& stage, BlockUid block) const;
  /// In-service status in [0, 1] at the solution `sol` (1 fixed line,
  /// switch value, α = C/C_max, 1 − Σα of the alternatives).
  [[nodiscard]] double ldf_ac_status(const ScenarioLP& scenario,
                                     const StageLP& stage,
                                     BlockUid block,
                                     std::span<const double> sol) const;
  /// AC check results of a block (series current [kA], losses [MW]).
  void set_ac_result(const ScenarioLP& scenario,
                     const StageLP& stage,
                     BlockUid block,
                     double current_ka,
                     double loss_mw) const
  {
    m_iac_[{scenario.uid(), stage.uid()}][block] = current_ka;
    m_lossac_[{scenario.uid(), stage.uid()}][block] = loss_mw;
  }
  /// AC check (`model_options.ac_check`) results of a block: series
  /// current [kA], losses [MW] and the larger terminal flow [MVA].
  void set_ac_result(const ScenarioLP& scenario,
                     const StageLP& stage,
                     BlockUid block,
                     double current_ka,
                     double loss_mw,
                     double s_mva) const
  {
    set_ac_result(scenario, stage, block, current_ka, loss_mw);
    m_sac_[{scenario.uid(), stage.uid()}][block] = s_mva;
  }
  /// AC check results of a block (nullopt: not checked / out).
  [[nodiscard]] std::optional<double> ac_loss(const ScenarioLP& scenario,
                                              const StageLP& stage,
                                              BlockUid block) const
  {
    return lookup_inner(m_lossac_, scenario, stage, block);
  }
  [[nodiscard]] std::optional<double> ac_mva(const ScenarioLP& scenario,
                                             const StageLP& stage,
                                             BlockUid block) const
  {
    return lookup_inner(m_sac_, scenario, stage, block);
  }

  /// The line's columns in the active balance rows of its buses, per
  /// block, recorded at build time when `model_options.ac_check` is on
  /// (else empty): (column, coefficient at bus A, at bus B).  Their sum
  /// at the solution is minus the LP's loss of the line.
  using AcTerms = std::vector<std::tuple<ColIndex, double, double>>;
  [[nodiscard]] const AcTerms* ac_terms(const ScenarioLP& scenario,
                                        const StageLP& stage,
                                        BlockUid block) const
  {
    const auto it = m_ac_terms_.find({scenario.uid(), stage.uid()});
    if (it == m_ac_terms_.end()) {
      return nullptr;
    }
    const auto bit = it->second.find(block);
    return bit == it->second.end() ? nullptr : &bit->second;
  }

  [[nodiscard]] constexpr const auto& vsqtap_cols_at(const ScenarioLP& scenario,
                                                     const StageLP& stage) const
  {
    return find_or_empty_inner(vsqtap_cols, scenario, stage);
  }

  [[nodiscard]] constexpr const auto& flowp_cols_at(const ScenarioLP& scenario,
                                                    const StageLP& stage) const
  {
    return find_or_empty_inner(flowp_cols, scenario, stage);
  }

  [[nodiscard]] constexpr const auto& flown_cols_at(const ScenarioLP& scenario,
                                                    const StageLP& stage) const
  {
    return find_or_empty_inner(flown_cols, scenario, stage);
  }

  /// Per-block signed-flow column map (populated only under
  /// `LineLossesMode::tangent_signed_flow`).  When present, the
  /// `flowp_cols` / `flown_cols` maps are empty for this `(scenario,
  /// stage)` and KVL stamps `+x_τ` on each signed flow column.  Same
  /// missing-key tolerance as the other flow accessors.
  [[nodiscard]] constexpr const auto& flows_cols_at(const ScenarioLP& scenario,
                                                    const StageLP& stage) const
  {
    return find_or_empty_inner(flows_cols, scenario, stage);
  }

  /// Per-block segment columns for the A→B direction (only populated
  /// in `piecewise_direct` line-loss mode; empty otherwise).  Returns
  /// the per-block map; each block maps to a `std::vector<ColIndex>`
  /// of segment cols.  Used by `kirchhoff::cycle_basis::add_kvl_rows`
  /// to stamp segments directly into per-cycle KVL rows when the
  /// flowp aggregator was elided.
  [[nodiscard]] constexpr const auto& flowp_seg_cols_at(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    return find_or_empty_inner(flowp_seg_cols, scenario, stage);
  }

  [[nodiscard]] constexpr const auto& flown_seg_cols_at(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    return find_or_empty_inner(flown_seg_cols, scenario, stage);
  }

  [[nodiscard]] constexpr const auto& lossp_cols_at(const ScenarioLP& scenario,
                                                    const StageLP& stage) const
  {
    return find_or_empty_inner(lossp_cols, scenario, stage);
  }

  [[nodiscard]] constexpr const auto& lossn_cols_at(const ScenarioLP& scenario,
                                                    const StageLP& stage) const
  {
    return find_or_empty_inner(lossn_cols, scenario, stage);
  }

  [[nodiscard]] constexpr const auto& capacityp_rows_at(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    return find_or_empty_inner(capacityp_rows, scenario, stage);
  }

  [[nodiscard]] constexpr const auto& capacityn_rows_at(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    return find_or_empty_inner(capacityn_rows, scenario, stage);
  }

  [[nodiscard]] constexpr const auto& thermalp_rows_at(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    return find_or_empty_inner(thermalp_rows, scenario, stage);
  }

  [[nodiscard]] constexpr const auto& thermaln_rows_at(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    return find_or_empty_inner(thermaln_rows, scenario, stage);
  }

  /// Overload-slack column accessors.  On a signed flow both directions
  /// return the SAME ``overload`` column.  Return a reference to a static
  /// empty BIndexHolder when the soft-cap feature is not active for
  /// this `(scenario, stage)` (no `tmax_normal_*` + positive
  /// `overload_penalty` resolved here).  Mirrors the missing-key
  /// tolerance of the flow accessors above so tests / PAMPL consumers
  /// can blindly query without branching.
  [[nodiscard]] constexpr const auto& overloadp_cols_at(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    return find_or_empty_inner(overloadp_cols, scenario, stage);
  }

  [[nodiscard]] constexpr const auto& overloadn_cols_at(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    return find_or_empty_inner(overloadn_cols, scenario, stage);
  }

  /// Dynamic line rating (``Line.dlr``), or nullptr when unset.
  [[nodiscard]] constexpr const LineDlrLP* dlr() const noexcept
  {
    return m_dlr_ ? &*m_dlr_ : nullptr;
  }

  /// Per-block effective DLR normal rating [MW] (A→B, capped by the
  /// static ``tmax_ab``).  Empty when DLR is off.
  [[nodiscard]] constexpr const auto& dlr_rating_at(const ScenarioLP& scenario,
                                                    const StageLP& stage) const
  {
    return find_or_empty_inner(dlr_rating_values, scenario, stage);
  }

  /// Per-block uid of the binding (argmin, normal tier) span; ``-1`` when
  /// the static ``tmax_ab`` is strictly lower than every span.
  [[nodiscard]] constexpr const auto& critical_span_at(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    return find_or_empty_inner(critical_span_values, scenario, stage);
  }

  /// Per-block per-span rows of ``span_mode = rows`` (both directions).
  [[nodiscard]] constexpr const auto& span_rows_at(const ScenarioLP& scenario,
                                                   const StageLP& stage) const
  {
    return find_or_empty_inner(span_rows, scenario, stage);
  }

  /// Per-block, per-span rating duals ``∂obj/∂T_k`` (raw LP scale, i.e.
  /// before the per-block cost-factor unfolding) evaluated from the
  /// given primal / reduced-cost / row-dual accessors.  Index ``k`` of
  /// each vector is the span position in ``dlr()->spans()``.
  template<typename Primal, typename Cost, typename Dual>
  [[nodiscard]] auto span_duals(const std::tuple<ScenarioUid, StageUid>& st,
                                Primal&& primal,
                                Cost&& cost,
                                Dual&& dual) const
      -> BIndexHolder<std::vector<double>>
  {
    BIndexHolder<std::vector<double>> out;
    if (!m_dlr_) {
      return out;
    }
    const auto it = dlr_dual_refs.find(st);
    if (it == dlr_dual_refs.end()) {
      return out;
    }
    const auto nspan = m_dlr_->spans().size();
    map_reserve(out, it->second.size());
    for (const auto& [buid, refs] : it->second) {
      auto& v = out[buid];
      v.assign(nspan, 0.0);
      for (const auto& r : refs) {
        if (r.span < 0 || static_cast<std::size_t>(r.span) >= nspan) {
          continue;
        }
        double d = 0.0;
        if (r.is_row) {
          d = dual(RowIndex {r.index}) / r.coef;
        } else {
          const auto col = ColIndex {r.index};
          const double p = primal(col);
          const double tol = 1e-7 * std::max(1.0, std::abs(r.bound));
          if (std::abs(p - r.bound) <= tol) {
            d = cost(col) / r.coef;
          }
        }
        v[static_cast<std::size_t>(r.span)] += d;
      }
    }
    return out;
  }

  /// Dual ``∂obj/∂L`` (raw LP scale) of one binding-limit ref; ``span``
  /// is the block's summed span dual (used when ``r.span_sum``).
  template<typename Primal, typename Cost, typename Dual>
  [[nodiscard]] static double limit_dual(
      const LimitRef& r, double span, Primal&& primal, Cost&& cost, Dual&& dual)
  {
    if (r.span_sum) {
      return span;
    }
    if (r.is_row) {
      return dual(RowIndex {r.index});
    }
    const auto col = ColIndex {r.index};
    const double tol = 1e-7 * std::max(1.0, std::abs(r.bound));
    return std::abs(primal(col) - r.bound) <= tol ? cost(col) / r.coef : 0.0;
  }

  /// Binding-limit refs per (scenario, stage) and block (A→B / B→A).
  [[nodiscard]] constexpr const auto& limitp_refs_at(const ScenarioLP& scenario,
                                                     const StageLP& stage) const
  {
    return find_or_empty_inner(limitp_refs, scenario, stage);
  }
  [[nodiscard]] constexpr const auto& limitn_refs_at(const ScenarioLP& scenario,
                                                     const StageLP& stage) const
  {
    return find_or_empty_inner(limitn_refs, scenario, stage);
  }

  /// Check if this line created Kirchhoff (theta) rows for a given
  /// (scenario, stage) pair.
  [[nodiscard]] constexpr bool has_theta_rows(
      const std::pair<ScenarioUid, StageUid>& st_key) const
  {
    return theta_rows.contains(st_key) && !theta_rows.at(st_key).empty();
  }

  /// Per-(scenario, stage) Kirchhoff KVL row indices.  Returns the
  /// inner per-block map for the ``(scenario, stage)`` cell, or a
  /// static empty map when this line has no KVL rows for that cell
  /// (radial network, ``node_angle`` mode skipped, etc.).  Read by
  /// ``LineCommitmentLP`` (issue #509) when the OTS big-M
  /// disjunction rewrite needs to mutate the existing equality row.
  [[nodiscard]] constexpr const auto& theta_rows_at(const ScenarioLP& scenario,
                                                    const StageLP& stage) const
  {
    return find_or_empty_inner(theta_rows, scenario, stage);
  }

  /// @name Parameter accessors for user constraint resolution
  /// @{
  /// Flow limit (PLEXOS ``Max Flow`` / ``Min Flow``) per direction as a
  /// magnitude: ``tmax_ab`` (= ``max_flow``) and ``tmax_ba`` (=
  /// ``-min_flow``).  nullopt = no flow limit.
  [[nodiscard]] std::optional<double> param_tmax_ab(StageUid s,
                                                    BlockUid b) const
  {
    return lim(tmax_ab, s, b);
  }
  [[nodiscard]] std::optional<double> param_tmax_ba(StageUid s,
                                                    BlockUid b) const
  {
    if (tmax_ba.has_value()) {
      return lim(tmax_ba, s, b);
    }
    return lim(min_flow, s, b, /*negate=*/true);
  }
  /// Static limit envelope [MW] at (s, b): max over both directions of
  /// the min over the set static parts (flow, max(rating, overload),
  /// conductor, equipment, security); 0 when none is set.  Spans the loss
  /// PWL.
  [[nodiscard]] double limit_envelope(StageUid s, BlockUid b) const
  {
    double env = 0.0;
    for (const bool fwd : {true, false}) {
      auto v = fwd ? param_tmax_ab(s, b) : param_tmax_ba(s, b);
      const auto take = [&v](std::optional<double> x)
      {
        if (x) {
          v = v ? std::min(*v, *x) : *x;
        }
      };
      auto r = fwd ? lim(max_rating, s, b) : lim(min_rating, s, b, true);
      const auto o = fwd ? lim(overload_max_rating, s, b)
                         : lim(overload_min_rating, s, b, true);
      if (r && o) {
        r = std::max(*r, *o);
      } else if (o) {
        r = o;
      }
      take(r);
      take(lim(fwd ? conductor_rating_ab : conductor_rating_ba, s, b));
      take(lim(fwd ? equipment_rating_ab : equipment_rating_ba, s, b));
      take(lim(fwd ? security_limit_ab : security_limit_ba, s, b));
      if (v) {
        env = std::max(env, *v);
      }
    }
    return env;
  }
  /// Raw (signed, PLEXOS-convention) limit fields for PAMPL.
  [[nodiscard]] std::optional<double> param_min_flow(StageUid s,
                                                     BlockUid b) const
  {
    const auto v = param_tmax_ba(s, b);
    return v ? std::optional {-*v} : std::nullopt;
  }
  [[nodiscard]] std::optional<double> param_max_rating(StageUid s,
                                                       BlockUid b) const
  {
    return lim(max_rating, s, b);
  }
  [[nodiscard]] std::optional<double> param_min_rating(StageUid s,
                                                       BlockUid b) const
  {
    return lim(min_rating, s, b);
  }
  [[nodiscard]] std::optional<double> param_overload_max_rating(
      StageUid s, BlockUid b) const
  {
    return lim(overload_max_rating, s, b);
  }
  [[nodiscard]] std::optional<double> param_overload_min_rating(
      StageUid s, BlockUid b) const
  {
    return lim(overload_min_rating, s, b);
  }
  [[nodiscard]] std::optional<double> param_outage_max_rating(StageUid s,
                                                              BlockUid b) const
  {
    return lim(outage_max_rating, s, b);
  }
  [[nodiscard]] std::optional<double> param_outage_min_rating(StageUid s,
                                                              BlockUid b) const
  {
    return lim(outage_min_rating, s, b);
  }
  [[nodiscard]] std::optional<double> param_units_out(StageUid s,
                                                      BlockUid b) const
  {
    return lim(units_out, s, b);
  }
  [[nodiscard]] std::optional<double> param_conductor_rating_ab(
      StageUid s, BlockUid b) const
  {
    return lim(conductor_rating_ab, s, b);
  }
  [[nodiscard]] std::optional<double> param_conductor_rating_ba(
      StageUid s, BlockUid b) const
  {
    return lim(conductor_rating_ba, s, b);
  }
  [[nodiscard]] std::optional<double> param_equipment_rating_ab(
      StageUid s, BlockUid b) const
  {
    return lim(equipment_rating_ab, s, b);
  }
  [[nodiscard]] std::optional<double> param_equipment_rating_ba(
      StageUid s, BlockUid b) const
  {
    return lim(equipment_rating_ba, s, b);
  }
  [[nodiscard]] std::optional<double> param_security_limit_ab(StageUid s,
                                                              BlockUid b) const
  {
    return lim(security_limit_ab, s, b);
  }
  [[nodiscard]] std::optional<double> param_security_limit_ba(StageUid s,
                                                              BlockUid b) const
  {
    return lim(security_limit_ba, s, b);
  }
  /// Post-contingency ratings [MW] (`model_options.contingency_mode`);
  /// nullopt = unset.
  [[nodiscard]] std::optional<double> param_ste_rating_ab(StageUid s,
                                                          BlockUid b) const
  {
    return lim(ste_rating_ab, s, b);
  }
  [[nodiscard]] std::optional<double> param_ste_rating_ba(StageUid s,
                                                          BlockUid b) const
  {
    return lim(ste_rating_ba, s, b);
  }
  [[nodiscard]] std::optional<double> param_lte_rating_ab(StageUid s,
                                                          BlockUid b) const
  {
    return lim(lte_rating_ab, s, b);
  }
  [[nodiscard]] std::optional<double> param_lte_rating_ba(StageUid s,
                                                          BlockUid b) const
  {
    return lim(lte_rating_ba, s, b);
  }
  /// Base-case hard limit [MW] of the block (A→B, B→A): the static
  /// rating parts with the capacity, the overload band's emergency cap
  /// and the DLR rating applied, as built by `add_to_lp`.  Recorded only
  /// when `model_options.contingency_mode` is not `off` (the "normal"
  /// post-contingency rating); `DblMax` = no finite limit.
  [[nodiscard]] std::optional<std::pair<double, double>> normal_limit(
      const ScenarioLP& scenario, const StageLP& stage, BlockUid buid) const
  {
    const auto& m = find_or_empty_inner(normal_limits, scenario, stage);
    if (const auto it = m.find(buid); it != m.end()) {
      return it->second;
    }
    return std::nullopt;
  }
  [[nodiscard]] auto param_tcost(StageUid s, BlockUid b) const
  {
    return tcost.at(s, b);
  }
  [[nodiscard]] auto param_reactance(StageUid s) const
  {
    return reactance.at(s);
  }
  [[nodiscard]] auto param_voltage(StageUid s) const { return voltage.at(s); }
  /// @name Reliability data (`reliability_radial.hpp`)
  /// @{
  /// Yearly failure rate of the section, `failure_rate · length`
  /// [1/yr]; nullopt when the line has no `failure_rate`.
  [[nodiscard]] std::optional<double> param_failure_rate_yr(StageUid s) const
  {
    const auto rate = failure_rate.at(s);
    if (!rate) {
      return std::nullopt;
    }
    return *rate * line().length.value_or(1.0);
  }
  /// Mean time to repair [h] (0 when unset).
  [[nodiscard]] double param_repair_time(StageUid s) const
  {
    return repair_time.at(s).value_or(0.0);
  }
  /// Switching (isolation) time [h] (0 when unset).
  [[nodiscard]] double param_switching_time(StageUid s) const
  {
    return switching_time.at(s).value_or(0.0);
  }
  /// @}

  /// Impedance base V² [kV² on 1 MVA, i.e. Ω per p.u. of a 1 MVA base]
  /// of the line's R / X in the DC LP (internal #968): `voltage²` when
  /// the line has a voltage (R / X in Ω), else @p pu_base_mva, the
  /// impedance base of a per-unit line
  /// (`PlanningOptionsLP::line_pu_base_mva`: the system base under
  /// `line_impedance_units = "pu"`, else 1, the historical V = 1 rule).
  /// With it `x_τ = τ·X/V²` [rad/MW]: `f = Δθ/x_τ` [MW], the loss is
  /// `R·f²/V²` [MW], and `phase_shift_deg` / `angle_max_deg` act in rad.  (The
  /// reactance classification — DC link / tie — keeps reading `X` with V = 1 on
  /// a per-unit line.)
  [[nodiscard]] double impedance_v2(StageUid s, double pu_base_mva) const
  {
    const auto v = voltage.at(s);
    return v.has_value() ? *v * *v : pu_base_mva;
  }

  /// The columns whose signed sum is the flow [MW] (A→B positive) of a
  /// block, whichever the loss mode built; empty when the block has none.
  [[nodiscard]] std::vector<std::pair<ColIndex, double>> signed_flow_terms(
      const ScenarioLP& scenario, const StageLP& stage, BlockUid buid) const;

  /// `line_losses::analytic_loss` of this line: its own resistance /
  /// voltage / lossfactor, input data that no update of a built LP changes
  /// (a dynamic rating moves the flow limits only).  0 for a line that
  /// states it has no losses (`use_line_losses = false`,
  /// `line_losses_mode = "none"`) and for a lossless zero-impedance tie.
  [[nodiscard]] line_losses::AnalyticLoss analytic_loss_at(
      const SystemContext& sc, const StageLP& stage, BlockUid buid) const;

  /// KVL treatment of the line at stage @p s (AC / zero-impedance tie /
  /// DC link): `PlanningOptionsLP::classify_line_reactance` on `X` and
  /// the line voltage, V = 1 on a per-unit line, so the tie floor reads
  /// `X` in p.u. (the classification is NOT on the `impedance_v2` base,
  /// internal #968).  The ONE call of every consumer — LP KVL emitters,
  /// contingency LODF, the AC check branch / tie-merge set — so the LP
  /// tie set and the AC merge set cannot drift apart.
  [[nodiscard]] LineKvlKind kvl_kind(StageUid s,
                                     const PlanningOptionsLP& opts) const
  {
    return opts.classify_line_reactance(param_reactance(s),
                                        kvl_class_voltage(s));
  }
  /// LinDistFlow zero-impedance tie at stage @p s: a LinDistFlow branch
  /// between @p bus_a and @p bus_b (`PlanningOptionsLP::ldf_branch`)
  /// whose R and X are both below the tie floor
  /// (`PlanningOptionsLP::ldf_tie`, V = the line voltage, else the
  /// receiving bus's, as the LinDistFlow rows use it).  The ONE call of
  /// the LinDistFlow rows, the line's loss model and the AC check
  /// tie-merge set, so they cannot drift apart.
  [[nodiscard]] bool ldf_tie(StageUid s,
                             const PlanningOptionsLP& opts,
                             const Bus& bus_a,
                             const Bus& bus_b) const;
  /// The voltage `kvl_kind` classifies with: the line voltage, 1 on a
  /// per-unit line.
  [[nodiscard]] double kvl_class_voltage(StageUid s) const
  {
    return voltage.at(s).value_or(1.0);
  }
  [[nodiscard]] auto param_tap_ratio(StageUid s) const
  {
    return tap_ratio.at(s);
  }
  [[nodiscard]] auto param_phase_shift_deg(StageUid s) const
  {
    return phase_shift_deg.at(s);
  }
  [[nodiscard]] auto param_phase_shift_min_deg(StageUid s) const
  {
    return phase_shift_min_deg.at(s);
  }
  [[nodiscard]] auto param_phase_shift_max_deg(StageUid s) const
  {
    return phase_shift_max_deg.at(s);
  }
  [[nodiscard]] auto param_phase_shift_cost(StageUid s) const
  {
    return phase_shift_cost.at(s);
  }
  /// True for a controllable phase-shifting transformer
  /// (`Line.phase_shift_mode = "controllable"`).
  [[nodiscard]] constexpr bool is_controllable_pst() const noexcept
  {
    return m_pst_controllable_;
  }
  /// Largest |α| [rad] the controllable PST may take at stage @p s
  /// (`max(|phase_shift_min_deg|, |phase_shift_max_deg|)`), 0 for a
  /// fixed-angle line.  Used by the big-M bounds of disjunctive KVL rows.
  [[nodiscard]] double pst_abs_max_rad(StageUid s) const;
  /// Per-block PST angle columns α [degrees] of one (scenario, stage);
  /// empty unless the line is a controllable PST with a KVL row.
  [[nodiscard]] const auto& phase_shift_cols_at(const ScenarioLP& scenario,
                                                const StageLP& stage) const
  {
    return find_or_empty_inner(phase_shift_cols, scenario, stage);
  }
  [[nodiscard]] auto param_lossfactor(StageUid s, BlockUid b) const
  {
    return lossfactor.at(s, b);
  }
  [[nodiscard]] auto param_resistance(StageUid s) const
  {
    return resistance.at(s);
  }
  /// Reactive loss booked at bus A / B [MVAr] (`Line::ldf_qloss_a` /
  /// `ldf_qloss_b`): a fixed withdrawal in that bus's Q balance.
  [[nodiscard]] auto param_ldf_qloss_a(StageUid s, BlockUid b) const
  {
    return ldf_qloss_a.at(s, b);
  }
  [[nodiscard]] auto param_ldf_qloss_b(StageUid s, BlockUid b) const
  {
    return ldf_qloss_b.at(s, b);
  }
  [[nodiscard]] auto param_loss_envelope(StageUid s) const
  {
    return loss_envelope.at(s);
  }
  /// @}

private:
  // The bus reference(s), built once: `BusLPSId {object().bus}` per call
  // copied the `SingleId` (a `Name` string for name-referenced buses) on
  // every `sc.element<BusLP>(bus_sid())` of the per-stage build.
  // (`object()`, not `line()`: a deduced-return member cannot be used in
  // a default member initializer of its own class.)
  BusLPSId m_bus_a_sid_ {object().bus_a};
  BusLPSId m_bus_b_sid_ {object().bus_b};

  /// LinDistFlow columns and rows of one (scenario, stage); see
  /// `line_lindistflow.cpp`.  `flow` = the signed active flow as a
  /// weighted column sum per block.
  void add_lindistflow(
      const SystemContext& sc,
      const ScenarioLP& scenario,
      const StageLP& stage,
      LinearProblem& lp,
      const BusLP& bus_a_lp,
      const BusLP& bus_b_lp,
      const BIndexHolder<std::vector<std::pair<ColIndex, double>>>& flow,
      std::optional<ColIndex> capacity_col,
      const BIndexHolder<double>& dlr_rating);

  /// Schedule value at (s, b); nullopt when unset or not finite (a NaN /
  /// missing cell means "no limit", never 0).  ``negate`` flips PLEXOS
  /// signed ``Min *`` values into B→A magnitudes.
  [[nodiscard]] static std::optional<double> lim(const OptTBRealSched& sched,
                                                 StageUid s,
                                                 BlockUid b,
                                                 bool negate = false)
  {
    const auto v = sched.at(s, b);
    if (!v || !std::isfinite(*v)) {
      return std::nullopt;
    }
    return negate ? -*v : *v;
  }

  OptTBRealSched tmax_ba;
  OptTBRealSched tmax_ab;
  /// PLEXOS limit fields and the limit classification (``Line``); every
  /// one optional (unset / NaN cell = no limit from that field).
  OptTBRealSched min_flow;
  OptTBRealSched max_rating;
  OptTBRealSched min_rating;
  OptTBRealSched overload_max_rating;
  OptTBRealSched overload_min_rating;
  OptTBRealSched outage_max_rating;
  OptTBRealSched outage_min_rating;
  OptTBRealSched units_out;
  OptTBRealSched conductor_rating_ab;
  OptTBRealSched conductor_rating_ba;
  OptTBRealSched equipment_rating_ab;
  OptTBRealSched equipment_rating_ba;
  OptTBRealSched security_limit_ab;
  OptTBRealSched security_limit_ba;
  OptTBRealSched ste_rating_ab;
  OptTBRealSched ste_rating_ba;
  OptTBRealSched lte_rating_ab;
  OptTBRealSched lte_rating_ba;
  /// True when any rating / classified limit is set (``Line::
  /// has_rating_limits``): the line reports per-part limit duals.
  bool m_rating_limits_ {false};
  /// `bound_unset_expansion` warned for this line already.
  mutable bool m_expansion_bound_warned_ {false};
  /// True when a conductor rating is set (the default DLR target).
  bool m_has_conductor_ {false};
  /// Per-(stage, block) in-service flag (PLEXOS ``Line.Units``).  When a
  /// block resolves to ``0`` the line is open for that block: no flow
  /// column, capacity row, loss segment, balance contribution, or KVL
  /// row is emitted.  Absent ⇒ in service in every block.
  OptTBIntBoolSched in_service;
  /// Per-(scenario, stage, block) in-service flag; ``0`` opens the line
  /// in that scenario and block only (see ``Line.scenario_in_service``).
  OptSTBIntBoolSched scenario_in_service;
  OptTBRealSched tmax_normal_ba;
  OptTBRealSched tmax_normal_ab;
  OptTBRealSched tcost;
  OptTBRealSched overload_penalty;
  OptTBRealSched lossfactor;
  OptTBRealSched ldf_rating_factor;
  OptTRealSched reactance;
  OptTRealSched voltage;
  OptTRealSched resistance;
  OptTRealSched loss_envelope;
  OptTRealSched tap_ratio;
  OptTRealSched phase_shift_deg;
  OptTRealSched phase_shift_min_deg;
  OptTRealSched phase_shift_max_deg;
  OptTRealSched phase_shift_cost;
  OptTRealSched failure_rate;
  OptTRealSched repair_time;
  OptTRealSched switching_time;
  bool m_pst_controllable_ {false};
  /// The line gets a DC KVL row (`θ_a − θ_b = x_τ·f + φ`) in @p stage:
  /// Kirchhoff on, not a DC link, not a LinDistFlow branch.
  [[nodiscard]] bool has_dc_kvl(const SystemContext& sc,
                                const StageLP& stage) const;
  /// `Line.angle_max_deg` δ as flow limits [MW].  With
  /// `θ_a − θ_b = x_τ·f + φ`, `|θ_a − θ_b| ≤ δ` is
  /// `|f + φ/x_τ| ≤ δ/|x_τ|`.
  struct AngleLimit
  {
    double cap_ab {LinearProblem::DblMax};  ///< on +f (< 0: |φ| > δ)
    double cap_ba {LinearProblem::DblMax};  ///< on −f (< 0: |φ| > δ)
    double span {LinearProblem::DblMax};  ///< δ/|x_τ|
    double alpha_coef {0.0};  ///< (π/180)/x_τ [MW/deg] of the PST angle α
  };
  [[nodiscard]] AngleLimit angle_limit(const SystemContext& sc,
                                       const StageLP& stage) const;
  /// The part of `Line.angle_max_deg` that no bound of one flow direction
  /// can hold: `|f + α/x_τ| ≤ δ/|x_τ|` of a controllable PST, and the
  /// one-sided row that forces a flow against a fixed shift `|φ| > δ`.
  void add_angle_max_rows(const SystemContext& sc,
                          const ScenarioLP& scenario,
                          const StageLP& stage,
                          LinearProblem& lp,
                          const AngleLimit& limit,
                          bool may_be_unbuilt) const;
  /// Emit the controllable-PST angle columns α of one (scenario, stage)
  /// (and the optional |α| cost columns); no-op for a fixed-angle line.
  void add_phase_shift_cols(const SystemContext& sc,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp);
  /// AC correction terms of the LinDistFlow rows (`Line::ldf_*`).
  OptTBRealSched ldf_drop_offset;
  OptTBRealSched ldf_ploss_a;
  OptTBRealSched ldf_ploss_b;
  OptTBRealSched ldf_qloss_a;
  OptTBRealSched ldf_qloss_b;

  STBIndexHolder<ColIndex> flowp_cols;
  STBIndexHolder<ColIndex> flown_cols;
  STBIndexHolder<ColIndex> qflow_cols;  ///< LinDistFlow reactive flow
  STBIndexHolder<ColIndex> vsqtap_cols;  ///< LinDistFlow y = w_a/t²
  STBIndexHolder<RowIndex> vdrop_rows;  ///< LinDistFlow voltage drop
  STIndexHolder<ColIndex> m_ldf_switch_cols_;  ///< `switchable` status
  /// Angle drops for the loop rows (filled only when they are on).
  std::map<std::tuple<ScenarioUid, StageUid, BlockUid>, LdfAngle> m_ldf_angle_;
  /// Flow terms for the three-phase coupling (filled only when on).
  std::map<std::tuple<ScenarioUid, StageUid, BlockUid>, LdfPhaseTerms>
      m_ldf_phase_;
  /// Relaxed drop rows of a replacement alternative (`ldf_big_m =
  /// circuit`), re-scaled by the replaced line as alternatives register.
  struct LdfAltRows
  {
    RowIndex up {};  ///< `… + (M/C)·cap ≤ M`
    RowIndex lo {};  ///< `… − (M/C)·cap ≥ −M`
    ColIndex cap {};  ///< capacity column
    double cap_max {1.0};  ///< C
    double m_bounds {0.0};  ///< M from the w bounds (an upper limit)
    double d_max {0.0};  ///< largest |drop| through this circuit
    double rhs {0.0};  ///< drop-row RHS (−`ldf_drop_offset`) [p.u.²]
  };
  std::map<std::tuple<ScenarioUid, StageUid, BlockUid>, LdfAltRows>
      m_ldf_alt_rows_;
  /// LinDistFlow rows of one block of a non-candidate line, kept for
  /// the replacement alternatives (`Line::replaces`) that relax them.
  struct LdfReplaceRows
  {
    RowIndex drop {};  ///< the vdrop row (`≤ 0` once replaced)
    std::optional<RowIndex> drop_lo {};  ///< its `≥ 0` copy (once replaced)
    RowIndex mva_first {};  ///< first MVA polygon row (contiguous)
    int mva_count {0};  ///< number of polygon rows
    double rating {0.0};  ///< polygon RHS (or max capacity) [MVA]
    double big_m {0.0};  ///< bound of |w_a/t² − w_b| [p.u.²]
    double drop_per_mva {0.0};  ///< largest |drop| per MVA [p.u.²/MVA]
    /// Alternatives registered so far (`ldf_big_m = circuit`).
    std::vector<LdfAltRows> alts {};
    double rhs {0.0};  ///< drop-row RHS (−`ldf_drop_offset`) [p.u.²]
  };
  /// Hull-form alternative (`ldf_disjunction = hull`): its drop terms
  /// `Σ coef·col` per block, added to the replaced line's drop row.
  std::map<std::tuple<ScenarioUid, StageUid, BlockUid>,
           std::vector<std::pair<ColIndex, double>>>
      m_ldf_hull_terms_;
  /// Filled by this line's `add_lindistflow`; the alternatives that
  /// replace it, built later in `line_array`, add their α columns.
  mutable std::map<std::tuple<ScenarioUid, StageUid, BlockUid>, LdfReplaceRows>
      m_ldf_replace_rows_;
  /// Per (scenario, stage): the `Σ α ≤ 1` row over the alternatives.
  mutable std::map<std::tuple<ScenarioUid, StageUid>, RowIndex>
      m_ldf_replace_sum_rows_;
  /// In-process AC check records (`ldf_ac_check` on), the
  /// alternatives' (capacity column, 1/C_max) of a replaced line, and
  /// the AC results written by `add_to_output`.
  std::map<std::tuple<ScenarioUid, StageUid, BlockUid>, LdfAcRec> m_ldf_ac_;
  mutable std::map<std::tuple<ScenarioUid, StageUid>,
                   std::vector<std::pair<ColIndex, double>>>
      m_ldf_alt_terms_;
  mutable STBIndexHolder<double> m_iac_;
  mutable STBIndexHolder<double> m_lossac_;
  mutable STBIndexHolder<double> m_sac_;
  STBIndexHolder<AcTerms> m_ac_terms_;  ///< `ac_check` balance terms
  /// Couple this candidate's capacity column to the line it replaces.
  void add_ldf_replacement(const SystemContext& sc,
                           const ScenarioLP& scenario,
                           const StageLP& stage,
                           LinearProblem& lp,
                           ColIndex capacity_col,
                           double cap_max) const;
  /// Per-direction LINEAR loss factors, keyed identically to
  /// `flowp_cols` / `flown_cols` (`(scenario, stage) → (buid →
  /// double)`).  Populated ONLY under `LineLossesMode::linear`, where
  /// the line's loss has no explicit column: `add_to_output`
  /// reconstructs the per-cell loss as
  /// `flowp_lossfactor · primal(flowp_cols) +
  ///  flown_lossfactor · primal(flown_cols)`.  Empty (no outer key)
  /// for every other mode — making the linear `add_to_output` branch a
  /// no-op even if reached.
  STBIndexHolder<double> flowp_lossfactor;
  STBIndexHolder<double> flown_lossfactor;
  STBIndexHolder<ColIndex> flows_cols;  ///< signed flow (tangent_signed_flow)
  STBIndexHolder<std::vector<ColIndex>> flowp_seg_cols;
  STBIndexHolder<std::vector<ColIndex>> flown_seg_cols;
  /// Per-segment physical loss factors `lf_k` parallel to
  /// `flowp_seg_cols` / `flown_seg_cols` (same `(scenario, stage) →
  /// (buid → vector)` keying and same per-segment order).  Populated
  /// only under `LineLossesMode::piecewise_direct`, which has no
  /// explicit loss LP column.  `add_to_output` reconstructs the exact
  /// LP-consistent loss `Σ_k lf_k · primal(seg_col_k)` summed over BOTH
  /// directional segment sets, capturing bidirectional loss-arbitrage
  /// flow (which a `R·f²/V²`-at-net-flow approximation would hide).
  STBIndexHolder<std::vector<double>> flowp_seg_loss;
  STBIndexHolder<std::vector<double>> flown_seg_loss;
  STBIndexHolder<ColIndex> lossp_cols;
  STBIndexHolder<ColIndex> lossn_cols;
  STBIndexHolder<ColIndex> overloadp_cols;
  STBIndexHolder<ColIndex> overloadn_cols;
  STBIndexHolder<RowIndex> capacityp_rows;
  STBIndexHolder<RowIndex> capacityn_rows;
  STBIndexHolder<RowIndex> overloadp_rows;
  STBIndexHolder<RowIndex> overloadn_rows;
  /// Thermal-limit rows ``f_dir + a·ℓ_dir ≤ T_dir`` (``sending`` /
  /// ``full`` only); duals written as ``thermalp_dual`` / ``thermaln_dual``.
  STBIndexHolder<RowIndex> thermalp_rows;
  STBIndexHolder<RowIndex> thermaln_rows;

  STBIndexHolder<RowIndex> theta_rows;
  /// Controllable PST angle columns α [deg] (`phase_shift_cols_at`).
  STBIndexHolder<ColIndex> phase_shift_cols;

  /// Dynamic line rating (``Line.dlr``); nullopt when unset.
  std::optional<LineDlrLP> m_dlr_;
  STBIndexHolder<double> dlr_rating_values;
  STBIndexHolder<double> dlr_rating_emergency_values;
  STBIndexHolder<double> critical_span_values;
  STBIndexHolder<std::vector<RowIndex>> span_rows;
  STBIndexHolder<std::vector<DlrDualRef>> dlr_dual_refs;
  STBIndexHolder<LimitRef> limitp_refs;
  /// Per-block base-case hard limit (see `normal_limit`).
  STBIndexHolder<std::pair<double, double>> normal_limits;
  STBIndexHolder<LimitRef> limitn_refs;
  bool m_dlr_never_critical_logged_ {false};
  /// The LinDistFlow "ldf_q_loss_segments needs a finite rating" warning
  /// was logged for this line (once per line, not per block).
  bool m_ldf_q_loss_unrated_logged_ {false};
  /// The "boundary band without a finite rating: no export guard"
  /// warning was logged for this line (once per line).
  bool m_ldf_boundary_unrated_logged_ {false};
};

// Defined after the class: the deduced `param_*` accessors must be
// complete.  Inline (not in line_lindistflow.cpp): `ac_network.cpp`, a
// gtopt_core source, calls it and may not reach into libgtopt.
inline bool LineLP::ldf_tie(StageUid s,
                            const PlanningOptionsLP& opts,
                            const Bus& bus_a,
                            const Bus& bus_b) const
{
  return opts.ldf_branch(bus_a, bus_b)
      && opts.ldf_tie(param_resistance(s),
                      param_reactance(s),
                      param_voltage(s),
                      bus_b.voltage.value_or(1.0));
}

// Pin the data-struct constant value so an accidental rename of the
// `Line::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"Line"`).
static_assert(LineLP::Element::class_name == LPClassName {"Line"},
              "Line::class_name must remain \"Line\"");

}  // namespace gtopt
