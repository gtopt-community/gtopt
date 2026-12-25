/**
 * @file      coal_supply.hpp
 * @brief     Coal injection at a coal node (ship arrivals, rail, mine)
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``CoalSupply`` injects coal into ``coal_node``: one ``flow``
 * column per block [t/h] in ``[fmin, fmax]`` at ``cost`` [$/t], with
 * an optional ``volume`` per stage (Σ_b Δt_b · flow_b ≤ volume).  Same
 * fields and LP as ``GasSupply`` (shared ``CarrierSupplyLP``).
 *
 * Ship arrivals: ``arrivals`` lists the scheduled cargoes (input
 * data, ``CargoArrival``).  Each unloads at its berth rate into the
 * node; ships at one berth unload one at a time.  In the unloading
 * blocks the flow is fixed to the injection (``fmin = fmax``) at the
 * cargo price; elsewhere ``fmin`` / ``fmax`` / ``cost`` apply, and
 * ``fmax`` defaults to 0 when ``arrivals`` is set (a ship supply
 * injects only while unloading).  An import or a mine is a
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
 * @struct CoalSupply
 * @brief Coal source at a ``CoalNode``.
 */
struct CoalSupply
{
  static constexpr LPClassName class_name {"CoalSupply"};
  static constexpr Carrier carrier = Carrier::Coal;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< "ship", "rail", "mine", …

  /// The ``CoalNode`` the supply injects into (uid or name).
  SingleId coal_node {unknown_uid};
  /// Minimum injection [t/h] per (stage, block).  Default 0.
  OptTBRealFieldSched fmin {};
  /// Maximum injection [t/h] per (stage, block).  Unset = unbounded.
  OptTBRealFieldSched fmax {};
  /// Coal cost [$/t] per stage.  Default 0.
  OptTRealFieldSched cost {};
  /// Volume available over each stage [t]: Σ_b Δt_b f_b ≤ volume.
  OptReal volume {};
  /// Scheduled ship cargoes [t] (see ``CargoArrival``).
  Array<CargoArrival> arrivals {};
};

}  // namespace gtopt
