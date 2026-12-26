/**
 * @file      reserve_market_raw.cpp
 * @brief     Raw (bidder-facing) reserve-market offers -> the offer book
 * @date      Wed Dec  2 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/reserve_market_book.hpp>
#include <gtopt/reserve_market_raw.hpp>

namespace gtopt
{

namespace
{

std::mutex& rejects_mutex()
{
  static std::mutex m;
  return m;
}

std::map<std::string, std::vector<RawOfferReject>, std::less<>>& rejects_map()
{
  static std::map<std::string, std::vector<RawOfferReject>, std::less<>> m;
  return m;
}

[[nodiscard]] std::string slot_text(const RawOfferRow& r)
{
  if (r.block) {
    return *r.block;
  }
  if (r.hour) {
    return std::format("h{}", *r.hour);
  }
  return {};
}

/// Up to `n` distinct ids of a list, comma separated, "..." when cut.
[[nodiscard]] std::string id_list(const std::set<std::string>& ids,
                                  std::size_t n = 10)
{
  std::string out;
  std::size_t k = 0;
  for (const auto& id : ids) {
    if (k == n) {
      out += ", ...";
      break;
    }
    out += k == 0 ? "" : ", ";
    out += id;
    ++k;
  }
  return out;
}

}  // namespace

RawOfferOptions RawOfferOptions::from(const ReserveMarketOptions& o,
                                      bool confidential)
{
  RawOfferOptions r;
  r.bands_error = o.raw_bands.value_or(
                      DefaultRef<std::string> {"reserve-market", "raw-bands"})
      == "error";
  r.offer_quantity = o.use_offer_quantity();
  r.drop_zero_price = o.raw_zero_price.value_or(DefaultRef<std::string> {
                          "reserve-market", "raw-zero-price"})
      == "drop";
  // Default: an error in the clear (fix the mapping), discard under
  // confidential mode (the rows go to the sealed audit only).
  r.discard_invalid =
      o.raw_invalid_rows.value_or(
          confidential
              ? DefaultRef<std::string> {"reserve-market",
                                         "raw-invalid-rows-confidential"}
              : DefaultRef<std::string> {"reserve-market", "raw-invalid-rows"})
      == "discard";
  r.hour_base = static_cast<double>(o.raw_hour_base.value_or(
      DefaultRef<Int> {"reserve-market", "raw-hour-base"}));
  r.confidential = confidential;
  return r;
}

std::string RawOfferExpansion::summary() const
{
  return std::format(
      "{} raw row(s): {} used, {} empty, {} band>1 dropped, {} price-0 "
      "dropped, {} invalid discarded; {} offer(s), {} above their θ, {} "
      "ineligible",
      rows,
      used,
      dropped_empty,
      dropped_band,
      dropped_zero_price,
      invalid,
      offers.size(),
      above_theta,
      ineligible);
}

std::expected<RawOfferExpansion, std::string> expand_raw_offers(
    const ReserveMarket& market,
    std::span<const RawOfferRow> rows,
    const RawOfferOptions& opts)
{
  RawOfferExpansion ex;
  ex.rows = rows.size();
  if (!market.offer_array.empty()) {
    return std::unexpected(
        "raw_offer_table and offer_array / offer_table are exclusive: give "
        "the offers in one form");
  }

  // ── the plaintext mapping ──────────────────────────────────────────
  std::map<std::string, std::size_t, std::less<>> cfg_of;
  for (std::size_t i = 0; i < market.configuration_array.size(); ++i) {
    const auto& c = market.configuration_array[i];
    const auto& id = c.market_id ? *c.market_id : c.name;
    if (!cfg_of.emplace(id, i).second) {
      return std::unexpected(std::format(
          "configuration market_id '{}' is used twice in the mapping", id));
    }
  }
  std::map<std::string, std::string, std::less<>> svc_of;
  for (const auto& s : market.service_array) {
    const auto& id = s.market_id ? *s.market_id : s.name;
    if (!svc_of.emplace(id, s.name).second) {
      return std::unexpected(std::format(
          "service market_id '{}' is used twice in the mapping", id));
    }
  }
  std::vector<ReserveMarketBlock> blocks;
  if (market.rules.value_or(std::string {kReserveMarketRulesGeneric})
      == kReserveMarketRulesCen)
  {
    blocks = cen_reserve_market_blocks();
  } else if (market.block_array.empty()) {
    blocks = {{.name = "ALL", .start_hour = 0.0, .end_hour = 24.0}};
  } else {
    blocks = market.block_array;
  }
  // Plaintext capacity rows (enabled / limitation / available) by
  // (configuration, service, day); the unscoped row (day -1) applies to
  // every day without a row of its own.
  using CapKey = std::tuple<std::string, std::string, Int>;
  std::map<CapKey, const ReserveMarketCapacity*> plain_cap;
  for (const auto& c : market.capacity_array) {
    plain_cap.emplace(CapKey {c.configuration, c.service, c.day.value_or(-1)},
                      &c);
  }
  const auto plain_cap_of = [&](const std::string& c,
                                const std::string& s,
                                Int day) -> const ReserveMarketCapacity*
  {
    if (const auto it = plain_cap.find({c, s, day}); it != plain_cap.end()) {
      return it->second;
    }
    const auto it = plain_cap.find({c, s, -1});
    return it == plain_cap.end() ? nullptr : it->second;
  };
  // A price-only offer takes its quantity from a capacity row: of its day
  // (or the unscoped one); an unscoped offer from any row (as the book).
  const auto has_capacity =
      [&](const std::string& c, const std::string& s, Int day)
  {
    if (day >= 0) {
      return plain_cap_of(c, s, day) != nullptr;
    }
    const auto it = plain_cap.lower_bound({c, s, -1});
    return it != plain_cap.end() && std::get<0>(it->first) == c
        && std::get<1>(it->first) == s;
  };

  // ── rows ───────────────────────────────────────────────────────────
  struct Slot
  {
    std::size_t row;
    std::optional<double> mw;
    double price;
  };
  // (configuration, service, block, day) -> rows; day -1 = unscoped
  // (every day of the horizon).
  std::map<std::tuple<std::string, std::string, std::string, Int>,
           std::vector<Slot>>
      by_offer;
  std::set<std::tuple<std::string, std::string, std::string, Int, Int>> seen;
  std::map<std::string, std::set<std::string>> bad_ids;  // reason -> ids
  std::map<std::string, std::size_t> bad_count;  // reason -> rows

  const auto reject = [&](std::size_t i,
                          const RawOfferRow& r,
                          const std::string& reason,
                          bool invalid)
  {
    ex.rejects.push_back({
        .row = i,
        .config_id = r.config_id,
        .service = r.service,
        .slot = slot_text(r),
        .band = r.band,
        .reason = reason,
    });
    if (invalid) {
      ++ex.invalid;
      bad_ids[reason].insert(r.config_id);
      ++bad_count[reason];
    }
  };

  for (std::size_t i = 0; i < rows.size(); ++i) {
    const auto& r = rows[i];
    if (r.day && *r.day < 0) {
      reject(i, r, "bad_day", true);
      continue;
    }
    const Int day = r.day.value_or(-1);
    // The table schema already matched the quantity source; a row of
    // the other kind is a caller error, kept as invalid.
    if (opts.offer_quantity != r.mw.has_value()) {
      reject(i, r, opts.offer_quantity ? "missing_mw" : "unexpected_mw", true);
      continue;
    }
    if (!std::isfinite(r.mw.value_or(0.0)) || !std::isfinite(r.price)) {
      reject(i, r, "not_finite", true);
      continue;
    }
    if (r.mw.value_or(0.0) < 0.0 || r.price < 0.0) {
      reject(i, r, "negative", true);
      continue;
    }
    if (r.mw && *r.mw == 0.0) {
      ++ex.dropped_empty;
      reject(i, r, "empty", false);
      continue;
    }
    if (r.band < 1) {
      reject(i, r, "bad_band", true);
      continue;
    }
    if (r.band > 1) {
      if (opts.bands_error) {
        reject(i, r, "band_gt_1", true);
      } else {
        ++ex.dropped_band;
        reject(i, r, "band_gt_1_dropped", false);
      }
      continue;
    }
    if (r.price == 0.0 && opts.drop_zero_price) {
      ++ex.dropped_zero_price;
      reject(i, r, "zero_price_dropped", false);
      continue;
    }
    const auto ci = cfg_of.find(r.config_id);
    if (ci == cfg_of.end()) {
      reject(i, r, "unmapped_configuration", true);
      continue;
    }
    const auto& cfg = market.configuration_array[ci->second];
    const auto si = svc_of.find(r.service);
    if (si == svc_of.end()) {
      reject(i, r, "unmapped_service", true);
      continue;
    }
    if (r.owner && *r.owner != cfg.participant) {
      reject(i, r, "owner_mismatch", true);
      continue;
    }
    std::optional<std::size_t> bi;
    if (r.block && r.hour) {
      reject(i, r, "both_block_and_hour", true);
      continue;
    }
    if (r.block) {
      for (std::size_t b = 0; b < blocks.size(); ++b) {
        if (blocks[b].name == *r.block) {
          bi = b;
        }
      }
    } else if (r.hour) {
      const double h = *r.hour - opts.hour_base;
      if (h >= 0.0 && h < 24.0 && std::floor(h) == h) {
        bi = reserve_market_hour_block(blocks, h);
      }
    }
    if (!bi) {
      reject(i, r, "unmapped_time", true);
      continue;
    }
    const auto key =
        std::tuple {cfg.name, si->second, slot_text(r), r.band, day};
    if (!seen.insert(key).second) {
      reject(i, r, "duplicate", true);
      continue;
    }
    if (!opts.offer_quantity && !has_capacity(cfg.name, si->second, day)) {
      reject(i, r, "no_capacity", true);
      continue;
    }
    by_offer[{cfg.name, si->second, blocks[*bi].name, day}].push_back(
        {.row = i, .mw = r.mw, .price = r.price});
  }

  // ── one price (and mw) per (configuration, service, block, day) ─────
  const auto opt_day = [](Int d) -> OptInt
  { return d < 0 ? OptInt {} : OptInt {d}; };
  for (const auto& [key, slots] : by_offer) {
    const auto& [c, s, b, day] = key;
    const bool one_price = std::ranges::all_of(
        slots, [&](const Slot& x) { return x.price == slots.front().price; });
    if (!one_price) {
      for (const auto& x : slots) {
        reject(x.row, rows[x.row], "price_varies_in_block", true);
      }
      continue;
    }
    // The offered maximum is per block (every hour of it): the hours of
    // one block must agree.
    const bool one_mw = std::ranges::all_of(
        slots, [&](const Slot& x) { return x.mw == slots.front().mw; });
    if (!one_mw) {
      for (const auto& x : slots) {
        reject(x.row, rows[x.row], "mw_varies_in_block", true);
      }
      continue;
    }
    ex.used += slots.size();
    ex.offers.push_back({
        .configuration = c,
        .service = s,
        .block = b,
        .price = slots.front().price,
        .day = opt_day(day),
        .mw = slots.front().mw,
    });
  }

  if (ex.invalid > 0 && !opts.discard_invalid) {
    std::string what;
    for (const auto& [reason, n] : bad_count) {
      what += std::format("\n  - {}: {} row(s)", reason, n);
      if (!opts.confidential) {
        what += std::format(" (config ids: {})", id_list(bad_ids[reason]));
      }
    }
    return std::unexpected(std::format(
        "{} invalid raw offer row(s){}{}",
        ex.invalid,
        what,
        opts.confidential
            ? "\n  (confidential mode: set reserve_market_options."
              "raw_invalid_rows = \"discard\" to get the rows in the sealed "
              "audit)"
            : ""));
  }

  // ── counts ─────────────────────────────────────────────────────────
  std::map<std::pair<std::string, std::string>, double> theta_of;
  for (const auto& t : market.theta_array) {
    theta_of[{t.technology, t.service}] = t.theta;
  }
  for (const auto& o : ex.offers) {
    const auto ci = std::ranges::find(market.configuration_array,
                                      o.configuration,
                                      &ReserveMarketConfiguration::name);
    const auto tech = ci->technology;
    if (const auto t = theta_of.find({tech, o.service});
        t != theta_of.end() && o.price > t->second)
    {
      ++ex.above_theta;
    }
    const auto* pc =
        plain_cap_of(o.configuration, o.service, o.day.value_or(-1));
    const bool enabled = pc == nullptr || pc->enabled.value_or(true);
    if (ci->status.value_or("in_force") != "in_force" || !enabled) {
      ++ex.ineligible;
    }
  }
  return ex;
}

void apply_raw_offers(ReserveMarket& market, RawOfferExpansion expansion)
{
  market.offer_array.insert(market.offer_array.end(),
                            std::make_move_iterator(expansion.offers.begin()),
                            std::make_move_iterator(expansion.offers.end()));
  const std::scoped_lock lock(rejects_mutex());
  rejects_map()[market.name] = std::move(expansion.rejects);
}

const std::vector<RawOfferReject>* raw_offer_rejects(std::string_view market)
{
  const std::scoped_lock lock(rejects_mutex());
  const auto it = rejects_map().find(market);
  return it == rejects_map().end() ? nullptr : &it->second;
}

void clear_raw_offer_rejects()
{
  const std::scoped_lock lock(rejects_mutex());
  rejects_map().clear();
}

CsvRows raw_offer_rejects_rows(const std::vector<RawOfferReject>& rejects)
{
  CsvRows rows({
      {"row", CsvRows::Kind::integer},
      {"config_id", CsvRows::Kind::text},
      {"service", CsvRows::Kind::text},
      {"slot", CsvRows::Kind::text},
      {"band", CsvRows::Kind::integer},
      {"reason", CsvRows::Kind::text},
  });
  for (const auto& r : rejects) {
    rows.integer(r.row)
        .text(r.config_id)
        .text(r.service)
        .text(r.slot)
        .integer(r.band)
        .text(r.reason);
  }
  return rows;
}

std::string raw_offer_rejects_csv(const std::vector<RawOfferReject>& rejects)
{
  // Written by Arrow (quoting / escaping are the library's).
  const auto rows = raw_offer_rejects_rows(rejects);
  auto text = rows.csv();
  if (!text) {
    throw std::runtime_error(
        std::format("raw offer rejects: {}", text.error()));
  }
  return std::move(*text);
}

}  // namespace gtopt
