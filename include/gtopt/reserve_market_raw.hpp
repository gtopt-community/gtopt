/**
 * @file      reserve_market_raw.hpp
 * @brief     Raw (bidder-facing) reserve-market offers -> the offer book
 * @date      Wed Dec  2 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Bidders submit offers in the market's own terms: one row per
 * (configuration id, service, hour or block, band, day) with a price
 * (and, with `offer_quantity_source = "offer"`, a quantity), using the
 * market's identifiers (`market_id` of a configuration /
 * service), not gtopt element names.  These rows are the confidential
 * part of the book; they are usually sealed (`*.gtseal`) and never seen
 * by a Python stage.  The mapping (configuration_array, participant_array,
 * service_array, block_array, theta_array) is plaintext and reviewable.
 *
 * expand_raw_offers() joins the rows on the mapping in memory and yields
 * the gtopt-form offer_array rows plus a list of rejected rows.  The
 * capacity rows stay those of the plaintext mapping (the computed
 * availability).  A reject names ids and a reason only, never a price or
 * a quantity; validation messages are counts (and ids outside
 * confidential mode).  Schema: docs/security/encrypted-inputs.md
 * ("Raw offer table").
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/csv_table_writer.hpp>
#include <gtopt/reserve_market.hpp>
#include <gtopt/reserve_market_options.hpp>

namespace gtopt
{

/// Schema tags of the raw offer table (Parquet key-value metadata
/// `gtopt_schema`, or a first CSV line `# gtopt_schema: <tag>`).
/// Price-only rows, no `mw` column (`offer_quantity_source =
/// "availability"`, the default; CEN SSCC).
inline constexpr std::string_view kRawPriceSchema =
    "reserve_market_raw_prices/1";
/// Rows with a price and an `mw` column, the offered divisible maximum
/// (`offer_quantity_source = "offer"`).
inline constexpr std::string_view kRawOfferSchema =
    "reserve_market_raw_offers/1";

/// The schema tag of the raw table for the quantity source.
[[nodiscard]] constexpr std::string_view raw_offer_schema(
    bool offer_quantity) noexcept
{
  return offer_quantity ? kRawOfferSchema : kRawPriceSchema;
}

/// One raw offer row (column names in brackets).
struct RawOfferRow
{
  std::string config_id {};  ///< [config_id] market configuration id
  std::string service {};  ///< [service] market service id
  std::optional<double> hour {};  ///< [hour] clock hour (see hour_base)
  std::optional<std::string> block {};  ///< [block] market block name
  /// [day] 0-based auction-day index (as the audit's `day`, see
  /// ReserveMarketOffer::day); unset = every day of the horizon.
  std::optional<std::int64_t> day {};
  std::int64_t band {1};  ///< [band] 1 = first band
  /// [mw] offered maximum [MW] (offer_quantity_source = "offer" only;
  /// the column is a schema error under the default "availability").
  std::optional<double> mw {};
  double price {0.0};  ///< [price] offer price
  std::optional<std::string> owner {};  ///< [owner] participant name
};

/// A rejected row: ids and reason only (no price, no quantity).
struct RawOfferReject
{
  std::size_t row {};  ///< 0-based row of the raw table
  std::string config_id {};
  std::string service {};
  std::string slot {};  ///< hour or block as given
  std::int64_t band {1};
  std::string reason {};
};

/// Options of the raw-offer expansion (`reserve_market_options.raw_*`).
struct RawOfferOptions
{
  bool bands_error {false};  ///< band > 1: invalid (else dropped)
  /// Rows carry `mw` (offer_quantity_source = "offer"); false: price only.
  bool offer_quantity {false};
  bool drop_zero_price {false};  ///< price-0 rows dropped (else kept)
  bool discard_invalid {false};  ///< invalid rows dropped (else error)
  double hour_base {0.0};  ///< 1 for hour-ending numbering 1..24
  bool confidential {false};  ///< messages without ids

  [[nodiscard]] static RawOfferOptions from(const ReserveMarketOptions& o,
                                            bool confidential);
};

struct RawOfferExpansion
{
  std::vector<ReserveMarketOffer> offers {};  ///< price per (cfg, svc, blk)
  std::vector<RawOfferReject> rejects {};  ///< invalid + dropped rows
  std::size_t rows {};  ///< rows read
  std::size_t used {};  ///< rows that made an offer
  std::size_t dropped_empty {};  ///< mw == 0 (offer mode)
  std::size_t dropped_band {};  ///< band > 1 (bands_error false)
  std::size_t dropped_zero_price {};  ///< price 0 (drop_zero_price)
  std::size_t invalid {};  ///< invalid rows (discarded)
  std::size_t above_theta {};  ///< offers priced above their θ
  std::size_t ineligible {};  ///< offers of configurations not in force
                              ///< or not enabled (the clearing discards)

  /// One log line of counts (no ids, no values).
  [[nodiscard]] std::string summary() const;
};

/// Expand raw rows of `market` into book rows.  `market` provides the
/// mapping (configuration_array / service_array with their `market_id`,
/// block_array or the CEN blocks, participant_array, theta_array,
/// capacity_array: the computed availability).  Price-only rows (default)
/// need a capacity row of their (configuration, service, day), else they
/// are invalid ("no_capacity").  Errors (no ids in confidential mode,
/// never values): invalid rows without `discard_invalid`, an offer_array
/// next to raw rows.
[[nodiscard]] std::expected<RawOfferExpansion, std::string> expand_raw_offers(
    const ReserveMarket& market,
    std::span<const RawOfferRow> rows,
    const RawOfferOptions& opts);

/// Apply an expansion to `market`: append the offers (the capacity rows
/// are left as they are).  Records the rejects for the audit
/// (raw_offer_rejects()).
void apply_raw_offers(ReserveMarket& market, RawOfferExpansion expansion);

/// Rejected rows of the last expansion of each market of this run.
[[nodiscard]] const std::vector<RawOfferReject>* raw_offer_rejects(
    std::string_view market);

/// Forget the recorded rejects (start of a run).
void clear_raw_offer_rejects();

/// Rejected rows as a table (row, config_id, service, slot, band,
/// reason); written in `output_format` by the market.
[[nodiscard]] CsvRows raw_offer_rejects_rows(
    const std::vector<RawOfferReject>& rejects);

/// The same table as CSV text (Arrow).
[[nodiscard]] std::string raw_offer_rejects_csv(
    const std::vector<RawOfferReject>& rejects);

}  // namespace gtopt
