/**
 * @file      kerosene_supply.hpp
 * @brief     Kerosene supply (price, optional cap) at a kerosene node
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Injection of kerosene (parafina) at ``kerosene_node``: ``flow`` [m³/h] in
 * ``[fmin, fmax]``, ``cost`` [$/m³], optional ``volume`` per stage
 * [m³] (regional harvest / sales cap).  Same LP as ``GasSupply``
 * (shared ``CarrierSupplyLP``), without ship arrivals.
 */

#pragma once

#include <gtopt/carrier.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/// Priced kerosene (parafina) supply with an optional rate / stage cap.
struct KeroseneSupply
{
  static constexpr LPClassName class_name {"KeroseneSupply"};
  static constexpr Carrier carrier = Carrier::Kerosene;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< "refinery", "import", "retail", …

  /// The ``KeroseneNode`` the supply injects into (uid or name).
  SingleId kerosene_node {unknown_uid};
  /// Minimum injection [m³/h] per (stage, block).  Default 0.
  OptTBRealFieldSched fmin {};
  /// Maximum injection [m³/h] per (stage, block).  Unset = unbounded.
  OptTBRealFieldSched fmax {};
  /// Price [$/m³] per stage.  Default 0.
  OptTRealFieldSched cost {};
  /// Quantity available over each stage [m³]: Σ_b Δt_b f_b ≤ volume.
  OptReal volume {};
};

}  // namespace gtopt
