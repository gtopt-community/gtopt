/**
 * @file      converter.hpp
 * @brief     Defines the Converter structure for battery-generator coupling
 * @date      Wed Apr  2 01:40:47 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the Converter structure which couples a Battery to a
 * Generator (discharge path) and a Demand (charge path), enabling energy
 * storage dispatch modeling in the LP formulation.
 *
 * ### JSON Example
 * ```json
 * {
 *   "uid": 1,
 *   "name": "conv1",
 *   "battery": "bess1",
 *   "generator": "g_discharge",
 *   "demand": "d_charge",
 *   "conversion_rate": 1.0
 * }
 * ```
 *
 * Fields that accept a `number/array/string` value can hold:
 * - A scalar constant
 * - A 1-D inline array indexed by `[stage]`
 * - A filename string referencing a Parquet/CSV schedule in
 *   `input_directory/Converter/`
 */

#pragma once

#include <gtopt/demand.hpp>
#include <gtopt/generator.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>

namespace gtopt
{

/**
 * @struct Converter
 * @brief Couples a battery to a generator (discharge) and a demand (charge)
 *
 * A converter links:
 * - A @ref Battery as the energy source/sink
 * - A @ref Generator for the discharge (generation) path
 * - A @ref Demand for the charge (load) path
 *
 * The `conversion_rate` is the grid-side power (MW) per unit of
 * battery-side power (MWh/h), the same factor on discharge and charge: it
 * rescales the battery and models no loss.  Losses are the battery's
 * `input_efficiency` / `output_efficiency`.
 *
 * @see Battery for energy storage parameters
 * @see ConverterLP for the LP formulation
 */
struct Converter
{
  /// Canonical class-name constant used in LP row labels and config
  /// fields like `VariableScale::class_name`.  Single source of truth —
  /// `ConverterLP` exposes no separate `ClassName` member; callers reach
  /// the constant via `Converter::class_name` directly (or
  /// `ConverterLP::Element::class_name` in generic contexts).
  static constexpr LPClassName class_name {"Converter"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)

  SingleId battery {unknown_uid};  ///< ID of the linked battery
  SingleId generator {unknown_uid};  ///< ID of the discharge generator
  SingleId demand {unknown_uid};  ///< ID of the charge demand

  /// Grid-side per battery-side power [MW/(MWh/h), dimensionless], on
  /// discharge (`gen = rate · fout`) and charge (`load = rate · finp`)
  /// alike, so no loss is modelled; default = 1.0
  OptTRealFieldSched conversion_rate {};

  OptTRealFieldSched capacity {};  ///< Installed power capacity [MW]
  OptTRealFieldSched expcap {};  ///< Power capacity per expansion module [MW]
  OptTRealFieldSched
      expmod {};  ///< Maximum number of expansion modules [dimensionless]
  OptTRealFieldSched capmax {};  ///< Absolute maximum power capacity [MW]
  OptTRealFieldSched
      annual_capcost {};  ///< Annualized investment cost [$/MW-year]
  OptTRealFieldSched
      annual_derating {};  ///< Annual capacity derating factor [p.u./year]
  OptBool integer_expmod {};  ///< Integer-constrain the expmod variable

  /// @name Annuity from overnight cost (per-candidate private rate)
  /// Used only when ``annual_capcost`` is unset: the LP charges
  /// ``annual_capcost = overnight_capcost × CRF(wacc, economic_life)``,
  /// CRF(r, n) = r(1+r)^n / ((1+r)^n − 1).  ``wacc`` unset → the social
  /// ``annual_discount_rate`` (the stage discount factors are never
  /// changed).  All unset (default) → today's LP.
  /// @{
  OptTRealFieldSched overnight_capcost {};  ///< Overnight investment cost
                                            ///< per unit of capacity [$/MW]
  OptTRealFieldSched economic_life {};  ///< Annuity life [years]
  OptTRealFieldSched wacc {};  ///< Private discount rate of the annuity
                               ///< (WACC / hurdle rate) [p.u./year]
  /// Fixed O&M of the expansion capacity [$/unit-year], charged on the
  /// capacity built from this stage on, next to the annuity and with
  /// the same stage discounting.  Unset → no fixed O&M.
  OptTRealFieldSched fixed_om_cost {};
  /// @}

  /// Gate the inner ``Demand.{lmin,lmax}`` and ``Generator.{pmin,pmax}``
  /// bounds with per-block INTEGER commitment binaries.  When set,
  /// the LP adds two integer columns per block — ``u_charge``,
  /// ``u_discharge``, each in ``{0, 1}`` — plus C2-style rows:
  ///
  ///     load    ≥ lmin × u_charge       load    ≤ lmax × u_charge
  ///     gen     ≥ pmin × u_discharge    gen     ≤ pmax × u_discharge
  ///
  /// and resets the static col floors on ``load`` / ``gen`` to 0 so
  /// the bounds only fire when the corresponding binary is 1.
  /// Mirrors UC.jl's conditional ``Minimum charge/discharge rate
  /// (MW)`` semantics.  Always integer (commitment is a MIP feature
  /// by convention — for LP-only solves leave ``commitment`` unset
  /// and accept hard static floors).  Set by
  /// ``System::expand_batteries()`` when ``Battery.commitment`` is
  /// enabled.
  OptBool commitment {};

  /// Charge/discharge exclusivity constraint ``u_charge + u_discharge
  /// ≤ 1`` per block (row ``charge_discharge_exclusive``).  Only used
  /// with ``commitment = true``; unset means true.  Set by
  /// ``System::expand_batteries()`` from
  /// ``Battery.exclusive_charge_discharge``.
  OptBool exclusive_charge_discharge {};

  /// Single per-block mode binary ``z`` (``mode`` column) with the rows
  /// ``gen ≤ Pd·z`` (``mode_discharge``) and ``load ≤ Pc·(1 − z)``
  /// (``mode_charge``): charge and discharge are exclusive with one
  /// integer per block.  Incompatible with ``commitment`` and with
  /// positive charge / discharge floors.  Unset: follows
  /// ``model_options.battery_mode_binary``.  Set by
  /// ``System::expand_batteries()`` from ``Battery.mode_binary``.
  OptBool mode_binary {};

  /// Fixed storage duration [h] of the linked battery: per stage
  /// ``battery capainst = energy_power_ratio × converter capainst``
  /// (added only when both capacity columns exist).  Set by
  /// ``System::expand_batteries()`` from ``Battery.energy_power_ratio``.
  OptReal energy_power_ratio {};
};

}  // namespace gtopt
