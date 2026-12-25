/**
 * @file      sddp_nested_cvar.hpp
 * @brief     Nested (stage-wise) mean-CVaR cuts of the SDDP backward pass
 * @date      2026-12-16
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `model_options.risk_measure = "cvar"` under `method = sddp` / `cascade`
 * (experimental).  The cost-to-go of a backward cell is the conditional
 * risk measure of its aperture values (Shapiro 2011; Philpott & de Matos
 * 2012):
 *
 *     ρ(Q) = (1 − λ)·Σ_a p_a Q_a + λ·CVaR_α(Q)
 *          = max_{w ∈ W} Σ_a w_a Q_a,
 *     W = { (1 − λ) p + λ q : 0 ≤ q_a ≤ p_a / (1 − α), Σ_a q_a = 1 },
 *
 * with p_a the aperture probabilities normalised over the cell.  At a
 * trial state x̂ with aperture values Q_a(x̂) and cuts
 * c_a(x) = Q_a(x̂) + g_a·(x − x̂), the cell's cut is
 *
 *     α ≥ Σ_a w_a c_a(x),
 *
 * where w is the maximiser at x̂: q puts p_a / (1 − α) on the apertures
 * with the largest Q_a(x̂) until a mass of 1 is reached, the boundary
 * aperture split, ties broken by the aperture's position in the cell
 * (`tail_risk_weights`, risk_measure_lp.hpp).  Valid: w ≥ 0 and
 * c_a ≤ Q_a, so Σ w_a c_a(x) ≤ Σ w_a Q_a(x) ≤ max_{w' ∈ W} Σ w'_a Q_a(x)
 * = ρ(Q(x)) for every x; tight at x̂ when every c_a is.  λ = 0 gives
 * w = p, the risk-neutral expected cut.
 *
 * See docs/methods/sddp.md, "Risk-averse SDDP (nested mean-CVaR)".
 */

#pragma once

#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <gtopt/option_defaults.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>

namespace gtopt
{

/// Parameters of the nested mean-CVaR of one backward cell.
struct NestedCvarSpec
{
  double alpha {default_cvar_alpha};  ///< CVaR tail level α ∈ [0, 1)
  double weight {default_cvar_weight};  ///< λ ∈ [0, 1]; 0 = expectation
};

/// Value at the trial point of the cut row
/// `a·α + Σ_j c_j x_j ≥ lowb` (`a` the coefficient of @p alpha_col):
/// `(lowb − Σ_j c_j x̂_j) / a`.  @p trial lists (column, x̂) for every
/// state column.  Empty when α has no positive coefficient or a non-α
/// column of the cut has no trial value.
[[nodiscard]] auto nested_cvar_cut_value(
    const SparseRow& cut,
    ColIndex alpha_col,
    std::span<const std::pair<ColIndex, double>> trial)
    -> std::optional<double>;

/// Risk-adjusted weights w_a = (1 − λ) p̄_a + λ q_a of the cell, with
/// p̄ = @p probabilities normalised to sum 1 and q the CVaR_α weights of
/// @p values (upper tail, see the file header).  Σ w_a = 1.
/// @throws std::invalid_argument on α ∉ [0, 1), λ ∉ [0, 1], a size
///         mismatch, a non-finite value or no positive probability.
[[nodiscard]] auto nested_cvar_weights(std::span<const double> values,
                                       std::span<const double> probabilities,
                                       double alpha,
                                       double weight) -> std::vector<double>;

/// ρ of @p values: Σ_a w_a values_a with w from `nested_cvar_weights`.
[[nodiscard]] auto nested_cvar_value(std::span<const double> values,
                                     std::span<const double> probabilities,
                                     double alpha,
                                     double weight) -> double;

/// The cell's risk-adjusted cut: every aperture cut evaluated at the
/// trial point (`nested_cvar_cut_value`), weighted by
/// `nested_cvar_weights` and combined with `weighted_average_benders_cut`.
/// Empty when the cuts are empty, the sizes differ or a cut cannot be
/// evaluated at the trial point (the caller then keeps the risk-neutral
/// expected cut, which is valid for ρ too: E ≤ ρ).
[[nodiscard]] auto nested_cvar_aperture_cut(
    const std::vector<SparseRow>& cuts,
    std::span<const double> probabilities,
    ColIndex alpha_col,
    std::span<const std::pair<ColIndex, double>> trial,
    const NestedCvarSpec& spec) -> std::optional<SparseRow>;

}  // namespace gtopt
