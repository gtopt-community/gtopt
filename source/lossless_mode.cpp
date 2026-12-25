/**
 * @file      lossless_mode.cpp
 * @brief     Signed-flow folding of the lossless verification mode
 * @date      2026-12-16
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <optional>
#include <utility>
#include <vector>

#include <gtopt/bus_lp.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/lossless_mode.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

namespace
{

/// Ratings at or above this are "no rating".
constexpr double signed_flow_unrated = 1e20;

/// The coefficients of one pair in one row: `a·g + b·d`, with `d` in the
/// units of the signed flow.
struct SignedFlowTerm
{
  std::size_t pair {};
  double a {0.0};
  double b {0.0};
};

[[nodiscard]] bool nearly_equal(double x, double y) noexcept
{
  return std::abs(x - y) <= 1e-12 * std::max({1.0, std::abs(x), std::abs(y)});
}

/// Rewrites the rows of one LP (see `resolve_signed_flows`).
class SignedFlowRewriter
{
public:
  explicit SignedFlowRewriter(LinearProblem& lp)
      : m_lp_(lp)
      , m_pairs_(lp.signed_flows().begin(), lp.signed_flows().end())
      , m_role_(static_cast<std::size_t>(lp.get_numcols()), 0)
      , m_forward_(m_pairs_.size())
      , m_backward_(m_pairs_.size())
  {
    for (std::size_t i = 0; i < m_pairs_.size(); ++i) {
      const auto id = static_cast<std::int64_t>(i) + 1;
      m_role_[slot(m_pairs_[i].flow)] = id;
      m_role_[slot(m_pairs_[i].closed)] = -id;
    }
  }

  SignedFlowRelaxed run()
  {
    const auto nrows = static_cast<std::size_t>(m_lp_.get_numrows());
    std::vector<bool> skip(nrows, false);
    for (const auto& r : m_lp_.signed_rows()) {
      skip[static_cast<std::size_t>(Index {r})] = true;
    }
    for (std::size_t r = 0; r < nrows; ++r) {
      if (!skip[r]) {
        rewrite(RowIndex {static_cast<Index>(r)});
      }
    }
    return std::move(m_relaxed_);
  }

private:
  [[nodiscard]] static std::size_t slot(ColIndex col)
  {
    return static_cast<std::size_t>(Index {col});
  }

  void collect(const SparseRow& row)
  {
    m_terms_.clear();
    m_others_ = 0;
    for (const auto& [col, coeff] : row.cmap) {
      const auto s = slot(col);
      const auto role = s < m_role_.size() ? m_role_[s] : 0;
      if (coeff == 0.0) {
        continue;
      }
      if (role == 0) {
        ++m_others_;
        continue;
      }
      const auto pair = static_cast<std::size_t>(std::abs(role) - 1);
      auto it = std::ranges::find(m_terms_, pair, &SignedFlowTerm::pair);
      if (it == m_terms_.end()) {
        m_terms_.push_back({
            .pair = pair,
        });
        it = std::prev(m_terms_.end());
      }
      if (role > 0) {
        it->a = coeff;
      } else {
        it->b = coeff * m_pairs_[pair].ratio;
      }
    }
  }

  void set_net(RowIndex row, const SignedFlowTerm& t, double coeff)
  {
    m_lp_.set_coeff(row, m_pairs_[t.pair].flow, coeff);
    if (t.b != 0.0) {
      m_lp_.set_coeff(row, m_pairs_[t.pair].closed, 0.0);
    }
  }

  /// Envelope `z ≥ ±p, z ≥ 0` of one direction, made on first use.
  [[nodiscard]] ColIndex envelope(std::size_t pair, bool forward)
  {
    auto& cache = forward ? m_forward_[pair] : m_backward_[pair];
    if (!cache) {
      const auto& pr = m_pairs_[pair];
      const auto name = forward ? SignedFlowUpName : SignedFlowDownName;
      cache = m_lp_.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = LinearProblem::DblMax,
          .class_name = pr.labels.class_name,
          .variable_name = name,
          .variable_uid = pr.labels.uid,
          .context = pr.labels.context,
      });
      auto row =
          SparseRow {
              .class_name = pr.labels.class_name,
              .constraint_name = name,
              .variable_uid = pr.labels.uid,
              .context = pr.labels.context,
          }
              .greater_equal(0.0);
      row[*cache] = 1.0;
      row[pr.flow] = forward ? -1.0 : 1.0;
      m_lp_.mark_signed_row(m_lp_.add_row(std::move(row)));
    }
    return *cache;
  }

  /// The [0, 1] status column that gates the lower limit of a row
  /// (positive coefficient in the `≤` form), when there is exactly one.
  [[nodiscard]] std::optional<ColIndex> status_of(const SparseRow& row,
                                                  double sign) const
  {
    std::optional<ColIndex> found;
    for (const auto& [col, coeff] : row.cmap) {
      const auto s = slot(col);
      if (sign * coeff <= 0.0 || (s < m_role_.size() && m_role_[s] != 0)) {
        continue;
      }
      const auto& c = m_lp_.col_at(col);
      if ((c.is_integer || c.pin_scale) && c.lowb >= 0.0 && c.uppb <= 1.0) {
        if (found) {
          return std::nullopt;
        }
        found = col;
      }
    }
    return found;
  }

  /// `slack · rating` added to the right-hand side of the `≤` form of
  /// @p index: the row lets the opposite direction run.
  void relax(RowIndex index, std::size_t pair, double slack, bool backward)
  {
    const auto& pr = m_pairs_[pair];
    auto& row = m_lp_.row_at(index);
    const bool upper = m_sign_ > 0.0;
    if (pr.capacity_col) {
      m_lp_.set_coeff(index,
                      *pr.capacity_col,
                      m_lp_.get_coeff(index, *pr.capacity_col)
                          - (m_sign_ * slack * pr.capacity_ratio));
      return;
    }
    const auto& col = m_lp_.col_at(pr.flow);
    const double rating = std::max(backward ? -col.lowb : col.uppb, 0.0);
    if (rating >= signed_flow_unrated) {
      (upper ? row.uppb : row.lowb) =
          m_sign_ * m_lp_.infinity();  // no limit left
      return;
    }
    const double shift = slack * rating;
    if (const auto status = status_of(row, m_sign_)) {
      m_lp_.set_coeff(
          index, *status, m_lp_.get_coeff(index, *status) + (m_sign_ * shift));
    }
    (upper ? row.uppb : row.lowb) += m_sign_ * shift;
  }

  void rewrite(RowIndex index)
  {
    collect(m_lp_.row_at(index));
    if (m_terms_.empty()) {
      return;
    }
    const double inf = std::min(m_lp_.infinity(), LinearProblem::DblMax);
    const auto& row = m_lp_.row_at(index);
    const bool has_low = row.lowb > -inf;
    const bool has_upp = row.uppb < inf;
    // An equality (or a range) sees the net flow.
    if (has_low == has_upp) {
      for (const auto& t : m_terms_) {
        const bool both = t.a != 0.0 && t.b != 0.0;
        if (both && !nearly_equal(t.a, -t.b)) {
          note(index);
        }
        set_net(index, t, both ? (t.a - t.b) / 2.0 : t.a - t.b);
      }
      return;
    }
    // `≤` form: A·g + B·d with A = sign·a, B = sign·b.
    m_sign_ = has_upp ? 1.0 : -1.0;
    const double bound = has_upp ? row.uppb : -row.lowb;
    const bool single = m_terms_.size() == 1;
    for (const auto& t : m_terms_) {
      rewrite_term(index, t, single, bound);
    }
  }

  void rewrite_term(RowIndex index,
                    const SignedFlowTerm& t,
                    bool single,
                    double bound)
  {
    if (nearly_equal(t.a, -t.b)) {
      set_net(index, t, t.a);
      return;
    }
    const double up = m_sign_ * t.a;
    const double down = m_sign_ * t.b;
    // A·max(p,0) + B·max(−p,0) = −B·p + (A+B)·max(p,0)
    //                          =  A·p + (A+B)·max(−p,0).
    const double curvature = up + down;
    const bool on_forward = std::abs(up) >= std::abs(down);
    if (curvature > 0.0) {
      // One upper limit on one side: the other direction adds headroom.
      if (single && (up == 0.0 || down == 0.0)) {
        set_net(index, t, t.a - t.b);
        return;
      }
      set_net(index, t, on_forward ? -t.b : t.a);
      m_lp_.set_coeff(index, envelope(t.pair, on_forward), m_sign_ * curvature);
      return;
    }
    // Lower limit.  A plain floor fixes the direction.
    set_net(index, t, on_forward ? t.a : -t.b);
    if (single && m_others_ == 0 && (up == 0.0 || down == 0.0) && bound < 0.0) {
      return;
    }
    relax(index, t.pair, -curvature, on_forward);
    note(index);
  }

  void note(RowIndex index)
  {
    const auto& row = m_lp_.row_at(index);
    ++m_relaxed_[std::format("{}.{}", row.class_name, row.constraint_name)];
  }

  // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
  LinearProblem& m_lp_;
  std::vector<SignedFlowPair> m_pairs_;
  /// Per column: +(i+1) = flow of pair i, −(i+1) = its closed column.
  std::vector<std::int64_t> m_role_;
  std::vector<std::optional<ColIndex>> m_forward_;
  std::vector<std::optional<ColIndex>> m_backward_;
  std::vector<SignedFlowTerm> m_terms_ {};
  std::size_t m_others_ {0};
  double m_sign_ {1.0};
  SignedFlowRelaxed m_relaxed_ {};
};

}  // namespace

SignedFlowRelaxed resolve_signed_flows(LinearProblem& lp)
{
  if (lp.signed_flows().empty()) {
    return {};
  }
  return SignedFlowRewriter {lp}.run();
}

bool same_bus(const SystemContext& sc,
              const GeneratorLP& generator,
              const DemandLP& demand)
{
  return sc.options().use_single_bus()
      || sc.element<BusLP>(generator.bus_sid()).uid()
      == sc.element<BusLP>(demand.bus_sid()).uid();
}

void add_signed_flow_headroom(const SystemContext& sc,
                              const ScenarioLP& scenario,
                              const StageLP& stage,
                              LinearProblem& lp,
                              const GeneratorLP& generator,
                              const DemandLP& demand,
                              const SignedFlowPair& pair)
{
  const auto buid = std::get<BlockUid>(pair.labels.context);
  std::vector<ColIndex> ups;
  std::vector<ColIndex> dns;
  bool from_load = false;
  bool offline = false;
  for (const auto& rp : sc.elements<ReserveProvisionLP>()) {
    const bool of_load = rp.has_demand()
        && sc.element<DemandLP>(rp.demand_sid()).uid() == demand.uid();
    const bool of_generator = !rp.has_demand() && rp.has_generator()
        && sc.element<GeneratorLP>(rp.generator_sid()).uid() == generator.uid();
    if (!of_load && !of_generator) {
      continue;
    }
    if (const auto c = rp.lookup_up_provision_col(scenario, stage, buid)) {
      ups.push_back(*c);
    }
    if (const auto c = rp.lookup_dn_provision_col(scenario, stage, buid)) {
      dns.push_back(*c);
    }
    from_load = from_load || of_load;
    offline = offline || rp.offline();
  }
  if (!from_load && !offline && !pair.capacity_col) {
    return;
  }
  const auto add_side = [&](std::string_view name,
                            const std::vector<ColIndex>& reserves,
                            double sign,
                            double rating)
  {
    if (reserves.empty()
        || (!pair.capacity_col && rating >= signed_flow_unrated))
    {
      return;
    }
    auto row =
        SparseRow {
            .class_name = pair.labels.class_name,
            .constraint_name = name,
            .variable_uid = pair.labels.uid,
            .context = pair.labels.context,
        }
            .less_equal(pair.capacity_col ? 0.0 : rating);
    row[pair.flow] = sign;
    for (const auto& col : reserves) {
      row[col] = 1.0;
    }
    if (pair.capacity_col) {
      row[*pair.capacity_col] = -pair.capacity_ratio;
    }
    lp.mark_signed_row(lp.add_row(std::move(row)));
  };
  const auto& flow = lp.col_at(pair.flow);
  const double forward = std::max(flow.uppb, 0.0);
  const double backward = std::max(-flow.lowb, 0.0);
  add_side(SignedFlowUpHeadroomName, ups, 1.0, forward);
  add_side(SignedFlowDnHeadroomName, dns, -1.0, backward);
}

void add_signed_flow_cost(LinearProblem& lp,
                          ColIndex flow,
                          double pos,
                          double neg,
                          const SignedFlowLabels& labels)
{
  if (pos + neg == 0.0) {
    lp.col_at(flow).cost = pos;
    return;
  }
  lp.col_at(flow).cost = 0.0;
  const double unit = std::max(std::abs(pos), std::abs(neg));
  const auto ucol = lp.add_col(SparseCol {
      .lowb = -LinearProblem::DblMax,
      .uppb = LinearProblem::DblMax,
      .cost = unit,
      .class_name = labels.class_name,
      .variable_name = SignedFlowCostName,
      .variable_uid = labels.uid,
      .context = labels.context,
  });
  const auto add_piece = [&](std::string_view name, double slope)
  {
    auto row =
        SparseRow {
            .class_name = labels.class_name,
            .constraint_name = name,
            .variable_uid = labels.uid,
            .context = labels.context,
        }
            .greater_equal(0.0);
    row[ucol] = 1.0;
    if (slope != 0.0) {
      row[flow] = -slope;
    }
    lp.mark_signed_row(lp.add_row(std::move(row)));
  };
  add_piece(SignedFlowPosName, pos / unit);
  add_piece(SignedFlowNegName, -neg / unit);
}

}  // namespace gtopt
