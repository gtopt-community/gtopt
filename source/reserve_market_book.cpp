/**
 * @file      reserve_market_book.cpp
 * @brief     Offer-book validation and the caps / RSI3 offer filter
 * @date      Tue Dec  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/confidential_mode.hpp>
#include <gtopt/reserve_market_book.hpp>

namespace gtopt
{

namespace
{

constexpr double kPriceTol = 1e-9;

[[nodiscard]] bool has_two_decimals(double price) noexcept
{
  const double cents = price * 100.0;
  return std::abs(cents - std::round(cents)) < 1e-6;
}

[[nodiscard]] std::string single_id_str(const SingleId& id)
{
  if (const auto* uid = std::get_if<Uid>(&id)) {
    return std::format("{}", *uid);
  }
  return std::get<Name>(id);
}

}  // namespace

std::vector<ReserveMarketBlock> cen_reserve_market_blocks()
{
  return {
      {.name = "B1", .start_hour = 0.0, .end_hour = 6.0},
      {.name = "B2", .start_hour = 6.0, .end_hour = 10.0},
      {.name = "B3", .start_hour = 10.0, .end_hour = 17.0},
      {.name = "B4", .start_hour = 17.0, .end_hour = 21.0},
      {.name = "B5", .start_hour = 21.0, .end_hour = 24.0},
  };
}

std::optional<std::size_t> ReserveMarketBook::service_index(
    std::string_view name) const noexcept
{
  const auto it = std::ranges::find(services, name, &Service::name);
  if (it == services.end()) {
    return std::nullopt;
  }
  return static_cast<std::size_t>(it - services.begin());
}

std::optional<std::size_t> ReserveMarketBook::block_index(
    std::string_view name) const noexcept
{
  const auto it = std::ranges::find(blocks, name, &ReserveMarketBlock::name);
  if (it == blocks.end()) {
    return std::nullopt;
  }
  return static_cast<std::size_t>(it - blocks.begin());
}

std::optional<std::size_t> ReserveMarketBook::config_index(
    std::string_view name) const noexcept
{
  const auto it = std::ranges::find(configs, name, &Config::name);
  if (it == configs.end()) {
    return std::nullopt;
  }
  return static_cast<std::size_t>(it - configs.begin());
}

std::optional<double> ReserveMarketBook::theta_of(std::size_t config,
                                                  std::size_t service) const
{
  const auto it = theta.find({configs.at(config).technology, service});
  if (it == theta.end()) {
    return std::nullopt;
  }
  return it->second;
}

const ReserveMarketBook::Capacity* ReserveMarketBook::capacity_of(
    std::size_t config,
    std::size_t service,
    std::optional<int> day) const noexcept
{
  if (day) {
    if (const auto it = day_capacity.find({config, service, *day});
        it != day_capacity.end())
    {
      return &it->second;
    }
  }
  const auto it = capacity.find({config, service});
  return it != capacity.end() ? &it->second : nullptr;
}

std::optional<std::vector<Name>> ReserveMarketBook::pivotal_of(
    std::size_t service, std::size_t block, std::optional<int> day) const
{
  std::optional<std::vector<Name>> out;
  if (const auto it = pivotal.find({service, block}); it != pivotal.end()) {
    out = it->second;
  }
  if (day) {
    if (const auto it = day_pivotal.find({service, block, *day});
        it != day_pivotal.end())
    {
      if (!out) {
        out.emplace();
      }
      for (const auto& g : it->second) {
        if (!std::ranges::contains(*out, g)) {
          out->push_back(g);
        }
      }
    }
  }
  return out;
}

std::optional<double> ReserveMarketBook::max_theta(
    std::size_t service) const noexcept
{
  std::optional<double> best;
  for (const auto& [key, value] : theta) {
    if (key.second == service) {
      best = std::max(best.value_or(value), value);
    }
  }
  return best;
}

std::optional<std::size_t> reserve_market_hour_block(
    const std::vector<ReserveMarketBlock>& blocks, double hour) noexcept
{
  double h = std::fmod(hour, 24.0);
  if (h < 0.0) {
    h += 24.0;
  }
  // Tolerate the rounding of accumulated block durations.
  constexpr double tol = 1e-9;
  for (std::size_t i = 0; i < blocks.size(); ++i) {
    if (h + tol >= blocks[i].start_hour && h + tol < blocks[i].end_hour) {
      return i;
    }
  }
  return std::nullopt;
}

std::optional<double> ReserveMarketBook::quantity_of(
    std::size_t k, std::optional<int> day) const noexcept
{
  const auto& o = offers[k];
  const auto* cap = capacity_of(o.config, o.service, day);
  if (offer_quantity && o.mw) {
    return cap != nullptr ? std::min(*o.mw, cap->available) : *o.mw;
  }
  if (cap == nullptr) {
    return std::nullopt;
  }
  return cap->available;
}

ReserveMarketBookResult index_reserve_market_book(const ReserveMarket& market,
                                                  bool time_scope,
                                                  bool offer_quantity)
{
  ReserveMarketBookResult res;
  auto& book = res.book;
  auto& errors = res.errors;
  auto& warnings = res.warnings;
  book.market = market.name;
  book.offer_quantity = offer_quantity;
  const auto err = [&](std::string msg)
  {
    errors.push_back(
        std::format("ReserveMarket '{}': {}", market.name, std::move(msg)));
  };
  const auto warn = [&](std::string msg)
  {
    warnings.push_back(
        std::format("ReserveMarket '{}': {}", market.name, std::move(msg)));
  };

  // Time scope of one row: nullopt (every day) when unset or ignored.
  bool ignored_day = false;
  const auto scope = [&](const OptInt& day,
                         std::string_view what) -> std::optional<int>
  {
    if (!day) {
      return std::nullopt;
    }
    if (!time_scope) {
      ignored_day = true;
      return std::nullopt;
    }
    if (*day < 0) {
      err(std::format("{}: day {} must be >= 0", what, *day));
      return std::nullopt;
    }
    book.scope_days.insert(static_cast<int>(*day));
    return static_cast<int>(*day);
  };
  const auto day_str = [](std::optional<int> d)
  { return d ? std::format(", day {}", *d) : std::string {}; };

  const auto rules =
      market.rules.value_or(std::string {kReserveMarketRulesGeneric});
  if (rules != kReserveMarketRulesGeneric && rules != kReserveMarketRulesCen) {
    err(std::format("rules = '{}' must be 'generic' or 'cen'", rules));
  }
  book.cen = rules == kReserveMarketRulesCen;

  // ── blocks ──────────────────────────────────────────────────────────
  if (book.cen) {
    book.blocks = cen_reserve_market_blocks();
    if (!market.block_array.empty() && market.block_array != book.blocks) {
      err("rules 'cen' fixes the five blocks B1 00-06, B2 06-10, B3 10-17, "
          "B4 17-21, B5 21-24; remove block_array or match them");
    }
  } else if (market.block_array.empty()) {
    book.blocks = {{.name = "ALL", .start_hour = 0.0, .end_hour = 24.0}};
  } else {
    book.blocks = market.block_array;
  }
  {
    std::set<Name> names;
    for (const auto& b : book.blocks) {
      if (!names.insert(b.name).second) {
        err(std::format("duplicate block '{}'", b.name));
      }
      if (!std::isfinite(b.start_hour) || !std::isfinite(b.end_hour)
          || b.start_hour < 0.0 || b.end_hour > 24.0
          || b.start_hour >= b.end_hour)
      {
        err(std::format("block '{}' needs 0 <= start_hour < end_hour <= 24",
                        b.name));
      }
    }
    // Blocks must not overlap.
    auto sorted = book.blocks;
    std::ranges::sort(sorted, {}, &ReserveMarketBlock::start_hour);
    for (std::size_t i = 1; i < sorted.size(); ++i) {
      if (sorted[i].start_hour < sorted[i - 1].end_hour - 1e-12) {
        err(std::format("blocks '{}' and '{}' overlap",
                        sorted[i - 1].name,
                        sorted[i].name));
      }
    }
  }

  // ── services ────────────────────────────────────────────────────────
  for (const auto& s : market.service_array) {
    if (book.service_index(s.name)) {
      err(std::format("duplicate service '{}'", s.name));
      continue;
    }
    ReserveMarketBook::Service svc {
        .name = s.name,
        .reserve_zone = s.reserve_zone,
    };
    if (s.direction == "up") {
      svc.up = true;
    } else if (s.direction == "dn") {
      svc.up = false;
    } else {
      err(std::format("service '{}': direction '{}' must be 'up' or 'dn'",
                      s.name,
                      s.direction));
    }
    if (s.gamma) {
      if (!std::isfinite(*s.gamma) || *s.gamma <= 0.0) {
        err(std::format("service '{}': gamma must be > 0", s.name));
      } else {
        svc.gamma = *s.gamma;
      }
    }
    if (book.cen && !svc.up && !s.gamma) {
      err(
          std::format("service '{}': a '-' service needs gamma (rules 'cen': "
                      "price in US$/MW/event x gamma)",
                      s.name));
    }
    if (book.cen && svc.up && s.gamma) {
      err(std::format(
          "service '{}': rules 'cen' prices '+' services in US$/MW (no gamma)",
          s.name));
    }
    if (s.min_mw) {
      if (!std::isfinite(*s.min_mw) || *s.min_mw < 0.0) {
        err(std::format("service '{}': min_mw must be >= 0", s.name));
      } else {
        svc.min_mw = *s.min_mw;
      }
    }
    book.services.push_back(std::move(svc));
  }
  if (book.services.empty()) {
    err("service_array is empty");
  }

  // ── participants ────────────────────────────────────────────────────
  std::map<Name, Name> group_of;
  for (const auto& p : market.participant_array) {
    if (p.group.empty()) {
      err(std::format("participant '{}' has no group", p.name));
    }
    if (!group_of.emplace(p.name, p.group).second) {
      err(std::format("duplicate participant '{}'", p.name));
    }
  }

  // ── configurations ──────────────────────────────────────────────────
  for (const auto& c : market.configuration_array) {
    if (book.config_index(c.name)) {
      err(std::format("duplicate configuration '{}'", c.name));
      continue;
    }
    const auto git = group_of.find(c.participant);
    if (git == group_of.end()) {
      err(std::format("configuration '{}': unknown participant '{}'",
                      c.name,
                      c.participant));
    }
    if (c.technology.empty()) {
      err(std::format("configuration '{}' has no technology", c.name));
    }
    const auto status = c.status.value_or("in_force");
    if (status != "in_force" && status != "testing" && status != "unavailable"
        && status != "not_in_force")
    {
      err(
          std::format("configuration '{}': status '{}' must be in_force, "
                      "testing, unavailable or not_in_force",
                      c.name,
                      status));
    }
    if (c.nominal_capacity && !(*c.nominal_capacity > 0.0)) {
      err(std::format("configuration '{}': nominal_capacity must be > 0",
                      c.name));
    }
    // One technology per unit: a generator may appear in several
    // configurations but always with the same technology.
    for (const auto& other : book.configs) {
      if (other.generator == c.generator && other.technology != c.technology) {
        err(std::format(
            "generator '{}' declared with technologies '{}' and '{}'",
            single_id_str(c.generator),
            other.technology,
            c.technology));
      }
    }
    book.configs.push_back({
        .name = c.name,
        .participant = c.participant,
        .group = git != group_of.end() ? git->second : Name {},
        .generator = c.generator,
        .reserve_provision = c.reserve_provision,
        .technology = c.technology,
        .status = status,
        .nominal_capacity = c.nominal_capacity,
    });
  }

  // ── capacities ──────────────────────────────────────────────────────
  for (const auto& cap : market.capacity_array) {
    const auto ci = book.config_index(cap.configuration);
    const auto si = book.service_index(cap.service);
    if (!ci || !si) {
      err(std::format("capacity: unknown {} '{}'",
                      ci ? "service" : "configuration",
                      ci ? cap.service : cap.configuration));
      continue;
    }
    const double lim = cap.limitation.value_or(0.0);
    if (!std::isfinite(cap.max_mw) || cap.max_mw < 0.0 || lim < 0.0
        || lim > cap.max_mw)
    {
      err(
          std::format("capacity ({}, {}): need 0 <= limitation <= "
                      "max_mw",
                      cap.configuration,
                      cap.service));
      continue;
    }
    const double avail = cap.max_mw - lim;
    const auto cday =
        scope(cap.day,
              std::format("capacity ({}, {})", cap.configuration, cap.service));
    if (cap.available && std::abs(*cap.available - avail) > 1e-6) {
      err(
          std::format("capacity ({}, {}): available {} != max_mw - "
                      "limitation = {}",
                      cap.configuration,
                      cap.service,
                      confidential_value(*cap.available),
                      confidential_value(avail)));
    }
    const ReserveMarketBook::Capacity row {
        .enabled = cap.enabled.value_or(true),
        .available = avail,
    };
    const bool inserted = cday
        ? book.day_capacity.emplace(std::tuple {*ci, *si, *cday}, row).second
        : book.capacity.emplace(std::pair {*ci, *si}, row).second;
    if (!inserted) {
      err(std::format("duplicate capacity ({}, {}{})",
                      cap.configuration,
                      cap.service,
                      day_str(cday)));
    }
    const double min_mw = book.services[*si].min_mw;
    if (min_mw > 0.0 && avail < min_mw) {
      warn(
          std::format("capacity ({}, {}): available {} MW is below the "
                      "service minimum {} MW (never awardable)",
                      cap.configuration,
                      cap.service,
                      confidential_value(avail),
                      min_mw));
    }
  }

  // ── caps θ ──────────────────────────────────────────────────────────
  for (const auto& t : market.theta_array) {
    const auto si = book.service_index(t.service);
    if (!si) {
      err(std::format("theta: unknown service '{}'", t.service));
      continue;
    }
    if (!std::isfinite(t.theta) || t.theta < 0.0) {
      err(std::format(
          "theta ({}, {}) must be finite and >= 0", t.technology, t.service));
      continue;
    }
    if (!book.theta.emplace(std::pair {t.technology, *si}, t.theta).second) {
      err(std::format("duplicate theta ({}, {})", t.technology, t.service));
    }
  }

  // ── offers ──────────────────────────────────────────────────────────
  // (config, service, block) → days already offered (-1 = every day).
  std::map<std::tuple<std::size_t, std::size_t, std::size_t>, std::set<int>>
      seen;
  const auto has_any_capacity = [&](std::size_t c, std::size_t s)
  {
    if (book.capacity.contains({c, s})) {
      return true;
    }
    const auto it =
        book.day_capacity.lower_bound({c, s, std::numeric_limits<int>::min()});
    return it != book.day_capacity.end() && std::get<0>(it->first) == c
        && std::get<1>(it->first) == s;
  };
  for (const auto& o : market.offer_array) {
    const auto ci = book.config_index(o.configuration);
    const auto si = book.service_index(o.service);
    const auto bi = book.block_index(o.block);
    if (!ci) {
      err(std::format("offer: unknown configuration '{}'", o.configuration));
      continue;
    }
    if (!si) {
      err(std::format("offer: unknown service '{}'", o.service));
      continue;
    }
    if (!bi) {
      err(std::format("offer: unknown block '{}'", o.block));
      continue;
    }
    if (!std::isfinite(o.price) || o.price < 0.0) {
      err(std::format("offer ({}, {}, {}): price {} must be finite and >= 0",
                      o.configuration,
                      o.service,
                      o.block,
                      confidential_value(o.price)));
      continue;
    }
    if (book.cen && !has_two_decimals(o.price)) {
      err(
          std::format("offer ({}, {}, {}): price {} has more than two "
                      "decimals (rules 'cen')",
                      o.configuration,
                      o.service,
                      o.block,
                      confidential_value(o.price)));
      continue;
    }
    const auto oday = scope(
        o.day,
        std::format("offer ({}, {}, {})", o.configuration, o.service, o.block));
    {
      // An unscoped offer covers every day, so it clashes with any other
      // offer of the same (configuration, service, block).
      auto& days = seen[{*ci, *si, *bi}];
      const int key = oday.value_or(-1);
      if (days.contains(key) || days.contains(-1)
          || (key == -1 && !days.empty()))
      {
        err(std::format("duplicate offer ({}, {}, {}{})",
                        o.configuration,
                        o.service,
                        o.block,
                        day_str(oday)));
        continue;
      }
      days.insert(key);
    }
    if (!book.theta_of(*ci, *si)) {
      err(
          std::format("offer ({}, {}, {}): technology '{}' has no theta for "
                      "service '{}'",
                      o.configuration,
                      o.service,
                      o.block,
                      book.configs[*ci].technology,
                      o.service));
    }
    if (offer_quantity) {
      if (!o.mw) {
        err(
            std::format("offer ({}, {}, {}{}): needs mw "
                        "(offer_quantity_source = \"offer\")",
                        o.configuration,
                        o.service,
                        o.block,
                        day_str(oday)));
        continue;
      }
      if (!std::isfinite(*o.mw) || *o.mw < 0.0) {
        err(std::format("offer ({}, {}, {}{}): mw {} must be finite and >= 0",
                        o.configuration,
                        o.service,
                        o.block,
                        day_str(oday),
                        confidential_value(*o.mw)));
        continue;
      }
    } else if (o.mw) {
      err(std::format(
          "offer ({}, {}, {}{}): carries mw, but offers are price only "
          "(reserve_market_options.offer_quantity_source = "
          "\"availability\"); set offer_quantity_source = \"offer\" to "
          "use the offered quantity",
          o.configuration,
          o.service,
          o.block,
          day_str(oday)));
      continue;
    }
    // Price-only offers take their quantity from the capacity rows; an
    // offer with its own quantity needs none (min(mw, Ō) with one).
    if (!offer_quantity
        && (oday ? book.capacity_of(*ci, *si, oday) == nullptr
                 : !has_any_capacity(*ci, *si)))
    {
      err(
          std::format("offer ({}, {}, {}{}): no capacity row for the "
                      "configuration in that service",
                      o.configuration,
                      o.service,
                      o.block,
                      day_str(oday)));
    }
    book.offers.push_back({
        .config = *ci,
        .service = *si,
        .block = *bi,
        .price = o.price,
        .model_price = o.price * book.services[*si].gamma,
        .day = oday,
        .mw = offer_quantity ? o.mw : std::nullopt,
    });
  }

  // ── pivotal flags ───────────────────────────────────────────────────
  for (const auto& p : market.pivotal_array) {
    const auto si = book.service_index(p.service);
    const auto bi = book.block_index(p.block);
    if (!si || !bi) {
      err(std::format("pivotal: unknown {} '{}'",
                      si ? "block" : "service",
                      si ? p.block : p.service));
      continue;
    }
    const auto pday =
        scope(p.day,
              std::format("pivotal ({}, {}, {})", p.service, p.block, p.group));
    if (pday) {
      book.day_pivotal[{*si, *bi, *pday}].push_back(p.group);
    } else {
      book.pivotal[{*si, *bi}].push_back(p.group);
    }
  }

  if (ignored_day) {
    warn(
        "rows carry a 'day' but reserve_market_options.offer_time_scope is "
        "false: every row applies to every day");
  }
  return res;
}

std::vector<std::string> check_reserve_market_scope(
    const ReserveMarketBook& book, const std::set<int>& horizon_days)
{
  std::vector<std::string> errors;
  for (const int d : book.scope_days) {
    if (!horizon_days.contains(d)) {
      errors.push_back(std::format(
          "ReserveMarket '{}': day {} is outside the horizon (days {}..{})",
          book.market,
          d,
          horizon_days.empty() ? 0 : *horizon_days.begin(),
          horizon_days.empty() ? -1 : *horizon_days.rbegin()));
    }
  }
  return errors;
}

double reserve_market_delta(const std::vector<ReserveMarketDelta>& rows,
                            std::string_view market,
                            std::string_view service,
                            std::string_view block) noexcept
{
  // A market-specific row wins over a market-wide one.
  std::optional<double> generic;
  for (const auto& r : rows) {
    if (r.service != service || r.block != block) {
      continue;
    }
    if (r.market && *r.market == market) {
      return r.delta;
    }
    if (!r.market) {
      generic = r.delta;
    }
  }
  return generic.value_or(0.0);
}

ReserveMarketClearing clear_reserve_market_offers(
    const ReserveMarketBook& book,
    const ReserveMarketOptions& options,
    const ReserveMarketRequirementFn& requirement,
    std::optional<int> day)
{
  ReserveMarketClearing out;
  out.audit.resize(book.offers.size());
  const double m = options.margin();

  // Scope, then eligibility (status, enabled, capacity of the day).
  for (std::size_t k = 0; k < book.offers.size(); ++k) {
    const auto& o = book.offers[k];
    auto& row = out.audit[k];
    row.offer = k;
    if (!o.in_day(day)) {
      row.in_scope = false;
      row.decision = OfferDecision::discarded;
      row.reason = "out_of_scope";
      continue;
    }
    const auto& cfg = book.configs[o.config];
    const auto* cap = book.capacity_of(o.config, o.service, day);
    // Quantity: Ō of the capacity row (price-only offers), or
    // min(mw, Ō) when the offer carries its quantity.
    const auto q = book.quantity_of(k, day);
    if (cfg.status != "in_force") {
      row.decision = OfferDecision::discarded;
      row.reason = std::format("status_{}", cfg.status);
    } else if (cap != nullptr && !cap->enabled) {
      row.decision = OfferDecision::discarded;
      row.reason = "not_enabled";
    } else if (!q || *q <= 0.0) {
      row.decision = OfferDecision::discarded;
      row.reason = "no_capacity";
    }
  }

  for (std::size_t s = 0; s < book.services.size(); ++s) {
    for (std::size_t b = 0; b < book.blocks.size(); ++b) {
      ServiceBlockCaps caps {
          .service = s,
          .block = b,
          .rsi3 = std::nullopt,
          .pivotal_groups = {},
      };
      caps.delta = reserve_market_delta(options.delta_array,
                                        book.market,
                                        book.services[s].name,
                                        book.blocks[b].name);
      // Offered quantity per business group.
      std::map<Name, double> by_group;
      bool any = false;
      for (std::size_t k = 0; k < book.offers.size(); ++k) {
        const auto& o = book.offers[k];
        if (o.service != s || o.block != b || !out.audit[k].in_scope) {
          continue;
        }
        any = true;
        if (out.audit[k].decision == OfferDecision::discarded) {
          continue;
        }
        const double q = book.quantity_of(k, day).value_or(0.0);
        by_group[book.configs[o.config].group] += q;
        caps.offered_mw += q;
      }
      if (!any) {
        continue;
      }
      caps.requirement = requirement ? requirement(s, b) : 0.0;

      std::vector<Name> pivotal;
      if (auto flags = book.pivotal_of(s, b, day)) {
        pivotal = std::move(*flags);  // book flags replace the computed RSI3
      } else if (caps.requirement > 0.0) {
        std::vector<std::pair<double, Name>> ranked;
        ranked.reserve(by_group.size());
        for (const auto& [g, q] : by_group) {
          ranked.emplace_back(q, g);
        }
        // Largest first; ties by name (deterministic).
        std::ranges::sort(ranked,
                          [](const auto& a, const auto& c)
                          {
                            return a.first != c.first ? a.first > c.first
                                                      : a.second < c.second;
                          });
        double top3 = 0.0;
        const auto n3 = std::min<std::size_t>(3, ranked.size());
        for (std::size_t i = 0; i < n3; ++i) {
          top3 += ranked[i].first;
        }
        caps.rsi3 = (caps.offered_mw - top3) / caps.requirement;
        if (*caps.rsi3 < 1.0) {
          for (std::size_t i = 0; i < n3; ++i) {
            pivotal.push_back(ranked[i].second);
          }
        }
      }
      caps.pivotal_groups = pivotal;

      for (std::size_t k = 0; k < book.offers.size(); ++k) {
        const auto& o = book.offers[k];
        if (o.service != s || o.block != b || !out.audit[k].in_scope) {
          continue;
        }
        auto& row = out.audit[k];
        const double theta = book.theta_of(o.config, s).value_or(0.0);
        row.theta = theta;
        row.delta = caps.delta;
        row.vmres = (theta * (1.0 + m)) + caps.delta;
        row.rsi3 = caps.rsi3;
        row.pivotal =
            std::ranges::contains(pivotal, book.configs[o.config].group);
        row.cap = row.pivotal ? theta : row.vmres;
        out.max_model_cap =
            std::max(out.max_model_cap, row.cap * book.services[s].gamma);
        if (row.decision == OfferDecision::discarded) {
          ++caps.discarded;
          continue;
        }
        if (o.price > row.cap + kPriceTol) {
          row.decision = OfferDecision::removed;
          row.reason = row.pivotal ? "pivotal_gt_theta" : "nonpivotal_gt_vmres";
          ++caps.removed;
        } else {
          ++caps.kept;
        }
      }
      out.caps.push_back(std::move(caps));
    }
  }
  return out;
}

CsvRows reserve_market_public_summary_rows(
    const ReserveMarketBook& book,
    const std::map<int, ReserveMarketClearing>& clearings,
    bool with_offered_mw)
{
  using K = CsvRows::Kind;
  std::vector<CsvRows::Column> cols {
      {"day", K::integer},
      {"service", K::text},
      {"block", K::text},
  };
  if (with_offered_mw) {
    cols.emplace_back("offered_mw", K::real);
  }
  for (auto c :
       std::initializer_list<CsvRows::Column> {
           {"requirement", K::real},
           {"kept", K::integer},
           {"removed", K::integer},
           {"discarded", K::integer},
           {"pivotal_groups", K::text},
       })
  {
    cols.push_back(std::move(c));
  }
  CsvRows f(std::move(cols));
  for (const auto& [day, clearing] : clearings) {
    for (const auto& c : clearing.caps) {
      std::string groups;
      if (c.removed > 0) {
        for (const auto& g : c.pivotal_groups) {
          groups += groups.empty() ? g : std::format(";{}", g);
        }
      }
      f.integer(static_cast<std::int64_t>(day))
          .text(book.services[c.service].name)
          .text(book.blocks[c.block].name);
      if (with_offered_mw) {
        f.real(c.offered_mw);
      }
      f.real(c.requirement)
          .integer(static_cast<std::int64_t>(c.kept))
          .integer(static_cast<std::int64_t>(c.removed))
          .integer(static_cast<std::int64_t>(c.discarded))
          .text(groups);
    }
  }
  return f;
}

CsvRows reserve_market_offered_mw_rows(
    const ReserveMarketBook& book,
    const std::map<int, ReserveMarketClearing>& clearings)
{
  using K = CsvRows::Kind;
  CsvRows f({
      {"day", K::integer},
      {"service", K::text},
      {"block", K::text},
      {"offered_mw", K::real},
  });
  for (const auto& [day, clearing] : clearings) {
    for (const auto& c : clearing.caps) {
      f.integer(static_cast<std::int64_t>(day))
          .text(book.services[c.service].name)
          .text(book.blocks[c.block].name)
          .real(c.offered_mw);
    }
  }
  return f;
}

}  // namespace gtopt
