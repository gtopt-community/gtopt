/**
 * @file      bus.hpp
 * @brief     Busbar electrical model definition
 * @date      Tue Mar 18 13:31:45 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defines the Bus struct representing an electrical busbar (node) in a
 * power system network. Buses serve as connection points for generators,
 * demands, and transmission lines.
 *
 * ### JSON Example
 * ```json
 * {
 *   "uid": 1,
 *   "name": "b1",
 *   "voltage": 220.0,
 *   "use_kirchhoff": true
 * }
 * ```
 */

#pragma once

#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>

namespace gtopt
{

/**
 * @brief Electrical busbar (node) in the power network
 *
 * Represents a busbar in power system analysis with electrical properties
 * and operational status. In DC power flow (Kirchhoff) mode a voltage-angle
 * variable θ is created for every bus; the reference bus is fixed at θ = 0.
 *
 * @see Line for branch connections between buses
 * @see Generator, Demand for injections at a bus
 */
struct Bus
{
  /// Canonical class-name constant used in LP row labels and config
  /// fields like `VariableScale::class_name`.  Single source of truth —
  /// `BusLP` exposes no separate `ClassName` member; callers reach the
  /// constant via `Bus::class_name` directly (or
  /// `BusLP::Element::class_name` in generic contexts).
  static constexpr LPClassName class_name {"Bus"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Operational status (default: active)
  OptName type {};  ///< Optional bus type tag (e.g. "pq", "pv", "slack")
  OptName description {};  ///< Optional free-text description (e.g. conversion
                           ///< provenance)
  OptReal voltage {};  ///< Nominal voltage level [kV].
                       ///< Used by needs_kirchhoff() to filter low-V buses.
  OptReal reference_theta {};  ///< Fixed voltage angle for reference bus [rad]
  OptBool use_kirchhoff {};  ///< Override global Kirchhoff setting for this bus

  /// @name LinDistFlow fields (`model_options.network_model =
  /// "lindistflow"`; ignored by the DC model)
  /// @{
  OptReal vmin_pu {};  ///< Minimum voltage magnitude [p.u.] (unset: none)
  OptReal vmax_pu {};  ///< Maximum voltage magnitude [p.u.] (unset: none)
  /// Fixed voltage magnitude [p.u.] (slack / substation bus).  A bus with
  /// `reference_theta` and no `reference_voltage` is held at 1 p.u.
  OptReal reference_voltage {};
  /// Shunt reactive injection at 1 p.u. [MVAr]; the LP injects
  /// `shunt_q · |V|²` (positive = capacitive, e.g. line charging or a
  /// fixed capacitor bank; negative = reactor).
  OptReal shunt_q {};
  /// Shunt active injection at 1 p.u. [MW]; the AC power flow consumes
  /// `shunt_p · |V|²` (positive = a constant-conductance load, e.g. a
  /// resistive shunt or corona loss; negative = conductance generation).
  /// The DC LP ignores it (AC check / LinDistFlow / stability data).
  OptReal shunt_p {};
  /// Radial zone membership for `model_options.ldf_radiality` (default
  /// true).  A `false` bus belongs to a meshed sector: the radiality
  /// rows skip the lines between two meshed buses and treat a meshed
  /// bus as a root of the radial feeders hanging from it.
  OptBool ldf_radial {};
  /// Network model of this bus in the mixed per-zone model
  /// (`model_options.ldf_voltage_max` set): `"dc"` or `"lindistflow"`;
  /// unset: from the voltage threshold.
  OptName network_model {};
  /// @}

  /// Optional geographic position, WGS84 decimal degrees (EPSG:4326).
  /// Pure metadata for maps and exports: never read by the LP.
  OptReal lat {};  ///< Latitude [deg], -90..90 (north positive)
  OptReal lon {};  ///< Longitude [deg], -180..180 (east positive)

  /// @name Pricing node (settlement) metadata
  /// Pure metadata: never read by the LP.  A pricing node (Pnode, the
  /// ISO-market term; ERCOT "settlement point", CEN "barra de
  /// transferencia") is a bus where the market prices energy: the
  /// marginal cost (CMg / LMP) of every element is settled at one of them
  /// (the element's `pricing_node`).  Network reductions
  /// (`gtopt_reduce_network`) retain pricing nodes first.
  /// @{
  /// Whether this bus is a pricing node.  Unset means true: in a PLP /
  /// PLEXOS case every bus is one; only an explicit `false` marks a bus
  /// that is not (e.g. an auxiliary or collector bus of a full network).
  OptBool pricing_node {};
  /// Operator key of the pricing node (CEN BARRA_TRANSF key, e.g.
  /// `A.JAHUEL______220`); unset when the bus is not a pricing node.
  OptName pricing_node_key {};
  /// @}

  /**
   * @brief Determines if Kirchhoff's law should be applied
   * @param v_threshold Minimum voltage threshold for application
   * @return true if Kirchhoff's law should be applied
   */
  [[nodiscard]] constexpr bool needs_kirchhoff(const double v_threshold) const
  {
    return use_kirchhoff.value_or(true)
        && voltage
               .transform([v_threshold](double v) { return v > v_threshold; })
               .value_or(true);
  }
};

}  // namespace gtopt
