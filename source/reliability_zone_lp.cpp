/**
 * @file      reliability_zone_lp.cpp
 * @brief     ReliabilityZone index columns and incentive schemes
 * @date      2026-12-14
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See `reliability_zone_lp.hpp` and an internal design note §6.5.
 */

#include <algorithm>
#include <array>
#include <format>
#include <initializer_list>
#include <string>
#include <tuple>
#include <utility>

#include <gtopt/cost_helper.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reliability_zone_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

namespace
{

constexpr std::string_view RelSegName {"incentive_seg"};
constexpr std::string_view RelDeadZoneName {"incentive_dead_zone"};
constexpr std::string_view RelPenaltyCapName {"incentive_penalty_cap"};
constexpr std::string_view RelSumName {"incentive_sum"};

/// Yearly cost [$/yr] → objective coefficient of the stage.
[[nodiscard]] double yearly_cost(const ScenarioLP& scenario,
                                 const StageLP& stage,
                                 double annual)
{
  return CostHelper::scenario_stage_ecost(
      scenario, stage, annual / hours_per_year);
}

}  // namespace

ReliabilityZoneLP::Scheme::Scheme(const InputContext& ic,
                                  const Id& id,
                                  OptTRealFieldSched pbenchmark,
                                  OptTRealFieldSched pincentive_rate,
                                  OptTRealFieldSched preward_rate,
                                  OptTRealFieldSched ppenalty_rate,
                                  OptTRealFieldSched preward_cap_point,
                                  OptTRealFieldSched preward_point,
                                  OptTRealFieldSched ppenalty_point,
                                  OptTRealFieldSched ppenalty_cap_point)
    : benchmark(ic, Element::class_name, id, std::move(pbenchmark))
    , incentive_rate(ic, Element::class_name, id, std::move(pincentive_rate))
    , reward_rate(ic, Element::class_name, id, std::move(preward_rate))
    , penalty_rate(ic, Element::class_name, id, std::move(ppenalty_rate))
    , reward_cap_point(
          ic, Element::class_name, id, std::move(preward_cap_point))
    , reward_point(ic, Element::class_name, id, std::move(preward_point))
    , penalty_point(ic, Element::class_name, id, std::move(ppenalty_point))
    , penalty_cap_point(
          ic, Element::class_name, id, std::move(ppenalty_cap_point))
{
}

ReliabilityZoneLP::ReliabilityZoneLP(const ReliabilityZone& zone,
                                     const InputContext& ic)
    : Base(zone, ic, Element::class_name)
    , eens_cost_(ic, Element::class_name, id(), std::move(object().eens_cost))
    , saidi_(ic,
             id(),
             std::move(object().saidi_benchmark),
             std::move(object().saidi_incentive_rate),
             std::move(object().saidi_reward_rate),
             std::move(object().saidi_penalty_rate),
             std::move(object().saidi_reward_cap_point),
             std::move(object().saidi_reward_point),
             std::move(object().saidi_penalty_point),
             std::move(object().saidi_penalty_cap_point))
    , saifi_(ic,
             id(),
             std::move(object().saifi_benchmark),
             std::move(object().saifi_incentive_rate),
             std::move(object().saifi_reward_rate),
             std::move(object().saifi_penalty_rate),
             std::move(object().saifi_reward_cap_point),
             std::move(object().saifi_reward_point),
             std::move(object().saifi_penalty_point),
             std::move(object().saifi_penalty_cap_point))
{
}

bool ReliabilityZoneLP::add_to_lp(const SystemContext& sc,
                                  const ScenarioLP& scenario,
                                  const StageLP& stage,
                                  LinearProblem& lp)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  static constexpr auto ampl_name = Element::class_name.snake_case();

  if (sc.options().reliability_mode() == ReliabilityMode::none
      || !is_active(stage))
  {
    return true;
  }

  const auto suid = stage.uid();
  const auto st_key = std::tuple {scenario.uid(), suid};
  const auto ctx = make_stage_context(scenario.uid(), suid);

  // Upper bounds of the indices (big-M of the penalty-cap segments):
  // a customer is interrupted at most `t_r + t_sw` hours per failure.
  double saidi_ub = 0.0;
  double saifi_ub = 0.0;
  for (const auto& line : sc.elements<LineLP>()) {
    if (const auto lam = line.param_failure_rate_yr(suid)) {
      saidi_ub += *lam
          * (line.param_repair_time(suid) + line.param_switching_time(suid));
      saifi_ub += *lam;
    }
  }

  const auto add_index = [&](std::string_view name, double cost)
  {
    return lp.add_col({
        .lowb = 0.0,
        .cost = cost,
        .class_name = cname,
        .variable_name = name,
        .variable_uid = uid(),
        .context = ctx,
    });
  };

  const auto eens_cost = eens_cost_.at(suid).value_or(0.0);
  if (eens_cost < 0.0) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "eens_cost",
                .detail = std::format("eens_cost {} $/MWh is negative "
                                      "(the reliability rows need costs "
                                      "non-decreasing in the indices)",
                                      eens_cost),
            });
  }
  // Linear incentive Inc = rate·(index − benchmark): the slope on the
  // index column, −rate·benchmark as an objective constant (a reward
  // when negative).
  const auto linear_cost = [&](const Scheme& scheme)
  {
    const auto rate = scheme.incentive_rate.at(suid);
    if (!rate) {
      return 0.0;
    }
    const auto coef = yearly_cost(scenario, stage, *rate);
    lp.add_obj_constant(-coef * scheme.benchmark.at(suid).value_or(0.0));
    return coef;
  };
  const auto eens =
      add_index(EensName, yearly_cost(scenario, stage, eens_cost));
  const auto saidi = add_index(SaidiName, linear_cost(saidi_));
  const auto saifi = add_index(SaifiName, linear_cost(saifi_));
  eens_cols_[st_key] = eens;
  saidi_cols_[st_key] = saidi;
  saifi_cols_[st_key] = saifi;

  add_scheme(sc,
             scenario,
             stage,
             lp,
             saidi_,
             SaidiName,
             IncentiveSaidiName,
             saidi,
             saidi_ub,
             incentive_saidi_cols_);
  add_scheme(sc,
             scenario,
             stage,
             lp,
             saifi_,
             SaifiName,
             IncentiveSaifiName,
             saifi,
             saifi_ub,
             incentive_saifi_cols_);

  sc.add_ampl_variable(ampl_name, uid(), EensName, scenario, stage, eens);
  sc.add_ampl_variable(ampl_name, uid(), SaidiName, scenario, stage, saidi);
  sc.add_ampl_variable(ampl_name, uid(), SaifiName, scenario, stage, saifi);
  return true;
}

void ReliabilityZoneLP::add_scheme(const SystemContext& sc,
                                   const ScenarioLP& scenario,
                                   const StageLP& stage,
                                   LinearProblem& lp,
                                   const Scheme& scheme,
                                   std::string_view index_name,
                                   std::string_view incentive_name,
                                   ColIndex index_col,
                                   double index_ub,
                                   STIndexHolder<ColIndex>& incentive_cols)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto suid = stage.uid();

  const auto rate = scheme.incentive_rate.at(suid);
  const auto irr = scheme.reward_rate.at(suid);
  const auto ipr = scheme.penalty_rate.at(suid);
  const auto rcp = scheme.reward_cap_point.at(suid);
  const auto rp = scheme.reward_point.at(suid);
  const auto pp = scheme.penalty_point.at(suid);
  const auto pcp = scheme.penalty_cap_point.at(suid);

  const auto fail = [&](std::string detail)
  {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = index_name,
                .detail = std::move(detail),
            });
  };

  const bool any_zone = irr || ipr || rcp || rp || pp || pcp;
  const bool all_zone = irr && ipr && rcp && rp && pp && pcp;
  if (rate) {
    if (any_zone) {
      fail(std::format(
          "{0}_incentive_rate (linear scheme) and the five-zone fields "
          "({0}_reward_rate, ...) are both set; use one scheme",
          index_name));
      return;
    }
    if (*rate < 0.0) {
      fail(std::format("{}_incentive_rate {} is negative", index_name, *rate));
    }
    return;  // priced on the index column by `add_to_lp`
  }
  if (!any_zone) {
    return;  // index reported, not priced
  }
  if (!all_zone) {
    fail(
        std::format("the five-zone scheme needs all of {0}_reward_rate, "
                    "{0}_penalty_rate, {0}_reward_cap_point, "
                    "{0}_reward_point, {0}_penalty_point and "
                    "{0}_penalty_cap_point",
                    index_name));
    return;
  }
  if (*irr < 0.0 || *ipr < 0.0) {
    fail(std::format("{} reward / penalty rates must be >= 0", index_name));
    return;
  }
  if (*rcp < 0.0 || *rp < *rcp || *pp < *rp || *pcp < *pp) {
    fail(
        std::format("{} points must satisfy 0 <= reward_cap_point ({}) <= "
                    "reward_point ({}) <= penalty_point ({}) <= "
                    "penalty_cap_point ({})",
                    index_name,
                    *rcp,
                    *rp,
                    *pp,
                    *pcp));
    return;
  }

  const auto ctx = make_stage_context(scenario.uid(), suid);
  // SAIDI and SAIFI rows share names: the context index tells them apart.
  const int base = index_name == SaidiName ? 0 : 10;
  const auto blk_ctx = [&](int k)
  {
    return make_block_context(
        scenario.uid(), suid, make_uid<Block>(0), base + k);
  };
  const bool integer = !sc.simulation().phase_is_continuous(stage);
  const double big_m = std::max({index_ub, *pcp, 1.0});

  // σ₁ … σ₅ (zones: reward cap, reward slope, dead, penalty slope,
  // penalty cap), x = Σ σ_k.
  const std::array<double, 5> sigma_ub {
      *rcp,
      *rp - *rcp,
      *pp - *rp,
      *pcp - *pp,
      big_m,
  };
  std::array<ColIndex, 5> sigma {};
  SparseRow sum {
      .class_name = cname,
      .constraint_name = RelSumName,
      .variable_uid = uid(),
      .context = blk_ctx(0),
  };
  sum[index_col] = 1.0;
  for (std::size_t k = 0; k < sigma.size(); ++k) {
    sigma[k] = lp.add_col({
        .lowb = 0.0,
        .uppb = sigma_ub[k],
        .class_name = cname,
        .variable_name = RelSegName,
        .variable_uid = uid(),
        .context = blk_ctx(static_cast<int>(k)),
    });
    sum[sigma[k]] = -1.0;
  }
  std::ignore = lp.add_row(std::move(sum).equal(0.0));

  const auto add_binary = [&](std::string_view name)
  {
    return lp.add_col({
        .lowb = 0.0,
        .uppb = 1.0,
        .is_integer = integer,
        .class_name = cname,
        .variable_name = name,
        .variable_uid = uid(),
        .context = blk_ctx(0),
    });
  };
  const auto w_dz = add_binary(RelDeadZoneName);
  const auto w_pc = add_binary(RelPenaltyCapName);

  const auto add_le =
      [&](std::string_view name,
          int k,
          std::initializer_list<std::pair<ColIndex, double>> terms,
          double rhs)
  {
    SparseRow row {
        .class_name = cname,
        .constraint_name = name,
        .variable_uid = uid(),
        .context = blk_ctx(k),
    };
    for (const auto& [col, coef] : terms) {
      row[col] += coef;
    }
    std::ignore = lp.add_row(std::move(row).less_equal(rhs));
  };
  // σ₃ ≤ ω_DZ (PP − RP),  σ₅ ≤ ω_PC M
  add_le(RelDeadZoneName, 0, {{sigma[2], 1.0}, {w_dz, -sigma_ub[2]}}, 0.0);
  add_le(RelPenaltyCapName, 0, {{sigma[4], 1.0}, {w_pc, -big_m}}, 0.0);
  // ω_DZ ≤ σ₂ / (RP − RCP): the dead zone opens once σ₂ is full.
  if (sigma_ub[1] > 0.0) {
    add_le(
        RelDeadZoneName, 1, {{w_dz, 1.0}, {sigma[1], -1.0 / sigma_ub[1]}}, 0.0);
  }
  // ω_PC ≤ σ₄ / (PCP − PP): the cap opens once σ₄ is full.
  if (sigma_ub[3] > 0.0) {
    add_le(RelPenaltyCapName,
           1,
           {{w_pc, 1.0}, {sigma[3], -1.0 / sigma_ub[3]}},
           0.0);
  }
  // ω_PC ≤ ω_DZ
  add_le(RelPenaltyCapName, 2, {{w_pc, 1.0}, {w_dz, -1.0}}, 0.0);

  // Inc ≥ −RCap + IRR σ₂ + IPR σ₄,  RCap = IRR (RP − RCP).
  const double rcap = *irr * sigma_ub[1];
  const auto inc = lp.add_col({
      .lowb = -rcap,
      .cost = yearly_cost(scenario, stage, 1.0),
      .class_name = cname,
      .variable_name = incentive_name,
      .variable_uid = uid(),
      .context = ctx,
  });
  SparseRow inc_row {
      .class_name = cname,
      .constraint_name = incentive_name,
      .variable_uid = uid(),
      .context = ctx,
  };
  inc_row[inc] = 1.0;
  inc_row[sigma[1]] = -*irr;
  inc_row[sigma[3]] = -*ipr;
  std::ignore = lp.add_row(std::move(inc_row).greater_equal(-rcap));
  incentive_cols[std::tuple {scenario.uid(), suid}] = inc;
}

std::optional<ReliabilityZoneLP::IndexCols> ReliabilityZoneLP::index_cols(
    const ScenarioLP& scenario, const StageLP& stage) const
{
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  const auto e = eens_cols_.find(st_key);
  if (e == eens_cols_.end()) {
    return std::nullopt;
  }
  return IndexCols {
      .eens = e->second,
      .saidi = saidi_cols_.at(st_key),
      .saifi = saifi_cols_.at(st_key),
  };
}

std::optional<ColIndex> ReliabilityZoneLP::incentive_col(
    const ScenarioLP& scenario, const StageLP& stage, bool saidi) const
{
  const auto& cols = saidi ? incentive_saidi_cols_ : incentive_saifi_cols_;
  if (const auto it = cols.find(std::tuple {scenario.uid(), stage.uid()});
      it != cols.end())
  {
    return it->second;
  }
  return std::nullopt;
}

void ReliabilityZoneLP::set_index_rows(const ScenarioLP& scenario,
                                       const StageLP& stage,
                                       RowIndex eens,
                                       RowIndex saidi,
                                       RowIndex saifi)
{
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  eens_rows_[st_key] = eens;
  saidi_rows_[st_key] = saidi;
  saifi_rows_[st_key] = saifi;
}

void ReliabilityZoneLP::set_line_cols(const Id& line_id,
                                      const ScenarioLP& scenario,
                                      const StageLP& stage,
                                      ColIndex ens,
                                      ColIndex cid,
                                      ColIndex ci)
{
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  auto [it, inserted] = line_cols_.try_emplace(
      line_id.first, LineCols {.id = line_id, .ens = {}, .cid = {}, .ci = {}});
  it->second.ens[st_key] = ens;
  it->second.cid[st_key] = cid;
  it->second.ci[st_key] = ci;
}

bool ReliabilityZoneLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  static constexpr std::string_view line_cname =
      LineLP::Element::class_name.full_name();
  const auto pid = id();

  if (eens_cols_.empty()) {
    return true;
  }
  out.add_col_sol(cname, EensName, pid, eens_cols_);
  out.add_col_sol(cname, SaidiName, pid, saidi_cols_);
  out.add_col_sol(cname, SaifiName, pid, saifi_cols_);
  out.add_col_cost(cname, EensName, pid, eens_cols_);
  out.add_col_cost(cname, SaidiName, pid, saidi_cols_);
  out.add_col_cost(cname, SaifiName, pid, saifi_cols_);
  out.add_row_dual(cname, EensName, pid, eens_rows_);
  out.add_row_dual(cname, SaidiName, pid, saidi_rows_);
  out.add_row_dual(cname, SaifiName, pid, saifi_rows_);
  if (!incentive_saidi_cols_.empty()) {
    out.add_col_sol(cname, IncentiveSaidiName, pid, incentive_saidi_cols_);
  }
  if (!incentive_saifi_cols_.empty()) {
    out.add_col_sol(cname, IncentiveSaifiName, pid, incentive_saifi_cols_);
  }
  for (const auto& [luid, lc] : line_cols_) {
    out.add_col_sol(line_cname, LineEnsName, lc.id, lc.ens);
    out.add_col_sol(line_cname, LineCidName, lc.id, lc.cid);
    out.add_col_sol(line_cname, LineCiName, lc.id, lc.ci);
  }
  return true;
}

}  // namespace gtopt
