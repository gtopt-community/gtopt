/**
 * @file      reserve_market_lp.cpp
 * @brief     LP formulation and stage-2 settlement of the reserve market
 * @date      Tue Dec  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <expected>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtopt/commitment_lp.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/converter_lp.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/error.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/reserve_market_lp.hpp>
#include <gtopt/reserve_market_raw.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/reserve_zone_lp.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <spdlog/spdlog.h>

namespace gtopt
{

namespace
{

constexpr auto npos = std::numeric_limits<std::size_t>::max();

/// Process-wide "already done" guard for once-per-market side effects
/// (audit log, audit files): several SystemLP cells hold their own copy
/// of the element.
[[nodiscard]] bool first_time(const std::string& key)
{
  static std::mutex mutex;
  static std::set<std::string> done;
  const std::scoped_lock lock(mutex);
  return done.insert(key).second;
}

[[nodiscard]] bool same_single_id(const SingleId& id, Uid uid, const Name& name)
{
  if (const auto* u = std::get_if<Uid>(&id)) {
    return *u == uid;
  }
  return std::get<Name>(id) == name;
}

/// Provision column of @p prov in one direction.
[[nodiscard]] std::optional<ColIndex> provision_col(
    const ReserveProvisionLP& prov,
    bool up,
    const ScenarioLP& scenario,
    const StageLP& stage,
    BlockUid buid)
{
  return up ? prov.lookup_up_provision_col(scenario, stage, buid)
            : prov.lookup_dn_provision_col(scenario, stage, buid);
}

}  // namespace

ReserveMarketLP::ReserveMarketLP(const ReserveMarket& market,
                                 const InputContext& ic)
    : Base(market, ic, Element::class_name)
{
  // `offer_time_scope = false` ignores every `day` field of the book.
  const auto& rmo = ic.system_context().options().reserve_market_options();
  auto res = index_reserve_market_book(
      object(), rmo.use_offer_time_scope(), rmo.use_offer_quantity());
  if (!res.ok()) {
    // validate_planning rejects such a book before the LP is built; a
    // direct LP build (tests) gets the first error as an exception.
    throw std::invalid_argument(res.errors.front());
  }
  book_ = std::move(res.book);
}

void ReserveMarketLP::ensure_cleared(const SystemContext& sc)
{
  if (cleared_) {
    return;
  }
  cleared_ = true;
  const auto& mo = sc.options().reserve_market_options();
  const double start_hour = reserve_market().start_hour.value_or(0.0);

  // Auction days of the horizon and the requirement of
  // (day, service, offer block): the largest hourly requirement of the
  // zone direction in that block of that day.  CEN Bases SSCC v7 run one
  // auction per operating day, so RSI3 and the caps are per day.
  std::vector<const ReserveZoneLP*> zones;
  zones.reserve(book_.services.size());
  for (const auto& svc : book_.services) {
    zones.push_back(
        &sc.element(ObjectSingleId<ReserveZoneLP> {svc.reserve_zone}));
  }
  std::set<int> days;
  for (const auto& stage : sc.simulation().stages()) {
    double hour = start_hour + stage.timeinit();
    for (const auto& block : stage.blocks()) {
      days.insert(market_day(hour));
      hour += block.duration();
    }
  }
  if (const auto errs = check_reserve_market_scope(book_, days); !errs.empty())
  {
    throw std::invalid_argument(errs.front());
  }
  for (const int day : days) {
    const auto requirement = [&](std::size_t s, std::size_t b) -> double
    {
      double req = 0.0;
      for (const auto& stage : sc.simulation().stages()) {
        double hour = start_hour + stage.timeinit();
        for (const auto& block : stage.blocks()) {
          const auto ob = reserve_market_hour_block(book_.blocks, hour);
          const int d = market_day(hour);
          hour += block.duration();
          if (ob != b || d != day) {
            continue;
          }
          req = std::max(req,
                         zones[s]
                             ->fixed_requirement(
                                 book_.services[s].up, stage.uid(), block.uid())
                             .value_or(0.0));
        }
      }
      return req;
    };
    auto clearing = clear_reserve_market_offers(book_, mo, requirement, day);
    tmax_ = std::max(tmax_, clearing.max_model_cap);
    for (std::size_t k = 0; k < book_.offers.size(); ++k) {
      if (clearing.kept(k)) {
        const auto& o = book_.offers[k];
        kept_[{day, o.service, o.block}].push_back(k);
      }
    }
    clearings_.emplace(day, std::move(clearing));
  }

  // Resolve the provision candidates of every (configuration, service).
  const auto& provs = sc.elements<ReserveProvisionLP>();
  for (std::size_t i = 0; i < book_.configs.size(); ++i) {
    const auto& cfg = book_.configs[i];
    const auto gen_index = sc.element_index(GeneratorLPSId {cfg.generator});
    std::optional<std::size_t> found;
    for (std::size_t p = 0; p < provs.size(); ++p) {
      const auto& prov = provs[p];
      if (cfg.reserve_provision) {
        if (same_single_id(
                *cfg.reserve_provision, prov.uid(), prov.id().second))
        {
          found = p;
          break;
        }
        continue;
      }
      if (sc.element_index(prov.generator_sid()) == gen_index) {
        found = p;
        break;
      }
    }
    for (std::size_t s = 0; s < book_.services.size(); ++s) {
      provision_of_[{i, s}] = found;
    }
  }

  // Log the cap filter once per market.
  if (first_time(std::format("log:{}", reserve_market().name))) {
    for (const auto& [day, clearing] : clearings_) {
      std::size_t removed = 0;
      std::size_t discarded = 0;
      std::size_t in_scope = 0;
      for (const auto& row : clearing.audit) {
        if (!row.in_scope) {
          continue;
        }
        ++in_scope;
        removed += row.decision == OfferDecision::removed ? 1U : 0U;
        discarded += row.decision == OfferDecision::discarded ? 1U : 0U;
      }
      if (removed + discarded == 0) {
        continue;
      }
      spdlog::warn(
          "ReserveMarket '{}' day {}: {} of {} offers removed above their "
          "cap, {} discarded (see ReserveMarket/{}_offer_audit.csv)",
          reserve_market().name,
          day,
          removed,
          in_scope,
          discarded,
          reserve_market().name);
      for (const auto& c : clearing.caps) {
        if (c.removed > 0) {
          spdlog::warn(
              "  service {} block {}: {} removed (RSI3 {}, pivotal "
              "groups {})",
              book_.services[c.service].name,
              book_.blocks[c.block].name,
              c.removed,
              c.rsi3 ? std::format("{:.3f}", *c.rsi3) : std::string {"n/a"},
              c.pivotal_groups.size());
        }
      }
    }
  }
}

bool ReserveMarketLP::add_to_lp(const SystemContext& sc,
                                const ScenarioLP& scenario,
                                const StageLP& stage,
                                LinearProblem& lp)
{
  if (!is_active(stage)) {
    return true;
  }
  ensure_cleared(sc);

  static constexpr std::string_view cname = Element::class_name.full_name();
  static constexpr std::string_view prov_cname =
      ReserveProvision::class_name.full_name();
  const auto& mo = sc.options().reserve_market_options();
  const bool cap_penalty = mo.cap_penalty();
  const bool rhs_constant = mo.priority_rhs_constant();
  const bool semicontinuous = mo.use_semicontinuous();
  const double eps = mo.eps();
  const double tmax = tmax_;
  const double nu = mo.nonbidder_settlement_cost();
  const auto& provs = sc.elements<ReserveProvisionLP>();
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};

  // Largest generation upper bound of the stage per generator (P_nom
  // fallback of the availability factor d).
  std::map<std::size_t, double> pnom_cache;
  const auto pnom_of = [&](std::size_t cfg_i, const GeneratorLP& gen)
  {
    if (const auto& p = book_.configs[cfg_i].nominal_capacity) {
      return *p;
    }
    if (const auto it = pnom_cache.find(cfg_i); it != pnom_cache.end()) {
      return it->second;
    }
    double pmax = 0.0;
    for (const auto& block : stage.blocks()) {
      if (const auto g =
              gen.lookup_generation_col(scenario, stage, block.uid()))
      {
        pmax = std::max(pmax, lp.get_col_uppb(*g));
      }
    }
    pnom_cache[cfg_i] = pmax;
    return pmax;
  };

  double hour = reserve_market().start_hour.value_or(0.0) + stage.timeinit();
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    const auto ob = reserve_market_hour_block(book_.blocks, hour);
    const int day = market_day(hour);
    hour += block.duration();
    if (!ob) {
      continue;
    }

    std::map<Index, double> stage1_cost;  // [$/MW·h] per column
    std::map<Index, double> offer_cap;  // r ≤ cap
    std::map<Index, double> min_award;  // r ∈ {0} ∪ [m, ub]

    for (std::size_t s = 0; s < book_.services.size(); ++s) {
      const auto& svc = book_.services[s];
      const auto& zone =
          sc.element(ObjectSingleId<ReserveZoneLP> {svc.reserve_zone});
      if (!zone.is_active(stage)) {
        continue;
      }
      const auto& all_rows =
          svc.up ? zone.urequirement_rows() : zone.drequirement_rows();
      const auto rows_it = all_rows.find(st_key);
      if (rows_it == all_rows.end()) {
        continue;
      }
      const auto row_it = rows_it->second.find(buid);
      if (row_it == rows_it->second.end()) {
        continue;
      }
      const auto req_row = row_it->second;
      const double req =
          zone.fixed_requirement(svc.up, stage.uid(), buid).value_or(0.0);

      // Column of configuration i in this service, or nullopt.
      const auto config_col = [&](std::size_t i) -> std::optional<ColIndex>
      {
        const auto pit = provision_of_.find({i, s});
        if (pit == provision_of_.end() || !pit->second) {
          return std::nullopt;
        }
        const auto col =
            provision_col(provs[*pit->second], svc.up, scenario, stage, buid);
        if (!col || lp.get_coeff(req_row, *col) <= 0.0) {
          return std::nullopt;
        }
        return col;
      };

      std::vector<std::size_t> bidder_terms;
      std::set<Index> bidder_cols;
      double k_const = 0.0;
      std::vector<std::pair<ColIndex, double>> u_terms;

      if (const auto kit = kept_.find({day, s, *ob}); kit != kept_.end()) {
        for (const auto k : kit->second) {
          const auto& offer = book_.offers[k];
          const auto i = offer.config;
          const auto col = config_col(i);
          if (!col) {
            if (first_time(std::format(
                    "nocol:{}:{}:{}", uid(), book_.configs[i].name, svc.name)))
            {
              spdlog::warn(
                  "ReserveMarket '{}': configuration '{}' bids in service "
                  "'{}' but has no provision column in zone requirement "
                  "row; offer ignored",
                  reserve_market().name,
                  book_.configs[i].name,
                  svc.name);
            }
            continue;
          }
          const double c = lp.get_coeff(req_row, *col);
          const double ub = lp.get_col_uppb(*col);
          const auto& gen =
              sc.element(GeneratorLPSId {book_.configs[i].generator});
          const auto gen_index =
              sc.element_index(GeneratorLPSId {book_.configs[i].generator});
          const auto gcol = gen.lookup_generation_col(scenario, stage, buid);
          const double gub = gcol ? lp.get_col_uppb(*gcol) : 0.0;
          const double pnom = pnom_of(i, gen);
          const double d = pnom > 0.0 ? std::min(1.0, gub / pnom) : 0.0;
          // Offer quantity of this hour [MW of service]: the computed
          // availability Ō·d of the capacity row; an offer carrying its
          // quantity (offer_quantity_source = "offer") is a divisible
          // maximum: min(mw, Ō·d), or mw alone without a capacity row.
          // Kept implies a capacity row or an offered mw (eligibility).
          const auto* cap_row = book_.capacity_of(i, s, day);
          double o_h = cap_row != nullptr
              ? cap_row->available * d
              : std::numeric_limits<double>::infinity();
          if (offer.mw) {
            o_h = std::min(o_h, *offer.mw);
          } else if (cap_row == nullptr) {
            o_h = 0.0;
          }
          const auto* cmt = find_unit_commitment(sc, gen_index, stage);
          const double pmin = committed_pmin(cmt, gen, stage.uid(), buid);
          // Deliverable offer a_i: the offer, the column bound and the
          // unit's operating range.
          double a = std::min({o_h, c * ub, c * std::max(0.0, gub - pmin)});
          double r_cap = std::min(ub, o_h / c);
          const double m_r = svc.min_mw / c;
          if (semicontinuous && svc.min_mw > 0.0 && m_r > r_cap + 1e-9) {
            // Never awardable: below the service minimum.
            a = 0.0;
            r_cap = 0.0;
          }
          auto [cap_it, inserted] =
              offer_cap.try_emplace(col->value_of(), r_cap);
          if (!inserted) {
            cap_it->second = std::min(cap_it->second, r_cap);
          }
          if (semicontinuous && svc.min_mw > 0.0 && r_cap > 0.0) {
            auto& m = min_award[col->value_of()];
            m = std::max(m, m_r);
          }

          double cost = offer.model_price;
          if (!cap_penalty && !mo.bid_cost_price()) {
            cost = tmax > 0.0 ? eps * offer.model_price / tmax : 0.0;
          }
          stage1_cost[col->value_of()] += cost * c;

          bidder_cols.insert(col->value_of());
          bidder_terms.push_back(terms_.size());
          terms_.push_back({
              .service = s,
              .config = i,
              .col = *col,
              .coef = c,
              .bidder = true,
              .model_price = offer.model_price,
              .offer = k,
              .scenario = scenario.uid(),
              .stage = stage.uid(),
              .block = buid,
              .duration = block.duration(),
              .settle_cost = CostHelper::block_ecost(
                  scenario, stage, block, offer.model_price * c),
          });

          if (a > 0.0) {
            std::optional<ColIndex> ucol;
            if (!rhs_constant && cmt != nullptr) {
              ucol = cmt->lookup_status_col(scenario, stage, buid);
            }
            if (ucol) {
              u_terms.emplace_back(*ucol, a);
            } else {
              k_const += a;
            }
          }
        }
      }

      // Non-bidders: every other provision column of the zone row.
      std::map<Index, std::size_t> config_of_col;
      for (std::size_t i = 0; i < book_.configs.size(); ++i) {
        if (const auto col = config_col(i)) {
          config_of_col.try_emplace(col->value_of(), i);
        }
      }
      for (const auto& [col, coef] : lp.row_at(req_row).cmap) {
        if (coef <= 0.0 || bidder_cols.contains(col.value_of())
            || lp.col_at(col).class_name != prov_cname)
        {
          continue;
        }
        const auto cit = config_of_col.find(col.value_of());
        const std::size_t i = cit != config_of_col.end() ? cit->second : npos;
        double cost = eps;
        if (cap_penalty) {
          auto theta =
              i != npos ? book_.theta_of(i, s) : std::optional<double> {};
          if (!theta) {
            // No θ for the unit's technology: impute the largest θ of the
            // service (the most conservative cap), and say so.
            theta = book_.max_theta(s);
            if (first_time(std::format(
                    "notheta:{}:{}:{}", uid(), col.value_of(), svc.name)))
            {
              const auto puid = lp.col_at(col).variable_uid;
              const auto pit = std::ranges::find_if(
                  provs, [&](const auto& p) { return p.uid() == puid; });
              spdlog::warn(
                  "ReserveMarket '{}': cap_penalty: unit '{}' (technology "
                  "'{}') has no cap θ for service '{}'; imputing the "
                  "service's largest θ = {}",
                  reserve_market().name,
                  pit != provs.end() ? std::string {pit->id().second}
                                     : std::format("uid {}", puid),
                  i != npos ? book_.configs[i].technology
                            : std::string {"not in the book"},
                  svc.name,
                  confidential_value(theta.value_or(0.0)));
            }
          }
          cost = theta.value_or(0.0) * svc.gamma;
        }
        stage1_cost[col.value_of()] += cost * coef;
        terms_.push_back({
            .service = s,
            .config = i,
            .col = col,
            .coef = coef,
            .bidder = false,
            .scenario = scenario.uid(),
            .stage = stage.uid(),
            .block = buid,
            .duration = block.duration(),
            .settle_cost =
                CostHelper::block_ecost(scenario, stage, block, nu * coef),
        });
      }

      if (bidder_terms.empty()) {
        continue;
      }
      covers_.push_back({
          .service = s,
          .scenario = scenario.uid(),
          .stage = stage.uid(),
          .block = buid,
          .requirement = req,
          .terms = bidder_terms,
      });

      // ── priority cut (hard_priority) ──────────────────────────────────
      if (cap_penalty || req <= 0.0) {
        continue;
      }
      double a_bar = k_const;
      for (const auto& [ucol, a] : u_terms) {
        a_bar += a;
      }
      if (a_bar <= 0.0) {
        continue;
      }
      const auto ctx = make_block_context(
          scenario.uid(), stage.uid(), buid, static_cast<int>(s));
      const auto make_row = [&](std::string_view name)
      {
        SparseRow row {
            .class_name = cname,
            .constraint_name = name,
            .variable_uid = uid(),
            .context = ctx,
        };
        for (const auto t : bidder_terms) {
          row[terms_[t].col] += terms_[t].coef;
        }
        return row;
      };
      auto& prow = priority_rows_[s][st_key];
      if (u_terms.empty() || k_const >= req) {
        // min(A, Req) is constant.
        auto row = make_row(PriorityName);
        prow[buid] =
            lp.add_row(std::move(row).greater_equal(std::min(k_const, req)));
      } else if (a_bar <= req) {
        // min(A, Req) = A always.
        auto row = make_row(PriorityName);
        for (const auto& [ucol, a] : u_terms) {
          row[ucol] -= a;
        }
        prow[buid] = lp.add_row(std::move(row).greater_equal(k_const));
      } else {
        const auto zcol = lp.add_col(SparseCol {
            .lowb = 0.0,
            .uppb = 1.0,
            .is_integer = true,
            .class_name = cname,
            .variable_name = PriorityZName,
            .variable_uid = uid(),
            .context = ctx,
        });
        binary_cols_.push_back(zcol);
        priority_z_cols_[s][st_key][buid] = zcol;
        auto row_a = make_row(PriorityAName);
        for (const auto& [ucol, a] : u_terms) {
          row_a[ucol] -= a;
        }
        row_a[zcol] = a_bar;
        prow[buid] = lp.add_row(std::move(row_a).greater_equal(k_const));
        auto row_r = make_row(PriorityReqName);
        row_r[zcol] = -req;
        std::ignore = lp.add_row(std::move(row_r).greater_equal(0.0));
      }
    }

    // ── apply the block's costs, bounds and minimum awards ──────────────
    for (const auto& [col, cost] : stage1_cost) {
      if (cost != 0.0) {
        lp.col_at(ColIndex {col}).cost +=
            CostHelper::block_ecost(scenario, stage, block, cost);
      }
    }
    for (const auto& [col, cap] : offer_cap) {
      const ColIndex c {col};
      const double lowb = lp.get_col_lowb(c);
      lp.set_col_uppb(c, std::max(lowb, std::min(lp.get_col_uppb(c), cap)));
    }
    for (const auto& [col, m] : min_award) {
      const ColIndex c {col};
      const double ub = lp.get_col_uppb(c);
      if (m <= 0.0 || lp.get_col_lowb(c) >= m) {
        continue;
      }
      const auto ctx = make_block_context(
          scenario.uid(), stage.uid(), buid, static_cast<int>(col));
      const auto ycol = lp.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = 1.0,
          .is_integer = true,
          .class_name = cname,
          .variable_name = MinAwardOnName,
          .variable_uid = uid(),
          .context = ctx,
      });
      binary_cols_.push_back(ycol);
      award_on_cols_.push_back(ycol);
      SparseRow lo {
          .class_name = cname,
          .constraint_name = MinAwardName,
          .variable_uid = uid(),
          .context = ctx,
      };
      lo[c] = 1.0;
      lo[ycol] = -m;
      std::ignore = lp.add_row(std::move(lo).greater_equal(0.0));
      SparseRow hi {
          .class_name = cname,
          .constraint_name = MinAwardCapName,
          .variable_uid = uid(),
          .context = ctx,
      };
      hi[c] = 1.0;
      hi[ycol] = -ub;
      std::ignore = lp.add_row(std::move(hi).less_equal(0.0));
    }
  }
  return true;
}

namespace
{

/// Field id of one (configuration, service) offer key.
[[nodiscard]] Id offer_id(const ReserveMarketBook& book,
                          std::size_t config,
                          std::size_t service)
{
  return {
      static_cast<Uid>((config * book.services.size()) + service + 1),
      std::format(
          "{}/{}", book.configs[config].name, book.services[service].name),
  };
}

[[nodiscard]] Id service_id(const ReserveMarketBook& book, std::size_t service)
{
  return {static_cast<Uid>(service + 1), book.services[service].name};
}

/// Write one market table as `<dir>/<stem>_<suffix>.csv` (Arrow, minimal
/// quoting: a name with a comma or quote is quoted, an empty cell is an
/// empty field).  @p confidential: sealed (`.csv.gtseal`) or omitted in
/// confidential market mode; every table also follows `encrypt_outputs`.
template<typename Table>
void write_market_csv(const std::filesystem::path& dir,
                      std::string_view stem,
                      std::string_view suffix,
                      const Table& table,
                      bool confidential)
{
  const auto path = dir / std::format("{}_{}.csv", stem, suffix);
  if (auto written = table.write(path, confidential); !written) {
    spdlog::warn(
        "ReserveMarket: cannot write '{}': {}", path.string(), written.error());
  }
}

void write_audit_files(const ReserveMarketLP& market,
                       const std::filesystem::path& dir)
{
  const auto& book = market.book();
  std::error_code ec;
  // false also means "already there" (the output writers may have made
  // it first): only the error code tells a failure.
  (void)sandbox_create_directories(dir, ec);
  if (ec) {
    spdlog::warn("ReserveMarket: cannot create '{}'", dir.string());
    return;
  }
  const auto stem = market.reserve_market().name;
  constexpr auto N = CsvKind::number;
  constexpr auto T = CsvKind::text;
  {
    // Internal audit (prices, δ): one row per offer.  Names are text
    // cells: Arrow quotes one with a comma or quote.  Sealed (or omitted)
    // in confidential mode.
    CsvTable audit {{
        {.name = "day", .kind = N},
        {.name = "configuration", .kind = T},
        {.name = "participant", .kind = T},
        {.name = "group", .kind = T},
        {.name = "service", .kind = T},
        {.name = "block", .kind = T},
        {.name = "price", .kind = N},
        {.name = "model_price", .kind = N},
        {.name = "theta", .kind = N},
        {.name = "delta", .kind = N},
        {.name = "vmres", .kind = N},
        {.name = "rsi3", .kind = N},
        {.name = "pivotal", .kind = N},
        {.name = "cap", .kind = N},
        {.name = "decision", .kind = T},
        {.name = "reason", .kind = T},
    }};
    for (const auto& [day, clearing] : market.clearings()) {
      for (const auto& row : clearing.audit) {
        if (!row.in_scope) {
          continue;  // scoped to another day
        }
        const auto& o = book.offers[row.offer];
        const auto& cfg = book.configs[o.config];
        audit.add_row({
            std::format("{}", day),
            cfg.name,
            cfg.participant,
            cfg.group,
            book.services[o.service].name,
            book.blocks[o.block].name,
            std::format("{}", o.price),
            std::format("{}", o.model_price),
            std::format("{}", row.theta),
            std::format("{}", row.delta),
            std::format("{}", row.vmres),
            row.rsi3 ? std::format("{}", *row.rsi3) : std::string {},
            row.pivotal ? "1" : "0",
            std::format("{}", row.cap),
            std::string {offer_decision_name(row.decision)},
            row.reason,
        });
      }
    }
    write_market_csv(dir, stem, "offer_audit", audit, /*confidential=*/true);
  }
  if (const auto* rejects = raw_offer_rejects(stem); rejects != nullptr) {
    // Rows of the raw offer table that made no offer (ids and reasons
    // only); sealed (or omitted) in confidential mode.
    write_market_csv(dir,
                     stem,
                     "raw_offer_rejects",
                     raw_offer_rejects_rows(*rejects),
                     /*confidential=*/true);
  }
  {
    // Public summary per (day, service, block).  The offered MW is bidder
    // data, sealed like a price in confidential mode: a separate
    // `<market>_offered_mw` table (sealed or omitted) carries it.
    const bool confidential = confidential_mode_active();
    write_market_csv(
        dir,
        stem,
        "public_summary",
        reserve_market_public_summary_rows(book,
                                           market.clearings(),
                                           /*with_offered_mw=*/!confidential),
        /*confidential=*/false);
    if (confidential) {
      write_market_csv(dir,
                       stem,
                       "offered_mw",
                       reserve_market_offered_mw_rows(book, market.clearings()),
                       /*confidential=*/true);
    }
  }
}

}  // namespace

bool ReserveMarketLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();

  // Stage-1 award per offer key: c·r at the stage-1 solution.
  std::map<std::pair<std::size_t, std::size_t>, STBIndexHolder<double>> award1;
  std::map<std::pair<std::size_t, std::size_t>, STBIndexHolder<double>> award2;
  std::map<std::pair<std::size_t, std::size_t>, STBIndexHolder<double>> pay;
  std::map<std::size_t, STBIndexHolder<double>> req_h;
  std::map<std::size_t, STBIndexHolder<double>> bidder_mw;
  std::map<std::size_t, STBIndexHolder<double>> clearing_price;
  std::map<std::size_t, STBIndexHolder<double>> payment_total;
  const bool settled = settlement_.done;

  // Confidential market mode: per-offer prices (payments), non-awarded
  // offers, the offers' reduced costs and the priority duals are written
  // only to the sealed audit; awarded MW and the per-service results stay
  // public.
  const bool confidential = confidential_mode_active();
  std::set<std::pair<std::size_t, std::size_t>> awarded;
  using K = CsvRows::Kind;
  CsvRows sealed_rows({
      {"scenario", K::integer},
      {"stage", K::integer},
      {"block", K::integer},
      {"configuration", K::text},
      {"service", K::text},
      {"model_price", K::real},
      {"stage1_award", K::real},
      {"award", K::real},
      {"payment", K::real},
      {"reduced_cost", K::real},
  });
  for (std::size_t t = 0; t < terms_.size(); ++t) {
    const auto& term = terms_[t];
    if (!term.bidder) {
      continue;
    }
    const auto key = std::pair {term.config, term.service};
    const auto st = std::tuple {term.scenario, term.stage};
    const double a1 = term.coef * out.primal(term.col);
    award1[key][st][term.block] = a1;
    const double a2 = settled ? settlement_.award[t] : 0.0;
    if (settled) {
      award2[key][st][term.block] = a2;
      pay[key][st][term.block] = term.model_price * a2 * term.duration;
    }
    if ((settled ? a2 : a1) > 1e-6) {
      awarded.insert(key);
    }
    if (confidential) {
      sealed_rows.integer(term.scenario.value())
          .integer(term.stage.value())
          .integer(term.block.value())
          .text(book_.configs[term.config].name)
          .text(book_.services[term.service].name)
          .real(term.model_price)
          .real(a1)
          .real(settled ? std::optional {a2} : std::nullopt)
          .real(settled ? std::optional {term.model_price * a2 * term.duration}
                        : std::nullopt)
          .real(out.has_col_costs() ? std::optional {out.cost(term.col)}
                                    : std::nullopt);
    }
  }
  const auto is_public = [&](const auto& key)
  { return !confidential || awarded.contains(key); };
  for (std::size_t v = 0; v < covers_.size(); ++v) {
    const auto& cv = covers_[v];
    const auto st = std::tuple {cv.scenario, cv.stage};
    req_h[cv.service][st][cv.block] = cv.requirement;
    if (!settled) {
      continue;
    }
    bidder_mw[cv.service][st][cv.block] = settlement_.cover[v];
    double price = 0.0;
    double total = 0.0;
    for (const auto t : cv.terms) {
      const double a = settlement_.award[t];
      if (a > 1e-6) {
        price = std::max(price, terms_[t].model_price);
        total += terms_[t].model_price * a * terms_[t].duration;
      }
    }
    clearing_price[cv.service][st][cv.block] = price;
    payment_total[cv.service][st][cv.block] = total;
  }

  for (const auto& [key, h] : award1) {
    if (is_public(key)) {
      out.add_col_sol_values(
          cname, "stage1_award", offer_id(book_, key.first, key.second), h);
    }
  }
  for (const auto& [key, h] : award2) {
    if (is_public(key)) {
      out.add_col_sol_values(
          cname, "award", offer_id(book_, key.first, key.second), h);
    }
  }
  if (!confidential) {
    for (const auto& [key, h] : pay) {
      out.add_col_sol_values(
          cname, "payment", offer_id(book_, key.first, key.second), h);
    }
  }
  for (const auto& [s, h] : req_h) {
    out.add_col_sol_values(cname, "requirement", service_id(book_, s), h);
  }
  for (const auto& [s, h] : bidder_mw) {
    out.add_col_sol_values(cname, "bidder_mw", service_id(book_, s), h);
  }
  for (const auto& [s, h] : clearing_price) {
    out.add_col_sol_values(cname, "clearing_price", service_id(book_, s), h);
  }
  for (const auto& [s, h] : payment_total) {
    out.add_col_sol_values(cname, "payment_total", service_id(book_, s), h);
  }
  CsvRows sealed_duals({
      {"scenario", K::integer},
      {"stage", K::integer},
      {"block", K::integer},
      {"service", K::text},
      {"lp_dual", K::real},
  });
  for (const auto& [s, rows] : priority_rows_) {
    if (!confidential) {
      out.add_row_dual(cname, PriorityName, service_id(book_, s), rows);
      continue;
    }
    if (!out.has_row_duals()) {
      continue;
    }
    for (const auto& [st, brows] : rows) {
      for (const auto& [b, row] : brows) {
        sealed_duals.integer(std::get<0>(st).value())
            .integer(std::get<1>(st).value())
            .integer(b.value())
            .text(book_.services[s].name)
            .real(out.dual(row));
      }
    }
  }

  const auto dir = std::filesystem::path(out.options().output_directory())
      / Element::class_name.full_name();
  if (confidential) {
    std::error_code ec;
    sandbox_create_directories(dir, ec);
    const auto cell = std::format(
        "s{}_p{}", out.scene_uid().value(), out.phase_uid().value());
    const auto& name = reserve_market().name;
    write_market_csv(dir,
                     name,
                     std::format("offer_results_{}", cell),
                     sealed_rows,
                     /*confidential=*/true);
    write_market_csv(dir,
                     name,
                     std::format("priority_dual_{}", cell),
                     sealed_duals,
                     /*confidential=*/true);
  }
  if (first_time(std::format("audit:{}", dir.string()) + reserve_market().name))
  {
    write_audit_files(*this, dir);
  }
  return true;
}

std::expected<void, Error> reserve_market_settle(
    SystemLP& system, const SolverOptions& solver_options)
{
  const auto& mo = system.options().reserve_market_options();
  if (!mo.run_settlement()) {
    return {};
  }
  if (!system.disposable_collections_resident()) {
    system.rebuild_collections_if_needed();
  }
  auto& markets = system.elements<ReserveMarketLP>();
  if (markets.empty()) {
    return {};
  }
  bool any = false;
  for (const auto& m : markets) {
    any = any || !m.covers().empty();
  }
  if (!any) {
    return {};
  }

  const auto& li = system.linear_interface();
  const auto sol = li.get_col_sol();
  auto clone = li.clone();
  const auto ncols = static_cast<std::size_t>(clone.get_numcols());

  // Free set: the market's reserve columns and its award indicators.
  std::vector<char> is_free(ncols, 0);
  for (const auto& m : markets) {
    for (const auto& t : m.terms()) {
      is_free[static_cast<std::size_t>(t.col.value_of())] = 1;
    }
    for (const auto& c : m.award_on_cols()) {
      is_free[static_cast<std::size_t>(c.value_of())] = 1;
    }
  }
  // BESS: the per-side split parts (r = r_dis + r_chg) move with r.  The
  // stage-1 state of charge stays fixed, so the reserve-energy rows
  // (e − h/η_d·Σr_up ≥ e_min, e + h·η_c·Σr_dn ≤ e_max) bound a battery's
  // award by the energy it holds.
  for (const auto& conv : system.elements<ConverterLP>()) {
    for (const auto c : conv.reserve_split_columns()) {
      is_free[static_cast<std::size_t>(c.value_of())] = 1;
    }
  }
  {
    std::vector<ColIndex> idx;
    std::vector<char> lu;
    std::vector<double> val;
    idx.reserve(ncols);
    for (std::size_t c = 0; c < ncols; ++c) {
      if (is_free[c] == 0) {
        idx.emplace_back(static_cast<Index>(c));
        lu.push_back('B');
        val.push_back(sol[c]);
      }
    }
    clone.set_col_bounds(idx, lu, val);
  }
  std::ignore = clone.relax_integers();
  for (const auto& m : markets) {
    for (const auto& c : m.award_on_cols()) {
      clone.set_binary(c);
    }
  }
  clone.set_obj_coeffs_raw(std::vector<double>(ncols, 0.0));

  // (a) maximise the bidder reserve W_h ≤ Req_h of every cover.
  struct CoverCol
  {
    std::size_t market;
    std::size_t cover;
    ColIndex col;
  };
  std::vector<CoverCol> cover_cols;
  for (std::size_t mi = 0; mi < markets.size(); ++mi) {
    const auto& m = markets[mi];
    for (std::size_t v = 0; v < m.covers().size(); ++v) {
      const auto& cv = m.covers()[v];
      const auto ctx = make_block_context(
          cv.scenario, cv.stage, cv.block, static_cast<int>(cv.service));
      const auto ycol = clone.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = std::max(0.0, cv.requirement),
          .cost = -1.0,
          .class_name = ReserveMarket::class_name.full_name(),
          .variable_name = ReserveMarketLP::SettleCoverName,
          .variable_uid = m.uid(),
          .context = ctx,
      });
      SparseRow row {
          .class_name = ReserveMarket::class_name.full_name(),
          .constraint_name = ReserveMarketLP::SettleCoverRowName,
          .variable_uid = m.uid(),
          .context = ctx,
      };
      for (const auto t : cv.terms) {
        row[m.terms()[t].col] += m.terms()[t].coef;
      }
      row[ycol] = -1.0;
      std::ignore = clone.add_row(std::move(row).greater_equal(0.0));
      cover_cols.push_back({.market = mi, .cover = v, .col = ycol});
    }
  }
  const auto solve = [&](std::string_view what) -> std::expected<void, Error>
  {
    auto r = clone.resolve(solver_options);
    if (!r) {
      return std::unexpected(std::move(r.error()));
    }
    if (*r != 0) {
      return std::unexpected(Error {
          .code = ErrorCode::SolverError,
          .message = std::format(
              "reserve market settlement ({}): not optimal (status {})",
              what,
              *r),
      });
    }
    return {};
  };
  if (auto r = solve("bidder cover"); !r) {
    return r;
  }
  {
    const auto s2 = clone.get_col_sol();
    for (const auto& cc : cover_cols) {
      const double w = s2[static_cast<std::size_t>(cc.col.value_of())];
      clone.set_col_low(cc.col, std::max(0.0, w - (1e-7 * std::max(1.0, w))));
      clone.set_obj_coeff(cc.col, 0.0);
    }
  }

  // (b) pay-as-bid: minimise Σ b·c·r (bidders) + ν·c·r (non-bidders).
  {
    std::map<Index, double> obj;
    for (const auto& m : markets) {
      for (const auto& t : m.terms()) {
        obj[t.col.value_of()] += t.settle_cost;
      }
    }
    for (const auto& [col, cost] : obj) {
      clone.set_obj_coeff(ColIndex {col}, cost);
    }
  }
  if (auto r = solve("pay-as-bid"); !r) {
    return r;
  }

  const auto s2 = clone.get_col_sol();
  for (std::size_t mi = 0; mi < markets.size(); ++mi) {
    auto& m = markets[mi];
    ReserveMarketLP::Settlement st {
        .done = true,
        .award = {},
        .cover = {},
    };
    st.award.resize(m.terms().size(), 0.0);
    for (std::size_t t = 0; t < m.terms().size(); ++t) {
      const auto& term = m.terms()[t];
      st.award[t] =
          term.coef * s2[static_cast<std::size_t>(term.col.value_of())];
    }
    st.cover.resize(m.covers().size(), 0.0);
    for (const auto& cc : cover_cols) {
      if (cc.market == mi) {
        st.cover[cc.cover] = s2[static_cast<std::size_t>(cc.col.value_of())];
      }
    }
    m.set_settlement(std::move(st));
  }
  spdlog::info("Reserve market settlement: {} market(s) settled pay-as-bid",
               markets.size());
  return {};
}

}  // namespace gtopt
