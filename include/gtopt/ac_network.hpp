/**
 * @file      ac_network.hpp
 * @brief     The one planning → AC network conversion (Ω/kV → p.u.)
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every AC consumer of a gtopt planning (the AC check, the AC-OPF and
 * gtopt-stability's load flow) builds its `acpf::Network` from the
 * planning through this file, so the same lines, bases and π models
 * reach all of them (D-items of the integration review).
 *
 * Units.  The planning carries physical values: `Line.resistance` /
 * `reactance` [Ω] with `Line.voltage` [kV], or per unit on
 * `pu_base_mva` (`ac_check_base_mva`) when the line has no `voltage`;
 * `Line.shunt_q` [MVAr at nominal voltage] (the total π charging);
 * `Bus.shunt_q` [MVAr at 1 p.u.].  The result is per unit on
 * `s_base_mva`:
 *
 *   z_pu = Z / z_base,  z_base = V² / S_base        (line with voltage)
 *                       z_base = pu_base / S_base   (p.u. line)
 *   b_pu = shunt_q / S_base
 *
 * S_base = 1 MVA reproduces the historical AC check / AC-OPF numbers
 * bit for bit (the division by 1.0 is exact); gtopt-stability passes
 * its own `s_base` (100 MVA by default).
 *
 * Lines whose reactance classifies as a DC link
 * (`classify_line_reactance == dc`) are not AC branches: their LP flow
 * stays an injection for every AC consumer.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/ac_power_flow.hpp>
#include <gtopt/basic_types.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{
struct Bus;
class SystemLP;
class StageLP;
class LineLP;
class PlanningOptionsLP;
}  // namespace gtopt

namespace gtopt::acpf
{

/// Power bases of the conversion.
// `ZeroImpedanceMode` (floor / open / merge) lives in ac_power_flow.hpp:
// `floor` / `open` keep a zero-impedance branch in `branches` (only the
// stamp differs); `merge` collapses its buses (the smallest index), drops
// the branches and records the map in `SystemNetwork::bus_map`.

struct NetworkBase
{
  /// Power base of the produced per-unit values [MVA] (1 = the AC
  /// check / AC-OPF convention, 100 = the usual stability base).
  double s_base_mva {1.0};
  /// Base of the planning impedances given without `Line.voltage`
  /// (already per unit) [MVA]: `model_options.ac_check_base_mva`.
  double pu_base_mva {100.0};
  /// Zero-impedance branches: `floor` / `open` keep them (the stamp
  /// decides), `merge` collapses their buses (see ZeroImpedanceMode):
  /// the LP's zero-impedance ties (`LineBranch::tie`, the one
  /// classification `PlanningOptionsLP::classify_line_reactance`) and
  /// any branch with |z| < k_min_branch_z.
  ZeroImpedanceMode zero_impedance {ZeroImpedanceMode::floor};
};

/// Impedance base [Ω per p.u.] of a line of nominal voltage `vkv` [kV]
/// (unset / non-positive: a per-unit line on `base.pu_base_mva`).
[[nodiscard]] constexpr double impedance_base(std::optional<double> vkv,
                                              const NetworkBase& base) noexcept
{
  const double z =
      vkv.has_value() && *vkv > 0.0 ? *vkv * *vkv : base.pu_base_mva;
  return z / base.s_base_mva;
}

/// Bus index of the planning buses (the `SystemLP` bus order), by uid or
/// by name.
class BusIndex
{
public:
  BusIndex() = default;
  explicit BusIndex(const SystemLP& system);

  /// Index of a bus referenced by uid or name (−1: unknown).
  [[nodiscard]] int operator()(const SingleId& id) const;
  [[nodiscard]] std::size_t size() const noexcept { return m_uids_.size(); }
  [[nodiscard]] const std::vector<Uid>& uids() const noexcept
  {
    return m_uids_;
  }

private:
  std::map<Uid, int> m_by_uid_ {};
  std::map<std::string, int> m_by_name_ {};
  std::vector<Uid> m_uids_ {};
};

/// One AC branch of a stage: a planning line with a reactance.
struct LineBranch
{
  std::size_t line {};  ///< index into `SystemLP::elements<LineLP>()`
  Branch br {};  ///< π model, per unit on `NetworkBase::s_base_mva`
  double vkv {1.0};  ///< nominal voltage [kV] (1 for a p.u. line)
  /// the LP treats the line as a zero-impedance tie (θ_a − θ_b = φ, no
  /// flow term): `classify_line_reactance` returns `LineKvlKind::tie`;
  /// a LinDistFlow branch: `LineLP::ldf_tie` (w_a/t² = w_b, no drop term)
  bool tie {false};
  /// the planning's end buses (`br.from` / `br.to` before a merge)
  int orig_from {-1};
  int orig_to {-1};
};

/// The π branch of one active line at `stage` between buses `from` and
/// `to`, nullopt for a DC link.  Per unit on `base`.
[[nodiscard]] std::optional<Branch> line_branch(const LineLP& line,
                                                const StageLP& stage,
                                                const PlanningOptionsLP& opts,
                                                int from,
                                                int to,
                                                const NetworkBase& base);

/// The stage's AC network of a planning: buses in `SystemLP` order, the
/// active AC branches and the bus shunts.  Loads, generation and
/// setpoints are per block and stay with each consumer.
struct SystemNetwork
{
  BusIndex buses {};
  std::vector<LineBranch> branches {};
  /// Shunt susceptance per bus [p.u. on s_base] (`Bus.shunt_q`).
  std::vector<double> b_shunt {};
  /// Shunt conductance per bus [p.u. on s_base] (consumed at 1 p.u.);
  /// zero from a planning, which has no bus conductance field yet.
  std::vector<double> g_shunt {};
  NetworkBase base {};
  /// Zero-impedance branches found (|z| < k_min_branch_z on s_base),
  /// kept or merged according to `base.zero_impedance`.
  std::size_t zero_impedance_branches {0};
  /// `merge` only: bus index → the index of the bus it was merged into
  /// (itself when not merged); empty otherwise.  The shunts of a merged
  /// bus move to its representative; injections must be mapped through
  /// it by the caller.
  std::vector<int> bus_map {};
  /// `merge` only: the merged branches (out of `branches`), with their
  /// planning ends in `orig_from` / `orig_to`; their flow is the bus
  /// balance of the buses they join (`merged_tie_flows`).
  std::vector<LineBranch> merged {};
};

/// True when the LP treats @p line as a zero-impedance tie at @p stage
/// (the one tie test of the LP, the AC check and the network merge).
[[nodiscard]] bool is_lp_tie(const LineLP& line,
                             const StageLP& stage,
                             const PlanningOptionsLP& opts);

/// Same, for a line between @p bus_a and @p bus_b: a LinDistFlow branch
/// (`PlanningOptionsLP::ldf_branch`) is a tie when its LinDistFlow rows
/// collapse it (`LineLP::ldf_tie`, R and X both below the tie floor),
/// any other line when `is_lp_tie` above says so.
[[nodiscard]] bool is_lp_tie(const LineLP& line,
                             const StageLP& stage,
                             const PlanningOptionsLP& opts,
                             const Bus& bus_a,
                             const Bus& bus_b);

/// Flows [same unit as the inputs] a → b of the @p merged branches of
/// a `merge` network (`SystemNetwork::merged`, `bus_map`), from the balance of
/// their planning buses: @p net_out[i] is what bus i sends into the merged
/// branches (its injection minus its flows out over the kept branches).  Per
/// group of merged buses the branches of a spanning tree carry the subtree
/// sums; a branch closing a loop of merged branches is flagged in @p loop
/// (when given).  Its flow is not determined by the balances: without
/// @p weight it carries 0; with @p weight (one rating per merged branch,
/// `model_options.tie_cycle_mode = split`) the circulation of every loop
/// is the one of the LP split rows (`kirchhoff::tie_cycle`):
/// `Σ_{e ∈ C} ε_e f_e / w_e = 0`, i.e. the flows of a network with
/// impedances ∝ 1 / w_e (parallel ties share in proportion to their
/// ratings).  A group with an unbounded rating uses equal weights; one
/// with a zero / negative rating keeps the 0 rule.
[[nodiscard]] std::vector<double> merged_tie_flows(
    std::span<const int> bus_map,
    std::span<const LineBranch> merged,
    std::span<const double> net_out,
    std::vector<char>* loop = nullptr,
    std::span<const double> weight = {});

/// True when @p br is a zero-impedance branch (|z| < k_min_branch_z).
[[nodiscard]] bool is_zero_impedance(const Branch& br) noexcept;

/// The one planning → AC conversion (see the file comment).  Lines out
/// of the stage, with an unknown end bus, or with both ends on one bus
/// are left out, like DC links.
[[nodiscard]] SystemNetwork network_from_system(const SystemLP& system,
                                                const StageLP& stage,
                                                const NetworkBase& base);

/// One row of the canonical network table of a stage (the input of
/// `network_fingerprint`).  Physical, convention-free units: series
/// r / x in Ω/kV² (= per unit on 1 MVA: the same number for a line in
/// Ω on its kV and for one in p.u. on any base), the π charging b in
/// MVAr at nominal voltage, tap [-], shift [deg], bus kV and bus shunt
/// in MVAr at 1 p.u.
struct NetworkRow
{
  std::string kind {};  ///< "bus", "ac" (AC branch) or "dc" (DC link)
  Uid uid {};
  Uid bus_a {};  ///< ac / dc: end buses (uids); bus: 0
  Uid bus_b {};
  double r {0.0};  ///< [Ω/kV²]
  double x {0.0};  ///< [Ω/kV²]
  double b {0.0};  ///< ac: line charging; bus: shunt [MVAr]
  double tap {1.0};
  double shift_deg {0.0};
  /// bus nominal voltage [kV] (0: unknown); 0 on lines, whose kV is
  /// already folded into r / x (a p.u. line has none)
  double kv {0.0};
};

/// THE row builder of the network fingerprint (gtopt-network-v1): one
/// AC branch from per-unit values on @p s_base_mva (r, x / s_base, b ·
/// s_base: Ω/kV² and MVAr; @p shift_rad in degrees).  `network_rows`
/// uses it on 1 MVA, gtopt-stability on its own base; no tool converts
/// the units itself (review DUP-2).
[[nodiscard]] NetworkRow branch_row_per_unit(
    Uid uid, Uid bus_a, Uid bus_b, const Branch& br, double s_base_mva);

/// One bus row: the shunt @p b_shunt_pu on @p s_base_mva (MVAr) and the
/// nominal @p kv (0: unknown).
[[nodiscard]] NetworkRow bus_row_per_unit(Uid uid,
                                          double b_shunt_pu,
                                          double kv,
                                          double s_base_mva);

/// One DC link row (no impedance).
[[nodiscard]] NetworkRow dc_row(Uid uid, Uid bus_a, Uid bus_b);

/// The reactive generation of a bus split among its voltage-holding
/// units (review DUP-3) — THE split of gtopt (the AC
/// check's operating point) and gtopt-stability (which reads the
/// per-unit Q of the point and never splits on its own):
///
///  - only the units that hold the voltage take part (PV / slack units
///    in service and built); a PQ unit keeps its scheduled Q, which the
///    caller has already taken out of @p q_bus;
///  - every unit at the same fraction of its range at its P,
///    q_u = lo_u + f·(hi_u − lo_u), f = (q_bus − Σlo)/Σ(hi − lo);
///  - f is NOT clamped: the parts always sum to @p q_bus, so the point
///    stays the solved power flow; `beyond_limits` says f ∉ [0, 1] (the
///    bus total itself is outside the units' summed range);
///  - a unit with an unbounded range, or a zero total width: equal parts.
struct BusQSplit
{
  std::vector<double> q {};  ///< per unit [same unit as q_bus]
  bool beyond_limits {false};
};

/// @p ranges: (lo, hi) of each holding unit at its P (±inf: unbounded).
[[nodiscard]] BusQSplit split_bus_q(
    double q_bus, std::span<const std::pair<double, double>> ranges);

/// The allocation-free split (the hot path of the stability rebind and
/// the AC check): writes the per-unit Q into @p q_out and returns
/// `beyond_limits`.  Same arithmetic, same order as the vector version
/// (which wraps it), so both give the same bits.
///
/// Precondition: `q_out.size() == ranges.size()`.  It is checked: on a
/// mismatch nothing is split, every element of @p q_out is set to NaN
/// and the result is `true` (beyond limits), so a misuse never passes
/// as a valid split.
[[nodiscard]] bool split_bus_q(
    double q_bus,
    std::span<const std::pair<double, double>> ranges,
    std::span<double> q_out) noexcept;

/// Significant digits of a hashed number (`canonical_row`).
inline constexpr int k_network_row_digits = 7;

/// The canonical rows of `stage`: buses by uid, then AC branches and DC
/// links by line uid (lines inactive in the stage are left out).
[[nodiscard]] std::vector<NetworkRow> network_rows(const SystemLP& system,
                                                   const StageLP& stage,
                                                   double pu_base_mva);

/// The canonical text of one row (the hashed bytes), e.g.
/// `ac 7 1 2 1.000000e-04 1.000000e-03 2.000000e+01 1.000000e+00
/// 0.000000e+00 0.000000e+00`: kind, uids, then every number rounded to
/// `k_network_row_digits` = 7 significant digits (`{:.6e}`, −0 written
/// 0).  Rounding is not a tolerance: a value within the round-trip noise
/// of a rounding edge still flips.  The two defences are (1) every tool
/// builds its rows with the builders above, from its own canonical
/// inputs, so the only noise left is the p.u. ↔ Ω/kV² conversion of
/// the inputs (a few ulp), and (2) 7 digits put that noise ~10⁹ times
/// below the rounding step: measured 0 flips in 2·10⁵ random Ω ↔ p.u.
/// round trips (`test_ac_network.cpp`), against 1·10⁻⁶ per value at the
/// former 10 digits.  Differences below 1e-6 relative are left to the
/// coherence rule V1 (`rel_tol` 1e-9), which compares the numbers.
[[nodiscard]] std::string canonical_row(const NetworkRow& row);

/// Network fingerprint of a stage.
struct NetworkFingerprint
{
  std::string sha256 {};  ///< hex SHA-256 of the canonical text
  std::size_t buses {0};
  std::size_t ac_lines {0};
  std::size_t dc_lines {0};
  /// AC branches with zero impedance (|z| < k_min_branch_z in Ω/kV²):
  /// metadata, not hashed — the hash is the data, the mode is how a
  /// tool treats them (recorded by the caller)
  std::size_t zero_impedance_branches {0};
};

/// SHA-256 of `"gtopt-network-v1\n"` followed by `canonical_row(r) +
/// "\n"` for every row of `network_rows` (P0-5).
/// Recomputable from the rows alone (`gtopt_check_fingerprint network`).
[[nodiscard]] NetworkFingerprint network_fingerprint(const SystemLP& system,
                                                     const StageLP& stage,
                                                     double pu_base_mva);

/// Header line of the canonical text.
inline constexpr std::string_view k_network_fingerprint_header =
    "gtopt-network-v1";

}  // namespace gtopt::acpf
