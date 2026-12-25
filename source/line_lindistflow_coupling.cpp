/**
 * @file      line_lindistflow_coupling.cpp
 * @brief     Three-phase LinDistFlow coupling of the phase lines
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `model_options.ldf_phase_model = "coupled"`: on a
 * per-phase network (one bus per phase, one line per phase conductor),
 * the drop row of the line of phase φ takes, for each partner ψ of
 * `Line.ldf_mutual_lines` with the mutual impedance Z_φψ = r + jx,
 *
 *   − 2·Re[Z_φψ·conj(S_ψ)·e^{jδ}] / V²,   δ = θ_ψ − θ_φ,
 *
 * θ_a = 0, θ_b = −120°, θ_c = +120° (balanced-voltage approximation of
 * Gan & Low 2014, Arnold et al. 2016), S_ψ = P_ψ + jQ_ψ the partner's
 * flow columns and V the line's voltage (the self terms' base).  With
 * loop rows on, the angle drop takes Im[Z_φψ·conj(S_ψ)·e^{jδ}]/(V²·v0²).
 * See an internal design note.
 */

#include <cmath>
#include <cstddef>
#include <format>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <vector>

#include <gtopt/lindistflow.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/system_context.hpp>

namespace gtopt
{

std::size_t LineLP::add_ldf_phase_coupling(const SystemContext& sc,
                                           const ScenarioLP& scenario,
                                           const StageLP& stage,
                                           LinearProblem& lp)
{
  const auto& ln = line();
  if (!sc.options().use_ldf_coupled() || ln.ldf_mutual_lines.empty()) {
    return 0;
  }
  const auto phase =
      ln.ldf_phase ? ldf_phase_index(*ln.ldf_phase) : std::optional<int> {};
  const auto n = ln.ldf_mutual_lines.size();
  if (!phase || ln.ldf_mutual_resistance.size() != n
      || ln.ldf_mutual_reactance.size() != n)
  {
    throw std::runtime_error(
        std::format("Line '{}': ldf_mutual_lines needs ldf_phase (a, b or "
                    "c) and one ldf_mutual_resistance / reactance per line",
                    ln.name));
  }

  struct Partner
  {
    const LineLP* lp {nullptr};
    LdfMutualCoef coef {};
  };
  std::vector<Partner> partners;
  partners.reserve(n);
  double angle_scale = 0.0;  // Σ (|angle_p| + |angle_q|) [Ω]
  for (std::size_t k = 0; k < n; ++k) {
    const auto& other = sc.element(LineLPSId {ln.ldf_mutual_lines[k]});
    const auto& olabel = other.line().ldf_phase;
    const auto ophase = olabel ? ldf_phase_index(*olabel) : std::nullopt;
    if (!ophase || *ophase == *phase || other.uid() == uid()) {
      throw std::runtime_error(std::format(
          "Line '{}': ldf_mutual_lines[{}] '{}' needs its own ldf_phase, "
          "different from '{}'",
          ln.name,
          k,
          other.line().name,
          ln.ldf_phase.value_or("")));
    }
    const double delta = ldf_phase_angle(*ophase) - ldf_phase_angle(*phase);
    const auto coef = ldf_mutual_coef(
        ln.ldf_mutual_resistance[k], ln.ldf_mutual_reactance[k], delta);
    angle_scale += std::abs(coef.angle_p) + std::abs(coef.angle_q);
    partners.push_back({.lp = &other, .coef = coef});
  }

  std::size_t changed = 0;
  const auto& drows = vdrop_rows_at(scenario, stage);
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    const auto key = std::tuple {scenario.uid(), stage.uid(), buid};
    const auto self = m_ldf_phase_.find(key);
    const auto drow = drows.find(buid);
    if (self == m_ldf_phase_.end() || drow == drows.end() || self->second.tie) {
      continue;
    }
    const auto& rec = self->second;
    auto* ang = [&] -> LdfAngle*
    {
      const auto it = m_ldf_angle_.find(key);
      return it == m_ldf_angle_.end() ? nullptr : &it->second;
    }();
    auto& row = lp.row_at(drow->second);
    for (const auto& p : partners) {
      const auto* other = p.lp->ldf_phase_terms(scenario, stage, buid);
      if (other == nullptr) {
        continue;  // out of service in this block: no flow
      }
      // Drop row: w_a/t² − w_b − Σ coef·flow = rhs.
      for (const auto& [col, sign] : other->pterms) {
        row[col] -= p.coef.drop_p * rec.inv_v2 * sign;
      }
      row[other->qcol] -= p.coef.drop_q * rec.inv_v2;
      if (ang != nullptr) {
        const double f = rec.inv_v02 * rec.inv_v2;
        for (const auto& [col, sign] : other->pterms) {
          ang->terms.emplace_back(col, f * p.coef.angle_p * sign);
        }
        ang->terms.emplace_back(other->qcol, f * p.coef.angle_q);
      }
    }
    // The angle bound (big-M of the switched loop rows) grows with the
    // partners' flows, taken at this line's own rating.
    if (ang != nullptr && rec.rx_abs > 0.0) {
      ang->bound *= 1.0 + (angle_scale / rec.rx_abs);
    }
    ++changed;
  }
  return changed;
}

}  // namespace gtopt
