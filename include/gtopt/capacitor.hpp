/**
 * @file      capacitor.hpp
 * @brief     Shunt capacitor bank with switched steps and investment
 * @date      Fri Nov 28 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``Capacitor`` injects reactive power at a bus under
 * ``network_model = "lindistflow"`` (it adds nothing to the DC model).
 * The bank size is a capacity in MVAr (``capacity``, expandable through
 * ``expcap`` / ``expmod`` / ``annual_capcost`` like any other element);
 * ``q_step`` is the size of one switching step.  A fixed bank keeps
 * every installed step in service; a ``switched`` bank picks the number
 * of steps in service per block (an integer by default).
 *
 * The injection of n steps is ``n · q_step · vmin_pu²`` of the bus: the
 * physical ``n · q_step · |V|²`` evaluated at the lowest allowed
 * voltage, so the LP never counts on more reactive support than the
 * bank gives (no far-end optimism; exact at |V| = vmin, conservative
 * above).  A bus without ``vmin_pu`` uses 1 p.u.
 */

#pragma once

#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

struct Capacitor
{
  static constexpr LPClassName class_name {"Capacitor"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Operational status (default: active)
  SingleId bus {unknown_uid};  ///< Bus the bank is connected to

  /// Size of one switching step [MVAr at 1 p.u.].  Unset: one step of
  /// the whole bank (a fixed bank with no steps).  Negative: a shunt
  /// reactor (each step absorbs |q_step|·|V|²; `capacity` stays the
  /// magnitude).
  OptReal q_step {};
  /// True: the steps in service are chosen per block (switched bank).
  /// False (default): every installed step is always in service.
  OptBool switched {};
  /// True (default): the number of steps in service is an integer
  /// (switched banks only).  False: its LP relaxation.
  OptBool integer_steps {};
  /// Squared bus voltage [p.u.²] the bank's reactive injection is taken
  /// at under LinDistFlow, per (stage, block): `Q = q_step·n·ldf_vsq`.
  /// Unset: `vmin_pu²` of the bus (1 when unset), the conservative
  /// default.  An AC sequential-LP loop (`gtopt2opendss slp`) sets the
  /// AC `|V|²` of the previous iterate.
  OptTBRealFieldSched ldf_vsq {};
  /// Voltage band [p.u.] of a switched bank in the AC check
  /// (`model_options.ac_check`): steps are switched in (capacitor) or
  /// out (reactor) while the bus |V| is below `vmin_pu`, and the other
  /// way while above `vmax_pu`, one step per round within
  /// [0, capacity/|q_step|].  Unset: the steps stay as dispatched (the
  /// LinDistFlow LP value, else all in service).  Not used by the LP.
  OptReal vmin_pu {};
  OptReal vmax_pu {};

  /// @name Bank size [MVAr] and its expansion (see `Capacity`)
  /// @{
  OptTRealFieldSched capacity {};
  OptTRealFieldSched expcap {};
  OptTRealFieldSched expmod {};
  OptTRealFieldSched capmax {};
  OptTRealFieldSched annual_capcost {};  ///< [$/MVAr-year]
  OptTRealFieldSched annual_derating {};
  OptBool integer_expmod {};
  /// @}

  /// Optional geographic position, WGS84 decimal degrees (EPSG:4326).
  /// Pure metadata for maps and exports: never read by the LP.
  OptReal lat {};  ///< Latitude [deg], -90..90 (north positive)
  OptReal lon {};  ///< Longitude [deg], -180..180 (east positive)
};

}  // namespace gtopt
