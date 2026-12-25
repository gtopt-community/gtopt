/**
 * @file      fuel_oil_supply.hpp
 * @brief     Fuel-oil injection at a fuel-oil node (refinery, imports, ships)
 * @date      Sun Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``FuelOilSupply`` injects fuel oil into ``fuel_oil_node``: one
 * ``flow`` column per block [m³/h] in ``[fmin, fmax]`` at ``cost``
 * [$/m³], with an optional ``volume`` per stage (Σ_b Δt_b · flow_b ≤
 * volume).  Same fields and LP as ``GasSupply`` / ``DieselSupply``
 * (shared ``CarrierSupplyLP``).
 *
 * Ship arrivals: ``arrivals`` lists the scheduled cargoes (input
 * data, ``CargoArrival``).  Each unloads at its berth rate into the
 * node; ships at one berth unload one at a time.  In the unloading
 * blocks the flow is fixed to the injection (``fmin = fmax``) at the
 * cargo price; elsewhere ``fmin`` / ``fmax`` / ``cost`` apply, and
 * ``fmax`` defaults to 0 when ``arrivals`` is set (a ship supply
 * injects only while unloading).  A refinery output or an import is a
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
 * @struct FuelOilSupply
 * @brief Fuel-oil source at a ``FuelOilNode``.
 */
struct FuelOilSupply
{
  static constexpr LPClassName class_name {"FuelOilSupply"};
  static constexpr Carrier carrier = Carrier::FuelOil;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< "ship", "import", "refinery", …

  /// The ``FuelOilNode`` the supply injects into (uid or name).
  SingleId fuel_oil_node {unknown_uid};
  /// Minimum injection [m³/h] per (stage, block).  Default 0.
  OptTBRealFieldSched fmin {};
  /// Maximum injection [m³/h] per (stage, block).  Unset = unbounded.
  OptTBRealFieldSched fmax {};
  /// Fuel-oil cost [$/m³] per stage.  Default 0.
  OptTRealFieldSched cost {};
  /// Volume available over each stage [m³]: Σ_b Δt_b f_b ≤ volume.
  OptReal volume {};
  /// Scheduled ship cargoes [m³] (see ``CargoArrival``).
  Array<CargoArrival> arrivals {};
};

}  // namespace gtopt
