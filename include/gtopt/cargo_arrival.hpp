/**
 * @file      cargo_arrival.hpp
 * @brief     Scheduled ship arrivals of a carrier supply (input data)
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``CargoArrival`` is one ship of a published arrival programme (in
 * Chile the Coordinador's "Programas Anuales de Arribo de Barcos"): a
 * cargo of ``cargo`` units (m³ of diesel, t of coal) arriving at hour
 * ``arrival`` of the horizon and unloaded at ``unloading_rate`` [unit/h]
 * into the supply's node.  The schedule is **input data**: never
 * optimised.  It is a shared option of ``CarrierSupplyLP``
 * (``DieselSupply``, ``CoalSupply``; LNG and fuel oil later).
 *
 * Per scenario, the ship may be late (``delay``) or not come at all
 * (``cancelled``).  Ships sharing a ``berth`` (by name, across the
 * supplies of one carrier; default: the supply's own name) unload one
 * at a time, in order of realised arrival: a ship whose berth is busy
 * waits until the previous one has finished (a deterministic queue,
 * no binary).  The expansion fixes the supply's flow column to the
 * resulting injection in the unloading blocks (``fmin = fmax``).
 *
 * @see carrier_supply_lp.hpp  expansion and LP
 */

#pragma once

#include <gtopt/basic_types.hpp>

namespace gtopt
{

/// Late arrival of a cargo in one scenario.
struct CargoDelay
{
  Uid scenario {unknown_uid};  ///< The ``Scenario`` uid
  Real hours {0.0};  ///< Delay [h] added to the scheduled arrival
};

/// One scheduled ship cargo of a carrier supply.
struct CargoArrival
{
  OptName name {};  ///< Ship / cargo label (logs)
  Real cargo {0.0};  ///< Cargo size [stock unit: m³, t]
  /// Scheduled arrival [h from the start of the horizon]: unloading
  /// starts then, or when the berth is free.
  Real arrival {0.0};
  /// Berth unloading rate [stock unit / h]; required, > 0.
  OptReal unloading_rate {};
  /// Berth name; ships at one berth unload one at a time.  Default:
  /// the supply's own name.
  OptName berth {};
  /// Price of the cargo [$ / stock unit].  Default: the supply ``cost``.
  OptReal price {};
  /// Late arrival per scenario (unlisted scenarios: on time).
  Array<CargoDelay> delay {};
  /// Scenario uids in which the ship does not come.
  Array<Uid> cancelled {};
};

}  // namespace gtopt
