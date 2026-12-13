/**
 * @file      reserve_market_book.hpp
 * @brief     Offer-book validation and the caps / RSI3 offer filter
 * @date      Tue Dec  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Pure (LP-free) part of the reserve market:
 *
 *  1. `index_reserve_market_book` checks the content of an offer book
 *     (unknown service / block / configuration, duplicates, prices,
 *     capacities, the `rules` profile) and indexes it.  Errors make the
 *     book unusable; warnings are informative.
 *  2. `clear_reserve_market_offers` applies the cap rule per
 *     (service, block): RSI3 = (Q − Q_top3) / Req over the offered
 *     quantities Q of the business groups; when RSI3 < 1 the three
 *     largest groups are pivotal and capped at θ, every other offer at
 *     VMres = θ·(1 + m) + δ.  Offers above their cap are REMOVED and,
 *     unlike the operator, reported: one audit row per offer with the
 *     decision and the reason.
 *  3. `reserve_market_hour_block` maps a clock hour to an offer block.
 */

#pragma once

#include <cmath>
#include <cstddef>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <gtopt/csv_table_writer.hpp>
#include <gtopt/reserve_market.hpp>
#include <gtopt/reserve_market_options.hpp>

namespace gtopt
{

/// Rule profile names (`ReserveMarket.rules`).
inline constexpr std::string_view kReserveMarketRulesGeneric = "generic";
inline constexpr std::string_view kReserveMarketRulesCen = "cen";

/// The five daily offer blocks of the CEN auction (Bases [B19, B20]).
[[nodiscard]] std::vector<ReserveMarketBlock> cen_reserve_market_blocks();

/// Audit decision of one offer.
enum class OfferDecision : unsigned char
{
  kept,  ///< Enters the market
  removed,  ///< Above its cap (pivotal > θ, non-pivotal > VMres)
  discarded,  ///< Not eligible (status, not enabled, no capacity)
};

[[nodiscard]] constexpr std::string_view offer_decision_name(
    OfferDecision d) noexcept
{
  switch (d) {
    case OfferDecision::kept:
      return "kept";
    case OfferDecision::removed:
      return "removed";
    case OfferDecision::discarded:
      return "discarded";
  }
  return "kept";
}

/// Indexed, validated book.
struct ReserveMarketBook
{
  struct Service
  {
    Name name {};
    SingleId reserve_zone {unknown_uid};
    bool up {true};
    double gamma {1.0};  ///< Price multiplier (1 when unset)
    double min_mw {0.0};
  };
  struct Config
  {
    Name name {};
    Name participant {};
    Name group {};
    SingleId generator {unknown_uid};
    OptSingleId reserve_provision {};
    Name technology {};
    Name status {"in_force"};
    std::optional<double> nominal_capacity {};
  };
  struct Capacity
  {
    bool enabled {true};
    double available {0.0};  ///< Ō [MW]
  };
  struct Offer
  {
    std::size_t config {0};
    std::size_t service {0};
    std::size_t block {0};
    double price {0.0};  ///< As offered
    /// Model price [$/MW·h] = price · gamma.
    double model_price {0.0};
    /// Auction day of the offer; nullopt = every day.
    std::optional<int> day {};
    /// Offered maximum [MW of service] in each hour of the block
    /// (`offer_quantity_source = "offer"`); nullopt for price-only offers.
    std::optional<double> mw {};

    [[nodiscard]] bool in_day(std::optional<int> d) const noexcept
    {
      return !day || !d || *day == *d;
    }
  };

  Name market {};
  bool cen {false};
  /// Offers carry their quantity (`offer_quantity_source = "offer"`).
  bool offer_quantity {false};
  std::vector<ReserveMarketBlock> blocks {};
  std::vector<Service> services {};
  std::vector<Config> configs {};
  /// (config, service) → capacity of every day (unscoped rows).
  std::map<std::pair<std::size_t, std::size_t>, Capacity> capacity {};
  /// (config, service, day) → day-scoped capacity (replaces the
  /// unscoped row on that day).
  std::map<std::tuple<std::size_t, std::size_t, int>, Capacity> day_capacity {};
  /// (technology, service) → θ.
  std::map<std::pair<Name, std::size_t>, double> theta {};
  std::vector<Offer> offers {};
  /// (service, block) → book-declared pivotal groups of every day.
  std::map<std::pair<std::size_t, std::size_t>, std::vector<Name>> pivotal {};
  /// (service, block, day) → day-scoped pivotal groups.
  std::map<std::tuple<std::size_t, std::size_t, int>, std::vector<Name>>
      day_pivotal {};
  /// Every day named by a scoped offer / capacity / pivotal row.
  std::set<int> scope_days {};

  [[nodiscard]] std::optional<std::size_t> service_index(
      std::string_view name) const noexcept;
  [[nodiscard]] std::optional<std::size_t> block_index(
      std::string_view name) const noexcept;
  [[nodiscard]] std::optional<std::size_t> config_index(
      std::string_view name) const noexcept;
  [[nodiscard]] std::optional<double> theta_of(std::size_t config,
                                               std::size_t service) const;
  /// Capacity of (config, service) on @p day: the day-scoped row, else
  /// the unscoped one; nullptr when neither exists.  With @p day unset
  /// only the unscoped row is returned.
  [[nodiscard]] const Capacity* capacity_of(
      std::size_t config,
      std::size_t service,
      std::optional<int> day = std::nullopt) const noexcept;
  /// Quantity of offer @p k on @p day [MW of service], before the
  /// per-hour availability factor: the capacity row's Ō (price-only
  /// offers), or min(mw, Ō) when the offer carries its quantity (just
  /// mw without a capacity row).  nullopt: no quantity (no capacity row
  /// for a price-only offer).
  [[nodiscard]] std::optional<double> quantity_of(
      std::size_t k, std::optional<int> day = std::nullopt) const noexcept;
  /// Book-declared pivotal groups of (service, block) on @p day (its
  /// own flags plus the unscoped ones); nullopt when there is none.
  [[nodiscard]] std::optional<std::vector<Name>> pivotal_of(
      std::size_t service,
      std::size_t block,
      std::optional<int> day = std::nullopt) const;
  /// Largest θ of @p service over every technology (nullopt: none).
  [[nodiscard]] std::optional<double> max_theta(
      std::size_t service) const noexcept;
};

struct ReserveMarketBookResult
{
  ReserveMarketBook book;
  std::vector<std::string> errors {};
  std::vector<std::string> warnings {};

  [[nodiscard]] bool ok() const noexcept { return errors.empty(); }
};

/// Validate and index the inline arrays of @p market (tables must
/// already be loaded into them).  @p time_scope false ignores every
/// `day` field (`reserve_market_options.offer_time_scope`).
/// @p offer_quantity: offers carry their quantity `mw`
/// (`reserve_market_options.offer_quantity_source = "offer"`); false
/// (default) = price-only offers, an `mw` is an error.
[[nodiscard]] ReserveMarketBookResult index_reserve_market_book(
    const ReserveMarket& market,
    bool time_scope = true,
    bool offer_quantity = false);

/// Errors for every scoped day of @p book outside @p horizon_days (the
/// auction days the horizon's blocks fall in).
[[nodiscard]] std::vector<std::string> check_reserve_market_scope(
    const ReserveMarketBook& book, const std::set<int>& horizon_days);

/// Auction day of clock hour @p hour: floor(hour / 24), 0-based from the
/// clock origin of the market (`start_hour` shifts the horizon onto it).
/// This is the index of the `day` time scope of offers.
[[nodiscard]] inline int reserve_market_day(double hour) noexcept
{
  return static_cast<int>(std::floor((hour / 24.0) + 1e-9));
}

/// Offer block of clock hour @p hour (taken modulo 24), or nullopt.
[[nodiscard]] std::optional<std::size_t> reserve_market_hour_block(
    const std::vector<ReserveMarketBlock>& blocks, double hour) noexcept;

/// One audit row per offer.
struct OfferAuditRow
{
  std::size_t offer {0};  ///< Index into `ReserveMarketBook::offers`
  double theta {0.0};
  double delta {0.0};
  double vmres {0.0};  ///< θ·(1 + m) + δ
  std::optional<double> rsi3 {};  ///< nullopt: book flags or no requirement
  bool pivotal {false};
  double cap {0.0};  ///< θ (pivotal) or VMres
  /// False: the offer is scoped to another day (no audit row, no column).
  bool in_scope {true};
  OfferDecision decision {OfferDecision::kept};
  std::string reason {};  ///< empty when kept
};

/// Per (service, block) cap summary (public part of the audit).
struct ServiceBlockCaps
{
  std::size_t service {0};
  std::size_t block {0};
  double offered_mw {0.0};  ///< Σ Ō of the eligible offers
  double requirement {0.0};
  std::optional<double> rsi3 {};
  std::vector<Name> pivotal_groups {};
  double delta {0.0};
  std::size_t kept {0};
  std::size_t removed {0};
  std::size_t discarded {0};
};

struct ReserveMarketClearing
{
  std::vector<OfferAuditRow> audit {};  ///< parallel to `book.offers`
  std::vector<ServiceBlockCaps> caps {};
  /// Largest cap over the market [offer units × gamma] (T_max of the
  /// scaled stage-1 bidder cost ε·b/T_max).
  double max_model_cap {0.0};

  [[nodiscard]] bool kept(std::size_t offer) const noexcept
  {
    return offer < audit.size() && audit[offer].in_scope
        && audit[offer].decision == OfferDecision::kept;
  }
};

/// Requirement of (service, block) used by RSI3 [MW] (the largest hourly
/// requirement of the block).
using ReserveMarketRequirementFn =
    std::function<double(std::size_t service, std::size_t block)>;

/// Apply the cap rule (RSI3, θ, δ) to every offer of @p book in scope
/// on auction day @p day; day-scoped capacities and pivotal flags of
/// that day replace / extend the unscoped ones.  Unset: every offer is
/// in scope and only the unscoped capacity and pivotal rows apply.
[[nodiscard]] ReserveMarketClearing clear_reserve_market_offers(
    const ReserveMarketBook& book,
    const ReserveMarketOptions& options,
    const ReserveMarketRequirementFn& requirement,
    std::optional<int> day = std::nullopt);

/// Public summary per (day, service, block): requirement, kept / removed
/// / discarded counts and the pivotal groups only of blocks with removed
/// offers (no δ, no price).  @p with_offered_mw adds the offered MW
/// (the sum of the eligible offers' quantities); false in confidential
/// mode, where it goes to the sealed reserve_market_offered_mw_rows()
/// table: like a price, it is bidder data (with one bidder, its MW).
[[nodiscard]] CsvRows reserve_market_public_summary_rows(
    const ReserveMarketBook& book,
    const std::map<int, ReserveMarketClearing>& clearings,
    bool with_offered_mw);

/// Offered MW per (day, service, block): sealed (or omitted) in
/// confidential mode.
[[nodiscard]] CsvRows reserve_market_offered_mw_rows(
    const ReserveMarketBook& book,
    const std::map<int, ReserveMarketClearing>& clearings);

struct Planning;

/// Read every `<table>_table` of each ReserveMarket and
/// `reserve_market_options.delta_table` from
/// `<input_directory>/ReserveMarket/<name>` (standard input reader, run
/// manifest role `input_table`) and append the rows to the inline arrays.
/// @p reset_rejects clears the process-wide raw-offer reject table first
/// (the main case); a swapped cascade / aperture system passes false so the
/// main case's rejects survive.
[[nodiscard]] std::expected<void, std::string> load_reserve_market_tables(
    Planning& planning, bool reset_rejects = true);

/// δ of (market, service, block) from the operator rows (0 when absent).
[[nodiscard]] double reserve_market_delta(
    const std::vector<ReserveMarketDelta>& rows,
    std::string_view market,
    std::string_view service,
    std::string_view block) noexcept;

}  // namespace gtopt
