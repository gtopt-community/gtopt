/**
 * @file      reserve_market.hpp
 * @brief     Day-ahead reserve (ancillary services) market auction
 * @date      Tue Dec  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A `ReserveMarket` is the OFFER BOOK of one reserve auction, laid on top
 * of the existing @ref ReserveZone / @ref ReserveProvision model.  It
 * never creates reserve variables of its own: a market *service* is one
 * direction (`up` / `dn`) of one reserve zone, and the reserve a
 * configuration holds in that service is the provision column `r` of the
 * configuration's ReserveProvision (one column per direction, shared by
 * every zone the provision serves).
 *
 * The book is a normal gtopt input: inline JSON arrays or, for each
 * table, a `<table>_table` name resolved like any input table to
 * `<input_directory>/ReserveMarket/<name>.{parquet,csv}` and recorded in
 * the run manifest (role `input_table`), so it is hashed and signed by
 * the same integrity policy as every other input file.
 *
 * Engine choices (clearing rule, `priority_rhs`, the second-stage
 * settlement, the operator margin δ) are NOT part of the book: they live
 * in `options.reserve_market_options` (@ref ReserveMarketOptions).  The
 * JSON contract of this element has no such member, so a book that
 * carries `priority_rhs` or `delta_*` is rejected by the strict parser.
 *
 * ### JSON Example
 * ```json
 * {
 *   "uid": 1, "name": "sscc", "rules": "generic",
 *   "service_array": [
 *     {"name": "S+", "reserve_zone": "z1", "direction": "up"},
 *     {"name": "S-", "reserve_zone": "z1", "direction": "dn",
 *      "gamma": 0.5, "min_mw": 5}
 *   ],
 *   "participant_array": [{"name": "p1", "group": "g1"}],
 *   "configuration_array": [
 *     {"name": "c1", "participant": "p1", "generator": "g1",
 *      "technology": "ccgt"}
 *   ],
 *   "capacity_array": [
 *     {"configuration": "c1", "service": "S+", "max_mw": 30}
 *   ],
 *   "theta_array": [{"technology": "ccgt", "service": "S+", "theta": 4}],
 *   "offer_array": [
 *     {"configuration": "c1", "service": "S+", "block": "ALL",
 *      "price": 2.5, "day": 0},
 *     {"configuration": "c1", "service": "S+", "block": "ALL",
 *      "price": 3.0, "day": 1}
 *   ]
 * }
 * ```
 */

#pragma once

#include <gtopt/basic_types.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/// One offer block of the auction day (`[start_hour, end_hour)` in clock
/// hours, 0–24).  `rules: "cen"` fixes the five CEN blocks.
struct ReserveMarketBlock
{
  Name name {};
  Real start_hour {0.0};  ///< First clock hour covered (inclusive)
  Real end_hour {24.0};  ///< Last clock hour covered (exclusive)

  [[nodiscard]] bool operator==(const ReserveMarketBlock&) const = default;
};

/// A market service: one direction of one reserve zone.
struct ReserveMarketService
{
  Name name {};  ///< Service name (e.g. "CPF+", "CSF-")
  SingleId reserve_zone {unknown_uid};  ///< Zone whose requirement it serves
  Name direction {"up"};  ///< `"up"` ("+") or `"dn"` ("−")
  /// Expected activations per hour [event/h] of a "−" service whose
  /// price is quoted per MW per event: the model uses `price · gamma`
  /// [$/MW·h].  Unset = the price is already per MW·h.
  OptReal gamma {};
  /// Minimum awardable quantity [MW] (CEN CSF: 5 MW): a configuration
  /// that bids is awarded 0 or at least `min_mw` (semi-continuous).
  OptReal min_mw {};
  /// The market's own service code in raw offers (default: name).
  OptName market_id {};

  [[nodiscard]] bool operator==(const ReserveMarketService&) const = default;
};

/// A market participant and its business group (RSI3 is per group).
struct ReserveMarketParticipant
{
  Name name {};
  Name group {};  ///< Grupo empresarial

  [[nodiscard]] bool operator==(const ReserveMarketParticipant&) const =
      default;
};

/// A configuration that may bid: a unit (generator) with one technology.
struct ReserveMarketConfiguration
{
  Name name {};
  Name participant {};
  SingleId generator {unknown_uid};  ///< The providing generator
  /// Provision whose columns carry the reserve; unset = the provision of
  /// `generator` that serves each service's zone.
  OptSingleId reserve_provision {};
  Name technology {};  ///< Technology class (selects the cap θ)
  /// `"in_force"` (default), `"testing"`, `"unavailable"` or
  /// `"not_in_force"`: only configurations in force may bid.
  OptName status {};
  /// Nominal capacity P_nom [MW] of the availability factor
  /// `d_h = pmax_h / P_nom`; unset = the largest pmax of the horizon.
  OptReal nominal_capacity {};
  /// The market's own configuration id in raw offers (bidder-facing,
  /// e.g. the operator's registry id; default: name).
  OptName market_id {};

  [[nodiscard]] bool operator==(const ReserveMarketConfiguration&) const =
      default;
};

/// Capacity of one configuration in one service (CEN [B25]).
struct ReserveMarketCapacity
{
  Name configuration {};
  Name service {};
  OptBool enabled {};  ///< Enabled (default true)
  Real max_mw {0.0};  ///< Maximum offered capacity [MW]
  OptReal limitation {};  ///< Limitation [MW] (default 0)
  /// Available capacity Ō [MW]; must equal `max_mw − limitation`
  /// when given.
  OptReal available {};
  /// Auction day this row applies to (see @ref ReserveMarketOffer::day);
  /// unset = every day.  A day-scoped row replaces the unscoped row of
  /// the same (configuration, service) on its day.
  OptInt day {};

  [[nodiscard]] bool operator==(const ReserveMarketCapacity&) const = default;
};

/// Cap θ of one technology in one service [offer price units].
struct ReserveMarketTheta
{
  Name technology {};
  Name service {};
  Real theta {0.0};

  [[nodiscard]] bool operator==(const ReserveMarketTheta&) const = default;
};

/// A price-only offer of one configuration in one (service, block).
struct ReserveMarketOffer
{
  Name configuration {};
  Name service {};
  Name block {};
  Real price {0.0};  ///< $/MW·h ("+") or $/MW/event ("−" with gamma)
  /// Time scope: the auction day the offer belongs to, 0-based index of
  /// the market's day partition, day = floor((start_hour + t) / 24) with
  /// t the hours from the start of the horizon (the `day` of the audit
  /// files).  Unset = every day of the horizon.  Honoured when
  /// `reserve_market_options.offer_time_scope` is true (default).
  OptInt day {};
  /// Offered quantity [MW of service]: the MAXIMUM of the offer in each
  /// hour of its block (and day), not a fixed quantity.  Required when
  /// `reserve_market_options.offer_quantity_source = "offer"`, an error
  /// otherwise (default `"availability"`: offers are price only and the
  /// quantity is the computed availability of the capacity rows).
  OptReal mw {};

  [[nodiscard]] bool operator==(const ReserveMarketOffer&) const = default;
};

/// Book-declared pivotal flag: `group` is pivotal in (service, block).
/// When any flag exists for a (service, block) of a day, the flags
/// replace the RSI3 computed by the engine for that pair and day.
struct ReserveMarketPivotal
{
  Name service {};
  Name block {};
  Name group {};
  /// Auction day of the flag (see @ref ReserveMarketOffer::day); unset =
  /// every day.  The flags of a day are its own plus the unscoped ones.
  OptInt day {};

  [[nodiscard]] bool operator==(const ReserveMarketPivotal&) const = default;
};

/**
 * @struct ReserveMarket
 * @brief Offer book of one day-ahead reserve auction
 *
 * @see ReserveMarketLP for the LP formulation
 * @see ReserveMarketOptions for the engine options
 */
struct ReserveMarket
{
  static constexpr LPClassName class_name {"ReserveMarket"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status
  OptName type {};  ///< Optional element type/category tag
  OptName description {};  ///< Optional free-text description

  /// Operator rule profile: `"generic"` (default) or `"cen"` (five
  /// daily blocks, price-only offers ≥ 0 with two decimals, "−"
  /// services priced per MW per event × gamma).
  OptName rules {};

  /// @name Header
  /// @{
  OptName auction_day {};  ///< Auction day (ISO date)
  OptName bases_version {};  ///< Version of the auction rules
  Array<Name> resolution_ids {};  ///< Resolutions the caps come from
  /// Clock hour of the first block of the horizon (default 0).
  OptReal start_hour {};
  /// @}

  /// @name Book tables (inline rows)
  /// @{
  Array<ReserveMarketBlock> block_array {};
  Array<ReserveMarketService> service_array {};
  Array<ReserveMarketParticipant> participant_array {};
  Array<ReserveMarketConfiguration> configuration_array {};
  Array<ReserveMarketCapacity> capacity_array {};
  Array<ReserveMarketTheta> theta_array {};
  Array<ReserveMarketOffer> offer_array {};
  Array<ReserveMarketPivotal> pivotal_array {};
  /// @}

  /// @name Book tables (input-table names)
  /// Each name is read from `<input_directory>/ReserveMarket/<name>` and
  /// appended to the matching inline array before validation.
  /// @{
  OptName participant_table {};
  OptName configuration_table {};
  OptName capacity_table {};
  OptName theta_table {};
  OptName offer_table {};
  OptName pivotal_table {};
  /// Raw (bidder-facing) offer table, read from
  /// `<input_directory>/ReserveMarket/<name>.{parquet,csv}[.gtseal]` and
  /// expanded in memory through the mapping above (reserve_market_raw.hpp).
  OptName raw_offer_table {};
  /// @}
};

}  // namespace gtopt
