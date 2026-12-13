// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      coherence.hpp
 * @brief     Coherence validators V1–V5: gtopt and a second tool (or a
 *            second gtopt view) simulate the SAME system
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A `CoherenceCase` holds two `CoherenceSide`s: the `reference` (the
 * gtopt planning and its LP / AC check solution) and the `candidate`
 * (the gtopt-stability `NetworkCase`, an emitted operating point read
 * back, a pf2gtopt conversion, ...).  Everything is in PHYSICAL units:
 * the network rows are the fingerprint rows (`acpf::network_rows`:
 * impedances in Ω/kV² = p.u. on 1 MVA, so a p.u. and an Ω/kV planning
 * of the same grid give the same rows), powers in MW / MVAr, inertia in
 * s on the machine base in MVA.
 *
 * Families of the "coherence" registry (integration
 * review §4.3), one per rule group, findings tagged with the rule id:
 *
 *  - `coherence_v1_network`: every AC line and bus of both sides has
 *    the same (r, x, b, tap, shift, kV) within `rel_tol`; a line listed
 *    in `repaired_lines` (network_repair_array, applied to the planning)
 *    differs with a warning only;
 *    every line the reference planning took out of plain KVL
 *    (`kvl_reclassified`: a tie or a DC link) is listed with its X, kV
 *    and flows (`V1.kvl_reclassified`, a warning: the other tool models
 *    it as an AC branch with its X); the two sides treat zero-impedance
 *    branches differently
 *    (`zero_impedance_mode`) while the network has some: a warning;
 *    `V1.rating_lost` / `V1.rating`: a line rated on one side has no
 *    rating (or the 9999 placeholder) on the other, or ratings differ by
 *    more than 0.5 MW; `V1.count`: element counts by type;
 *    `V1.reference`: every island of each side has exactly one
 *    reference bus (`V1.reference_implicit` warns where the tool picked
 *    it itself);
 *  - `coherence_v2_topology`: the same buses and lines (a DC link the
 *    candidate declares as constant injections warns), the same
 *    islands, and the candidate's slack of each island is the
 *    reference's reference bus there; p.u. lines (no voltage) without a
 *    declared base MVA: one aggregated `V2.base_implicit` warning when
 *    every side resolves the same effective base, a `V2.base` error
 *    when the bases differ or a side cannot resolve one; `V2.per_unit_extra`:
 * no R, `angle_max_deg` or `phase_shift_deg` on a p.u. line (,
 *    `reject_per_unit_extras`);
 *  - `coherence_v3_machines`: `mbase` = `rated_power`, `h` =
 *    `inertia_constant`; every unit in service in a candidate block has
 *    a dynamic model (or is listed `unmodeled`); a unit off in the
 *    reference block is not in service in the candidate; `V3.limits`
 *    pmin / pmax, `V3.unit_count`, `V3.hash` (the machine table hashes,
 *    when the unit sets differ); per side `V3.pmin_negative` (#964,
 *    warning), `V3.q_fixed` (qmin = qmax, warning) and
 *    `V3.q_without_vset` (#967, error);
 *  - `coherence_v4_operating_point`: unit P and demand P equal the
 *    reference within `p_tol_mw`; the AC − DC losses of each block
 *    below `loss_tol_mw` (a warning, the threshold is reported);
 *    `V4.total`: Σ charging, Σ shunt B / G, Σ Qd and the Z-load totals
 *    equal; `V4.zip`: the demand ZIP load compositions (`Demand.zip`)
 *    equal coefficient by coefficient; `V4.loss_range`: losses over no
 *    rating or a placeholder (#970, warning);
 *  - `coherence_v5_qv`: `vset` and the Q limits [qmin, qmax] are the
 *    same on both sides; `V5.handoff`: per unit P / Q / V of the
 *    candidate's initialised point vs the reference set-point within
 *    `handoff_tol_pu` (1e-6 p.u.); `V5.slack`: the slack's ΔP / ΔQ
 *    (a warning: the point was not AC feasible).
 *
 * All families are cheap (linear in the model size).  The registry is
 * the shared validation framework's (`check_registry.hpp`), so gtopt-
 * stability runs the same rules on its own loader output.
 */

#pragma once

#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include <gtopt/ac_network.hpp>
#include <gtopt/basic_types.hpp>
#include <gtopt/validation/check_registry.hpp>
#include <gtopt/validation/check_runner.hpp>

namespace gtopt
{
class SystemLP;
class StageLP;
}  // namespace gtopt

namespace gtopt::coherence
{

inline constexpr double k_nan = std::numeric_limits<double>::quiet_NaN();

/// Static machine data of one unit (NaN: not given).
struct MachineRow
{
  Uid uid {};
  Uid bus {};
  double mbase {k_nan};  ///< [MVA] (`InertiaProvision.rated_power` or the
                         ///< Generator's, inherited)
  double h {k_nan};  ///< [s] on mbase (`inertia_constant`, likewise)
  double vset {k_nan};  ///< [p.u.]
  double qmin {k_nan};  ///< [MVAr]
  double qmax {k_nan};  ///< [MVAr]
  double pmin {k_nan};  ///< [MW]
  double pmax {k_nan};  ///< [MW]
  int units {1};  ///< identical units the row stands for (unit-count rule)
  bool modeled {true};  ///< candidate: has a dynamic model
  /// gtopt side, where `h` came from: "inertia_provision" (set on the
  /// provision) or "generator" (inherited from the Generator).  Empty:
  /// not given / the other tool does not report it.
  std::string h_source {};
  /// Same as `h_source` for `mbase`.
  std::string mbase_source {};
};

/// Line data outside the fingerprint rows (V1 rating, V2 base, V4 loss
/// range).  NaN: not given.
struct LineData
{
  Uid uid {};
  double rating_mw {k_nan};  ///< thermal rating [MW]
  double kv {k_nan};  ///< line voltage [kV]; NaN / <= 0: a p.u. line
  double r {k_nan};  ///< resistance as given (Ω, or p.u. on a p.u. line)
  double angle_max_deg {k_nan};  ///< angle-difference limit [deg]
  double shift_deg {k_nan};  ///< phase shift [deg]
  bool losses {false};  ///< the LP models losses on the line
};

/// AC totals of a side (V4 completeness).  NaN: not given; charging and
/// bus-shunt B default to the sums over the network rows.
struct AcTotals
{
  double charging_mvar {k_nan};  ///< Σ line charging [MVAr]
  double shunt_b_mvar {k_nan};  ///< Σ bus shunt B [MVAr]
  double shunt_g_mw {k_nan};  ///< Σ bus shunt G [MW]
  double qd_mvar {k_nan};  ///< Σ demand Q [MVAr]
  double zload_p_mw {k_nan};  ///< Σ constant-impedance load P [MW]
  double zload_q_mvar {k_nan};  ///< Σ constant-impedance load Q [MVAr]
};

/// One unit at the operating-point hand-off: the set-point of the
/// reference vs the candidate's initialised value (V5).
struct HandoffRow
{
  Uid uid {};
  bool slack {false};  ///< the unit at the candidate's slack bus
  double p_ref_mw {k_nan};
  double p_init_mw {k_nan};
  double q_ref_mvar {k_nan};
  double q_init_mvar {k_nan};
  double v_ref_pu {k_nan};
  double v_init_pu {k_nan};
};

/// (scenario, stage, block) of an operating-point row.
struct BlockKey
{
  int scenario {0};
  int stage {0};
  int block {0};

  [[nodiscard]] auto operator<=>(const BlockKey&) const = default;
};

/// One unit or demand in one block.
struct PointRow
{
  BlockKey k {};
  Uid uid {};
  int status {1};  ///< units: 1 in service
  double p {k_nan};  ///< [MW]
  double q {k_nan};  ///< [MVAr]
};

/// ZIP composition of one demand (`Demand.zip`, the load model of the
/// stability hand-off).  NaN: not given.
struct ZipRow
{
  Uid uid {};
  double pz {k_nan};  ///< constant-impedance share of P [p.u.]
  double pi {k_nan};  ///< constant-current share of P [p.u.]
  double pp {k_nan};  ///< constant-power share of P [p.u.]
  double qz {k_nan};  ///< constant-impedance share of Q [p.u.]
  double qi {k_nan};  ///< constant-current share of Q [p.u.]
  double qp {k_nan};  ///< constant-power share of Q [p.u.]
};

/// Losses of one block [MW].
struct BlockLoss
{
  BlockKey k {};
  double ac_mw {k_nan};
  double dc_mw {k_nan};
};

/// A line with a reactance the planning does not model as an AC branch
/// in its KVL rows: a `tie` (|X/V²| below the tie floor or X = 0: angle
/// equality, no flow term) or a `dc` link (no KVL row).
struct KvlReclassified
{
  Uid uid {};
  std::string kind {};  ///< "tie" | "dc"
  double x_ohm {k_nan};  ///< planning X [Ω] (p.u. when kv = 0)
  double kv {0.0};  ///< line voltage [kV] (0: a p.u. line)
  double flow_lp_mw {k_nan};  ///< optional: the LP flow
  double flow_ac_mw {k_nan};  ///< optional: the AC flow at the same point
};

/// One side of the comparison.
struct CoherenceSide
{
  std::string label {};  ///< "gtopt", "stability", ...
  std::vector<acpf::NetworkRow> network {};  ///< buses + lines, physical
  std::vector<Uid> slack_buses {};  ///< reference / slack bus uids
  /// the slack buses the tool picked itself (gtopt: the first bus of an
  /// island without `reference_theta`); a V1 warning each
  std::vector<Uid> implicit_reference_buses {};
  std::vector<MachineRow> machines {};
  std::vector<PointRow> units {};
  std::vector<PointRow> demands {};
  /// the ZIP load model per demand (V4; demands with `Demand.zip` set)
  std::vector<ZipRow> zips {};
  /// how the tool treats a zero-impedance branch (`floor`, `open`,
  /// `merge`; empty: unknown) — see acpf::ZeroImpedanceMode
  std::string zero_impedance_mode {};
  /// reference DC links the candidate models as constant injections
  /// (an explicit approximation: a warning, not a missing line)
  std::vector<Uid> dc_links_as_injections {};
  /// reference: the lines the planning took out of plain KVL
  std::vector<KvlReclassified> kvl_reclassified {};
  /// V1 rating / V2 base / V4 loss range
  std::vector<LineData> lines {};
  /// V1 element counts by type ("generator", "demand", "impedance",
  /// "shunt", ...; a type one side does not count is not compared).  The
  /// buses and lines are compared one by one in V2.
  std::map<std::string, int, std::less<>> element_counts {};
  /// V2: the case declares the base of its p.u. lines (gtopt:
  /// `model_options.ac_check_base_mva` given)
  bool base_mva_declared {true};
  /// V2: the base its p.u. lines resolve to [MVA] when none is declared
  /// (gtopt: the documented default; NaN: the side cannot resolve one)
  double effective_base_mva {k_nan};
  /// V4 AC completeness
  AcTotals totals {};
};

/// Tolerances of the rules.
struct CoherenceTolerances
{
  double rel_tol {1e-9};  ///< V1 / V3 / V5 relative
  double abs_tol {1e-12};  ///< V1 / V3 / V5 absolute (zeros)
  double p_tol_mw {1e-6};  ///< V4 [MW]
  double loss_tol_mw {std::numeric_limits<double>::infinity()};  ///< V4
  /// V1 / V4: a rating at or above this is a "no rating" placeholder
  double rating_sentinel_mw {9999.0};
  double rating_tol_mw {0.5};  ///< V1 rating difference [MW]
  double total_rel_tol {1e-6};  ///< V4 totals, relative
  double total_abs_tol {1e-3};  ///< V4 totals, absolute [MW / MVAr]
  double handoff_tol_pu {1e-6};  ///< V5 hand-off mismatch [p.u.]
  double s_base_mva {100.0};  ///< V5 p.u. base [MVA]
  /// V2: reject R, angle limits and phase shift on p.u. lines
  /// (they are applied on the wrong base)
  bool reject_per_unit_extras {true};
};

struct CoherenceCase
{
  CoherenceSide reference {};
  CoherenceSide candidate {};
  CoherenceTolerances tol {};
  std::vector<Uid> repaired_lines {};  ///< accepted V1 differences
  std::vector<BlockLoss> losses {};  ///< V4, from the AC check
  std::vector<HandoffRow> handoff {};  ///< V5, from the candidate's init
};

/// Family names, in registration order.
inline constexpr std::string_view k_family_v1 = "coherence_v1_network";
inline constexpr std::string_view k_family_v2 = "coherence_v2_topology";
inline constexpr std::string_view k_family_v3 = "coherence_v3_machines";
inline constexpr std::string_view k_family_v4 = "coherence_v4_operating_point";
inline constexpr std::string_view k_family_v5 = "coherence_v5_qv";

/// `a` and `b` equal within the tolerances (two NaN are equal).
[[nodiscard]] bool same_value(double a,
                              double b,
                              const CoherenceTolerances& tol) noexcept;

/// SHA-256 of the (uid, pmin, pmax, qmin, qmax, vset, h, mbase, units)
/// table of @p side, by uid, every number `{:.9e}` (V3.hash).
[[nodiscard]] std::string machine_table_sha256(const CoherenceSide& side);

/// The coherence registry (V1–V5, all cheap).
[[nodiscard]] const CheckRegistry<CoherenceCase>& coherence_registry();

/// Run V1–V5 on @p c.
[[nodiscard]] ValidationResult validate_coherence(
    CoherenceCase& c, const CheckRunOptions& opts = {});

/// The gtopt side of @p stage: the network rows (`acpf::network_rows`
/// on @p pu_base_mva), the reference buses, and every active generator
/// with its vset / Q limits and the `InertiaProvision` mbase / H.
[[nodiscard]] CoherenceSide gtopt_side(const SystemLP& system,
                                       const StageLP& stage,
                                       double pu_base_mva);

}  // namespace gtopt::coherence
