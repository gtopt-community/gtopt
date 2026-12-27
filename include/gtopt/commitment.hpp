/**
 * @file      commitment.hpp
 * @brief     Unit commitment data for generator on/off scheduling
 * @date      Tue Apr  8 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defines the Commitment structure which specifies unit commitment parameters
 * for a generator: startup/shutdown costs, no-load cost, minimum up/down
 * times, and initial conditions.  Each Commitment entry links to exactly one
 * Generator via a foreign key, or — a *configuration commitment* — to
 * several generators through `members`: the fuel / contract variants of
 * one physical unit share ONE on/off status (see `CommitmentMember`).
 *
 * Commitment constraints are only enforced on stages marked as chronological.
 * On non-chronological stages (e.g. duration-weighted representative blocks)
 * the commitment is silently skipped and the generator dispatches normally.
 *
 * ### JSON Example
 * ```json
 * {
 *   "uid": 1,
 *   "name": "thermal1_uc",
 *   "generator": "thermal1",
 *   "startup_cost": 5000,
 *   "shutdown_cost": 1000,
 *   "noload_cost": 50,
 *   "min_up_time": 4,
 *   "min_down_time": 2,
 *   "initial_status": 1,
 *   "initial_hours": 8
 * }
 * ```
 *
 * Configuration commitment (one status for the fuel variants of a unit):
 * ```json
 * {
 *   "uid": 2,
 *   "name": "NEHUENCO_1",
 *   "members": [
 *     {"generator": "NEHUENCO_1_TG_DIE", "pmin": 120},
 *     {"generator": "NEHUENCO_1_GNL_A", "pmin": 150}
 *   ],
 *   "startup_cost": 8000,
 *   "min_up_time": 4,
 *   "min_down_time": 4
 * }
 * ```
 *
 * Machine commitment (a gas or steam turbine that several operating
 * configurations of a combined cycle use): its status is the sum of the
 * statuses of these configurations, which carry the energy:
 * ```json
 * {
 *   "uid": 3,
 *   "name": "TG1",
 *   "status_sum": [
 *     {"commitment": "TG1_open"},
 *     {"commitment": "TG1_TV_closed"}
 *   ],
 *   "startup_cost": 12000,
 *   "min_up_time": 6
 * }
 * ```
 *
 * @see CommitmentLP for the LP formulation (three-bin u/v/w)
 * @see Generator for the linked generation unit
 */

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/enum_option.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/transition_integrality.hpp>

namespace gtopt
{

/// Scope of ``Commitment::max_starts`` — defines the rolling time window
/// over which the LP cap ``Σ startup ≤ max_starts`` is enforced.  Mirrors
/// PLEXOS's per-Generator ``Max Starts {Hour|Day|Week|Month|Year}``
/// properties (prop_id 203..207); the longer per-month / per-year scopes
/// collapse to ``Horizon`` here because a typical gtopt stage is shorter
/// than a month.  See ``Commitment::max_starts`` docstring for the full
/// LP-row emission rule.
enum class StartsScope : std::uint8_t
{
  Hour = 0,  ///< One LP row per single-period window
  Day = 1,  ///< One LP row per 24h cumulative-duration window
  Week = 2,  ///< One LP row per 7×24h window (CEN PCP target)
  Horizon = 3,  ///< One LP row per stage; default + collapse-target
                ///< for per-month / per-year PLEXOS scopes
};

inline constexpr auto starts_scope_entries =
    std::to_array<EnumEntry<StartsScope>>({
        {.name = "hour", .value = StartsScope::Hour},
        {.name = "day", .value = StartsScope::Day},
        {.name = "week", .value = StartsScope::Week},
        {.name = "horizon", .value = StartsScope::Horizon},
        // Aliases for the longer PLEXOS scopes that we collapse to
        // Horizon — kept so a JSON faithfully transcribed from PLEXOS
        // parses without surfacing a misleading "expected: hour, day,
        // week, horizon" error.
        {.name = "month", .value = StartsScope::Horizon, .is_alias = true},
        {.name = "year", .value = StartsScope::Horizon, .is_alias = true},
    });

[[nodiscard]] constexpr auto enum_entries(StartsScope) noexcept
{
  return std::span {starts_scope_entries};
}

/// Two-shape scope value for ``Commitment::starts_scope``:
///
///   * ``Name``  — a NamedEnum entry: ``"hour" | "day" | "week" |
///                 "horizon"`` (also ``"month" | "year"`` aliasing to
///                 Horizon).  Convenient + PLEXOS-faithful.
///   * ``Int``   — an explicit window length in HOURS (e.g. ``48`` for
///                 a 2-day window, ``336`` for a fortnight, ``720`` for
///                 a calendar month).  Lets users express arbitrary
///                 rolling windows the NamedEnum doesn't cover.
///
/// Resolved to a window length [hours] at LP-build time by
/// ``Commitment::starts_window_hours()`` — a value of 0 (or unset,
/// or any unrecognised name) means "horizon = never flush until stage
/// end".
// Int FIRST: keeps variant alternative ordering aligned with the
// ``json_variant_type_list<Int, Name>`` in ``json_commitment.hpp``
// (daw::json maps alternative index → type list index 1:1 during
// serialisation, so a mismatch corrupts the JSON-out path even though
// JSON-in still parses).  See ``json_single_id.hpp`` for the same
// precedent (``variant<Uid, Name>`` ↔ ``json_variant_type_list<Uid, Name>``).
using StartsScopeValue = std::variant<Int, Name>;
using OptStartsScope = std::optional<StartsScopeValue>;

/// ``Commitment.commitment_period``: a length in hours (Real, variant
/// alternative 0 — keep aligned with ``json_variant_type_list<Real, Name>``
/// in ``json_commitment.hpp``) or ``"auto"`` (Name).
using CommitmentPeriodValue = std::variant<Real, Name>;
using OptCommitmentPeriod = std::optional<CommitmentPeriodValue>;

/**
 * @struct ProhibitedZone
 * @brief One prohibited (rough-running / forbidden) operating zone
 *
 * The unit may run at or below `lower` or at or above `upper` [MW], never
 * strictly inside `(lower, upper)` (Lee & Breipohl 1993; PLEXOS
 * `Rough Running Point` = `lower`, `Rough Running Range` = `upper − lower`).
 * See `Commitment::prohibited_zones`.
 */
struct ProhibitedZone
{
  Real lower {0.0};  ///< Start of the zone [MW]
  Real upper {0.0};  ///< End of the zone [MW]
};

/// Most zones of one unit (each zone adds a band binary per block).
inline constexpr std::size_t max_prohibited_zones = 15;

/// One allowed operating band [MW] left by the prohibited zones.
struct OperatingBand
{
  Real lower {0.0};  ///< Lowest output of the band [MW]
  Real upper {0.0};  ///< Highest output of the band [MW]
};

/// Allowed operating bands of a committed unit with range
/// [@p pmin, @p pmax] and prohibited @p zones (any order): the closed
/// intervals of [pmin, pmax] outside every open zone (lower, upper),
/// sorted, with zero-width bands (width <= @p tol) dropped.  A zone that
/// covers pmin raises the first band's lower end, one that covers pmax
/// lowers the last band's upper end; zones outside the range are inert.
/// Empty when the zones cover the whole range (the unit cannot run).
[[nodiscard]] inline std::vector<OperatingBand> allowed_operating_bands(
    double pmin,
    double pmax,
    std::span<const ProhibitedZone> zones,
    double tol = 1e-9)
{
  std::vector<ProhibitedZone> sorted(zones.begin(), zones.end());
  std::ranges::sort(sorted, {}, &ProhibitedZone::lower);
  std::vector<OperatingBand> bands;
  double cur = pmin;
  for (const auto& z : sorted) {
    if (z.upper <= cur || z.upper <= z.lower) {
      continue;  // below the current band start, or empty
    }
    if (z.lower >= pmax) {
      break;  // this and every later zone lie above the range
    }
    if (z.lower - cur > tol) {
      bands.push_back({.lower = cur, .upper = z.lower});
    }
    cur = z.upper;
  }
  if (pmax - cur > tol) {
    bands.push_back({.lower = cur, .upper = pmax});
  }
  return bands;
}

/**
 * @struct CommitmentMember
 * @brief One generator of a configuration commitment
 *
 * A configuration commitment (`Commitment.members`) gives several
 * generators — typically the fuel or contract variants of one physical
 * unit, which PLEXOS models as separate generators — ONE integer status
 * y.  Each member k gets a continuous share u_k ∈ [0, 1] with
 * Σ_k u_k = y and its own committed band
 * `pmin_k·u_k ≤ p_k ≤ pmax_k·u_k`: the unit is either off or on burning
 * one fuel mix, and switching fuel while on is no start.
 */
struct CommitmentMember
{
  SingleId generator {unknown_uid};  ///< FK to the member Generator
  /// Name of the member's status element (the `Commitment` user
  /// constraints reference as `commitment("<name>").status`).  Unset:
  /// `"<configuration name>:<generator>"`.
  OptName name {};
  /// Minimum stable level of this member when it carries the unit [MW]
  /// (the conditional floor `p_k ≥ pmin_k·u_k`).  Unset: the generator
  /// column's lower bound (as `Commitment.pmin`).  Never
  /// `Generator.pmin`, which is the always-on floor.
  OptTBRealFieldSched pmin {};
  /// No-load cost of this member [$/h], on u_k (in addition to the
  /// configuration's `noload_cost` on y).
  OptReal noload_cost {};
  /// Start cost of this member [$/start]: used only with
  /// `Commitment.startup_cost_mode = "member"` (fuel-weighted start).
  OptTBRealFieldSched startup_cost {};
};

/**
 * @struct CommitmentStatusTerm
 * @brief One term of `Commitment.status_sum`
 *
 * The status of another commitment: a plain one, a configuration
 * (`members`) or one member of a configuration (by its name).
 */
struct CommitmentStatusTerm
{
  SingleId commitment {unknown_uid};  ///< FK to the other Commitment
  OptReal coefficient {};  ///< Weight of its status, > 0 (default 1)
};

/**
 * @struct Commitment
 * @brief Unit commitment parameters for a generator
 *
 * Links to a Generator and defines the three-bin UC model parameters:
 * - u (status): binary, 1 = online
 * - v (startup): binary, 1 = started up this block
 * - w (shutdown): binary, 1 = shut down this block
 *
 * Constraints:
 * - C1 (logic): u[t] - u[t-1] = v[t] - w[t]
 * - C2 (gen limits): Pmin*u <= p <= Pmax*u
 * - C3 (exclusion): v[t] + w[t] <= 1
 */
struct Commitment
{
  /// Canonical class-name constant used in LP row labels and config
  /// fields like `VariableScale::class_name`.  Single source of truth —
  /// `CommitmentLP` exposes no separate `ClassName` member; callers
  /// reach the constant via `Commitment::class_name` directly (or
  /// `CommitmentLP::Element::class_name` in generic contexts).
  static constexpr LPClassName class_name {"Commitment"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< Optional element type/category tag
  OptName description {};  ///< Optional free-text description (e.g. conversion
                           ///< provenance)

  /// @name Commitment target (exactly one of generator / demand / battery)
  /// @{
  SingleId generator {unknown_uid};  ///< FK to the Generator
  /// FK to a dispatchable Demand: the served load is gated by the status
  /// (`load <= lmax·u`, `load >= pmin·u`).  A battery charge-mode
  /// commitment resolves to this target.
  OptSingleId demand {};
  /// FK to a Battery: commits one operating mode of the battery (see
  /// `mode`).  Resolved by `System::expand_batteries()` to the battery's
  /// discharge Generator or charge Demand.
  OptSingleId battery {};
  /// Battery operating mode, with `battery` only: `"discharge"` (default)
  /// or `"charge"`.
  OptName mode {};
  /// Configuration commitment: several generators sharing ONE status
  /// (instead of `generator`).  See `CommitmentMember`.  The unit-level
  /// fields (start / shutdown / no-load costs, `pmin`, min up / down,
  /// ramps, starts, initial state, grid) act on the configuration status
  /// y and on the configuration output Σ_k p_k.
  std::vector<CommitmentMember> members {};
  /// @}

  /// Status given by other commitments: `u = sum_c coefficient_c * u_c` in
  /// every block.  The start and shutdown columns, costs, minimum times,
  /// start counts and initial state of this commitment then follow that
  /// sum.  Use: a machine (gas or steam turbine) that several operating
  /// configurations of a combined cycle share.  A change between two
  /// configurations that both use the machine is no start of it, a real
  /// start is counted once, and `u <= 1` lets at most one of them run.
  ///
  /// With `generator` or `members` the sum is one more condition on their
  /// status.  Without a target the commitment is a *machine commitment*:
  /// it has no output of its own, so the fields that need one (`pmin`,
  /// ramps, `initial_power`, ...) are not allowed.  A term that is out of
  /// service counts as 0; a commitment with `status_sum` cannot be a term.
  /// Empty (default): no effect.
  std::vector<CommitmentStatusTerm> status_sum {};

  /// True when `generator` is given.
  [[nodiscard]] bool has_generator() const noexcept
  {
    const auto* u = std::get_if<Uid>(&generator);
    return u == nullptr || *u != unknown_uid;
  }

  /// True for a machine commitment: `status_sum` and no target.
  [[nodiscard]] bool is_machine() const noexcept
  {
    return !status_sum.empty() && !has_generator() && !demand.has_value()
        && !battery.has_value() && members.empty();
  }

  /// True for a configuration commitment (`members` given).
  [[nodiscard]] bool is_configuration() const noexcept
  {
    return !members.empty();
  }

  /// True when the commitment gates a single Generator (the classic
  /// target; false for demand, battery and configuration targets and for
  /// machine commitments).
  [[nodiscard]] bool targets_generator() const noexcept
  {
    return !demand.has_value() && !battery.has_value() && members.empty()
        && !is_machine();
  }

  /// True for a battery charge-mode commitment.
  [[nodiscard]] bool is_charge_mode() const noexcept
  {
    return battery.has_value() && mode.value_or("discharge") == "charge";
  }

  // ``fuel`` / ``pmax_segments`` / ``heat_rate_segments`` / ``fuel_cost``
  // / ``fuel_emission_factor`` were removed from Commitment on
  // 2026-05-20 — those fields are dispatch-cost properties of the
  // *Generator*, not of the commitment binary.  Use
  // ``Generator.fuel`` / ``Generator.pmax_segments`` /
  // ``Generator.heat_rate_segments`` instead; ``GeneratorLP`` builds
  // the piecewise cost as a pure-LP convex-slack formulation that
  // works with or without a Commitment binary (see
  // ``source/generator_lp.cpp:272+``).

  /// Startup cost [$/start], **per-(stage, block)** schedulable.
  ///
  /// Accepts the same value forms as `Generator.pmax`: a scalar
  /// constant, a `[stage]` 1-D array, a `[stage][block]` 2-D matrix, or
  /// a filename string referencing a schedule.  Scalar / per-stage
  /// values broadcast to every block (back-compat with the legacy
  /// per-stage `startup_cost`).  This lets a single-stage PLEXOS
  /// conversion carry the per-period Gen_StartCost profile across the
  /// horizon instead of collapsing it to one value.  Applied to the
  /// startup (`v`) variable in the objective, resolved block-by-block.
  OptTBRealFieldSched startup_cost {};  ///< Startup cost [$/start]
  /// Shutdown cost [$/stop], **per-(stage, block)** schedulable — same
  /// value forms and broadcast semantics as `startup_cost`.  Applied to
  /// the shutdown (`w`) variable in the objective, resolved per block.
  OptTBRealFieldSched shutdown_cost {};  ///< Shutdown cost [$/stop]
  OptReal noload_cost {};  ///< No-load cost when committed [$/hr]
  /// No-load fuel burn while committed [fuel-unit / h] (PLEXOS
  /// ``Heat Rate Base``).  Accounting only: it adds
  /// ``noload_fuel · u · dt`` to the generator's fuel burn seen by
  /// ``Fuel`` offtake limits and fuel-basis emission sources
  /// (``EmissionSource.fuel_rate``).  Its fuel *cost* stays in
  /// ``noload_cost`` (not re-priced from ``Fuel.price``).
  OptReal noload_fuel {};

  /// Minimum stable level when committed [MW].  Distinct from
  /// ``Generator.pmin`` (which is the *always-on* hard floor that
  /// applies regardless of commitment).  When this field is set,
  /// ``commitment_lp.cpp`` uses it as the per-unit minimum
  /// (``gen ≥ pmin × u_commit``) and leaves ``Generator.pmin`` alone
  /// as the unconditional dispatch floor.  Defaults to falling back
  /// on ``lp.get_col_lowb(gcol)`` (legacy behaviour) when unset.
  /// PLEXOS analogue: ``Generator.Min Stable Level`` is
  /// commitment-conditional per the official Energy Exemplar docs,
  /// so the plexos2gtopt converter writes Min Stable Level here
  /// (not into Generator.pmin) and keeps Generator.pmin = 0.
  ///
  /// Per-(stage, block) schedule: PLEXOS ``Min Stable Level`` is a
  /// time series (e.g. CEN PCP coal units carry 98.53 MW for most of
  /// the week and 170.53 MW for a few hours), so this is a
  /// ``FieldSched`` accepting either a scalar (constant floor, the
  /// common case) or a per-block vector.  ``commitment_lp.cpp``
  /// resolves it block-by-block.
  OptTBRealFieldSched pmin {};

  OptReal min_up_time {};  ///< Minimum up time [hours]
  OptReal min_down_time {};  ///< Minimum down time [hours]

  /// Per-(stage, block) ramp limits / startup-shutdown output envelopes.
  /// Each accepts either a scalar (constant rate, the common case) or a
  /// per-block vector; ``commitment_lp.cpp`` resolves them block-by-block.
  /// Scalar inputs produce identical LP rows to the legacy ``OptReal``
  /// fields (the schedule resolves to the same constant on every block).
  OptTBRealFieldSched ramp_up {};  ///< Ramp-up limit [MW/hr] while online
  OptTBRealFieldSched ramp_down {};  ///< Ramp-down limit [MW/hr] while online
  OptTBRealFieldSched startup_ramp {};  ///< Max output in startup block [MW]
  OptTBRealFieldSched shutdown_ramp {};  ///< Max output in shutdown block [MW]

  OptReal initial_status {};  ///< Initial on/off (1.0 = online, 0.0 = offline)
  /// Hours the unit has already spent in ``initial_status`` at the
  /// horizon start t = 0 [h]: hours ON when ``initial_status = 1``, hours
  /// OFF when ``initial_status = 0`` (non-negative; a negative value, the
  /// former signed convention, is read as its magnitude and warned by the
  /// validation).  Two uses:
  ///
  ///  * min up / down carry-over: an online unit with
  ///    ``initial_hours < min_up_time`` stays ON (u = 1, column bound)
  ///    over the first ``min_up_time − initial_hours`` hours of the
  ///    horizon; an offline unit with ``initial_hours < min_down_time``
  ///    stays OFF (u = 0, no start) over the first
  ///    ``min_down_time − initial_hours`` hours.  Hours are counted with
  ///    the real period durations; a commitment period (block, cell)
  ///    that STARTS inside the window is fixed whole (a period partly
  ///    inside counts as inside, the conservative rule).  Explicit data
  ///    wins: a period whose data contradicts the window (fixed_status /
  ///    must_run / Generator.pmin > 0 against OFF; fixed_status 0, no or
  ///    zero pmax, pmax < Commitment.pmin, or a first-block ramp that
  ///    cannot reach pmin from ``initial_power`` against ON) ends the
  ///    window there, with a warning naming the unit and blocks.  Only
  ///    at the horizon start (first stage, continued over the linked
  ///    stages of the same phase); never on cyclic units.
  ///  * hot / warm / cold start pricing of an initially offline unit.
  ///
  /// Unset → no carry-over (and an initially offline unit counts as
  /// offline "forever" for the start tiers).
  OptReal initial_hours {};

  /// Length of the min up / down carry-over window [h] (see
  /// ``initial_hours``): ``min_up_time − initial_hours`` when
  /// ``initial_status = 1``, ``min_down_time − initial_hours`` when 0;
  /// 0 when ``initial_hours`` or that minimum time is unset, when the
  /// minimum time is already served, or on a cyclic unit.  With minimum
  /// up times by start type the ON window uses ``initial_min_up_time``.
  [[nodiscard]] double initial_carry_hours() const noexcept
  {
    if (!initial_hours || is_cyclic()) {
      return 0.0;
    }
    const bool on = initial_status.value_or(0.0) >= 0.5;
    const auto min_time = on ? initial_min_up_time() : min_down_time;
    if (!min_time) {
      return 0.0;
    }
    return std::max(0.0, *min_time - std::abs(*initial_hours));
  }

  /// Raw PLEXOS ``Gen_IniHoursUp.csv`` value [h]: hours the unit has
  /// been continuously online at t = 0.  Informational round-trip
  /// field for the plexos2gtopt converter — the LP uses
  /// ``initial_hours`` (the hours in ``initial_status``: the up hours
  /// when online, the down hours when offline) for the min up / down
  /// carry-over and the start tiers.  Carrying the raw pair lets
  /// downstream tooling (audits, PLEXOS diffs) inspect the original
  /// values without re-reading the CSV.  Unset → not published.
  OptReal ini_hours_up {};
  /// Raw PLEXOS ``Gen_IniHoursDown.csv`` value [h]: hours the unit
  /// has been continuously offline at t = 0.  See ``ini_hours_up``
  /// for the round-trip rationale.
  OptReal ini_hours_down {};
  /// Initial power output [MW] at ``t = -1``.  When set, the
  /// first-block ramp-up / ramp-down rows include the
  /// ``p_prev = initial_power`` term:
  ///
  ///   p[0] − initial_power ≤ RU·u_init + SU·(1 − u_init)
  ///   initial_power − p[0] ≤ RD·u[0] + SD·w[0]
  ///
  /// instead of the looser ``p_prev = 0`` form that the previous
  /// "for simplicity" stub used (commit ID predates this field).
  ///
  /// When ``std::nullopt`` (default), the legacy ``p_prev = 0``
  /// behaviour is preserved — correct for cold starts and any
  /// generator where the converter / user didn't supply a value.
  ///
  /// Required to round-trip UC.jl's ``Initial power (MW)`` on
  /// hot-start generators with ``pmin > 0`` (e.g. RTS-GMLC
  /// ``216_STEAM_1``: pmin = 62, ramp_up = 60, initial_power = 62 —
  /// without this field the first-block LP is infeasible because
  /// the pmin floor of 62 collides with the ramp-up cap of 60).
  /// Unset → ``Generator.initial_generation`` at the horizon start
  /// (first stage of the first phase), else 0.  Never re-applied at the
  /// first stage of a LATER phase (another LP): there the first block
  /// has no backward ramp rows at all.
  OptReal initial_power {};

  OptBool relax {};  ///< LP relaxation: u/v/w continuous in [0,1]
  OptBool must_run {};  ///< Force committed: u = 1 always

  /// Fast-start unit for `model_options.pricing_mode = "fast_start"`:
  /// its u/v/w columns are relaxed to continuous [0,1] in the pricing LP
  /// (the rest of the integers stay pinned at the MIP incumbent), so its
  /// pmin / no-load / startup costs become divisible and can set the
  /// price.  Explicit `true`/`false` wins; unset applies the auto rule
  /// `min_up_time <= H && min_down_time <= H` with
  /// `H = model_options.fast_start_max_hours` (default 1 h; unset min
  /// up/down count as 0).  No effect on the MIP or the dispatch.
  OptBool fast_start {};

  /// Integrality of this unit's startup / shutdown columns (v / w):
  /// `"auto"` (binary), `"continuous"` or `"binary"`.  Unset →
  /// `model_options.transition_integrality` (default `"auto"`).  See
  /// `TransitionIntegrality`.  `relax` still relaxes u, v, w together.
  OptName transition_integrality {};

  /// REMOVED 2026-11-26 (see `ModelOptions::transition_status_rows`):
  /// parsed so old inputs load, ignored with a warning.
  OptBoolOrName transition_status_rows {};

  /// Integrality of this unit's hot / warm / cold startup-tier
  /// selectors: `"continuous"` (TU tier rows) or `"integer"`.  Unset →
  /// `model_options.startup_tier_integrality` (default `"continuous"`).
  OptName startup_tier_integrality {};

  /// Per-(stage, block) forced commitment status — pins the ``u`` variable
  /// to a specific value at each (stage, block) where it is set.  A value
  /// in ``[0, 1]`` pins ``u`` (rounded at 0.5: ``1.0 → committed``,
  /// ``0.0 → not committed``); a value outside ``[0, 1]`` (``-1``, the
  /// converters' "un-pinned" marker) leaves ``u`` free, as does an unset
  /// field.  In a long input file an ABSENT (stage, block) row reads as 0
  /// (the long format drops exact zeros) and so pins the unit OFF: write
  /// ``-1`` rows for the blocks that must stay free (empty / NaN cells are
  /// rejected by the reader).  Generalises
  /// the all-or-nothing ``must_run`` flag to schedules like UC.jl's
  /// per-block ``Commitment status: [true, false, true, ...]`` field
  /// (case14/fixed.json), and is also useful for hot-start / scenario-
  /// tracing replay where a previous solve's commitment is pinned.
  /// Overrides ``must_run`` per block — if both are set, the per-block
  /// ``fixed_status`` value wins for the blocks it covers and
  /// ``must_run`` covers the remainder.
  OptTBRealFieldSched fixed_status {};

  /// Binary variable period [hours].  When set, u/v/w variables are created
  /// at a coarser time resolution than the generation blocks.  For example,
  /// `commitment_period = 2.0` with 15-minute blocks yields one binary
  /// variable per 2-hour window (8 blocks), while generation variables
  /// remain at 15-minute resolution.  Default (nullopt) = one per block.
  ///
  /// Periods are unions of whole cells of the stage partition (blocks;
  /// quadrature cells on `Stage.sampling = "point"` stages): see
  /// `duration_groups` in cell_partition.hpp.  Uniform block stages keep
  /// the legacy accumulated grouping.
  ///
  /// `"auto"`: P = max(smallest cell, ½·min(min_up_time,
  /// min_down_time)); per-block binaries when neither min_up_time nor
  /// min_down_time is set.
  OptCommitmentPeriod commitment_period {};

  /// Commitment grid: `"block"` — one status per block / cell (min up /
  /// down, starts and hours-on in the real cell durations, also for
  /// variable durations); `"overlay"` — a UC grid of `commitment_period`
  /// periods laid over the blocks (each block / cell joins its period by
  /// `duration_groups`, the status is shared by the blocks of a period).
  /// Default: `"block"` when `commitment_period` is unset, `"overlay"`
  /// when set.  `"block"` with a `commitment_period`, or `"overlay"`
  /// without one, is a validation error.
  ///
  /// Point stages (`Stage.sampling = "point"`): unset / `"overlay"` = the
  /// unit's uniform grid of max(commitment_period, 1 h) cells, nodes
  /// mapped by their time (never one status per node).  The previous
  /// behaviour stays reachable: `"block"` = one status per node, `"cells"`
  /// (needs `commitment_period`) = periods as unions of the quadrature
  /// cells (midpoint rule, see cell_partition.hpp).  On block stages
  /// `"cells"` equals `"overlay"`.
  OptName commitment_grid {};

  /// Start-up / shut-down allowance of the ramp rows: `"boundary"`
  /// (default, master's behaviour since the commitment tightening) —
  /// SU·v / SD·w only on the ramp rows that cross a commitment-period
  /// boundary (inside a period the plain ramp limit holds); `"period"` —
  /// every block of a commitment period gets the allowance of its
  /// period's v / w (the older, looser form).  Without
  /// `commitment_period` every block is its own period and both are
  /// identical.
  OptName ramp_allowance {};

  /// Delivery time of the unit's scheduled reserve [min].  Set (> 0): the
  /// reserve and the hourly ramp share the same ramp capability.  Each ramp
  /// row gets a companion row over tau = min(reserve_ramp_minutes, step):
  /// `(tau/step)·(p_b - p_{b-1}) + sum r_up <= RU·tau` for an online unit,
  /// and its down analogue with RD.  Without reserve the companion is the
  /// ramp row scaled, so it never cuts an energy-only schedule.  Unset
  /// (default): the reserve does not see the ramp (energy-block rows), or
  /// sees it over the whole block (power-based PB5 / PB6).  Single-generator
  /// commitments with `ramp_up` / `ramp_down`; needs chronological stages.
  OptReal reserve_ramp_minutes {};

  /// Daily commitment grid: cell boundaries in hours of the day
  /// (clock time, [0, 24), strictly increasing, at least one), e.g.
  /// `[3.5, 7.5, 10.5, 14.5, 17.5, 23.5]` = the cells 23:30–03:30,
  /// 03:30–07:30, 07:30–10:30, 10:30–14:30, 14:30–17:30 and the peak
  /// 17:30–23:30 (the last cell wraps around midnight).  The status u
  /// lives on these cells: every node (point stages: `Block.time`;
  /// block stages: the block midpoint) joins the cell holding its clock
  /// time `Stage.start_hour + t` (half-open [a, b): a node exactly on a
  /// boundary starts the later cell), v / w happen only at cell
  /// boundaries and min up / down count the real cell hours.  Cells
  /// holding no node continue the previous cell's status (as the
  /// uniform overlay grid).  On a cyclic stage whose length is a whole
  /// number of days, the cell straddling the period start is ONE cell:
  /// its two pieces share the status (no start / stop at the wrap).
  ///
  /// Precedence: the unit's own `commitment_breaks` > its
  /// `commitment_period` > `Stage.commitment_breaks` (per-stage
  /// pattern, e.g. seasonal) > `model_options.commitment_breaks` (the
  /// planning default) — the last two only for units without
  /// `commitment_period` / `commitment_grid` "block" / "cells" — >
  /// `Block.commitment_cell` > the per-block grid.  A unit with both
  /// `commitment_breaks` and `commitment_period`, or with
  /// `commitment_grid` "block" / "cells", is a validation error.
  /// Empty (default) = unset.  Non-chronological stages ignore it.
  std::vector<Real> commitment_breaks {};

  /// Daily cell boundaries in force for this unit on a stage whose own
  /// pattern is @p stage_breaks (`Stage.commitment_breaks`, empty =
  /// none) given the planning default @p dflt
  /// (`model_options.commitment_breaks`): the unit's own list, else —
  /// for units without their own grid (`commitment_period`, legacy
  /// `commitment_grid` "block" / "cells") — the stage's list, else
  /// @p dflt; empty = no daily grid.
  [[nodiscard]] std::span<const Real> effective_commitment_breaks(
      std::span<const Real> stage_breaks,
      const std::optional<std::vector<Real>>& dflt) const noexcept
  {
    if (!commitment_breaks.empty()) {
      return commitment_breaks;
    }
    if (commitment_period.has_value() || uses_legacy_point_grid()) {
      return {};
    }
    if (!stage_breaks.empty()) {
      return stage_breaks;
    }
    if (!dflt) {
      return {};
    }
    return *dflt;
  }

  /// Resolved commitment grid: true for the overlay grid.
  [[nodiscard]] bool uses_overlay_grid() const noexcept
  {
    return commitment_grid
        ? (*commitment_grid == "overlay" || *commitment_grid == "cells")
        : commitment_period.has_value();
  }

  /// Point stages keep the previous grid (`"block"` / `"cells"`).
  [[nodiscard]] bool uses_legacy_point_grid() const noexcept
  {
    return commitment_grid
        && (*commitment_grid == "block" || *commitment_grid == "cells");
  }

  /// True for the default boundary-only ramp allowance.
  [[nodiscard]] bool ramp_allowance_at_boundary() const noexcept
  {
    return ramp_allowance.value_or("boundary") != "period";
  }

  /// Cyclic commitment: `"none"` (default, chronological from
  /// `initial_status`) or `"stage"` — the stage is a typical day / week
  /// repeated in a cycle: the first period's transition wraps to the
  /// last (u_1 − u_P = v_1 − w_1, no initial state), min up/down and
  /// hot/warm/cold windows wrap around the cycle, ramps wrap (backward
  /// from the last block; central2 skipping the duplicated t_N ≡ t_0,
  /// which shares the status of t_0), and start / shutdown costs per
  /// cycle are scaled by the stage weight `duration / period_hours`.
  /// `initial_status` / `initial_hours` / `initial_power` are ignored.
  OptName cycle {};

  /// True when `cycle = "stage"`.
  [[nodiscard]] bool is_cyclic() const noexcept
  {
    return cycle.value_or("none") == "stage";
  }

  /// Explicit handling of a cyclic unit whose time constraints do not
  /// fit the typical period (min_up_time, min_down_time or a finite
  /// start window longer than the cycle length T = Σ real cell
  /// durations of the stage).  The constraints that cannot be honoured
  /// within the cycle are NOT emitted (one warning per unit):
  ///  - `"on"`: committed (u = 1) for the whole typical period: pmin ..
  ///    pmax, no starts / stops inside it;
  ///  - `"off"`: unavailable (u = 0, output 0);
  ///  - `"no_uc"`: dispatched without commitment — no u/v/w, output
  ///    0 .. pmax as a continuous generator (pmin relaxed to 0, no
  ///    start costs, ramps kept).
  /// Unset: `model_options.long_transition`; when neither is set a long
  /// unit is a validation error (no silent dropping).
  OptName long_transition {};

  /// Per-stage override of `long_transition` ("on" / "off" / "no_uc",
  /// by stage position; an empty entry or a short list falls back to
  /// `long_transition`) — e.g. on in winter months, off in summer.
  std::vector<Name> long_transition_schedule {};

  /// Declared long-transition mode at stage position @p stage_pos
  /// (schedule, unit, then planning default @p dflt); empty when
  /// undeclared.
  [[nodiscard]] std::string_view long_transition_at(
      std::size_t stage_pos, const OptName& dflt) const noexcept
  {
    if (stage_pos < long_transition_schedule.size()
        && !long_transition_schedule[stage_pos].empty())
    {
      return long_transition_schedule[stage_pos];
    }
    if (long_transition) {
      return *long_transition;
    }
    if (dflt) {
      return *dflt;
    }
    return {};
  }

  /// Time constraints of this unit longer than a cycle of @p cycle_hours:
  /// (name, hours) pairs.  Empty for non-cyclic units.
  [[nodiscard]] std::vector<std::pair<std::string_view, double>>
  long_constraints(double cycle_hours) const
  {
    std::vector<std::pair<std::string_view, double>> out;
    if (!is_cyclic() || cycle_hours <= 0.0) {
      return out;
    }
    const auto add = [&](std::string_view what, double hours)
    {
      if (hours > cycle_hours + 1e-9) {
        out.emplace_back(what, hours);
      }
    };
    add("min_up_time", cyclic_min_up_time(cycle_hours).value_or(0.0));
    add("min_down_time", min_down_time.value_or(0.0));
    if (max_starts || min_starts) {
      add("starts_scope", starts_window_hours());
    }
    return out;
  }

  /// Resolved `commitment_period` [h] for a stage whose smallest time
  /// step is @p resolution (0 = one period per block).
  [[nodiscard]] double commitment_period_hours(double resolution) const
  {
    if (!commitment_period || !uses_overlay_grid()) {
      return 0.0;
    }
    if (const auto* hours = std::get_if<Real>(&*commitment_period)) {
      return std::max(*hours, 0.0);
    }
    if (std::get<Name>(*commitment_period) != "auto") {
      return 0.0;
    }
    double mut_mdt = 0.0;
    // The shortest of the minimum up times when they depend on the start
    // type: the grid must resolve every one of them.
    const auto min_up = shortest_min_up_time();
    if (min_up && min_down_time) {
      mut_mdt = std::min(*min_up, *min_down_time);
    } else if (min_up) {
      mut_mdt = *min_up;
    } else if (min_down_time) {
      mut_mdt = *min_down_time;
    }
    if (mut_mdt <= 0.0) {
      return 0.0;
    }
    return std::max(resolution, 0.5 * mut_mdt);
  }

  // Piecewise heat-rate curve (``pmax_segments`` /
  // ``heat_rate_segments``) and the legacy ``fuel_cost`` /
  // ``fuel_emission_factor`` schedules were removed from Commitment
  // on 2026-05-20.  They are dispatch-cost properties belonging on
  // ``Generator``; see the comment near ``generator`` above for
  // migration guidance.

  /// @name Startup cost tiers (hot/warm/cold)
  /// When all five fields are present, the single startup_cost is replaced
  /// by three tier-dependent costs based on offline duration.
  /// hot_start_time < cold_start_time; offline < hot → hot cost, etc.
  /// @{
  OptReal hot_start_cost {};  ///< Startup cost when recently offline [$/start]
  OptReal warm_start_cost {};  ///< Startup cost at medium offline [$/start]
  OptReal cold_start_cost {};  ///< Startup cost when long offline [$/start]
  OptReal hot_start_time {};  ///< Max offline hours for hot start [h]
  OptReal cold_start_time {};  ///< Min offline hours for cold start [h]
  /// @}

  /// @name Minimum up time by start type
  /// Minimum hours in service after a hot / warm / cold start (e.g. an
  /// environmental rule that asks for a longer service after a cold
  /// start).  Unset = ``min_up_time``.  When at least one is set,
  /// ``hot_start_time`` and ``cold_start_time`` are required (they define
  /// the type of a start: offline ``< hot_start_time`` hot, ``<
  /// cold_start_time`` warm, else cold); the tier costs are not.  The LP
  /// then determines the type of every start exactly, whatever the order
  /// of the times and of the costs.  All unset: no effect.
  /// @{
  OptReal hot_min_up_time {};  ///< Minimum up time after a hot start [h]
  OptReal warm_min_up_time {};  ///< Minimum up time after a warm start [h]
  OptReal cold_min_up_time {};  ///< Minimum up time after a cold start [h]
  /// Type of the start that brought an initially online unit into
  /// service: ``"hot"``, ``"warm"`` or ``"cold"``.  Selects the minimum
  /// up time of the ``initial_hours`` carry-over.  Unset = unknown: the
  /// LONGEST of the three times (never too short).
  OptName initial_start_type {};
  /// @}

  /// True when any minimum up time by start type is set.
  [[nodiscard]] constexpr bool has_min_up_by_type() const noexcept
  {
    return hot_min_up_time.has_value() || warm_min_up_time.has_value()
        || cold_min_up_time.has_value();
  }

  /// True when the minimum up times by start type can be built: at least
  /// one is set and the type thresholds are given and ordered.
  [[nodiscard]] constexpr bool uses_min_up_by_type() const noexcept
  {
    return has_min_up_by_type() && hot_start_time.has_value()
        && cold_start_time.has_value() && *cold_start_time >= *hot_start_time;
  }

  /// Minimum up times after a hot / warm / cold start (in this order),
  /// each its own field or ``min_up_time``; empty = none.
  [[nodiscard]] constexpr std::array<OptReal, 3> min_up_times() const noexcept
  {
    return {
        hot_min_up_time.has_value() ? hot_min_up_time : min_up_time,
        warm_min_up_time.has_value() ? warm_min_up_time : min_up_time,
        cold_min_up_time.has_value() ? cold_min_up_time : min_up_time,
    };
  }

  /// Longest minimum up time over the start types [h] (= ``min_up_time``
  /// without times by type).
  [[nodiscard]] constexpr OptReal longest_min_up_time() const noexcept
  {
    OptReal out;
    for (const auto& t : min_up_times()) {
      if (t.has_value() && (!out.has_value() || *t > *out)) {
        out = t;
      }
    }
    return out;
  }

  /// Shortest given minimum up time over the start types [h] (=
  /// ``min_up_time`` without times by type).
  [[nodiscard]] constexpr OptReal shortest_min_up_time() const noexcept
  {
    OptReal out;
    for (const auto& t : min_up_times()) {
      if (t.has_value() && (!out.has_value() || *t < *out)) {
        out = t;
      }
    }
    return out;
  }

  /// Minimum up time [h] of the start before the horizon of an initially
  /// online unit: the one of ``initial_start_type``, else the longest.
  [[nodiscard]] constexpr OptReal initial_min_up_time() const noexcept
  {
    const auto times = min_up_times();
    const std::string_view type =
        initial_start_type ? std::string_view {*initial_start_type} : "";
    if (type == "hot") {
      return times[0];
    }
    if (type == "warm") {
      return times[1];
    }
    if (type == "cold") {
      return times[2];
    }
    return longest_min_up_time();
  }

  /// Longest minimum up time [h] of the start types a unit cycling within
  /// @p cycle_hours can have: it is offline for less than the cycle, so a
  /// type whose offline time starts at or beyond the cycle never occurs.
  [[nodiscard]] constexpr OptReal cyclic_min_up_time(
      double cycle_hours) const noexcept
  {
    if (!uses_min_up_by_type()) {
      return longest_min_up_time();
    }
    const auto times = min_up_times();
    const double hot = hot_start_time.value_or(0.0);
    const double cold = cold_start_time.value_or(0.0);
    const std::array<bool, 3> possible {
        hot > 0.0,
        hot < cycle_hours && hot < cold,
        cold < cycle_hours,
    };
    OptReal out;
    for (std::size_t k = 0; k < times.size(); ++k) {
      if (possible.at(k) && times.at(k).has_value()
          && (!out.has_value() || *times.at(k) > *out))
      {
        out = times.at(k);
      }
    }
    return out;
  }

  /// @name Startup-count bounds (PLEXOS ``Max Starts {Hour|Day|Week|...}``
  /// + symmetric ``Min Starts`` floor for forced-commitment).
  ///
  /// Two-sided bound on the number of startup events within a rolling
  /// time window.  The LP emits at most TWO rows per (commitment,
  /// window) pair — one for each side that's set:
  ///
  ///     min_starts  ≤  Σ_{block in window} startup_col[block]  ≤  max_starts
  ///
  /// where ``window`` is determined by the SHARED ``starts_scope``:
  ///   - ``"hour"``    → 1 row per block (effectively startup ≤/≥ N/h)
  ///   - ``"day"``     → 1 row per 24 h window (cumulative-duration
  ///                     boundary flush, like ``UserConstraint.daily_sum``)
  ///   - ``"week"``    → 1 row per 7×24 h window
  ///   - ``"horizon"`` (default) → 1 row per stage, Σ over all blocks
  ///   - integer hour count (e.g. 48, 336, 720) → per-window with that
  ///     length, for arbitrary scopes the NamedEnum doesn't cover
  ///
  /// PLEXOS exposes the cap family on its Generator class (prop 202..207:
  /// per-horizon / hour / day / week / month / year) — month/year alias
  /// to Horizon here because a typical gtopt stage is shorter than a
  /// month.  PLEXOS doesn't ship a symmetric ``Min Starts`` property,
  /// but the same per-window mechanism naturally supports a floor too —
  /// useful for forced-commitment patterns and as a complement when
  /// adapting ``Min Energy {Day|Week}`` / ``Min CF`` to a startup-count
  /// surrogate.
  ///
  /// Defaults (unset semantics):
  ///   * ``max_starts`` unset → +∞ (no cap; no upper row emitted)
  ///   * ``min_starts`` unset → 0  (no floor; no lower row emitted)
  /// When BOTH are set to the same value the constraint pins the
  /// per-window startup count to exactly that value (two opposing
  /// inequality rows; CPLEX presolve detects the equality).
  ///
  /// Both bounds are HARD (no soft-slack tier).  PLEXOS exposes
  /// ``Max Starts Penalty`` (prop 208) but CEN PCP never populates it;
  /// surface it here only if a future case ships non-zero values.
  OptInt max_starts {};
  OptInt min_starts {};
  /// Window-scope for ``max_starts``.  Accepts EITHER a named
  /// StartsScope (``"hour" | "day" | "week" | "horizon"``, plus
  /// ``"month" | "year"`` aliasing to Horizon) OR a positive integer
  /// number of HOURS (e.g. ``48`` for a 2-day window, ``720`` for a
  /// calendar month).  See ``StartsScopeValue`` for the variant
  /// definition; ``starts_window_hours()`` resolves both shapes to
  /// the LP-side window length.
  OptStartsScope starts_scope {};

  /// Per-unit UC formulation: `"energy_block"` or `"power_based"`
  /// (see `ModelOptions::uc_formulation`, which it overrides).
  OptName uc_formulation {};
  /// Power-based UC only: start-up power trajectory
  /// `[P^SU_1, ..., P^SU_S]` [MW] — the power at the successive
  /// `trajectory_step` instants of the start-up process, before the
  /// unit reaches its minimum output at the start of the up period
  /// (Morales-España et al., OR Spectrum 2015, eq. 12).  Empty: a
  /// quick-start unit (one block from 0 to pmin..startup_ramp).
  std::vector<Real> startup_trajectory {};
  /// Power-based UC only: shut-down power trajectory
  /// `[P^SD_2, ..., P^SD_{S+1}]` [MW] — the power at the successive
  /// `trajectory_step` instants after the unit leaves its minimum
  /// output (the last entry is normally 0).
  std::vector<Real> shutdown_trajectory {};
  /// Spacing of the trajectory samples [h] (default 1).
  OptReal trajectory_step {};

  /// @name Operation wear adders (SSCC maintenance signal), default off
  /// Separate from the fuel / energy start cost so the outputs can split
  /// them (`Commitment/startup_wear_cost_sol`,
  /// `Commitment/operation_wear_cost_sol`).  All linear: valid for a
  /// relaxed commitment and with capacity expansion.
  /// @{
  /// Wear part of one start [$/start] (added to the startup column, also
  /// with hot / warm / cold tiers).  Must be >= 0.
  OptTBRealFieldSched startup_wear_cost {};
  /// `a`: wear cost per committed hour [$/h] (term `a·u`).  Must be >= 0.
  OptTBRealFieldSched wear_hour_cost {};
  /// `b`: wear cost per MWh above the committed floor [$/MWh] (term
  /// `b·(p − Pmin·u)`), any sign: `b < 0` makes low load more costly.
  /// The hourly wear `a + b·(Pmax − Pmin)` at Pmax must stay >= 0.
  OptTBRealFieldSched wear_load_cost {};
  /// @}

  /// Start cost of a configuration commitment (`members`):
  /// `"configuration"` (default) — `startup_cost` / tiers on the
  /// configuration start v, one value whatever the fuel; `"member"` —
  /// fuel-weighted: in addition, each member k pays its
  /// `CommitmentMember.startup_cost` c_k on s_k ≥ u_k + v − 1 (= u_k at a
  /// start, 0 otherwise), so a start on a fuel mix pays Σ_k c_k·u_k.  A
  /// fuel switch while on is never a start.
  OptName startup_cost_mode {};

  /// Prohibited (rough-running / forbidden) operating zones [MW], at most
  /// `max_prohibited_zones`.  The committed output must lie in one of the
  /// allowed bands that the zones leave inside [`pmin`, Pmax]: with zones
  /// sorted by `lower`, the bands are [pmin, l_1], [u_1, l_2], ...,
  /// [u_K, Pmax] (zones clipped to [pmin, Pmax], zero-width bands
  /// dropped).  Several bands add one band binary y_k per block with
  /// Σ_k y_k = u and Σ_k L_k·y_k ≤ p ≤ Σ_k U_k·y_k, and the up / down
  /// reserve headroom of the unit stays inside the selected band.  Only
  /// on an integer commitment (chronological stage, not `relax`, not a
  /// continuous phase, energy-block formulation, `method = monolithic`)
  /// and with `model_options.use_prohibited_zones` (default true);
  /// anywhere else the zones are not emitted (INFO log).  Generator
  /// targets only.  Empty (default) = no zone.
  std::vector<ProhibitedZone> prohibited_zones {};

  /// True for `startup_cost_mode = "member"`.
  [[nodiscard]] bool member_startup_cost() const noexcept
  {
    return startup_cost_mode.value_or("configuration") == "member";
  }

  /// INTERNAL (not in the JSON contract): set on the member status
  /// elements that `expand_commitment_members` derives from a
  /// configuration commitment — the configuration's uid.  A member
  /// builds only its continuous share u_k and its committed band.
  OptUid configuration {};

  /// Resolved per-unit formulation: true for power-based, given the
  /// planning-wide default @p global_power_based.
  [[nodiscard]] bool is_power_based(bool global_power_based) const noexcept
  {
    return uc_formulation ? *uc_formulation == "power_based"
                          : global_power_based;
  }

  /// Resolve ``starts_scope`` (either a named StartsScope or an
  /// integer hour count) to the rolling window length in HOURS used by
  /// ``CommitmentLP::add_to_lp`` to decide when to flush the
  /// ``Σ_{p ∈ window} v[p] ≤ max_starts`` accumulator row.
  ///
  ///   * unset → ``0.0`` (treated as Horizon — single row per stage)
  ///   * Int variant → that many hours (clamped to 0 if non-positive)
  ///   * Name variant → enum-resolved hours:
  ///       Hour=1, Day=24, Week=168, Horizon=0
  ///       month/year aliases → Horizon (0)
  ///       unrecognised string → Horizon (0)
  [[nodiscard]] constexpr double starts_window_hours() const noexcept
  {
    if (!starts_scope.has_value()) {
      return 0.0;
    }
    if (std::holds_alternative<Int>(*starts_scope)) {
      const auto h = std::get<Int>(*starts_scope);
      return h > 0 ? static_cast<double>(h) : 0.0;
    }
    // Name variant — resolve through the NamedEnum table.
    const auto& name = std::get<Name>(*starts_scope);
    const auto resolved = enum_from_name<StartsScope>(name);
    if (!resolved.has_value()) {
      return 0.0;  // unrecognised → Horizon
    }
    switch (*resolved) {
      case StartsScope::Hour:
        return 1.0;
      case StartsScope::Day:
        return 24.0;
      case StartsScope::Week:
        return 7.0 * 24.0;
      case StartsScope::Horizon:
        return 0.0;
    }
    return 0.0;
  }

  /// Symbolic view of ``starts_scope`` for diagnostic / test use.
  /// Returns ``Horizon`` when unset, when the variant holds an Int
  /// (the explicit hour count has no enum entry), or when the Name
  /// doesn't match an enum entry.  Use ``starts_window_hours()``
  /// for the LP-side resolved window length.
  [[nodiscard]] constexpr StartsScope starts_scope_enum() const noexcept
  {
    if (!starts_scope.has_value() || std::holds_alternative<Int>(*starts_scope))
    {
      return StartsScope::Horizon;
    }
    if (const auto e =
            enum_from_name<StartsScope>(std::get<Name>(*starts_scope)))
    {
      return *e;
    }
    return StartsScope::Horizon;
  }
};

/// Name of the status element of member @p m of configuration @p c:
/// `CommitmentMember.name`, or `"<C.name>:<generator>"`.
[[nodiscard]] std::string commitment_member_name(const Commitment& c,
                                                 const CommitmentMember& m);

/// Commitment list with the member status elements of every
/// configuration commitment (`Commitment.members`) inserted right before
/// their configuration (so their status columns exist when the
/// configuration couples them).  Member k of configuration C becomes a
/// `Commitment` with `generator` = the member, `pmin` / `noload_cost` /
/// `startup_cost` from the member, `active` from C, `relax = true` and
/// `configuration = C.uid`; its uid is allocated after the largest input
/// uid (input order), its name is
/// `commitment_member_name`.  The commitments with `status_sum` go to the
/// end (in input order): the status columns of their terms must exist
/// when their sum is built.  Returns an empty vector when there is no
/// configuration commitment and no `status_sum` (callers keep the input
/// as is).
[[nodiscard]] std::vector<Commitment> expand_commitment_members(
    std::span<const Commitment> commitments);

}  // namespace gtopt
