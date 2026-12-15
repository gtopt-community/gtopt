/**
 * @file      datacenter_lp.hpp
 * @brief     LP layer of a DataCenter: facility envelope, token market,
 *            firm share, curtailment budget and spatial shifts
 * @date      Wed Dec  9 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The IT loads `p_k,b` are the served-load columns of the cohort
 * Demands `<dc>_<k>` (sink demands synthesised by
 * `System::expand_datacenters`); `X_k` is their capacity (column
 * `capainst` when expandable, else the installed value).  Per
 * (scenario s, stage t), with Δ_b the block duration, T = Σ_b Δ_b and
 * η_k the cohort `tokens_per_mwh`:
 *
 *   facility   Σ_k p_k,b − F ≤ 0                              per block
 *   tokens     τ_j ∈ [0, T̄_j],  cost −P_j·π_s·δ_t·T            per tranche
 *   balance    Σ_j τ_j − Σ_out s + Σ_in s − Σ_k η_k Σ_b (Δ_b/T) p_k,b ≤ 0
 *   firm       p_k,b − φ·X_k (+ e_k,b) ≥ 0                     per block
 *   budget     Σ_k Σ_{b∈w} Δ_b p_k,b − (1−ψ)·ν·Σ_{b∈w} Δ_b Σ_k X_k
 *              (+ e_w) ≥ 0                                    per window w
 *   shift      s_i ∈ [0, S̄_i],  cost +c_i·π_s·δ_t·T            per shift
 *
 * τ, s are average token rates [Gtok/h] over the stage, so the balance
 * dual divided by π_s·δ_t·T is the token shadow price [$/Gtok]; η_k
 * times it is the cohort's willingness to pay for energy [$/MWh].
 * Under `datacenter_priority = below_public` the marginal value of a
 * served MWh (token value + avoided firm / budget penalties) is kept
 * below α·c_fail: with n = 1 + [φ > 0] + [ψ set] terms, the slacks e
 * cost α·c_fail / n per MWh and the token prices are clipped to
 * (α·c_fail / n) / max_k η_k.  Under `economic` the rows are hard and
 * the prices as given.  No row spans two stages: no SDDP state beyond
 * the facility / cohort capacities.
 */

#pragma once

#include <array>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <gtopt/bus_lp.hpp>
#include <gtopt/capacity_object_lp.hpp>
#include <gtopt/datacenter.hpp>
#include <gtopt/index_holder.hpp>

namespace gtopt
{

class DataCenterLP : public CapacityObjectLP<DataCenter>
{
public:
  static constexpr std::string_view FacilityName {"facility"};
  static constexpr std::string_view TokenBalanceName {"token_balance"};
  static constexpr std::string_view FirmName {"firm"};
  static constexpr std::string_view FirmSlackName {"firm_slack"};
  static constexpr std::string_view BudgetName {"budget"};
  static constexpr std::string_view BudgetSlackName {"budget_slack"};

  /// Largest number of token tranches and of spatial shifts.
  static constexpr std::size_t max_tranches = datacenter_max_tranches;
  static constexpr std::size_t max_shifts = datacenter_max_shifts;

  /// LP / output names of the tranche (`token<j>`) and shift
  /// (`shift<i>`) columns.
  static constexpr std::array<std::string_view, max_tranches> TokenNames {
      "token1",
      "token2",
      "token3",
      "token4",
      "token5",
      "token6",
      "token7",
      "token8",
  };
  static constexpr std::array<std::string_view, max_shifts> ShiftNames {
      "shift1",
      "shift2",
      "shift3",
      "shift4",
      "shift5",
      "shift6",
      "shift7",
      "shift8",
  };

  using CapacityBase = CapacityObjectLP<DataCenter>;

  [[nodiscard]]
  explicit DataCenterLP(const DataCenter& pdatacenter, const InputContext& ic);

  [[nodiscard]] constexpr auto&& datacenter(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]] constexpr auto bus_sid() const noexcept
  {
    return ObjectSingleId<BusLP> {datacenter().bus};
  }

  bool add_to_lp(SystemContext& sc,
                 const ScenarioLP& scenario,
                 const StageLP& stage,
                 LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// Token balance row of a (scenario, stage), if built.
  [[nodiscard]] std::optional<RowIndex> token_balance_row_at(
      const ScenarioLP& scenario, const StageLP& stage) const;

  /// Column of tranche @p j in a (scenario, stage), if built.
  [[nodiscard]] std::optional<ColIndex> token_col_at(const ScenarioLP& scenario,
                                                     const StageLP& stage,
                                                     std::size_t j) const;

  /// Column of shift @p i in a (scenario, stage), if built.
  [[nodiscard]] std::optional<ColIndex> shift_col_at(const ScenarioLP& scenario,
                                                     const StageLP& stage,
                                                     std::size_t i) const;

  /// Firm-share slack column of cohort @p k at a block (below_public).
  [[nodiscard]] const STBIndexHolder<ColIndex>& firm_slack_cols(
      std::size_t k) const noexcept
  {
    return m_firm_slack_cols_.at(k);
  }

  /// Number of shifts of this site.
  [[nodiscard]] std::size_t shift_count() const noexcept
  {
    return m_shift_targets_.size();
  }

  /// True when shift @p i of this site moves token demand to @p target.
  [[nodiscard]] bool shift_targets(std::size_t i,
                                   const DataCenterLP& target) const;

private:
  std::vector<Name> m_cohort_names_;
  std::vector<double> m_cohort_eta_;
  std::vector<OptTRealSched> m_tranche_price_;
  std::vector<OptTRealSched> m_tranche_quantity_;
  std::vector<SingleId> m_shift_targets_;
  std::vector<OptTRealSched> m_shift_cost_;
  std::vector<OptTRealSched> m_shift_quantity_;

  STIndexHolder<RowIndex> m_token_rows_;
  std::vector<STIndexHolder<ColIndex>> m_token_cols_;
  std::vector<STIndexHolder<ColIndex>> m_shift_cols_;
  STBIndexHolder<RowIndex> m_facility_rows_;
  std::vector<STBIndexHolder<RowIndex>> m_firm_rows_;
  std::vector<STBIndexHolder<ColIndex>> m_firm_slack_cols_;
  STBIndexHolder<RowIndex> m_budget_rows_;
  STBIndexHolder<ColIndex> m_budget_slack_cols_;
};

using DataCenterLPId = ObjectId<class DataCenterLP>;
using DataCenterLPSId = ObjectSingleId<class DataCenterLP>;

static_assert(DataCenterLP::Element::class_name == LPClassName {"DataCenter"},
              "DataCenter::class_name must remain \"DataCenter\"");

}  // namespace gtopt
