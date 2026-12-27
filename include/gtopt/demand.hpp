/**
 * @file      demand.hpp
 * @brief     Header file defining demand-related structures for power system
 * planning
 * @date      Thu Mar 27 09:12:21 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides structures and types to represent and manipulate
 * electrical demand (load) entities within the planning framework. A demand
 * absorbs active power at a bus and can be expanded via capacity-planning
 * variables to model flexible or expandable load.
 *
 * ### JSON Example
 * ```json
 * {
 *   "uid": 1,
 *   "name": "d1",
 *   "bus": "b1",
 *   "lmax": 125.0,
 *   "capacity": 0,
 *   "expcap": 20,
 *   "expmod": 10,
 *   "annual_capcost": 8760
 * }
 * ```
 *
 * Fields that accept a `number/array/string` value can hold:
 * - A scalar constant
 * - A 2-D inline array indexed by `[stage][block]`
 * - A filename string referencing a Parquet/CSV schedule in
 *   `input_directory/Demand/`
 */

#pragma once

#include <cstdint>

#include <gtopt/capacity.hpp>
#include <gtopt/fail_segment.hpp>
#include <gtopt/lp_class_name.hpp>

namespace gtopt
{

/**
 * @struct DemandAttrs
 * @brief Technical and economic attributes shared by demand objects
 *
 * Used as a lightweight value type when parsing demand-attribute updates
 * separately from the demand identity fields.
 */
struct DemandAttrs
{
  OptName type {};  ///< Optional element type/category tag
  OptName description {};  ///< Optional free-text description (e.g. conversion
                           ///< provenance)
  SingleId bus {unknown_uid};  ///< Bus ID where the demand is connected
  OptTBRealFieldSched lmax {};  ///< Maximum served load [MW]
  OptTBRealFieldSched lmin {};  ///< Minimum served load [MW] per-(stage,
                                ///< block).  When set, the LP column's
                                ///< lower bound is ``max(lmin, forced?
                                ///< lmax : 0)``, forcing dispatch ≥ lmin
                                ///< every block.  Used by
                                ///< ``System::expand_batteries()`` to
                                ///< propagate ``Battery.pmin_charge`` onto
                                ///< the synthetic charge demand.
  OptTBRealFieldSched lossfactor {};  ///< Network loss factor [p.u.]
                                      ///< per-(stage, block).
  OptTBRealFieldSched fcost {};  ///< Demand curtailment cost [$/MWh]
                                 ///< per-(stage, block).  Accepts a scalar
                                 ///< (broadcast), a 2-D nested array
                                 ///< ``[[block0, block1, ...], ...]``, or a
                                 ///< file-backed schedule.  Mirrors UC.jl's
                                 ///< per-hour ``Revenue ($/MW)`` on
                                 ///< price-sensitive loads.
  Array<FailSegment> fail_segments {};  ///< Stepwise VoLL curve; see
                                        ///< ``Demand::fail_segments``.
  OptBool forced {};  ///< When true, load is fixed at lmax (PLP-style)
  OptTRealFieldSched
      emin {};  ///< Minimum energy that must be served per stage [MWh]
  OptTRealFieldSched ecost {};  ///< Energy-shortage cost [$/MWh]

  OptTRealFieldSched capacity {};  ///< Installed demand capacity [MW]
  OptTRealFieldSched expcap {};  ///< Capacity added per expansion module [MW]
  OptTRealFieldSched
      expmod {};  ///< Maximum number of expansion modules [dimensionless]
  OptTRealFieldSched
      capmax {};  ///< Absolute maximum capacity after expansion [MW]
  OptTRealFieldSched
      annual_capcost {};  ///< Annualized investment cost [$/MW-year]
  OptTRealFieldSched
      annual_derating {};  ///< Annual capacity derating factor [p.u./year]
  OptBool integer_expmod {};  ///< Integer-constrain the expmod variable
};

/**
 * @struct ZipLoad
 * @brief ZIP voltage-dependency composition of a load (stability data)
 *
 * How the served load varies with the bus voltage magnitude |V|:
 *
 *   P(|V|) = (pz·|V|² + pi·|V| + pp) · P₀
 *   Q(|V|) = (qz·|V|² + qi·|V| + qp) · Q₀
 *
 * with P₀/Q₀ the nominal load (`Demand.lmax` / `qload`).  The
 * coefficients are [p.u.] shares of the Z/I/P terms; a fully specified
 * ZIP sums to 1 per axis (pz + pi + pp = 1, qz + qi + qp = 1).  All
 * zeros (the default) is a fixed PQ load — today's behaviour.  The
 * planning LP keeps treating the demand as fixed P (this is physical
 * load data, part of the gtopt-stability hand-off contract).
 */
struct ZipLoad
{
  double pz {0.0};  ///< constant-impedance share of P [p.u.]
  double pi {0.0};  ///< constant-current share of P [p.u.]
  double pp {0.0};  ///< constant-power share of P [p.u.]
  double qz {0.0};  ///< constant-impedance share of Q [p.u.]
  double qi {0.0};  ///< constant-current share of Q [p.u.]
  double qp {0.0};  ///< constant-power share of Q [p.u.]
};

using OptZipLoad = std::optional<ZipLoad>;

/// What a demand stands for.  Set by the expansions of `System`, never
/// read from nor written to JSON.
enum class DemandRole : std::uint8_t
{
  load,  ///< load to serve: `lmax − served` is unserved energy (default)
  battery_charge,  ///< charging power of a battery
                   ///< (`System::expand_batteries`): `lmax − served` is
                   ///< idle charging capacity, never unserved energy
};

/**
 * @struct Demand
 * @brief Represents an electrical demand (load) at a bus
 *
 * A demand consumes active power `load ∈ [0, lmax]` at its connected bus.
 * Any deficit between `lmax` and the served load is treated as unserved
 * demand and penalized at the global `demand_fail_cost`. When `expcap` and
 * `expmod` are non-null the solver may invest in additional load capacity.
 *
 * @see DemandProfile for time-varying demand profiles
 * @see DemandLP for the LP formulation
 */
struct Demand
{
  /// Canonical class-name constant used in LP row labels and config
  /// fields like `VariableScale::class_name`.  Single source of truth —
  /// `DemandLP` exposes no separate `ClassName` member; callers reach
  /// the constant via `Demand::class_name` directly (or
  /// `DemandLP::Element::class_name` in generic contexts).
  static constexpr LPClassName class_name {"Demand"};

  /// Opt-in to build retirement by `lifetime` (build_lifetime.hpp).
  /// The trait only enables the field: retirement happens only when
  /// `lifetime` is set, so a demand without it keeps today's LP.
  static constexpr bool has_build_lifetime = true;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Descriptive name
  OptActive active {};  ///< Activation status (default: active)
  OptName
      type {};  ///< Optional demand type tag (e.g. "residential", "industrial")
  OptName description {};  ///< Optional free-text description (e.g. conversion
                           ///< provenance)

  SingleId bus {unknown_uid};  ///< Bus ID where the demand is connected
  /// Pricing node (Pnode) whose marginal cost values this element's
  /// energy (CEN "barra de transferencia", ERCOT settlement point).
  /// Unset: the connection `bus`.  Pure metadata: never read by the LP.
  OptSingleId pricing_node {};
  OptTBRealFieldSched lmax {};  ///< Maximum served load [MW]
  OptTBRealFieldSched lmin {};  ///< Minimum served load [MW] per-(stage,
                                ///< block); see ``DemandAttrs::lmin``.
  OptTBRealFieldSched lossfactor {};  ///< Network loss factor [p.u.]
                                      ///< per-(stage, block).
  OptTBRealFieldSched fcost {};  ///< Demand curtailment cost [$/MWh]
                                 ///< per-(stage, block); see
                                 ///< ``DemandAttrs::fcost`` for accepted
                                 ///< JSON shapes.
  /// Stepwise demand-failure (VoLL) curve.  When non-empty it takes
  /// precedence over ``fcost`` and the global defaults: the served load
  /// is split into one LP column per segment (bounds
  /// ``fraction_k × lmax``, cost ``cost_k``).  A single segment is
  /// LP-identical to ``fcost``.  See ``FailSegment``.
  Array<FailSegment> fail_segments {};
  OptBool forced {};  ///< When true, load is fixed at lmax (PLP-style)
  OptTRealFieldSched
      emin {};  ///< Minimum energy that must be served per stage [MWh]
  OptTRealFieldSched ecost {};  ///< Energy-shortage cost [$/MWh]

  OptTRealFieldSched capacity {};  ///< Installed demand capacity [MW]
  OptTRealFieldSched expcap {};  ///< Capacity added per expansion module [MW]
  OptTRealFieldSched
      expmod {};  ///< Maximum number of expansion modules [dimensionless]
  OptTRealFieldSched
      capmax {};  ///< Absolute maximum capacity after expansion [MW]
  OptTRealFieldSched
      annual_capcost {};  ///< Annualized investment cost [$/MW-year]
  OptTRealFieldSched
      annual_derating {};  ///< Annual capacity derating factor [p.u./year]
  OptBool integer_expmod {};  ///< Integer-constrain the expmod variable

  /// @name Annuity from overnight cost (per-candidate private rate)
  /// Used only when ``annual_capcost`` is unset: the LP charges
  /// ``annual_capcost = overnight_capcost × CRF(wacc, economic_life)``.
  /// ``wacc`` unset → the social ``annual_discount_rate`` (a public
  /// project).  All unset (default) → today's LP.
  /// @{
  OptTRealFieldSched overnight_capcost {};  ///< Overnight investment cost
                                            ///< per unit of capacity [$/MW]
  OptTRealFieldSched economic_life {};  ///< Annuity life [years]
  OptTRealFieldSched wacc {};  ///< Private discount rate of the annuity
                               ///< [p.u./year]
  /// Fixed O&M of the expansion capacity [$/unit-year], charged on the
  /// capacity built from this stage on, next to the annuity and with
  /// the same stage discounting.  Unset → no fixed O&M.
  OptTRealFieldSched fixed_om_cost {};
  /// Lifetime [years] of the capacity built (opt-in).  A build of the
  /// stage starting at τ_s leaves `capainst` — and its annuity and
  /// fixed O&M leave `capacost` — at the first stage starting at
  /// τ ≥ τ_s + lifetime·8760 h (e.g. a GPU cohort of a data center
  /// retired after its economic life).  Unset (default) = builds stay
  /// until the end of the horizon, today's LP.  Not combined with
  /// `annual_derating`; a build and its retirement must fall in the
  /// same phase.
  OptReal lifetime {};
  /// @}

  /// Signed power factor of the served load under `network_model =
  /// "lindistflow"`: reactive load `sign(pf)·tan(acos|pf|)·load`
  /// (negative = leading / capacitive).  Unset → unity.
  OptReal power_factor {};

  /// Reactive load schedule [MVAr] per (stage, block), at full `lmax`:
  /// the reactive load is `qload · served / lmax` (scaled by the served
  /// share; `qload` itself when `lmax` is 0).  Overrides `power_factor`
  /// in the AC check and under LinDistFlow.  Unset → `power_factor`.
  OptTBRealFieldSched qload {};

  /// ZIP voltage-dependency composition of the load (see `ZipLoad`):
  /// physical load data of the gtopt-stability hand-off.  Unset (or all
  /// coefficients 0) = fixed PQ load, the LP's behaviour today.
  OptZipLoad zip {};

  /// Optional sink [$/MWh]: when set, the served load is a free
  /// variable in `[lmin, lmax]` worth `sink_price` per MWh (a negative
  /// price is a cost), with NO failure variable — unused `lmax` is not
  /// unserved energy and never reaches `fail_sol`.  `fcost`,
  /// `fail_segments` and `demand_fail_cost` do not apply.  Models a
  /// feeder's export through the substation, a dump load or a
  /// price-taking buyer.  Unset (default) → an ordinary demand.
  OptTBRealFieldSched sink_price {};

  /// Formulation of the `emin` minimum-energy requirement
  /// (`demand_emin_mode.hpp`): `"served"` (the floor acts on the served
  /// load, the shortfall priced at `ecost`, hard when `ecost` is unset)
  /// or `"lman"` (the legacy PLP path: extra per-block load `lman`
  /// rewarded at `ecost`, independent of `lmax`).  Unset →
  /// `"served"` when `emin_period` is set, else
  /// `model_options.demand_emin_mode`, else `"served"`.
  OptName emin_mode {};

  /// Period of the `emin` energy requirement on the SERVED load
  /// (`emin_mode = "served"`; unset = the stage):
  ///  - `"stage"`: `Σ_b Δt_b·load_b ≥ emin` over the stage,
  ///  - `"day"`:   the same per calendar day, `emin` in MWh/day; days
  ///    are the 24 h windows of the stage's real block hours (as
  ///    `Battery.max_cycles_day`; a partial last day gets the pro-rata
  ///    share).
  /// The load stays within `[lmin, lmax]` (a flexible load, e.g. a
  /// managed EV fleet: lmax = available charging power).  Hard unless
  /// `ecost` is set: then a shortfall column priced
  /// at `ecost` [$/MWh] relaxes it.  Set `sink_price: 0` for a
  /// flexible load: idle `lmax` headroom costs nothing and is not
  /// unserved energy.  `fcost: 0` gives the same LP, but the headroom is
  /// written to `fail_sol`.
  OptName emin_period {};

  /// Optional geographic position, WGS84 decimal degrees (EPSG:4326).
  /// Pure metadata for maps and exports: never read by the LP.
  OptReal lat {};  ///< Latitude [deg], -90..90 (north positive)
  OptReal lon {};  ///< Longitude [deg], -180..180 (east positive)

  /// Customers served by the demand [customers], per stage: the weight
  /// of the demand in SAIDI / SAIFI (`model_options.reliability_mode`).
  /// Unset → 0: the demand counts in the expected energy not supplied
  /// only.
  OptTRealFieldSched customers {};

  /// Internal role of the demand (not a JSON field).
  DemandRole role {DemandRole::load};

  /**
   * @brief Sets the demand attributes from a DemandAttrs object
   *
   * @tparam T Type of attributes (deduced automatically)
   * @param self  The demand object to update (deduced; supports
   * const/non-const).
   * @param attrs The attribute object to transfer values from
   * @return Reference to the updated demand object
   */
  auto& set_attrs(this auto&& self, auto&& attrs)
  {
    self.type = std::exchange(attrs.type, {});
    self.description = std::exchange(attrs.description, {});
    self.bus = std::exchange(attrs.bus, {});
    self.lmax = std::exchange(attrs.lmax, {});
    self.lmin = std::exchange(attrs.lmin, {});
    self.lossfactor = std::exchange(attrs.lossfactor, {});
    self.fcost = std::exchange(attrs.fcost, {});
    self.fail_segments = std::exchange(attrs.fail_segments, {});
    self.forced = std::exchange(attrs.forced, {});
    self.emin = std::exchange(attrs.emin, {});
    self.ecost = std::exchange(attrs.ecost, {});

    self.capacity = std::exchange(attrs.capacity, {});
    self.expcap = std::exchange(attrs.expcap, {});
    self.expmod = std::exchange(attrs.expmod, {});
    self.capmax = std::exchange(attrs.capmax, {});
    self.annual_capcost = std::exchange(attrs.annual_capcost, {});
    self.annual_derating = std::exchange(attrs.annual_derating, {});
    self.integer_expmod = std::exchange(attrs.integer_expmod, {});

    return self;
  }
};
}  // namespace gtopt
