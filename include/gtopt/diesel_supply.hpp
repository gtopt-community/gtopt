/**
 * @file      diesel_supply.hpp
 * @brief     Diesel injection at a diesel node (ships, imports, refinery)
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``DieselSupply`` injects diesel into ``diesel_node``: one ``flow``
 * column per block [m³/h] in ``[fmin, fmax]`` at ``cost`` [$/m³], with
 * an optional ``volume`` per stage (Σ_b Δt_b · flow_b ≤ volume).  Same
 * fields and LP as ``GasSupply`` (shared ``CarrierSupplyLP``).
 *
 * Ship arrivals: ``arrivals`` lists the scheduled cargoes (input
 * data, ``CargoArrival``).  Each unloads at its berth rate into the
 * node; ships at one berth unload one at a time.  In the unloading
 * blocks the flow is fixed to the injection (``fmin = fmax``) at the
 * cargo price; elsewhere ``fmin`` / ``fmax`` / ``cost`` apply, and
 * ``fmax`` defaults to 0 when ``arrivals`` is set (a ship supply
 * injects only while unloading).  An import or a refinery is a
 * price with a rate cap.
 */

#pragma once

#include <gtopt/cargo_arrival.hpp>
#include <gtopt/carrier.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/**
 * @struct DieselSupply
 * @brief Diesel source at a ``DieselNode``.
 */
struct DieselSupply
{
  static constexpr LPClassName class_name {"DieselSupply"};
  static constexpr Carrier carrier = Carrier::Diesel;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< "ship", "import", "refinery", …

  /// The ``DieselNode`` the supply injects into (uid or name).
  SingleId diesel_node {unknown_uid};
  /// Minimum injection [m³/h] per (stage, block).  Default 0.
  OptTBRealFieldSched fmin {};
  /// Maximum injection [m³/h] per (stage, block).  Unset = unbounded.
  OptTBRealFieldSched fmax {};
  /// Diesel cost [$/m³] per stage.  Default 0.
  OptTRealFieldSched cost {};
  /// Volume available over each stage [m³]: Σ_b Δt_b f_b ≤ volume.
  OptReal volume {};
  /// Scheduled ship cargoes [m³] (see ``CargoArrival``).
  Array<CargoArrival> arrivals {};
};

}  // namespace gtopt
