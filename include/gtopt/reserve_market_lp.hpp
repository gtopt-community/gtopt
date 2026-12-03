/**
 * @file      reserve_market_lp.hpp
 * @brief     LP formulation of the day-ahead reserve market
 * @date      Tue Dec  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `ReserveMarketLP` lays the offer book of a @ref ReserveMarket on the
 * provision columns `r` of the existing ReserveProvisionLP (it runs after
 * ReserveZoneLP, ReserveProvisionLP and CommitmentLP).  Per service s
 * (zone z, direction), hour h and offer block B(h):
 *
 *  - stage-1 reserve cost on r (never on generation):
 *      hard_priority: bidder ε·b/T_max (`bid_cost: "scaled"`) or b,
 *                     non-bidder ε;
 *      cap_penalty:   bidder b, non-bidder θ_tech (soft priority);
 *  - offer bound  c·r ≤ Ō_h  for a bidder, c the coefficient of r in the
 *    zone requirement row;
 *  - hard_priority only: the priority cut
 *      Σ_bidders c·r ≥ min(A_h, Req_h),  A_h = Σ a_i·u_i (+ constants),
 *    linearised with one binary z_h as
 *      Σ c·r ≥ A_h − Ā_h·z_h,   Σ c·r ≥ Req_h·z_h,
 *    or a plain row when min(A, Req) is constant;
 *  - `min_mw` as a semi-continuous award (binary y per column and hour).
 *
 * The stage-2 pay-as-bid settlement (`reserve_market_settle`) runs after
 * the stage-1 solve on a clone of the LP with energy and commitment fixed.
 */

#pragma once

#include <cmath>
#include <cstddef>
#include <expected>
#include <map>
#include <optional>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/error.hpp>
#include <gtopt/object_lp.hpp>
#include <gtopt/reserve_market.hpp>
#include <gtopt/reserve_market_book.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

class SystemLP;
class ReserveProvisionLP;

class ReserveMarketLP : public ObjectLP<ReserveMarket>
{
public:
  static constexpr std::string_view PriorityName {"priority"};
  static constexpr std::string_view PriorityAName {"priority_a"};
  static constexpr std::string_view PriorityReqName {"priority_req"};
  static constexpr std::string_view PriorityZName {"priority_z"};
  static constexpr std::string_view MinAwardName {"min_award"};
  static constexpr std::string_view MinAwardOnName {"min_award_on"};
  static constexpr std::string_view MinAwardCapName {"min_award_cap"};
  static constexpr std::string_view SettleCoverName {"settle_cover"};
  static constexpr std::string_view SettleCoverRowName {"settle_cover_row"};

  using Base = ObjectLP<ReserveMarket>;

  explicit ReserveMarketLP(const ReserveMarket& market, const InputContext& ic);

  [[nodiscard]] constexpr auto&& reserve_market(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]] bool add_to_lp(const SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);
  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// The validated book and its cap filter (after the first add_to_lp).
  [[nodiscard]] const ReserveMarketBook& book() const noexcept { return book_; }
  /// Cap filter of the first auction day (the only one of a one-day
  /// horizon).
  [[nodiscard]] const ReserveMarketClearing& clearing() const noexcept
  {
    static const ReserveMarketClearing empty {};
    return clearings_.empty() ? empty : clearings_.begin()->second;
  }
  /// Cap filter per auction day (day = floor(clock hour / 24)): RSI3 and
  /// the caps are computed per (day, service, block) [Bases SSCC v7].
  [[nodiscard]] const std::map<int, ReserveMarketClearing>& clearings()
      const noexcept
  {
    return clearings_;
  }
  /// Auction day of clock hour @p hour.
  [[nodiscard]] static int market_day(double hour) noexcept
  {
    return reserve_market_day(hour);
  }

  /// One award term: the contribution c·r of one provision column to
  /// one service in one block.
  struct Term
  {
    std::size_t service {0};
    std::size_t config {0};  ///< npos for a provider outside the book
    ColIndex col {};
    double coef {0.0};  ///< c (pf·zone factor) of r in the zone row
    bool bidder {false};
    double model_price {0.0};  ///< b·γ (bidder) [$/MW·h]
    std::size_t offer {0};  ///< index into book().offers (bidder)
    ScenarioUid scenario {};
    StageUid stage {};
    BlockUid block {};
    double duration {0.0};  ///< block duration [h]
    double settle_cost {0.0};  ///< stage-2 objective coefficient (scaled)
  };

  /// Requirement of one service in one block (bidder rows).
  struct Cover
  {
    std::size_t service {0};
    ScenarioUid scenario {};
    StageUid stage {};
    BlockUid block {};
    double requirement {0.0};
    std::vector<std::size_t> terms {};  ///< bidder terms (indices)
  };

  [[nodiscard]] const std::vector<Term>& terms() const noexcept
  {
    return terms_;
  }
  [[nodiscard]] const std::vector<Cover>& covers() const noexcept
  {
    return covers_;
  }
  /// Columns created by the market (z, y binaries).
  [[nodiscard]] const std::vector<ColIndex>& binary_cols() const noexcept
  {
    return binary_cols_;
  }
  /// Columns of the semi-continuous indicator y (kept free in stage 2).
  [[nodiscard]] const std::vector<ColIndex>& award_on_cols() const noexcept
  {
    return award_on_cols_;
  }

  /// Stage-2 results (filled by `reserve_market_settle`).
  struct Settlement
  {
    bool done {false};
    std::vector<double> award {};  ///< per term: c·r [MW]
    std::vector<double> cover {};  ///< per cover: bidder MW W_h
  };
  [[nodiscard]] const Settlement& settlement() const noexcept
  {
    return settlement_;
  }
  void set_settlement(Settlement s) { settlement_ = std::move(s); }

private:
  void ensure_cleared(const SystemContext& sc);

  ReserveMarketBook book_;
  std::map<int, ReserveMarketClearing> clearings_ {};
  /// Largest model cap over every day (T_max of the scaled bidder cost).
  double tmax_ {0.0};
  /// Kept offers by (day, service, offer block).
  std::map<std::tuple<int, std::size_t, std::size_t>, std::vector<std::size_t>>
      kept_ {};
  bool cleared_ {false};
  /// (config, service) → provision resolved (index into the
  /// ReserveProvisionLP collection), nullopt = none.
  std::map<std::pair<std::size_t, std::size_t>, std::optional<std::size_t>>
      provision_of_ {};

  std::vector<Term> terms_ {};
  std::vector<Cover> covers_ {};
  std::vector<ColIndex> binary_cols_ {};
  std::vector<ColIndex> award_on_cols_ {};
  /// Priority rows per service (for the duals).
  std::map<std::size_t, STBIndexHolder<RowIndex>> priority_rows_ {};
  std::map<std::size_t, STBIndexHolder<ColIndex>> priority_z_cols_ {};
  Settlement settlement_;
};

static_assert(ReserveMarketLP::Element::class_name
                  == LPClassName {"ReserveMarket"},
              "ReserveMarket::class_name must remain \"ReserveMarket\"");

/// Stage-2 pay-as-bid settlement of every ReserveMarket of @p system
/// (no-op unless `reserve_market_options.settlement` is true and the
/// system holds a market): on a clone of the solved LP, every column
/// except the market's reserve columns is fixed at its stage-1 value;
/// (a) the bidder reserve W_h = min(deliverable, Req_h) is maximised,
/// (b) holding W_h, Σ b·c·r (bidders) + ν·c·r (non-bidders) is
/// minimised.  Awards are stored on the ReserveMarketLP elements.
[[nodiscard]] std::expected<void, Error> reserve_market_settle(
    SystemLP& system, const SolverOptions& solver_options);

}  // namespace gtopt
