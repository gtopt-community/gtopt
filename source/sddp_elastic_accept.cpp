// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      sddp_elastic_accept.cpp
 * @brief     Real-cost elastic solve shared by the SDDP forward numerical
 *            accept and the aperture elastic value cut
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <ranges>
#include <span>
#include <vector>

#include <gtopt/sddp_elastic_accept.hpp>

namespace gtopt
{

auto elastic_accept_solve(const LinearInterface& li,
                          std::span<const StateVarLink> links,
                          double penalty,
                          const SolverOptions& opts,
                          ElasticCostPolicy cost_policy)
    -> std::optional<ElasticAcceptSolution>
{
  // Vertex duals of the fixing rows: the aperture value cut reads them
  // as the state prices, the forward accept as the reduced costs of the
  // fixed state columns.
  auto elastic_opts = opts;
  elastic_opts.crossover = CrossoverMode::primal;
  elastic_opts.advanced_basis = false;
  auto elastic =
      elastic_value_solve(li, links, penalty, elastic_opts, cost_policy);
  if (!elastic.has_value() || !elastic->solved) {
    return std::nullopt;
  }
  ElasticAcceptSolution sol {
      .elastic = std::move(*elastic),
  };
  const auto& clone = sol.elastic.clone;
  sol.value = clone.get_obj_value();
  if (!std::isfinite(sol.value)) {
    return std::nullopt;
  }
  const auto obj = clone.get_obj_coeff();
  const auto x = clone.get_col_sol_raw();
  double repair_raw = 0.0;
  for (const auto& [link, info] :
       std::views::zip(links, sol.elastic.link_infos))
  {
    if (!info.relaxed) {
      continue;
    }
    double sup = 0.0;
    double sdn = 0.0;
    if (info.sup_col != ColIndex {unknown_index}) {
      sup = x[info.sup_col];
      repair_raw += obj[info.sup_col] * sup;
    }
    if (info.sdn_col != ColIndex {unknown_index}) {
      sdn = x[info.sdn_col];
      repair_raw += obj[info.sdn_col] * sdn;
    }
    const double scale = clone.get_col_scale(link.dependent_col);
    sol.max_move = std::max(sol.max_move, std::abs((sdn - sup) * scale));
  }
  sol.repair_cost = repair_raw * clone.scale_objective();
  return sol;
}

bool install_elastic_accept_solution(LinearInterface& li,
                                     std::span<const StateVarLink> links,
                                     ElasticAcceptSolution& sol)
{
  auto& clone = sol.elastic.clone;
  if (sol.elastic.link_infos.size() != links.size()) {
    return false;
  }
  const auto ncols = static_cast<std::size_t>(li.get_numcols());
  const auto nrows = static_cast<std::size_t>(li.get_numrows());
  const auto x = clone.get_col_sol_raw();
  const auto rc = clone.get_col_cost_raw();
  const auto y = clone.get_row_dual_raw();
  if (x.size() < ncols || rc.size() < ncols || y.size() < nrows) {
    return false;
  }
  const auto obj = clone.get_obj_coeff();
  std::vector<double> col_cost(rc.begin(),
                               rc.begin() + static_cast<std::ptrdiff_t>(ncols));
  double repair_raw = 0.0;
  for (const auto& [link, info] :
       std::views::zip(links, sol.elastic.link_infos))
  {
    if (!info.relaxed || info.fixing_row == RowIndex {unknown_index}) {
      continue;
    }
    const auto fix = static_cast<std::size_t>(info.fixing_row);
    const auto dep = static_cast<std::size_t>(link.dependent_col);
    if (fix >= y.size() || dep >= ncols) {
      return false;
    }
    for (const auto& col : {info.sup_col, info.sdn_col}) {
      if (col != ColIndex {unknown_index}) {
        repair_raw += obj[col] * x[col];
      }
    }
    // c − Aᵀy of the LP: the clone's reduced cost plus the fixing-row
    // term (the dependent column is the only LP column of that row).
    col_cost[dep] +=
        clone.get_coeff_raw(info.fixing_row, link.dependent_col) * y[fix];
  }
  return li.install_solution(x.first(ncols),
                             col_cost,
                             y.first(nrows),
                             clone.get_obj_value_raw() - repair_raw);
}

auto elastic_accept_basis(const LinearInterface& li,
                          std::span<const StateVarLink> links,
                          const ElasticAcceptSolution& sol)
    -> std::optional<Basis>
{
  const auto& clone = sol.elastic.clone;
  if (sol.elastic.link_infos.size() != links.size()) {
    return std::nullopt;
  }
  auto basis = clone.get_basis();
  if (!basis.has_value()) {
    return std::nullopt;
  }
  const auto ncols = static_cast<std::size_t>(li.get_numcols());
  const auto nrows = static_cast<std::size_t>(li.get_numrows());
  // The clone must be the LP plus exactly the relaxed links' fixing rows
  // and slack columns, appended after the LP's own.
  std::size_t extra_rows = 0;
  std::size_t extra_cols = 0;
  for (const auto& info : sol.elastic.link_infos) {
    if (!info.relaxed) {
      continue;
    }
    extra_rows += info.fixing_row != RowIndex {unknown_index} ? 1 : 0;
    extra_cols += info.sup_col != ColIndex {unknown_index} ? 1 : 0;
    extra_cols += info.sdn_col != ColIndex {unknown_index} ? 1 : 0;
  }
  if (basis->num_cols() != ncols + extra_cols
      || basis->num_rows() != nrows + extra_rows)
  {
    return std::nullopt;
  }
  const auto is_basic = [](BasisStatus s) { return s == BasisStatus::basic; };
  auto& cols = basis->col_status;
  for (const auto& [link, info] :
       std::views::zip(links, sol.elastic.link_infos))
  {
    if (!info.relaxed) {
      continue;
    }
    const auto dep = static_cast<std::size_t>(link.dependent_col);
    if (info.fixing_row == RowIndex {unknown_index} || dep >= ncols) {
      return std::nullopt;
    }
    const auto fix = static_cast<std::size_t>(info.fixing_row);
    if (fix < nrows) {
      return std::nullopt;
    }
    // The basic variables of the fixing row among its own columns (the
    // slacks and the row's logical appear in no other row).
    int n_own_basic = is_basic(basis->row_status[fix]) ? 1 : 0;
    for (const auto& col : {info.sup_col, info.sdn_col}) {
      if (col != ColIndex {unknown_index}) {
        const auto c = static_cast<std::size_t>(col);
        if (c < ncols) {
          return std::nullopt;
        }
        n_own_basic += is_basic(cols[c]) ? 1 : 0;
      }
    }
    if (n_own_basic > 1) {
      return std::nullopt;  // not a basis (two columns of one row only)
    }
    if (n_own_basic == 0) {
      // `dep` is the row's only basic variable: it leaves with the row.
      if (!is_basic(cols[dep])) {
        return std::nullopt;  // the row has no basic variable
      }
      cols[dep] = BasisStatus::at_lower;
    } else if (!is_basic(cols[dep])) {
      // The row's own basic variable leaves with it; `dep` was nonbasic
      // at a bound of its source box: the LP fixes it at the trial.
      cols[dep] = BasisStatus::at_lower;
    }
    // Else `dep` stays basic, at its fixed bound when the repair moved it
    // (a degenerate basic variable of the LP).
  }

  cols.resize(ncols);
  basis->row_status.resize(nrows);
  return basis;
}

}  // namespace gtopt
