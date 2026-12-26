/**
 * @file      reserve_market_options.hpp
 * @brief     Market-wide engine options of the reserve auction
 * @date      Tue Dec  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * ```json
 * {"options": {"reserve_market_options": {
 *     "clearing_rule": "hard_priority",
 *     "priority_rhs": "committed",
 *     "settlement": true}}}
 * ```
 *
 * These are ENGINE choices applied to every @ref ReserveMarket of the
 * case; none of them belongs to an offer book.  The operator margin δ
 * (`delta_array` / `delta_table`) is a confidential operator input: keep
 * it in its own planning file (merged like any other planning file, hence
 * hashed and optionally signed through the run manifest and policy) or in
 * a separate input table.  Without it δ = 0.
 */

#pragma once

#include <string>
#include <string_view>

#include <gtopt/basic_types.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

/// Clearing rule names (`reserve_market_options.clearing_rule`).
inline constexpr std::string_view kClearingRuleHardPriority = "hard_priority";
inline constexpr std::string_view kClearingRuleCapPenalty = "cap_penalty";
/// `priority_rhs` names.
inline constexpr std::string_view kPriorityRhsCommitted = "committed";
inline constexpr std::string_view kPriorityRhsConstant = "constant";
/// `bid_cost` names (stage-1 cost of a bidder under hard_priority).
inline constexpr std::string_view kBidCostScaled = "scaled";
inline constexpr std::string_view kBidCostPrice = "price";

/// Operator margin δ of one (service, block) [offer price units].
struct ReserveMarketDelta
{
  OptName market {};  ///< ReserveMarket name; unset = every market
  Name service {};
  Name block {};
  Real delta {0.0};

  [[nodiscard]] bool operator==(const ReserveMarketDelta&) const = default;
};

/**
 * @struct ReserveMarketOptions
 * @brief Engine options of the reserve market
 * (`options.reserve_market_options`)
 */
struct ReserveMarketOptions
{
  /// How bidders get priority over non-bidders (both modes give it):
  ///  - `"hard_priority"` (default): HARD priority through the cut
  ///    Σ r_bidders ≥ min(Σ Ō·d·u, Req) with one binary z per (service,
  ///    hour) and `priority_rhs`; non-bidders cost ε, bidders a
  ///    discounted ε·b/T (or b with `bid_cost: "price"`);
  ///  - `"cap_penalty"` (the CEN rule today, Bases SSCC v7): SOFT
  ///    priority paid for with a cost distortion — non-bidders are
  ///    penalised at the cap θ of their technology, bidders cost their
  ///    offer price; no cut, no z, `priority_rhs` does not apply.
  OptName clearing_rule {};
  /// Right-hand side of the priority cut (hard_priority only):
  /// `"committed"` (default, A = Σ Ō·d·u: no unit is switched on just
  /// because it bids) or `"constant"` (A = Σ Ō·d: forces commitment).
  OptName priority_rhs {};
  /// ε [$/MW·h] of the stage-1 reserve cost (default 0.1).
  OptReal epsilon {};
  /// Stage-1 cost of a bidder under hard_priority: `"scaled"`
  /// (default, ε·b/T_max: merit order kept, below every non-bidder) or
  /// `"price"` (the offer price b itself).
  OptName bid_cost {};
  /// Model the service minimum `min_mw` as semi-continuous (default
  /// true).  False drops the binaries (LP).
  OptBool semicontinuous {};
  /// Run the stage-2 pay-as-bid settlement after the stage-1 solve
  /// (default true; monolithic method only, skipped with a warning by
  /// SDDP / cascade).
  OptBool settlement {};
  /// Stage-2 cost of a non-bidder's reserve [$/MW·h] (default 1e-3).
  OptReal settlement_nonbidder_cost {};
  /// Margin m of the non-pivotal cap VMres = θ·(1 + m) + δ (default 0).
  OptReal cap_margin {};
  /// Operator margins δ (confidential; default 0).
  Array<ReserveMarketDelta> delta_array {};
  /// Honour the time scope (`day`) of offers, capacities and pivotal
  /// flags (default true).  False ignores every `day` field: each row
  /// applies to every day, the behaviour before per-day books.
  OptBool offer_time_scope {};
  /// Where the quantity of an offer comes from: `"availability"`
  /// (default; offers are price only, the quantity is the computed
  /// availability Ō·d of the capacity rows bounded by the provision and
  /// the unit's operating range) or `"offer"` (each offer carries `mw`,
  /// the MAXIMUM it offers in each hour of its block and day; the award
  /// satisfies 0 <= award <= min(mw, computed availability)).
  OptName offer_quantity_source {};
  /// Input-table name of more δ rows, read from
  /// `<input_directory>/ReserveMarket/<name>` (columns service, block,
  /// delta and optionally market).
  OptName delta_table {};
  /// Raw offers (ReserveMarket.raw_offer_table): bands above 1 are
  /// `"first"` dropped (default) or `"error"` invalid.
  OptName raw_bands {};
  /// Raw offers priced 0: `"keep"` (default) or `"drop"`.
  OptName raw_zero_price {};
  /// Invalid raw rows: `"error"` (default in the clear) or `"discard"`
  /// (default in confidential mode; listed in the rejects audit).
  OptName raw_invalid_rows {};
  /// First hour number of the raw `hour` column: 0 (default) or 1.
  OptInt raw_hour_base {};
  /// Confidential market mode only: publish the reserve-requirement duals
  /// and the ReserveMarket clearing price in plaintext (default false:
  /// sealed, they reveal the marginal offer price).  For markets that
  /// must publish a uniform price.
  OptBool publish_requirement_dual {};

  [[nodiscard]] bool cap_penalty() const noexcept
  {
    return clearing_rule.value_or(
               DefaultRef<std::string> {"reserve-market", "clearing-rule"})
        == kClearingRuleCapPenalty;
  }
  [[nodiscard]] bool priority_rhs_constant() const noexcept
  {
    return priority_rhs.value_or(
               DefaultRef<std::string> {"reserve-market", "priority-rhs"})
        == kPriorityRhsConstant;
  }
  [[nodiscard]] bool bid_cost_price() const noexcept
  {
    return bid_cost.value_or(
               DefaultRef<std::string> {"reserve-market", "bid-cost"})
        == kBidCostPrice;
  }
  [[nodiscard]] double eps() const noexcept
  {
    return epsilon.value_or(DefaultRef<double> {"reserve-market", "epsilon"});
  }
  [[nodiscard]] bool use_semicontinuous() const noexcept
  {
    return semicontinuous.value_or(
        DefaultRef<bool> {"reserve-market", "semicontinuous"});
  }
  [[nodiscard]] bool run_settlement() const noexcept
  {
    return settlement.value_or(
        DefaultRef<bool> {"reserve-market", "settlement"});
  }
  [[nodiscard]] double nonbidder_settlement_cost() const noexcept
  {
    return settlement_nonbidder_cost.value_or(
        DefaultRef<double> {"reserve-market", "settlement-nonbidder-cost"});
  }
  [[nodiscard]] bool use_offer_time_scope() const noexcept
  {
    return offer_time_scope.value_or(
        DefaultRef<bool> {"reserve-market", "offer-time-scope"});
  }
  /// True when offers carry their quantity (`offer_quantity_source =
  /// "offer"`); false (default) for price-only offers.
  [[nodiscard]] bool use_offer_quantity() const noexcept
  {
    return offer_quantity_source.value_or(DefaultRef<std::string> {
               "reserve-market", "offer-quantity-source"})
        == "offer";
  }
  [[nodiscard]] double margin() const noexcept
  {
    return cap_margin.value_or(
        DefaultRef<double> {"reserve-market", "cap-margin"});
  }

  void merge(const ReserveMarketOptions& other)
  {
    merge_opt(clearing_rule, other.clearing_rule);
    merge_opt(priority_rhs, other.priority_rhs);
    merge_opt(epsilon, other.epsilon);
    merge_opt(bid_cost, other.bid_cost);
    merge_opt(semicontinuous, other.semicontinuous);
    merge_opt(settlement, other.settlement);
    merge_opt(settlement_nonbidder_cost, other.settlement_nonbidder_cost);
    merge_opt(cap_margin, other.cap_margin);
    merge_opt(offer_time_scope, other.offer_time_scope);
    merge_opt(offer_quantity_source, other.offer_quantity_source);
    merge_opt(delta_table, other.delta_table);
    merge_opt(raw_bands, other.raw_bands);
    merge_opt(raw_zero_price, other.raw_zero_price);
    merge_opt(raw_invalid_rows, other.raw_invalid_rows);
    merge_opt(raw_hour_base, other.raw_hour_base);
    merge_opt(publish_requirement_dual, other.publish_requirement_dual);
    delta_array.insert(
        delta_array.end(), other.delta_array.begin(), other.delta_array.end());
  }
};

}  // namespace gtopt
