/**
 * @file      carrier_process.hpp
 * @brief     Multi-input / multi-output technology on carrier nodes
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * ``CarrierProcess`` is the technology of an energy-system model
 * (OSeMOSYS ``TECHNOLOGY``, TIMES process): one **activity** column per
 * (mode, scenario, stage, block) that draws its inputs from and injects
 * its outputs into carrier balance nodes in fixed proportions
 *
 *     withdrawal from input node  f = ratio_f · activity_m
 *     injection into output node  f = ratio_f · activity_m
 *
 * (OSeMOSYS ``InputActivityRatio`` / ``OutputActivityRatio``).  Any
 * number of inputs and outputs, on any carriers (``Bus`` for
 * electricity, ``CommodityNode`` for fuels and energy services, the
 * hydrogen / thermal / ammonia nodes): a refinery (crude → diesel +
 * gasoline), a power plant (coal → electricity), a heater
 * (electricity → heat service), an import (nothing → diesel).
 *
 * The **capacity** limits the total activity of all modes, block by
 * block:
 *
 *     Σ_m activity_m,b ≤ capacity_factor_b · capacity_to_activity · C_t
 *
 * where ``C_t`` is the installed capacity (``capacity`` when fixed, the
 * ``capainst`` column of the expansion model otherwise).  Capacity and
 * activity units differ by ``capacity_to_activity`` (OSeMOSYS
 * ``CapacityToActivityUnit``, e.g. 31.536 PJ/year per GW).
 *
 * Costs: ``vcost`` per unit of activity × hours (every mode),
 * ``annual_fixed_cost`` per unit of **total** installed capacity and
 * year (existing + built, OSeMOSYS ``FixedCost``), and the expansion
 * annuity ``annual_capcost`` (or ``overnight_capcost`` × CRF) of the
 * capacity built.  ``lifetime`` retires each build after that many
 * years (capacity and annuity), the OSeMOSYS ``OperationalLife`` of new
 * capacity; unset = built capacity stays until the end of the horizon
 * (the default of every gtopt expansion element).
 *
 * Modes (OSeMOSYS ``MODE_OF_OPERATION``): a flow belongs to one mode
 * (``mode``, 1-based, default 1); each mode has its own activity
 * columns and they share the capacity.  At most
 * ``model_options.process_max_modes`` hand-written modes (default 8);
 * an ``OperatingMap`` with ``formulation: "modes"`` generates up to
 * ``CarrierProcess::max_modes`` (one per map point).  Modes 1..8 have
 * the AMPL names ``activity`` … ``activity_8``.
 */

#pragma once

#include <cstddef>
#include <vector>

#include <gtopt/carrier.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/**
 * @struct ProcessFlow
 * @brief One input or output of a CarrierProcess
 */
struct ProcessFlow
{
  /// Carrier of the node (resolves ``node`` against the matching
  /// array: ``electric`` → Bus, ``commodity`` → CommodityNode, ...).
  /// JSON key ``node_carrier``: a plain ``carrier`` key would be
  /// rewritten to ``fuel`` by the PyPSA naming dialect.
  Carrier node_carrier {Carrier::Commodity};
  /// The balance node (uid or name).
  SingleId node {unknown_uid};
  /// Flow per unit of activity [node unit / activity unit].  Default 1.
  Real ratio {1.0};
  /// Mode of operation the flow belongs to (1-based).  Default 1.
  OptInt mode {};

  [[nodiscard]] constexpr int mode_or_default() const noexcept
  {
    return mode.value_or(1);
  }

  /// True when the mode is in [1, CarrierProcess::max_modes].
  [[nodiscard]] constexpr bool mode_in_range() const noexcept;
};

/**
 * @struct CarrierProcess
 * @brief Technology converting carriers with input / output ratios
 */
struct CarrierProcess
{
  /// Canonical class-name used in LP row labels and PAMPL element
  /// resolution.  Matches the JSON ``carrier_process_array`` entry name.
  static constexpr LPClassName class_name {"CarrierProcess"};

  /// Structural ceiling of the number of modes (the largest map an
  /// `OperatingMap` may generate modes from).  Hand-written modes are
  /// limited by `model_options.process_max_modes` (default 8).
  static constexpr int max_modes = 4096;

  /// Modes with an AMPL / output name `activity` … `activity_8` that
  /// the attribute catalogue lists; higher modes are named
  /// `activity_<m>` in the outputs only.
  static constexpr int max_named_modes = 8;

  /// Opt-in to build retirement by `lifetime` (build_lifetime.hpp).
  static constexpr bool has_build_lifetime = true;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Operational status (default: active)
  OptName type {};  ///< Optional tag ("power_plant", "refinery", ...)

  std::vector<ProcessFlow> inputs {};  ///< Flows drawn from nodes
  std::vector<ProcessFlow> outputs {};  ///< Flows injected into nodes

  /// Variable cost per unit of activity × hour [$/(activity unit · h)],
  /// charged on the activity of every mode.  Default 0.
  OptTBRealFieldSched vcost {};
  /// Fraction of the capacity available as activity in a block
  /// [p.u.] (OSeMOSYS ``CapacityFactor``).  Default 1.
  OptTBRealFieldSched capacity_factor {};
  /// Activity per unit of capacity [activity unit / capacity unit]
  /// (OSeMOSYS ``CapacityToActivityUnit``).  Default 1.
  OptReal capacity_to_activity {};
  /// Fixed cost per unit of total installed capacity (existing and
  /// built) and year [$/(capacity unit · year)].  Unset = none.
  OptTRealFieldSched annual_fixed_cost {};
  /// Minimum total installed capacity [capacity unit] (OSeMOSYS
  /// ``TotalAnnualMinCapacity``); above the existing ``capacity`` it
  /// forces a build.  Unset = none.
  OptTRealFieldSched capmin {};
  /// Years a build stays in service: the capacity built in a stage that
  /// starts at τ_s retires at the first stage that starts at
  /// τ ≥ τ_s + lifetime (8760-h years, build_lifetime.hpp), and its
  /// annuity stops with it.  Unset or +inf = never (built capacity
  /// stays until the end of the horizon).  Must be > 0; a build and its
  /// retirement must fall in the same phase; not with
  /// `annual_derating` (validate_planning rejects both).
  OptReal lifetime {};

  // ── Capacity expansion ──────────────────────────────────────────
  OptTRealFieldSched capacity {};  ///< Existing capacity per stage
                                   ///< (OSeMOSYS ``ResidualCapacity``)
  OptTRealFieldSched expcap {};  ///< Capacity per expansion module
  OptTRealFieldSched expmod {};  ///< Maximum expansion modules per stage
  OptTRealFieldSched capmax {};  ///< Maximum total installed capacity
  OptTRealFieldSched annual_capcost {};  ///< Annuity of the built
                                         ///< capacity [$/(unit · year)]
  OptTRealFieldSched annual_derating {};  ///< Annual derating factor
  OptBool integer_expmod {};  ///< Integer-constrain the expmod variable
  OptTRealFieldSched overnight_capcost {};  ///< Overnight cost [$/unit]
  OptTRealFieldSched economic_life {};  ///< Annuity life [years]
  OptTRealFieldSched wacc {};  ///< Private discount rate of the annuity
};

constexpr bool ProcessFlow::mode_in_range() const noexcept
{
  const int m = mode_or_default();
  return m >= 1 && m <= CarrierProcess::max_modes;
}

/// Array slot (0-based) of the mode of @p flow.  The mode must be in
/// range (`mode_in_range`, checked by validate_planning and by the
/// CarrierProcessLP constructor): the one int → size_t conversion of
/// the mode index.
[[nodiscard]] constexpr std::size_t mode_slot(const ProcessFlow& flow) noexcept
{
  return static_cast<std::size_t>(flow.mode_or_default() - 1);
}

}  // namespace gtopt
