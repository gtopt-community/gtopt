/**
 * @file      datacenter.hpp
 * @brief     AI data center: an investable demand with token revenue
 * @date      Wed Dec  9 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A `DataCenter` is a site at a bus that sells **tokens**.  Its IT load
 * is a set of vintaged GPU cohorts; each cohort becomes one sink
 * `Demand` (`<dc>_<cohort>`, `type: "datacenter"`, `sink_price: 0`)
 * through `System::expand_datacenters()`, so the cohort reuses the
 * Demand machinery: served-load column at the bus, capacity row,
 * expansion with annuity (`overnight_capcost` + `economic_life` +
 * `wacc`), fixed O&M and retirement at the end of its `lifetime`.
 *
 * `DataCenterLP` adds the economic layer on top of those loads:
 *  - the facility (shell + connection) capacity `F` with its own,
 *    longer-lived expansion: `Σ_k load_k,b ≤ F` per block;
 *  - a token market of decreasing price tranches per stage, each
 *    capped (`quantity`), sold against the tokens the cohorts produce
 *    (`tokens_per_mwh` × energy) — revenue as a negative cost;
 *  - a firm share (`load_k,b ≥ φ·X_k`) and a curtailment budget per
 *    day / stage window (`Σ_b Δ_b load ≥ (1−ψ)·ν·Σ_b Δ_b X`): windows
 *    close inside the stage, so there is no new SDDP state;
 *  - optional spatial shifts of token demand to another site, priced
 *    per token moved.
 *
 * ### JSON Example
 * ```json
 * {
 *   "uid": 1, "name": "dc_rm", "bus": "b1",
 *   "capmax": 300, "expcap": 1, "expmod": 300, "annual_capcost": 1.24e6,
 *   "lifetime": 20,
 *   "cohort_array": [
 *     {"uid": 1, "name": "b200", "tokens_per_mwh": 10,
 *      "capacity": 0, "expcap": 1, "expmod": 300,
 *      "overnight_capcost": 2.29e7, "economic_life": 5, "lifetime": 5}
 *   ],
 *   "token_tranches": [{"price": 400, "quantity": 1500},
 *                      {"price": 150, "quantity": 1500}],
 *   "firm_share": 0.75, "curtail_budget": 0.01, "flex_window": "day"
 * }
 * ```
 */

#pragma once

#include <cstddef>

#include <gtopt/capacity.hpp>
#include <gtopt/lp_class_name.hpp>

namespace gtopt
{

/**
 * @struct TokenTranche
 * @brief One step of the decreasing token-demand curve of a site
 *
 * The site sells up to `quantity` [Gtok/h, average rate over the stage] at
 * `price` [$/Gtok].  Tranches are listed from the most to the least
 * valuable; the LP fills them in price order by itself.
 */
struct TokenTranche
{
  OptTRealFieldSched price {};  ///< Token price [$/Gtok] per stage
  OptTRealFieldSched quantity {};  ///< Tranche width [Gtok/h] per stage
                                   ///< (unset = uncapped)

  [[nodiscard]] bool operator==(const TokenTranche&) const = default;
};

/**
 * @struct DataCenterCohort
 * @brief One vintage (generation) of GPUs of a data center
 *
 * Expanded into the sink Demand `<datacenter>_<cohort>` at the site
 * bus: its capacity [MW_fac] is the IT load envelope of the vintage,
 * with the Demand expansion and retirement fields.
 */
struct DataCenterCohort
{
  Uid uid {unknown_uid};  ///< Unique identifier within the data center
  Name name {};  ///< Cohort name (the Demand is `<dc>_<name>`)
  OptActive active {};  ///< Activation status (default: active)

  /// Token yield of the cohort [Gtok/MWh_fac] (required, > 0).
  OptReal tokens_per_mwh {};

  OptTRealFieldSched capacity {};  ///< Installed IT capacity [MW]
  OptTRealFieldSched expcap {};  ///< Capacity per expansion module [MW]
  OptTRealFieldSched expmod {};  ///< Maximum number of modules
  OptTRealFieldSched capmax {};  ///< Maximum capacity [MW]
  OptTRealFieldSched annual_capcost {};  ///< Annual cost [$/MW-year]
  OptTRealFieldSched overnight_capcost {};  ///< Overnight cost [$/MW]
  OptTRealFieldSched economic_life {};  ///< Annuity life [years]
  OptTRealFieldSched wacc {};  ///< Private discount rate [p.u./year]
  OptTRealFieldSched fixed_om_cost {};  ///< Fixed O&M [$/MW-year]
  OptReal lifetime {};  ///< Service life [years] (retirement, opt-in)
  OptBool integer_expmod {};  ///< Integer expansion modules
};

/**
 * @struct DataCenterShift
 * @brief Spatial shift of token demand from this site to another one
 *
 * Tokens of this site's market may be produced at `datacenter` (the
 * work moves there) at `cost` [$/Gtok], up to `quantity` [Gtok/h].
 */
struct DataCenterShift
{
  SingleId datacenter {unknown_uid};  ///< Target site
  OptTRealFieldSched cost {};  ///< Shift cost [$/Gtok] (default 0)
  OptTRealFieldSched quantity {};  ///< Shift limit [Gtok/h] (unset = none)
};

/**
 * @struct DataCenter
 * @brief A data center site: vintaged GPU cohorts, a facility capacity
 *        and a capped token market
 *
 * The site-level expansion fields (`capacity`, `expcap`, `expmod`,
 * `capmax`, annuity inputs, `lifetime`) describe the facility (shell +
 * electrical connection) envelope `F` [MW_fac]: `Σ_k load_k ≤ F` per
 * block.  Unset `capacity` and no expansion = no facility row.
 *
 * @see DataCenterLP for the LP formulation
 */
struct DataCenter
{
  static constexpr LPClassName class_name {"DataCenter"};

  /// Opt-in to build retirement of the facility by `lifetime`.
  static constexpr bool has_build_lifetime = true;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Site name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< Optional tag ("hyperscale", "edge", ...)
  SingleId bus {unknown_uid};  ///< Bus of the site
  /// Pricing node (Pnode) whose marginal cost values this element's
  /// energy (CEN "barra de transferencia", ERCOT settlement point).
  /// Unset: the connection `bus`.  Pure metadata: never read by the LP.
  OptSingleId pricing_node {};

  Array<DataCenterCohort> cohort_array {};  ///< GPU vintages
  Array<TokenTranche> token_tranches {};  ///< Token-demand curve

  /// Firm share φ ∈ [0, 1] of the built IT capacity, served every
  /// block (`load_k,b ≥ φ·X_k`).  Unset = 0 (no floor).
  OptReal firm_share {};
  /// Nominal utilisation ν ∈ (0, 1] of the built IT capacity over a
  /// window (default 1); enters the curtailment-budget row only.
  OptReal utilization {};
  /// Curtailment budget ψ ∈ [0, 1]: at most ψ of the nominal window
  /// energy `ν·Σ_b Δ_b X` may be left unserved.  Unset = no budget
  /// row (curtailment purely economic).
  OptReal curtail_budget {};
  /// Window of the curtailment budget: `"day"` (default, 24 h of real
  /// block hours) or `"stage"`.
  OptName flex_window {};

  Array<DataCenterShift> shift_array {};  ///< Spatial shifts (optional)

  /// @name Facility (shell + connection) envelope [MW_fac]
  /// @{
  OptTRealFieldSched capacity {};
  OptTRealFieldSched expcap {};
  OptTRealFieldSched expmod {};
  OptTRealFieldSched capmax {};
  OptTRealFieldSched annual_capcost {};
  OptTRealFieldSched annual_derating {};
  OptBool integer_expmod {};
  OptTRealFieldSched overnight_capcost {};
  OptTRealFieldSched economic_life {};
  OptTRealFieldSched wacc {};
  OptTRealFieldSched fixed_om_cost {};
  OptReal lifetime {};
  /// @}

  /// Name of the Demand synthesised for @p cohort.
  [[nodiscard]] Name cohort_demand_name(const DataCenterCohort& cohort) const
  {
    return name + "_" + cohort.name;
  }
};

/// Largest number of token tranches and of spatial shifts of a site.
inline constexpr std::size_t datacenter_max_tranches = 8;
inline constexpr std::size_t datacenter_max_shifts = 8;

/// Fixed share α of the public failure cost below which a data center
/// is valued under `datacenter_priority = "below_public"`.
inline constexpr double datacenter_priority_factor = 0.9;

}  // namespace gtopt
