/**
 * @file      cuopt_presolve_default.hpp
 * @brief     The presolver the cuOpt plugin selects by default, per version
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * cuOpt's default presolver for LPs is PSLP.  In cuOpt 26.10.1 PSLP drops
 * a row that is infeasible at its implied bounds and reports the LP
 * OPTIMAL (`cases/lng_econ_room_hard_infeasible`: "Optimal 5520000" where
 * HiGHS and CPLEX say infeasible; internal #1082).  cuOpt 26.12 ships
 * PSLP 0.3.1, which returns INFEASIBLE on the same LPs.
 *
 * PAPILO is no way out: with PAPILO, PDLP + crossover crashes inside
 * `cuOptSolve` (SIGSEGV, 26.10.1 and 26.12 alike, on the IEEE-118 and VAD
 * LPs), and a CONCURRENT solve returns PDLP's result whenever PDLP wins
 * the race.  So LPs run:
 *   - cuOpt < 26.12: presolve OFF (correct on every LP of the inventory);
 *   - cuOpt >= 26.12: PSLP.
 * MIPs keep cuOpt's default (PAPILO), which has no crossover step.
 *
 * "26.12" means the final release: the plugin compares the version from
 * cuopt_gate_version() (cuopt_version.hpp), so a 26.12.0 pre-release such
 * as the 26.12.0a93 nightly keeps presolve OFF.  `cuOptGetVersion` exposes
 * no pre-release tag; the plugin reads it from the wheel's VERSION file and
 * gates as final when that file is missing (conda / source installs).
 *
 * A `presolve` pair in cuopt.cfg / cuopt.prm is applied after these
 * defaults, so it would silently undo them: `presolve 2` (PSLP) brings back
 * the infeasible-reported-OPTIMAL LPs of #1082 before 26.12,
 * `presolve 1` (PAPILO) crashes PDLP + crossover, and any presolve makes
 * the 26.12 lone barrier return a non-vertex (#1093).
 * cuopt_prm_presolve_decision() refuses such a pair for an LP whenever the
 * policy runs presolve OFF (warned once); MIPs and `presolve 0` pass.
 *
 * Header-only and free of cuOpt headers (the plugin static_asserts that the
 * codes below match cuOpt's `constants.h`), so the policy is unit-tested on
 * any host.
 */

#pragma once

#include <format>
#include <string>
#include <string_view>

#include <gtopt/cuopt_barrier_interior.hpp>

namespace gtopt
{

/// cuOpt `CUOPT_PRESOLVE_DEFAULT`.
inline constexpr int k_cuopt_presolve_default = -1;
/// cuOpt `CUOPT_PRESOLVE_OFF`.
inline constexpr int k_cuopt_presolve_off = 0;
/// cuOpt `CUOPT_PRESOLVE_PSLP`.
inline constexpr int k_cuopt_presolve_pslp = 2;

/// First cuOpt release whose PSLP detects infeasible-at-implied-bounds rows.
inline constexpr int k_cuopt_pslp_fix_major = 26;
inline constexpr int k_cuopt_pslp_fix_minor = 12;

/// The `CUOPT_PRESOLVE` value the plugin sets when presolve is enabled and
/// no MIP start / warm start forces it off.
[[nodiscard]] constexpr int cuopt_default_presolve(bool is_mip,
                                                   int major,
                                                   int minor) noexcept
{
  if (is_mip) {
    return k_cuopt_presolve_default;
  }
  const bool pslp_fixed = major > k_cuopt_pslp_fix_major
      || (major == k_cuopt_pslp_fix_major && minor >= k_cuopt_pslp_fix_minor);
  return pslp_fixed ? k_cuopt_presolve_pslp : k_cuopt_presolve_off;
}

/// What the plugin does with a `presolve` pair of cuopt.cfg / cuopt.prm.
enum class CuOptPrmPresolve
{
  keep,  ///< forwarded to cuOpt
  refused_pslp_unfixed,  ///< LP on cuOpt < 26.12: presolve stays OFF
  refused_barrier_vertex,  ///< lone-barrier LP on >= 26.12: presolve OFF
};

/**
 * Decides on a tuning-file `presolve` value (already translated to cuOpt's
 * integer code, e.g. "2") for a solve with cuOpt method @p method on the
 * gate version @p major.@p minor (cuopt_gate_version()).  `0` (off) and
 * MIPs always pass; for an LP, a non-zero value is refused whenever the
 * version policy runs that LP with presolve OFF:
 *   - cuopt_barrier_presolve_off(): the lone barrier of cuOpt >= 26.12
 *     returns the vertex only without presolve;
 *   - cuopt_default_presolve() == OFF: cuOpt < 26.12, whose PSLP reports
 *     infeasible LPs OPTIMAL and whose PAPILO crashes PDLP + crossover.
 */
[[nodiscard]] constexpr CuOptPrmPresolve cuopt_prm_presolve_decision(
    std::string_view prm_value,
    bool is_mip,
    int method,
    int major,
    int minor) noexcept
{
  if (is_mip || prm_value == "0") {
    return CuOptPrmPresolve::keep;
  }
  if (cuopt_barrier_presolve_off(method, /*is_mip=*/false, major, minor)) {
    return CuOptPrmPresolve::refused_barrier_vertex;
  }
  if (cuopt_default_presolve(/*is_mip=*/false, major, minor)
      == k_cuopt_presolve_off)
  {
    return CuOptPrmPresolve::refused_pslp_unfixed;
  }
  return CuOptPrmPresolve::keep;
}

/// The one-time warning for a refused tuning-file `presolve` (empty for
/// `keep`).  @p version is the cuOpt version as text, e.g. "26.10.1".
[[nodiscard]] inline std::string cuopt_prm_presolve_message(
    CuOptPrmPresolve decision,
    std::string_view prm_value,
    std::string_view version)
{
  switch (decision) {
    case CuOptPrmPresolve::keep:
      return {};
    case CuOptPrmPresolve::refused_pslp_unfixed:
      return std::format(
          "cuOpt {}: cuopt.cfg/.prm 'presolve {}' ignored for LPs: before "
          "cuOpt 26.12 (final) PSLP reports infeasible LPs OPTIMAL "
          "(#1082) and PAPILO crashes PDLP + crossover; LPs run "
          "presolve OFF",
          version,
          prm_value);
    case CuOptPrmPresolve::refused_barrier_vertex:
      return std::format(
          "cuOpt {}: cuopt.cfg/.prm 'presolve {}' ignored for this "
          "lone-barrier LP: cuOpt's barrier returns the crossover vertex "
          "only with presolve OFF (#1093)",
          version,
          prm_value);
  }
  return {};
}

}  // namespace gtopt
