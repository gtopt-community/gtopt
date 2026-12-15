/**
 * @file      datacenter_lp.cpp
 * @brief     DataCenterLP — facility envelope, token market, firm share,
 *            curtailment budget and spatial shifts of a data center
 * @date      Wed Dec  9 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See datacenter_lp.hpp for the LP shape.
 */

#include <algorithm>
#include <utility>

#include <gtopt/cell_partition.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/datacenter_lp.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

DataCenterLP::DataCenterLP(const DataCenter& pdatacenter,
                           const InputContext& ic)
    : CapacityBase(pdatacenter, ic, Element::class_name)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  auto& dc = object();
  m_cohort_names_.reserve(dc.cohort_array.size());
  m_cohort_eta_.reserve(dc.cohort_array.size());
  for (const auto& cohort : dc.cohort_array) {
    m_cohort_names_.push_back(dc.cohort_demand_name(cohort));
    m_cohort_eta_.push_back(cohort.tokens_per_mwh.value_or(0.0));
  }
  const auto ntr = std::min(dc.token_tranches.size(), max_tranches);
  m_tranche_price_.reserve(ntr);
  m_tranche_quantity_.reserve(ntr);
  for (std::size_t j = 0; j < ntr; ++j) {
    auto& tr = dc.token_tranches[j];
    m_tranche_price_.emplace_back(ic, cname, id(), std::move(tr.price));
    m_tranche_quantity_.emplace_back(ic, cname, id(), std::move(tr.quantity));
  }
  const auto nsh = std::min(dc.shift_array.size(), max_shifts);
  m_shift_targets_.reserve(nsh);
  m_shift_cost_.reserve(nsh);
  m_shift_quantity_.reserve(nsh);
  for (std::size_t i = 0; i < nsh; ++i) {
    auto& sh = dc.shift_array[i];
    m_shift_targets_.push_back(sh.datacenter);
    m_shift_cost_.emplace_back(ic, cname, id(), std::move(sh.cost));
    m_shift_quantity_.emplace_back(ic, cname, id(), std::move(sh.quantity));
  }
  m_token_cols_.resize(ntr);
  m_shift_cols_.resize(nsh);
  m_firm_rows_.resize(m_cohort_names_.size());
  m_firm_slack_cols_.resize(m_cohort_names_.size());
}

std::optional<RowIndex> DataCenterLP::token_balance_row_at(
    const ScenarioLP& scenario, const StageLP& stage) const
{
  return get_optvalue(m_token_rows_, std::tuple {scenario.uid(), stage.uid()});
}

std::optional<ColIndex> DataCenterLP::token_col_at(const ScenarioLP& scenario,
                                                   const StageLP& stage,
                                                   std::size_t j) const
{
  if (j >= m_token_cols_.size()) {
    return std::nullopt;
  }
  return get_optvalue(m_token_cols_[j],
                      std::tuple {scenario.uid(), stage.uid()});
}

std::optional<ColIndex> DataCenterLP::shift_col_at(const ScenarioLP& scenario,
                                                   const StageLP& stage,
                                                   std::size_t i) const
{
  if (i >= m_shift_cols_.size()) {
    return std::nullopt;
  }
  return get_optvalue(m_shift_cols_[i],
                      std::tuple {scenario.uid(), stage.uid()});
}

bool DataCenterLP::shift_targets(std::size_t i,
                                 const DataCenterLP& target) const
{
  if (i >= m_shift_targets_.size()) {
    return false;
  }
  const auto& sid = m_shift_targets_[i];
  if (const auto* u = std::get_if<Uid>(&sid)) {
    return *u == target.uid();
  }
  return std::get<Name>(sid) == target.datacenter().name;
}

namespace
{

/// A site builds its token-balance row in a stage when it is active
/// there, its bus too, and the stage has blocks.
[[nodiscard]] bool datacenter_builds_rows(const SystemContext& sc,
                                          const DataCenterLP& dc,
                                          const StageLP& stage)
{
  return dc.is_active(stage) && !stage.blocks().empty()
      && sc.element(dc.bus_sid()).is_active(stage);
}

/// One cohort's LP handles in a (scenario, stage).
struct CohortTerms
{
  const BIndexHolder<ColIndex>* loads {nullptr};
  std::optional<ColIndex> cap_col {};
  double cap {0.0};  ///< installed capacity when there is no column
  double eta {0.0};
};

}  // namespace

bool DataCenterLP::add_to_lp(SystemContext& sc,
                             const ScenarioLP& scenario,
                             const StageLP& stage,
                             LinearProblem& lp)
{
  static constexpr auto ampl_name = Element::class_name.snake_case();
  static constexpr std::string_view cname = Element::class_name.full_name();

  if (!CapacityBase::add_to_lp(sc, ampl_name, scenario, stage, lp)) {
    return false;
  }
  if (!datacenter_builds_rows(sc, *this, stage)) {
    return true;
  }

  const auto& blocks = stage.blocks();
  const auto scen_uid = scenario.uid();
  const auto stage_uid = stage.uid();
  const auto st_key = std::tuple {scen_uid, stage_uid};
  const auto stage_ctx = make_stage_context(scen_uid, stage_uid);
  const double stage_hours = stage.duration();
  const auto& dc = datacenter();

  // ── Priority against public demand ───────────────────────────────
  // Under `below_public` the whole marginal value of a served MWh —
  // token value plus the avoided firm-share and budget penalties — must
  // stay below α·c_fail, or the LP would still curtail public demand
  // first.  The bound is split evenly among the terms in use: the token
  // price is clipped to (α·c_fail / n) / max_k η_k and each penalty
  // costs α·c_fail / n per MWh.
  const bool below_public =
      sc.options().datacenter_priority() == DataCenterPriority::below_public;
  const double firm = std::clamp(dc.firm_share.value_or(0.0), 0.0, 1.0);
  const int n_terms = 1 + static_cast<int>(firm > 0.0)
      + static_cast<int>(dc.curtail_budget.has_value());
  const double public_value = datacenter_priority_factor
      * sc.options().demand_fail_cost() / static_cast<double>(n_terms);

  // ── Cohort loads (served-load columns of the cohort Demands) ─────
  std::vector<CohortTerms> cohorts;
  cohorts.reserve(m_cohort_names_.size());
  double eta_max = 0.0;
  for (std::size_t k = 0; k < m_cohort_names_.size(); ++k) {
    const auto& dem =
        sc.element(ObjectSingleId<DemandLP> {SingleId {m_cohort_names_[k]}});
    CohortTerms terms {.eta = m_cohort_eta_[k]};
    terms.loads = &dem.lookup_load_cols(scenario, stage);
    const auto [opt_cap, cap_col] = dem.capacity_and_col(stage, lp);
    terms.cap_col = cap_col;
    terms.cap = opt_cap.value_or(LinearProblem::DblMax);
    eta_max = std::max(eta_max, terms.eta);
    cohorts.push_back(terms);
  }

  // ── Facility envelope: Σ_k p_k,b ≤ F ─────────────────────────────
  {
    const auto [fac_cap, fac_col] = capacity_and_col(stage, lp);
    const bool bounded =
        fac_col.has_value() || (fac_cap && *fac_cap < LinearProblem::DblMax);
    if (bounded) {
      BIndexHolder<RowIndex> rows;
      map_reserve(rows, blocks.size());
      for (const auto& block : blocks) {
        const auto buid = block.uid();
        auto row =
            SparseRow {
                .class_name = cname,
                .constraint_name = FacilityName,
                .variable_uid = uid(),
                .context = make_block_context(scen_uid, stage_uid, buid),
            }
                .less_equal(fac_col ? 0.0 : fac_cap.value_or(0.0));
        bool any = false;
        for (const auto& c : cohorts) {
          if (const auto it = c.loads->find(buid); it != c.loads->end()) {
            row[it->second] = 1.0;
            any = true;
          }
        }
        if (!any) {
          continue;
        }
        if (fac_col) {
          row[*fac_col] = -1.0;
        }
        rows[buid] = lp.add_row(std::move(row));
      }
      if (!rows.empty()) {
        m_facility_rows_[st_key] = std::move(rows);
      }
    }
  }

  // ── Firm share: p_k,b ≥ φ·X_k (soft under below_public) ──────────
  if (firm > 0.0) {
    for (std::size_t k = 0; k < cohorts.size(); ++k) {
      const auto& c = cohorts[k];
      BIndexHolder<RowIndex> rows;
      BIndexHolder<ColIndex> slacks;
      for (const auto& block : blocks) {
        const auto buid = block.uid();
        const auto it = c.loads->find(buid);
        if (it == c.loads->end()) {
          continue;
        }
        const auto ctx = make_block_context(scen_uid, stage_uid, buid);
        double rhs = 0.0;
        if (!c.cap_col) {
          if (!(c.cap < LinearProblem::DblMax)) {
            continue;  // unbounded cohort: no meaningful floor
          }
          rhs = firm * c.cap;
        }
        auto row =
            SparseRow {
                .class_name = cname,
                .constraint_name = FirmName,
                .variable_uid = uid(),
                .context = ctx,
            }
                .greater_equal(rhs);
        row[it->second] = 1.0;
        if (c.cap_col) {
          row[*c.cap_col] = -firm;
        }
        if (below_public) {
          const auto scol = lp.add_col({
              .lowb = 0.0,
              .cost =
                  CostHelper::block_ecost(scenario, stage, block, public_value),
              .class_name = cname,
              .variable_name = FirmSlackName,
              .variable_uid = uid(),
              .context = make_block_context(
                  scen_uid, stage_uid, buid, static_cast<int>(k + 1)),
          });
          row[scol] = 1.0;
          slacks[buid] = scol;
        }
        rows[buid] = lp.add_row(std::move(row));
      }
      if (!rows.empty()) {
        m_firm_rows_[k][st_key] = std::move(rows);
      }
      if (!slacks.empty()) {
        m_firm_slack_cols_[k][st_key] = std::move(slacks);
      }
    }
  }

  // ── Curtailment budget per window (day / stage) ──────────────────
  //   Σ_k Σ_{b∈w} Δ_b p_k,b ≥ (1−ψ)·ν·Σ_{b∈w} Δ_b Σ_k X_k
  if (const auto budget = dc.curtail_budget) {
    const double share = (1.0 - std::clamp(*budget, 0.0, 1.0))
        * std::clamp(dc.utilization.value_or(1.0), 0.0, 1.0);
    const bool day = dc.flex_window.value_or("day") != "stage";
    std::vector<double> real;
    real.reserve(blocks.size());
    for (const auto& block : blocks) {
      real.push_back(stage.real_duration(block));
    }
    const auto group = day ? duration_groups(real, 24.0, stage.point_sampling())
                           : std::vector<std::size_t>(blocks.size(), 0);
    BIndexHolder<RowIndex> rows;
    BIndexHolder<ColIndex> slacks;
    std::size_t first = 0;
    for (std::size_t n = 0; n <= blocks.size(); ++n) {
      if (n < blocks.size() && group[n] == group[first]) {
        continue;
      }
      // window [first, n)
      const auto first_uid = blocks[first].uid();
      const auto ctx = make_block_context(scen_uid, stage_uid, first_uid);
      auto row = SparseRow {
          .cost_scale_type = ConstraintScaleType::Energy,
          .class_name = cname,
          .constraint_name = BudgetName,
          .variable_uid = uid(),
          .context = ctx,
      };
      double window_h = 0.0;
      bool any = false;
      for (std::size_t j = first; j < n; ++j) {
        const double dt = day ? real[j] : blocks[j].duration();
        window_h += dt;
        for (const auto& c : cohorts) {
          if (const auto it = c.loads->find(blocks[j].uid());
              it != c.loads->end())
          {
            row[it->second] += dt;
            any = true;
          }
        }
      }
      double rhs = 0.0;
      for (const auto& c : cohorts) {
        if (c.cap_col) {
          row[*c.cap_col] -= share * window_h;
        } else if (c.cap < LinearProblem::DblMax) {
          rhs += share * window_h * c.cap;
        }
      }
      if (any) {
        if (below_public) {
          const auto scol = lp.add_col({
              .lowb = 0.0,
              .cost = public_value
                  * CostHelper::cost_factor(scenario.probability_factor(),
                                            stage.discount_factor()),
              .cost_scale_type = ConstraintScaleType::Energy,
              .class_name = cname,
              .variable_name = BudgetSlackName,
              .variable_uid = uid(),
              .context = ctx,
          });
          row[scol] = 1.0;
          slacks[first_uid] = scol;
        }
        rows[first_uid] = lp.add_row(std::move(row).greater_equal(rhs));
      }
      first = n;
    }
    if (!rows.empty()) {
      m_budget_rows_[st_key] = std::move(rows);
    }
    if (!slacks.empty()) {
      m_budget_slack_cols_[st_key] = std::move(slacks);
    }
  }

  // ── Token market ─────────────────────────────────────────────────
  //   Σ_j τ_j − Σ_out s + Σ_in s − Σ_k η_k Σ_b (Δ_b/T) p_k,b ≤ 0
  const auto& all_dcs = sc.elements<DataCenterLP>();
  bool has_incoming = false;
  for (const auto& other : all_dcs) {
    for (std::size_t i = 0; i < other.shift_count(); ++i) {
      has_incoming = has_incoming || other.shift_targets(i, *this);
    }
  }
  if (m_tranche_price_.empty() && m_shift_targets_.empty() && !has_incoming) {
    return true;
  }
  auto row =
      SparseRow {
          .class_name = cname,
          .constraint_name = TokenBalanceName,
          .variable_uid = uid(),
          .context = stage_ctx,
      }
          .less_equal(0.0);
  for (const auto& c : cohorts) {
    for (const auto& block : blocks) {
      if (const auto it = c.loads->find(block.uid()); it != c.loads->end()) {
        row[it->second] -= c.eta * block.duration() / stage_hours;
      }
    }
  }
  const double price_cap = below_public && eta_max > 0.0
      ? public_value / eta_max
      : LinearProblem::DblMax;
  for (std::size_t j = 0; j < m_tranche_price_.size(); ++j) {
    const double price =
        std::min(m_tranche_price_[j].at(stage_uid).value_or(0.0), price_cap);
    const double quantity =
        m_tranche_quantity_[j].at(stage_uid).value_or(LinearProblem::DblMax);
    const auto col = lp.add_col({
        .lowb = 0.0,
        .uppb = std::max(0.0, quantity),
        .cost = -CostHelper::scenario_stage_ecost(scenario, stage, price),
        .class_name = cname,
        .variable_name = TokenNames.at(j),
        .variable_uid = uid(),
        .context = stage_ctx,
    });
    row[col] = 1.0;
    m_token_cols_[j][st_key] = col;
  }
  // Outgoing shifts (owned here): −1 here, +1 in the target's row.
  std::vector<std::pair<std::size_t, ColIndex>> own_shifts;
  for (std::size_t i = 0; i < m_shift_targets_.size(); ++i) {
    const auto& target = sc.element(DataCenterLPSId {m_shift_targets_[i]});
    if (!datacenter_builds_rows(sc, target, stage)) {
      continue;  // no target row: a shift would serve tokens from nowhere
    }
    const auto col = lp.add_col({
        .lowb = 0.0,
        .uppb = std::max(
            0.0,
            m_shift_quantity_[i].at(stage_uid).value_or(LinearProblem::DblMax)),
        .cost = CostHelper::scenario_stage_ecost(
            scenario, stage, m_shift_cost_[i].at(stage_uid).value_or(0.0)),
        .class_name = cname,
        .variable_name = ShiftNames.at(i),
        .variable_uid = uid(),
        .context = stage_ctx,
    });
    row[col] = -1.0;
    m_shift_cols_[i][st_key] = col;
    own_shifts.emplace_back(i, col);
  }
  const auto row_idx = lp.add_row(std::move(row));
  m_token_rows_[st_key] = row_idx;

  // Link the shifts with the rows of the other sites, whichever of the
  // two was built first (the second one stamps the +1 coefficient).
  for (const auto& [i, col] : own_shifts) {
    const auto& target = sc.element(DataCenterLPSId {m_shift_targets_[i]});
    if (const auto trow = target.token_balance_row_at(scenario, stage)) {
      lp.set_coeff(*trow, col, 1.0);
    }
  }
  for (const auto& other : all_dcs) {
    if (&other == this) {
      continue;
    }
    for (std::size_t i = 0; i < other.shift_count(); ++i) {
      if (!other.shift_targets(i, *this)) {
        continue;
      }
      if (const auto col = other.shift_col_at(scenario, stage, i)) {
        lp.set_coeff(row_idx, *col, 1.0);
      }
    }
  }
  return true;
}

bool DataCenterLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();
  for (std::size_t j = 0; j < m_token_cols_.size(); ++j) {
    out.add_col_sol(cname, TokenNames.at(j), pid, m_token_cols_[j]);
  }
  for (std::size_t i = 0; i < m_shift_cols_.size(); ++i) {
    out.add_col_sol(cname, ShiftNames.at(i), pid, m_shift_cols_[i]);
  }
  if (!m_token_rows_.empty()) {
    out.add_row_dual(cname, TokenBalanceName, pid, m_token_rows_);
  }
  if (!m_facility_rows_.empty()) {
    out.add_row_dual(cname, FacilityName, pid, m_facility_rows_);
  }
  if (!m_budget_rows_.empty()) {
    out.add_row_dual(cname, BudgetName, pid, m_budget_rows_);
  }
  if (!m_budget_slack_cols_.empty()) {
    out.add_col_sol(cname, BudgetSlackName, pid, m_budget_slack_cols_);
  }
  return CapacityBase::add_to_output(out);
}

}  // namespace gtopt
