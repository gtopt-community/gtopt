/**
 * @file      lpg_supply.hpp
 * @brief     Lpg supply (price, optional cap) at a lpg node
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Injection of LPG (GLP) at ``lpg_node``: ``flow`` [t/h] in
 * ``[fmin, fmax]``, ``cost`` [$/t], optional ``volume`` per stage
 * [t] (regional harvest / sales cap).  Same LP as ``GasSupply``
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

/// Priced LPG (GLP) supply with an optional rate / stage cap.
struct LpgSupply
{
  static constexpr LPClassName class_name {"LpgSupply"};
  static constexpr Carrier carrier = Carrier::Lpg;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< "import", "refinery", "retail", …

  /// The ``LpgNode`` the supply injects into (uid or name).
  SingleId lpg_node {unknown_uid};
  /// Minimum injection [t/h] per (stage, block).  Default 0.
  OptTBRealFieldSched fmin {};
  /// Maximum injection [t/h] per (stage, block).  Unset = unbounded.
  OptTBRealFieldSched fmax {};
  /// Price [$/t] per stage.  Default 0.
  OptTRealFieldSched cost {};
  /// Quantity available over each stage [t]: Σ_b Δt_b f_b ≤ volume.
  OptReal volume {};
};

}  // namespace gtopt
