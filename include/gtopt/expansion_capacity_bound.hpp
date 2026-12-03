/**
 * @file      expansion_capacity_bound.hpp
 * @brief     Finite fallback bound of an unbounded expansion line
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A line marked for expansion (`expcap`·`expmod` > 0) with `capacity`
 * unset has no fixed capacity: what it carries is limited only by its
 * expansion decision.  Where the formulation needs a FINITE number for
 * that limit (today only the `C_max` of the disjunctive candidate KVL,
 * `model_options.candidate_line_kvl_disjunctive`) and the expansion
 * itself gives none, gtopt uses the loadability of one circuit at the
 * line's voltage, else a fixed fallback
 * (`model_options.expansion_capacity_bound_mode`,
 * `model_options.default_expansion_capacity_bound`).
 *
 * Loadability by voltage: `3 · SIL(kV)`.
 *
 * - SIL (surge impedance loading, `V² / Z_c`) per voltage class:
 *   P. Kundur, *Power System Stability and Control*, McGraw-Hill 1994,
 *   ch. 6, Table 6.1 (230 kV 140 MW, 345 kV 425 MW, 500 kV 1000 MW,
 *   765 kV 2300 MW); the sub-transmission classes are `V² / Z_c` with
 *   the typical single-conductor `Z_c ≈ 375–400 Ω` of the same table.
 * - The multiple 3 is the short-line (≤ 80 km) end of the St. Clair
 *   curve: H. P. St. Clair, "Practical concepts in capability and
 *   performance of transmission lines", AIEE Trans. PAS 72(2), 1953,
 *   pp. 1152–1157; analytical form in R. D. Dunlop, R. Gutman,
 *   P. P. Marchenko, "Analytical development of loadability
 *   characteristics for EHV and UHV transmission lines", IEEE Trans.
 *   PAS-98(2), 1979, pp. 606–617 (DOI 10.1109/TPAS.1979.319410).
 *   Longer lines are limited lower (≈ 1.0–2.0·SIL), so 3·SIL is the
 *   largest load one circuit of the class carries: as a bound of an
 *   unknown-length line it never cuts off a physically possible
 *   single-circuit build, while staying orders of magnitude below an
 *   "infinite" sentinel.
 *
 * Why SIL × St. Clair and not a thermal-rating table: the bound is a
 * stability-type limit of the corridor, it scales with `V²` like the
 * physics, and the source table is the textbook one; thermal ratings
 * depend on the conductor and bundle, which an unset `capacity` does not
 * tell.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>

#include <gtopt/line_enums.hpp>

namespace gtopt
{

/// A `capainst` upper bound at or above this [MW] counts as "no finite
/// expansion limit" (the solver-infinity convention, e.g. CPLEX 1e20):
/// `expcap`·`expmod` or `capmax` given as an "unlimited" sentinel.
inline constexpr double expansion_unbounded_threshold = 1e20;

/// One point of the SIL table: nominal kV → SIL [MW].
struct SilPoint
{
  double kv;
  double sil_mw;
};

/// Surge impedance loading per voltage class (see the file header).
inline constexpr auto sil_table = std::to_array<SilPoint>({
    {.kv = 66.0, .sil_mw = 11.0},
    {.kv = 69.0, .sil_mw = 12.0},
    {.kv = 110.0, .sil_mw = 31.0},
    {.kv = 115.0, .sil_mw = 34.0},
    {.kv = 138.0, .sil_mw = 48.0},
    {.kv = 154.0, .sil_mw = 60.0},
    {.kv = 220.0, .sil_mw = 129.0},
    {.kv = 230.0, .sil_mw = 140.0},
    {.kv = 345.0, .sil_mw = 425.0},
    {.kv = 500.0, .sil_mw = 1000.0},
    {.kv = 765.0, .sil_mw = 2300.0},
});

/// St. Clair loadability multiple of a short line (≤ 80 km).
inline constexpr double st_clair_short_line_multiple = 3.0;

/// SIL [MW] at @p kv: linear between table points; below the first and
/// above the last point it scales with `V²` from the end point (SIL =
/// V²/Z_c).  @p kv must be > 0.
[[nodiscard]] constexpr double surge_impedance_loading_mw(double kv) noexcept
{
  const auto& lo = sil_table.front();
  const auto& hi = sil_table.back();
  if (kv <= lo.kv) {
    return lo.sil_mw * (kv / lo.kv) * (kv / lo.kv);
  }
  if (kv >= hi.kv) {
    return hi.sil_mw * (kv / hi.kv) * (kv / hi.kv);
  }
  const auto it = std::ranges::upper_bound(sil_table, kv, {}, &SilPoint::kv);
  const auto& b = *it;
  const auto& a = *(it - 1);
  return a.sil_mw + ((b.sil_mw - a.sil_mw) * (kv - a.kv) / (b.kv - a.kv));
}

/// Loadability bound of one circuit [MW]: `3 · SIL(kv)`.
[[nodiscard]] constexpr double loadability_bound_mw(double kv) noexcept
{
  return st_clair_short_line_multiple * surge_impedance_loading_mw(kv);
}

/// A voltage counts as a known nominal kV when > 1 (1.0 is the per-unit
/// convention of `Line.voltage`).
[[nodiscard]] constexpr std::optional<double> known_kv(
    std::optional<double> v) noexcept
{
  return (v && *v > 1.0) ? v : std::nullopt;
}

/// The kV of an expansion line: `Line.voltage` when known, else the
/// lower kV of its two buses (a transformer when they differ), else the
/// one known bus kV.
struct LineKv
{
  std::optional<double> kv {};
  bool transformer {false};  ///< bus kVs differ: the lower one is used
  bool from_line {false};  ///< taken from `Line.voltage`
};

[[nodiscard]] constexpr LineKv expansion_line_kv(
    std::optional<double> line_kv,
    std::optional<double> bus_a_kv,
    std::optional<double> bus_b_kv) noexcept
{
  if (const auto v = known_kv(line_kv)) {
    return {.kv = v, .from_line = true};
  }
  const auto a = known_kv(bus_a_kv);
  const auto b = known_kv(bus_b_kv);
  if (a && b) {
    return {.kv = std::min(*a, *b), .transformer = *a != *b};
  }
  return {.kv = a ? a : b};
}

/// Where an expansion bound came from.
enum class ExpansionBoundSource : uint8_t
{
  voltage,  ///< 3·SIL at the line kV
  no_kv_fallback,  ///< by_voltage without a known kV
  fixed,  ///< mode fixed
};

struct ExpansionBound
{
  double mw {};
  ExpansionBoundSource source {ExpansionBoundSource::fixed};
  LineKv kv {};
};

/// The finite bound for an expansion line, or nullopt under `off`.
[[nodiscard]] constexpr std::optional<ExpansionBound> expansion_capacity_bound(
    ExpansionCapacityBoundMode mode,
    double fallback_mw,
    std::optional<double> line_kv,
    std::optional<double> bus_a_kv,
    std::optional<double> bus_b_kv) noexcept
{
  switch (mode) {
    case ExpansionCapacityBoundMode::off:
      return std::nullopt;
    case ExpansionCapacityBoundMode::fixed:
      return ExpansionBound {.mw = fallback_mw};
    case ExpansionCapacityBoundMode::by_voltage:
      break;
  }
  const auto kv = expansion_line_kv(line_kv, bus_a_kv, bus_b_kv);
  if (!kv.kv) {
    return ExpansionBound {
        .mw = fallback_mw,
        .source = ExpansionBoundSource::no_kv_fallback,
    };
  }
  return ExpansionBound {
      .mw = loadability_bound_mw(*kv.kv),
      .source = ExpansionBoundSource::voltage,
      .kv = kv,
  };
}

}  // namespace gtopt
