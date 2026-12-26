/**
 * @file      mip_start_dive.cpp
 * @brief     Relaxation-guided propagation dive + verify/repair MIP start
 * @date      2026-11-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <expected>
#include <format>
#include <limits>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/domain_rules.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/log_async.hpp>
#include <gtopt/log_flush.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/mip_start.hpp>
#include <gtopt/mip_start_dive.hpp>
#include <gtopt/scope_exit.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

namespace
{

constexpr double kInf = std::numeric_limits<double>::infinity();
/// Feasibility tolerance of the propagation (relative to max(1, |rhs|)).
constexpr double kFeasTol = 1e-6;
/// Integrality tolerance when rounding a propagated integer bound.
constexpr double kIntTol = 1e-6;
/// Minimum relative tightening accepted on a CONTINUOUS bound: smaller steps
/// are dropped so long chains of tiny tightenings cannot stall propagation.
constexpr double kContStep = 1e-3;

/// Row-major copy of a CSC flat LP (only what propagation needs).
struct CsrMatrix
{
  std::vector<std::size_t> beg {};
  std::vector<int> ind {};
  std::vector<double> val {};

  explicit CsrMatrix(const FlatLinearProblem& flat)
  {
    const auto nrows = static_cast<std::size_t>(flat.nrows);
    const auto ncols = static_cast<std::size_t>(flat.ncols);
    beg.assign(nrows + 1, 0);
    const auto nnz = static_cast<std::size_t>(flat.matbeg[ncols]);
    for (std::size_t k = 0; k < nnz; ++k) {
      ++beg[static_cast<std::size_t>(flat.matind[k]) + 1];
    }
    for (std::size_t i = 0; i < nrows; ++i) {
      beg[i + 1] += beg[i];
    }
    ind.resize(nnz);
    val.resize(nnz);
    std::vector<std::size_t> pos(beg.begin(), beg.end() - 1);
    for (std::size_t j = 0; j < ncols; ++j) {
      const auto kb = static_cast<std::size_t>(flat.matbeg[j]);
      const auto ke = static_cast<std::size_t>(flat.matbeg[j + 1]);
      for (std::size_t k = kb; k < ke; ++k) {
        const auto i = static_cast<std::size_t>(flat.matind[k]);
        ind[pos[i]] = static_cast<int>(j);
        val[pos[i]] = flat.matval[k];
        ++pos[i];
      }
    }
  }

  [[nodiscard]] std::size_t length(std::size_t i) const noexcept
  {
    return beg[i + 1] - beg[i];
  }
};

/// Activity-based bound propagation with an undo trail.
class Propagator
{
public:
  Propagator(const DiveInput& in, const CsrMatrix& csr)
      : m_flat_(in.flat)
      , m_csr_(&csr)
      , m_nrows_(static_cast<std::size_t>(in.flat->nrows))
      , m_flat_ncols_(static_cast<std::size_t>(in.flat->ncols))
      , m_work_limit_(in.work_limit)
  {
    // Live LP may carry columns appended after flatten (future-cost α, …):
    // they have no flat-matrix entries and simply keep their bounds.
    const auto ncols = in.col_low.size();
    const auto norm = [&](double v)
    {
      if (v >= in.infinity) {
        return kInf;
      }
      if (v <= -in.infinity) {
        return -kInf;
      }
      return v;
    };
    m_lb_.resize(ncols);
    m_ub_.resize(ncols);
    for (std::size_t j = 0; j < ncols; ++j) {
      m_lb_[j] = norm(in.col_low[j]);
      m_ub_[j] = norm(in.col_upp[j]);
    }
    m_rlo_.resize(m_nrows_);
    m_rup_.resize(m_nrows_);
    for (std::size_t i = 0; i < m_nrows_; ++i) {
      m_rlo_[i] = (i < in.row_low.size()) ? norm(in.row_low[i]) : -kInf;
      m_rup_[i] = (i < in.row_upp.size()) ? norm(in.row_upp[i]) : kInf;
    }
    m_is_int_.assign(ncols, 0);
    for (const int j : in.int_cols) {
      m_is_int_[static_cast<std::size_t>(j)] = 1;
    }
    m_in_queue_.assign(m_nrows_, 0);
    m_ignored_.assign(m_nrows_, 0);
    for (std::size_t i = 0; i < m_nrows_; ++i) {
      const bool free_row = m_rlo_[i] == -kInf && m_rup_[i] == kInf;
      if (free_row || m_csr_->length(i) > in.max_row_length) {
        m_ignored_[i] = 1;
        ++m_ignored_count_;
      }
    }
  }

  [[nodiscard]] double lb(std::size_t j) const noexcept { return m_lb_[j]; }
  [[nodiscard]] double ub(std::size_t j) const noexcept { return m_ub_[j]; }
  [[nodiscard]] std::size_t mark() const noexcept { return m_trail_.size(); }
  [[nodiscard]] bool exhausted() const noexcept { return m_exhausted_; }
  [[nodiscard]] std::size_t work() const noexcept { return m_work_; }
  [[nodiscard]] int ignored_count() const noexcept { return m_ignored_count_; }

  /// Undo every bound change recorded after `mark`.
  void undo(std::size_t mark)
  {
    while (m_trail_.size() > mark) {
      const auto& t = m_trail_.back();
      m_lb_[t.col] = t.lb;
      m_ub_[t.col] = t.ub;
      m_trail_.pop_back();
    }
    clear_queue();
  }

  /// Fix column `j` to `v` (bounds) and enqueue its rows.
  void fix(std::size_t j, double v) { change(j, v, v); }

  /// Fix column `j` to `v` WITHOUT enqueuing its rows (a deferred cell set
  /// blindly — propagating it would only re-report its conflict).
  void force(std::size_t j, double v)
  {
    m_trail_.push_back({.col = j, .lb = m_lb_[j], .ub = m_ub_[j]});
    m_lb_[j] = v;
    m_ub_[j] = v;
  }

  /// Enqueue every (non-ignored) row — the root propagation.
  void enqueue_all()
  {
    for (std::size_t i = 0; i < m_nrows_; ++i) {
      enqueue(i);
    }
  }

  /// Process the queue.  @return false on a conflict (queue cleared).  With
  /// `drop_conflicts`, a conflicting row is ignored from then on and the
  /// queue keeps going (root propagation: the relaxation satisfies every
  /// row, so a root conflict is numerical noise, not infeasibility).
  [[nodiscard]] bool propagate(bool drop_conflicts = false)
  {
    while (m_head_ < m_queue_.size()) {
      if (m_exhausted_) {
        clear_queue();
        return true;
      }
      const std::size_t i = m_queue_[m_head_++];
      m_in_queue_[i] = 0;
      if (m_ignored_[i] != 0) {
        continue;
      }
      if (!process_row(i)) {
        if (drop_conflicts) {
          m_ignored_[i] = 1;
          ++m_ignored_count_;
          continue;
        }
        clear_queue();
        return false;
      }
      if (m_work_limit_ > 0 && m_work_ > m_work_limit_) {
        m_exhausted_ = true;
      }
    }
    clear_queue();
    return true;
  }

private:
  struct TrailEntry
  {
    std::size_t col {};
    double lb {};
    double ub {};
  };

  void clear_queue() noexcept
  {
    for (std::size_t k = m_head_; k < m_queue_.size(); ++k) {
      m_in_queue_[m_queue_[k]] = 0;
    }
    m_queue_.clear();
    m_head_ = 0;
  }

  void enqueue(std::size_t i)
  {
    if (m_in_queue_[i] == 0 && m_ignored_[i] == 0) {
      m_in_queue_[i] = 1;
      m_queue_.push_back(i);
    }
  }

  void change(std::size_t j, double nl, double nu)
  {
    m_trail_.push_back({.col = j, .lb = m_lb_[j], .ub = m_ub_[j]});
    m_lb_[j] = nl;
    m_ub_[j] = nu;
    if (j >= m_flat_ncols_) {
      return;  // a column added after flatten (e.g. a future-cost α)
    }
    const auto kb = static_cast<std::size_t>(m_flat_->matbeg[j]);
    const auto ke = static_cast<std::size_t>(m_flat_->matbeg[j + 1]);
    for (std::size_t k = kb; k < ke; ++k) {
      enqueue(static_cast<std::size_t>(m_flat_->matind[k]));
    }
  }

  /// Contribution of `a·x_j` to the row's min / max activity.
  [[nodiscard]] std::pair<double, double> contrib(double a,
                                                  std::size_t j) const noexcept
  {
    const double l = m_lb_[j];
    const double u = m_ub_[j];
    if (a > 0.0) {
      return {(l == -kInf) ? -kInf : a * l, (u == kInf) ? kInf : a * u};
    }
    return {(u == kInf) ? -kInf : a * u, (l == -kInf) ? kInf : a * l};
  }

  /// Check row `i` and tighten its columns.  @return false on a conflict.
  [[nodiscard]] bool process_row(std::size_t i)
  {
    const std::size_t rb = m_csr_->beg[i];
    const std::size_t re = m_csr_->beg[i + 1];
    m_work_ += 2 * (re - rb);
    double minf = 0.0;
    double maxf = 0.0;
    int nmin_inf = 0;
    int nmax_inf = 0;
    for (std::size_t k = rb; k < re; ++k) {
      const auto [cmin, cmax] =
          contrib(m_csr_->val[k], static_cast<std::size_t>(m_csr_->ind[k]));
      if (cmin == -kInf) {
        ++nmin_inf;
      } else {
        minf += cmin;
      }
      if (cmax == kInf) {
        ++nmax_inf;
      } else {
        maxf += cmax;
      }
    }
    const double rlo = m_rlo_[i];
    const double rup = m_rup_[i];
    if (nmin_inf == 0 && rup != kInf
        && minf > rup + (kFeasTol * std::max(1.0, std::abs(rup))))
    {
      return false;
    }
    if (nmax_inf == 0 && rlo != -kInf
        && maxf < rlo - (kFeasTol * std::max(1.0, std::abs(rlo))))
    {
      return false;
    }
    // Nothing to tighten when neither side can bound a single column.
    const bool up_usable = rup != kInf && nmin_inf <= 1;
    const bool lo_usable = rlo != -kInf && nmax_inf <= 1;
    if (!up_usable && !lo_usable) {
      return true;
    }

    m_pending_.clear();
    for (std::size_t k = rb; k < re; ++k) {
      const double a = m_csr_->val[k];
      if (a == 0.0) {
        continue;
      }
      const auto j = static_cast<std::size_t>(m_csr_->ind[k]);
      if (m_lb_[j] == m_ub_[j]) {
        continue;  // already fixed
      }
      const auto [cmin, cmax] = contrib(a, j);
      // Residual min/max activity of the row without column j.
      double resmin = -kInf;
      if (cmin == -kInf) {
        if (nmin_inf == 1) {
          resmin = minf;
        }
      } else if (nmin_inf == 0) {
        resmin = minf - cmin;
      }
      double resmax = kInf;
      if (cmax == kInf) {
        if (nmax_inf == 1) {
          resmax = maxf;
        }
      } else if (nmax_inf == 0) {
        resmax = maxf - cmax;
      }
      double nl = -kInf;
      double nu = kInf;
      if (rup != kInf && resmin != -kInf) {
        const double b = (rup - resmin) / a;
        if (a > 0.0) {
          nu = b;
        } else {
          nl = b;
        }
      }
      if (rlo != -kInf && resmax != kInf) {
        const double b = (rlo - resmax) / a;
        if (a > 0.0) {
          nl = std::max(nl, b);
        } else {
          nu = std::min(nu, b);
        }
      }
      if (nl == -kInf && nu == kInf) {
        continue;
      }
      m_pending_.push_back({.col = j, .lb = nl, .ub = nu});
    }

    return std::ranges::all_of(m_pending_,
                               [this](const TrailEntry& p)
                               { return tighten(p.col, p.lb, p.ub); });
  }

  /// Tighten column `j` to `[nl, nu]` ∩ current.  @return false on conflict.
  [[nodiscard]] bool tighten(std::size_t j, double nl, double nu)
  {
    const double l = m_lb_[j];
    const double u = m_ub_[j];
    double new_l = l;
    double new_u = u;
    if (m_is_int_[j] != 0) {
      if (nu != kInf) {
        new_u = std::min(u, std::floor(nu + kIntTol));
      }
      if (nl != -kInf) {
        new_l = std::max(l, std::ceil(nl - kIntTol));
      }
      if (new_l > new_u) {
        return false;
      }
    } else {
      // Continuous: accept only significant tightenings, slightly relaxed so
      // a derived bound never cuts a feasible point by round-off.
      const double width =
          (l != -kInf && u != kInf) ? std::max(1.0, u - l) : 1.0;
      if (nu != kInf) {
        const double cand = nu + (kFeasTol * std::max(1.0, std::abs(nu)));
        if (cand < u - (kContStep * width)) {
          new_u = cand;
        }
      }
      if (nl != -kInf) {
        const double cand = nl - (kFeasTol * std::max(1.0, std::abs(nl)));
        if (cand > l + (kContStep * width)) {
          new_l = cand;
        }
      }
      const double tol =
          kFeasTol * std::max({1.0, std::abs(new_l), std::abs(new_u)});
      if (new_l > new_u + tol) {
        return false;
      }
      if (new_l > new_u) {
        // Within tolerance: collapse onto the old bound that is still valid.
        if (new_l != l) {
          new_l = new_u;
        } else {
          new_u = new_l;
        }
      }
    }
    if (new_l != l || new_u != u) {
      change(j, new_l, new_u);
    }
    return true;
  }

  const FlatLinearProblem* m_flat_;
  const CsrMatrix* m_csr_;
  std::size_t m_nrows_ {};
  std::size_t m_flat_ncols_ {};
  std::size_t m_work_limit_ {};
  std::size_t m_work_ {0};
  bool m_exhausted_ {false};
  int m_ignored_count_ {0};
  std::vector<double> m_lb_ {};
  std::vector<double> m_ub_ {};
  std::vector<double> m_rlo_ {};
  std::vector<double> m_rup_ {};
  std::vector<char> m_is_int_ {};
  std::vector<char> m_in_queue_ {};
  std::vector<char> m_ignored_ {};
  std::vector<std::size_t> m_queue_ {};
  std::size_t m_head_ {0};
  std::vector<TrailEntry> m_trail_ {};
  std::vector<TrailEntry> m_pending_ {};
};

/// Round `v` to the nearest integer and clamp it into `[l, u]`.
[[nodiscard]] double round_clamp(double v, double l, double u) noexcept
{
  return std::clamp(std::round(v), l, u);
}

}  // namespace

double repair_sub_mip_time_limit(std::optional<double> configured,
                                 double relax_seconds) noexcept
{
  if (configured.has_value()) {
    return *configured;
  }
  const double scaled =
      std::isfinite(relax_seconds) ? kSubMipRelaxFactor * relax_seconds : 0.0;
  return std::max(kSubMipTimeLimitFloor, scaled);
}

std::optional<double> repair_elastic_lp_time_limit(
    std::optional<double> configured,
    double relax_seconds,
    std::optional<double> inherited) noexcept
{
  const auto whole = (inherited.has_value() && *inherited > 0.0)
      ? inherited
      : std::optional<double> {};
  if (configured.has_value() && *configured <= 0.0) {
    return whole;
  }
  double own = 0.0;
  if (configured.has_value()) {
    own = *configured;
  } else {
    const double scaled = std::isfinite(relax_seconds)
        ? kElasticRelaxFactor * relax_seconds
        : 0.0;
    own = std::max(kElasticTimeLimitFloor, scaled);
  }
  return whole.has_value() ? std::min(own, *whole) : own;
}

int unit_repair_targets(std::span<const CommitmentRunInfo> units,
                        std::span<const double> cand,
                        std::span<const double> elastic,
                        std::span<double> target,
                        std::span<double> priority,
                        std::span<char> handled,
                        double move_tol)
{
  const double kMoveTol = move_tol;
  const auto n = std::min({cand.size(),
                           elastic.size(),
                           target.size(),
                           priority.size(),
                           handled.size()});
  const auto valid = [n](int c) { return c >= 0 && std::cmp_less(c, n); };
  const auto col_at = [](const std::vector<int>& cols, std::size_t t)
  { return t < cols.size() ? cols[t] : -1; };

  int rounded = 0;
  for (const auto& unit : units) {
    const auto nt = unit.status_cols.size();
    // Largest move of the elastic LP over the unit's u, v and w cells.
    double max_move = 0.0;
    for (std::size_t t = 0; t < nt; ++t) {
      for (const int c : {unit.status_cols[t],
                          col_at(unit.startup_cols, t),
                          col_at(unit.shutdown_cols, t)})
      {
        if (valid(c)) {
          const auto j = static_cast<std::size_t>(c);
          max_move = std::max(max_move, std::abs(elastic[j] - cand[j]));
        }
      }
    }
    if (max_move <= kMoveTol) {
      continue;
    }
    // Round u only: raised cells up, lowered cells down, the rest kept.
    std::vector<double> u(nt, 0.0);
    bool u_changed = false;
    for (std::size_t t = 0; t < nt; ++t) {
      const int c = unit.status_cols[t];
      if (!valid(c)) {
        continue;
      }
      const auto j = static_cast<std::size_t>(c);
      const double d = elastic[j] - cand[j];
      u[t] = (std::abs(d) > kMoveTol)
          ? repair_cell_target(cand[j], elastic[j], kMoveTol)
          : cand[j];
      u_changed = u_changed || std::abs(u[t] - cand[j]) > kIntTol;
    }
    if (!u_changed) {
      continue;  // only v / w moved: left to the per-cell rounding
    }
    ++rounded;
    const double prio = 2.0 + max_move;
    const auto set = [&](int c, double v)
    {
      if (valid(c)) {
        const auto j = static_cast<std::size_t>(c);
        target[j] = v;
        priority[j] = prio;
        handled[j] = 1;
      }
    };
    double prev = unit.initial_status;
    for (std::size_t t = 0; t < nt; ++t) {
      if (!valid(unit.status_cols[t])) {
        continue;
      }
      set(unit.status_cols[t], u[t]);
      set(col_at(unit.startup_cols, t), std::max(0.0, u[t] - prev));
      set(col_at(unit.shutdown_cols, t), std::max(0.0, prev - u[t]));
      prev = u[t];
    }
  }
  return rounded;
}

double resolve_repair_move_tol(std::optional<double> v) noexcept
{
  if (v.has_value() && std::isfinite(*v) && *v > 0.0) {
    return *v;
  }
  return k_default_repair_move_tol;
}

double repair_cell_target(double cand, double el, double move_tol) noexcept
{
  const double d = el - cand;
  if (std::abs(d) <= move_tol) {
    return cand;
  }
  return (d > 0.0) ? std::ceil(el - kIntTol) : std::floor(el + kIntTol);
}

bool widen_free_cells(const FlatLinearProblem& flat,
                      std::span<const char> is_int,
                      std::span<char> free_mask)
{
  // Longer rows (balances, reserve, inertia) tie the whole system together.
  constexpr std::size_t kShortRow = 64;
  if (flat.matbeg.empty()) {
    return false;
  }
  const CsrMatrix csr(flat);
  // Neighbours of the cells free on entry only: one row further per call.
  const std::vector<char> seed(free_mask.begin(), free_mask.end());
  bool grew = false;
  const auto n = std::min(
      {static_cast<std::size_t>(flat.ncols), is_int.size(), seed.size()});
  for (std::size_t j = 0; j < n; ++j) {
    if (seed[j] == 0) {
      continue;
    }
    const auto kb = static_cast<std::size_t>(flat.matbeg[j]);
    const auto ke = static_cast<std::size_t>(flat.matbeg[j + 1]);
    for (std::size_t k = kb; k < ke; ++k) {
      const auto i = static_cast<std::size_t>(flat.matind[k]);
      if (csr.length(i) > kShortRow) {
        continue;
      }
      for (std::size_t q = csr.beg[i]; q < csr.beg[i + 1]; ++q) {
        const auto c = static_cast<std::size_t>(csr.ind[q]);
        if (c < n && is_int[c] != 0 && free_mask[c] == 0) {
          free_mask[c] = 1;
          grew = true;
        }
      }
    }
  }
  return grew;
}

DiveOutput propagation_dive(const DiveInput& in)
{
  DiveOutput out;
  if (in.flat == nullptr || in.flat->matbeg.empty()) {
    out.values.assign(in.target.begin(), in.target.end());
    return out;
  }
  const auto& flat = *in.flat;
  const auto ncols = in.col_low.size();  // live LP (may exceed flat)
  const CsrMatrix csr(flat);

  DiveInput tuned = in;
  if (tuned.work_limit == 0) {
    tuned.work_limit = 200 * std::max<std::size_t>(csr.val.size(), 1);
  }
  Propagator prop(tuned, csr);

  // Root propagation: tighten the domains implied by the original bounds.
  prop.enqueue_all();
  (void)prop.propagate(/*drop_conflicts=*/true);

  // Fixing order: decreasing priority, ties by index (deterministic).
  std::vector<int> order(in.int_cols.begin(), in.int_cols.end());
  std::ranges::stable_sort(order,
                           [&](int a, int b)
                           {
                             return in.priority[static_cast<std::size_t>(a)]
                                 > in.priority[static_cast<std::size_t>(b)];
                           });

  std::vector<int> deferred;
  for (const int jj : order) {
    const auto j = static_cast<std::size_t>(jj);
    const double l = prop.lb(j);
    const double u = prop.ub(j);
    if (l == u) {
      ++out.forced;  // implied by earlier fixings (or fixed in the input)
      continue;
    }
    const double v = round_clamp(in.target[j], l, u);
    const std::size_t m = prop.mark();
    prop.fix(j, v);
    if (prop.propagate()) {
      ++out.fixed;
      continue;
    }
    prop.undo(m);
    // Alternatives: the other end of a binary domain, else v ± 1.
    bool placed = false;
    for (const double alt : {v + 1.0, v - 1.0}) {
      if (alt < l || alt > u) {
        continue;
      }
      prop.fix(j, alt);
      if (prop.propagate()) {
        placed = true;
        break;
      }
      prop.undo(m);
    }
    if (placed) {
      ++out.flipped;
    } else {
      deferred.push_back(jj);
    }
  }
  // Deferred cells: both values conflicted given the earlier fixings — set
  // the target blindly; the fixed-LP verify + repair stage handles them.
  for (const int jj : deferred) {
    const auto j = static_cast<std::size_t>(jj);
    if (prop.lb(j) == prop.ub(j)) {
      ++out.forced;
      continue;
    }
    prop.force(j, round_clamp(in.target[j], prop.lb(j), prop.ub(j)));
    ++out.deferred;
  }

  out.values.assign(in.target.begin(), in.target.end());
  for (const int jj : in.int_cols) {
    const auto j = static_cast<std::size_t>(jj);
    out.values[j] = prop.lb(j);
  }
  (void)ncols;
  out.ignored_rows = prop.ignored_count();
  out.budget_exhausted = prop.exhausted();
  out.work = prop.work();
  return out;
}

std::vector<int> violated_integer_rows(const FlatLinearProblem& flat,
                                       std::span<const double> row_low,
                                       std::span<const double> row_upp,
                                       std::span<const int> int_cols,
                                       std::span<const double> values,
                                       double infinity,
                                       double tol)
{
  std::vector<int> bad;
  if (flat.matbeg.empty()) {
    return bad;
  }
  const auto ncols = static_cast<std::size_t>(flat.ncols);
  const auto nrows = static_cast<std::size_t>(flat.nrows);
  std::vector<char> is_int(ncols, 0);
  for (const int j : int_cols) {
    if (std::cmp_less(j, ncols)) {
      is_int[static_cast<std::size_t>(j)] = 1;
    }
  }
  std::vector<double> act(nrows, 0.0);
  std::vector<char> has_cont(nrows, 0);
  std::vector<char> has_any(nrows, 0);
  for (std::size_t j = 0; j < ncols; ++j) {
    const auto kb = static_cast<std::size_t>(flat.matbeg[j]);
    const auto ke = static_cast<std::size_t>(flat.matbeg[j + 1]);
    for (std::size_t k = kb; k < ke; ++k) {
      const auto i = static_cast<std::size_t>(flat.matind[k]);
      if (flat.matval[k] == 0.0) {
        continue;
      }
      has_any[i] = 1;
      if (is_int[j] == 0) {
        has_cont[i] = 1;
      } else {
        act[i] += flat.matval[k] * values[j];
      }
    }
  }
  for (std::size_t i = 0; i < nrows; ++i) {
    if (has_any[i] == 0 || has_cont[i] != 0) {
      continue;
    }
    const double lo = (i < row_low.size()) ? row_low[i] : -infinity;
    const double up = (i < row_upp.size()) ? row_upp[i] : infinity;
    if ((up < infinity && act[i] > up + (tol * std::max(1.0, std::abs(up))))
        || (lo > -infinity
            && act[i] < lo - (tol * std::max(1.0, std::abs(lo)))))
    {
      bad.push_back(static_cast<int>(i));
    }
  }
  return bad;
}

std::map<std::string, int> row_families(const LinearInterface& li,
                                        std::span<const int> rows)
{
  std::map<std::string, int> fam;
  for (const int r : rows) {
    const auto* lbl = li.row_label_at(RowIndex {r});
    if (lbl != nullptr) {
      ++fam[std::string {lbl->class_name} + ":"
            + std::string {lbl->constraint_name}];
    } else {
      ++fam["unlabeled"];
    }
  }
  return fam;
}

bool mip_start_stop_requested() noexcept
{
  return ProcessControl::instance().stop_requested()
      || solver_interrupt_requested();
}

namespace
{

/// Whether `opts` is a barrier solve WITHOUT crossover whose non-optimal
/// result is re-decided by one barrier + primal crossover re-solve.
[[nodiscard]] bool retry_with_crossover(const SolverOptions& opts) noexcept
{
  return opts.algorithm == LPAlgo::barrier
      && opts.crossover == CrossoverMode::none && !opts.force_barrier_crossover;
}

/// TEST-ONLY: `GTOPT_TEST_FORCE_ELASTIC_UNCLEAR=1` makes an elastic LP (and
/// the LP relaxation) solved by barrier without crossover count as not optimal
/// (a real one needs numerical trouble).  Read fresh on every call.
[[nodiscard]] bool test_force_elastic_unclear() noexcept
{
#ifdef GTOPT_TEST_HOOKS
  const char* const v = std::getenv("GTOPT_TEST_FORCE_ELASTIC_UNCLEAR");
  return v != nullptr && v[0] == '1';
#else
  return false;  // test hooks compiled out (GTOPT_TEST_HOOKS, Release)
#endif
}

/// Resolve one MIP-start LP; a barrier solve without `advanced_basis` is
/// COLD: the start resident from the previous solve (the verify's interior
/// point, a basis) is dropped first.  CPLEX's default ADVIND = 1 otherwise
/// skips presolve and barrier and crosses over from that point on the
/// unpresolved model; HiGHS skips presolve when a basis is resident.
[[nodiscard]] std::expected<int, Error> resolve_mip_start_lp(
    LinearInterface& li, const SolverOptions& opts)
{
  if (!opts.advanced_basis
      && (opts.algorithm == LPAlgo::barrier || opts.force_barrier_crossover))
  {
    li.clear_basis();
  }
  return li.resolve(opts);
}

/// `opts` with the forced cold barrier + primal crossover (the options the
/// MIP-start LPs used before the no-crossover default).
[[nodiscard]] SolverOptions with_forced_crossover(SolverOptions opts)
{
  opts.algorithm = LPAlgo::barrier;
  opts.crossover = CrossoverMode::primal;
  opts.force_barrier_crossover = true;
  opts.advanced_basis = false;
  return opts;
}

}  // namespace

std::expected<int, Error> solve_relaxation_lp(LinearInterface& li,
                                              const SolverOptions& opts)
{
  if (!retry_with_crossover(opts)) {
    return li.resolve(opts);
  }
  SolverOptions first = opts;
  first.max_fallbacks = 0;
  const auto t0 = std::chrono::steady_clock::now();
  auto rr = li.resolve(first);
  if (rr.has_value() && li.is_optimal() && !test_force_elastic_unclear()) {
    return rr;
  }
  const std::chrono::duration<double> dt =
      std::chrono::steady_clock::now() - t0;
  if (mip_start_stop_requested()
      || stopped_by_time_limit(dt.count(), opts.time_limit))
  {
    return rr;
  }
  SPDLOG_INFO(
      "MIP-start: LP relaxation: barrier without crossover ended not optimal "
      "({:.1f}s); re-solving with barrier + primal crossover",
      dt.count());
  return resolve_mip_start_lp(li, with_forced_crossover(opts));
}

FixedLpResult solve_fixed_integer_lp(LinearInterface& li,
                                     std::span<const int> int_cols,
                                     std::span<const double> candidate,
                                     const SolverOptions& opts,
                                     bool unclear_retry,
                                     double accept_primal_tol)
{
  FixedLpResult res;
  const auto n = int_cols.size();
  if (n == 0) {
    return res;
  }
  const auto lo = li.get_col_low_raw();
  const auto up = li.get_col_upp_raw();
  std::vector<double> old_lo(n);
  std::vector<double> old_up(n);
  std::vector<ColIndex> idx(n);
  std::vector<char> lu(n, 'B');
  std::vector<double> vals(n);
  for (std::size_t k = 0; k < n; ++k) {
    const auto j = static_cast<std::size_t>(int_cols[k]);
    old_lo[k] = lo[j];
    old_up[k] = up[j];
    idx[k] = ColIndex {int_cols[k]};
    vals[k] = round_clamp(candidate[j], old_lo[k], old_up[k]);
  }
  // Restore the original integer-column bounds on every exit (also an
  // exception out of the solve or the solution read-back).
  std::vector<ColIndex> ridx;
  std::vector<char> rlu;
  std::vector<double> rvals;
  ridx.reserve(2 * n);
  rlu.reserve(2 * n);
  rvals.reserve(2 * n);
  for (std::size_t k = 0; k < n; ++k) {
    ridx.push_back(idx[k]);
    rlu.push_back('L');
    rvals.push_back(old_lo[k]);
    ridx.push_back(idx[k]);
    rlu.push_back('U');
    rvals.push_back(old_up[k]);
  }
  li.set_col_bounds_raw(idx, lu, vals);
  const ScopeExit restore_bounds {[&]
                                  { li.set_col_bounds_raw(ridx, rlu, rvals); }};

  // Status classification (see the header): optimal ⇒ feasible; proven
  // primal infeasible ⇒ infeasible; any other status of a barrier solve
  // WITHOUT crossover (an interior point that missed its tolerances) ⇒ one
  // re-solve with barrier + primal crossover decides.
  const auto solve_once = [&](const SolverOptions& o, bool& infeasible)
  {
    infeasible = false;
    try {
      const auto rr = resolve_mip_start_lp(li, o);
      if (rr.has_value() && li.is_optimal()) {
        return true;
      }
      infeasible = li.is_prim_infeasible();
    } catch (const std::exception& e) {
      SPDLOG_WARN("MIP-start[dive]: fixed-integer LP solve threw: {}",
                  e.what());
    }
    return false;
  };
  bool infeasible = false;
  bool ok = solve_once(opts, infeasible);
  if (!ok && !infeasible) {
    const auto [scode, sname] = li.raw_solver_status();
    if (const auto q = li.solution_quality()) {
      SPDLOG_INFO(
          "MIP-start[dive]: fixed-integer LP quality: status {} ({}): primal "
          "infeas {:.3g} (scaled {:.3g}), dual infeas {:.3g} (scaled "
          "{:.3g}), comp slack {:.3g}, max|x| {:.3g}, max|pi| {:.3g}, "
          "obj {:.10g}",
          scode,
          sname,
          q->primal_infeas,
          q->scaled_primal_infeas,
          q->dual_infeas,
          q->scaled_dual_infeas,
          q->comp_slack.value_or(-1.0),
          q->max_x,
          q->max_pi.value_or(-1.0),
          q->obj);
    } else {
      SPDLOG_INFO(
          "MIP-start[dive]: fixed-integer LP status {} ({}), "
          "no quality available",
          scode,
          sname);
    }
    if (accept_primal_tol > 0.0) {
      const auto q = li.solution_quality();
      // Relative to the largest primal value: a stalled-but-feasible point
      // (CEN week: 5.9e-5 over max|x| 1.8e6 = 3e-11) versus a diverged one
      // on an infeasible LP (3.2e4 over 1.2e6 = 3e-2).  A barrier that
      // diverges also inflates max|x|, hence the cap and the
      // complementarity test of `fixed_lp_point_acceptable`.
      if (q && fixed_lp_point_acceptable(*q, accept_primal_tol)) {
        SPDLOG_INFO(
            "MIP-start[dive]: fixed-integer LP: barrier without crossover "
            "ended neither optimal nor proven infeasible, but its point is "
            "primal feasible (max infeasibility {:.3g} <= {:.3g} x max|x| "
            "{:.3g}): accepted as a feasible start",
            q->primal_infeas,
            accept_primal_tol,
            q->max_x);
        ok = true;
        res.accepted_by_quality = true;
      }
    }
  }
  if (!ok && mip_start_stop_requested()) {
    // An interrupted solve is no verdict on the candidate: no retry.
    SPDLOG_INFO(
        "MIP-start[dive]: fixed-integer LP interrupted on request (not "
        "classified)");
    res.interrupted = true;
    return res;
  }
  if (!ok && !infeasible && retry_with_crossover(opts) && !unclear_retry) {
    SPDLOG_INFO(
        "MIP-start[dive]: fixed-integer LP: barrier without crossover "
        "ended neither optimal nor proven infeasible; taken as not "
        "feasible, repairing (dive.verify_unclear_retry = true re-solves "
        "with crossover instead)");
    res.unclear = true;
    return res;
  }
  if (!ok && !infeasible && retry_with_crossover(opts)) {
    SPDLOG_INFO(
        "MIP-start[dive]: fixed-integer LP: barrier without crossover "
        "ended neither optimal nor proven infeasible; re-solving with "
        "barrier + primal crossover");
    ok = solve_once(with_forced_crossover(opts), infeasible);
  }
  if (ok) {
    res.feasible = true;
    res.obj = li.get_obj_value();
    const auto sol = li.get_col_sol_raw();
    res.solution.assign(sol.begin(), sol.end());
    res.basis = li.get_basis();
    if (!res.accepted_by_quality) {
      const auto dual = li.get_row_dual_raw();
      const auto cost = li.get_col_cost_raw();
      if (dual.size() == static_cast<std::size_t>(li.get_numrows())
          && cost.size() == res.solution.size())
      {
        res.duals = FixedLpDuals {
            .row_dual = {dual.begin(), dual.end()},
            .col_cost = {cost.begin(), cost.end()},
            .obj_raw = li.get_obj_value_raw(),
        };
      }
    }
  }
  return res;
}

SolverOptions elastic_lp_options(SolverOptions lp_opts,
                                 const MipStartDive& dopts)
{
  switch (dopts.elastic_algorithm.value_or(
      DefaultRef<LPAlgo> {"monolithic.mip-start.dive", "elastic-algorithm"}))
  {
    case LPAlgo::primal:
      lp_opts.algorithm = LPAlgo::primal;
      break;
    case LPAlgo::dual:
      lp_opts.algorithm = LPAlgo::dual;
      break;
    case LPAlgo::default_algo:
    case LPAlgo::last_algo:
      lp_opts.algorithm = LPAlgo::default_algo;
      lp_opts.advanced_basis = false;
      break;
    case LPAlgo::automatic:
      // The solver's own method choice, cold like default_algo.
      lp_opts.algorithm = LPAlgo::automatic;
      lp_opts.advanced_basis = false;
      break;
    case LPAlgo::barrier:
      // Cold barrier.  A warm primal simplex re-optimises the whole
      // relaxation for the new objective: on the CEN PCP week (1.5 M
      // columns) that took more than 30 min per round.  The repair reads
      // only the column values, so by default no crossover
      // (`elastic_crossover` unset / false): on the daily weekly UC the
      // forced primal crossover of the MIP-start LPs ran a devex cleanup of
      // more than 50 min.  `elastic_crossover = true`: forced barrier +
      // primal crossover (vertex solution), the previous behaviour.
      lp_opts.algorithm = LPAlgo::barrier;
      lp_opts.advanced_basis = false;
      if (dopts.elastic_crossover.value_or(DefaultRef<Bool> {
              "monolithic.mip-start.dive", "elastic-crossover"}))
      {
        // Forced crossover: an inherited `crossover = none` (the case's
        // relax options) must not switch it off again.
        lp_opts.crossover = CrossoverMode::primal;
        lp_opts.force_barrier_crossover = true;
      } else {
        lp_opts.crossover = CrossoverMode::none;
        lp_opts.force_barrier_crossover = false;
      }
      break;
  }
  return lp_opts;
}

SolverOptions make_verify_lp_options(SolverOptions relax_opts,
                                     const MipStartDive& dopts)
{
  // No algorithm-fallback ladder, no .prm (the method is chosen here).  The
  // fixed-integer LP is solved COLD: with every integer fixed, presolve
  // removes most of the model, whereas a warm dual simplex from the
  // relaxation basis cannot presolve and, on a weekly UC with ~10^5
  // binaries, needs tens of thousands of iterations.
  SolverOptions opts = std::move(relax_opts);
  opts.max_fallbacks = 0;
  opts.param_file.reset();
  opts.advanced_basis = false;
  if (dopts.verify_crossover.value_or(
          DefaultRef<Bool> {"monolithic.mip-start.dive", "verify-crossover"}))
  {
    // Previous behaviour: dual simplex overridden by the forced barrier +
    // primal crossover (vertex solution).  The crossover is set explicitly:
    // a case whose `mip_start.relax.solver_options.crossover` is `none`
    // (gtopt-daily writes it) passed `none` on to this verify LP, and CPLEX
    // then skipped the forced crossover (SolutionType NONBASIC), leaving no
    // basis for `reuse_verify_basis`.
    opts.algorithm = LPAlgo::dual;
    opts.crossover = CrossoverMode::primal;
    opts.force_barrier_crossover = true;
  } else {
    // Barrier, no crossover: the verify reads the status, the objective
    // and the primal only.
    opts.algorithm = LPAlgo::barrier;
    opts.crossover = CrossoverMode::none;
    opts.force_barrier_crossover = false;
  }
  return opts;
}

SolverOptions make_polish_lp_options(SolverOptions relax_opts, LPAlgo algo)
{
  SolverOptions opts = std::move(relax_opts);
  opts.max_fallbacks = 0;
  opts.param_file.reset();
  opts.algorithm = algo;
  if (polish_uses_basis(algo)) {
    opts.advanced_basis = true;
    opts.crossover = CrossoverMode::none;
    opts.force_barrier_crossover = false;
  } else if (algo == LPAlgo::barrier) {
    opts.advanced_basis = false;
    opts.crossover = CrossoverMode::automatic;
    opts.force_barrier_crossover = true;
  } else {
    opts.advanced_basis = false;
  }
  return opts;
}

std::vector<double> solve_elastic_lp(LinearInterface& li,
                                     std::span<const int> int_cols,
                                     std::span<const double> candidate,
                                     double penalty,
                                     const SolverOptions& opts,
                                     ElasticLpStats* stats,
                                     double accept_primal_tol,
                                     std::span<const char> held)
{
  const auto obj = li.get_obj_coeff();
  const std::vector<double> orig(obj.begin(), obj.end());
  // penalty > 0: original objective + penalty·deviation.  penalty <= 0: a
  // PURE feasibility LP (deviation only, unit weights) — far better
  // conditioned, and from the relaxation basis it starts primal feasible.
  std::vector<double> mod =
      (penalty > 0.0) ? orig : std::vector<double>(orig.size(), 0.0);
  const double w = (penalty > 0.0) ? penalty : 1.0;
  const auto lo = li.get_col_low_raw();
  const auto up = li.get_col_upp_raw();
  std::vector<ColIndex> hold_idx;
  std::vector<double> hold_vals;
  std::vector<ColIndex> free_idx;
  std::vector<char> free_lu;
  std::vector<double> free_vals;
  for (const int jj : int_cols) {
    const auto j = static_cast<std::size_t>(jj);
    const double v = candidate[j];
    if (j < held.size() && held[j] != 0) {
      hold_idx.emplace_back(jj);
      hold_vals.push_back(round_clamp(v, lo[j], up[j]));
      free_idx.insert(free_idx.end(), 2, ColIndex {jj});
      free_lu.insert(free_lu.end(), {'L', 'U'});
      free_vals.insert(free_vals.end(), {lo[j], up[j]});
      continue;
    }
    // Linear |x − v| for a candidate at a bound: push toward that bound.
    if (v <= lo[j] + 0.5) {
      mod[j] += w;
    } else if (v >= up[j] - 0.5) {
      mod[j] -= w;
    }
  }
  if (!hold_idx.empty()) {
    const std::vector<char> hold_lu(hold_idx.size(), 'B');
    li.set_col_bounds_raw(hold_idx, hold_lu, hold_vals);
  }
  li.set_obj_coeffs_raw(mod);
  // Restore the objective and the bounds on every exit.
  const ScopeExit restore_obj {[&]
                               {
                                 li.set_obj_coeffs_raw(orig);
                                 if (!free_idx.empty()) {
                                   li.set_col_bounds_raw(
                                       free_idx, free_lu, free_vals);
                                 }
                               }};
  // Status: optimal (CPLEX OPTIMAL_INFEAS too, under accept_optimal_infeas)
  // ⇒ use the column values.  Any other result of a barrier solve WITHOUT
  // crossover ⇒ one re-solve with barrier + primal crossover decides (the
  // elastic LP is feasible by construction, so no infeasibility verdict is
  // trusted from an interior point) — unless the solve was stopped by its
  // time limit: that limit keeps the MIP's time, and a retry would double it.
  std::vector<double> sol;
  ElasticLpStats local;
  ElasticLpStats& st = (stats != nullptr) ? *stats : local;
  st = {};
  const auto solve_once = [&](const SolverOptions& o)
  {
    ++st.solves;
    const auto t0 = std::chrono::steady_clock::now();
    const auto timed_out = [&]
    {
      const std::chrono::duration<double> dt =
          std::chrono::steady_clock::now() - t0;
      return stopped_by_time_limit(dt.count(), o.time_limit);
    };
    try {
      const auto rr = resolve_mip_start_lp(li, o);
      const bool unclear =
          retry_with_crossover(o) && test_force_elastic_unclear();
      if (rr.has_value() && li.is_optimal() && !unclear) {
        const auto s = li.get_col_sol_raw();
        sol.assign(s.begin(), s.end());
        return true;
      }
    } catch (const std::exception& e) {
      SPDLOG_WARN("MIP-start[dive]: elastic LP solve threw: {}", e.what());
    }
    st.timed_out = timed_out();
    return false;
  };
  // The primal of an unclear barrier point, when its measured violation is
  // within the tolerance: the repair needs nothing else.
  const auto take_acceptable_point = [&]
  {
    if (!(accept_primal_tol > 0.0)) {
      return false;
    }
    const auto q = li.solution_quality();
    if (!q || !fixed_lp_point_acceptable(*q, accept_primal_tol)) {
      return false;
    }
    const auto s = li.get_col_sol_raw();
    if (s.size() != orig.size()) {
      return false;
    }
    SPDLOG_INFO(
        "MIP-start[dive]: elastic LP: barrier without crossover ended not "
        "optimal, but its point is primal feasible (max infeasibility {:.3g} "
        "<= {:.3g} x max|x| {:.3g}): used for the repair",
        q->primal_infeas,
        accept_primal_tol,
        q->max_x);
    sol.assign(s.begin(), s.end());
    st.accepted_by_quality = true;
    return true;
  };
  if (!solve_once(opts) && !mip_start_stop_requested()
      && retry_with_crossover(opts))
  {
    if (!st.timed_out && take_acceptable_point()) {
      return sol;
    }
    if (st.timed_out) {
      SPDLOG_INFO(
          "MIP-start[dive]: elastic LP stopped by its time limit ({:.0f}s); "
          "not re-solved with crossover",
          opts.time_limit.value_or(0.0));
      return sol;
    }
    SPDLOG_INFO(
        "MIP-start[dive]: elastic LP: barrier without crossover ended not "
        "optimal; re-solving with barrier + primal crossover");
    (void)solve_once(with_forced_crossover(opts));
  }
  return sol;
}

namespace
{

/// Push the dive's progress lines out of the async logger now: the stage can
/// run for minutes on a large UC before the MIP solve, and an interrupted run
/// must not lose its diagnosis.
void flush_log()
{
  flush_default_logger_best_effort(log_phase_flush_timeout);
}

/// "<n>s" for an elastic LP time limit, "none" when unset.
[[nodiscard]] std::string elastic_time_limit_text(std::optional<double> tl)
{
  return tl.has_value() ? std::format("{:.0f}s", *tl) : std::string {"none"};
}

/// Log `rows` grouped by label family (top entries only).
void log_families(const LinearInterface& li,
                  std::span<const int> rows,
                  std::string_view what)
{
  if (rows.empty()) {
    SPDLOG_INFO("MIP-start[dive]: {}: 0 violated pure-integer rows", what);
    return;
  }
  const auto fam = row_families(li, rows);
  std::vector<std::pair<std::string, int>> v(fam.begin(), fam.end());
  std::ranges::sort(
      v, [](const auto& a, const auto& b) { return a.second > b.second; });
  std::string s;
  const std::size_t n = std::min<std::size_t>(v.size(), 8);
  for (std::size_t k = 0; k < n; ++k) {
    s += std::format("{}{}={}", (k == 0) ? "" : ", ", v[k].first, v[k].second);
  }
  SPDLOG_INFO("MIP-start[dive]: {}: {} violated pure-integer rows ({})",
              what,
              rows.size(),
              s);
}

/// The bounded repair sub-MIP: free the `free_mask` integer cells, fix the
/// rest at `candidate`, restore integrality, solve with `opts` (time-limited),
/// read the incumbent back, then re-relax.  @return the incumbent's dense
/// raw values (may be empty / stale when the sub-MIP found nothing — the
/// caller verifies with the fixed LP anyway).  @p infeasible: the backend
/// proved that the free cells hold no feasible start.
[[nodiscard]] std::vector<double> solve_repair_sub_mip(
    LinearInterface& li,
    std::span<const int> int_cols,
    std::span<const double> candidate,
    std::span<const char> free_mask,
    const SolverOptions& opts,
    bool& infeasible)
{
  infeasible = false;
  const auto lo = li.get_col_low_raw();
  const auto up = li.get_col_upp_raw();
  std::vector<ColIndex> idx;
  std::vector<char> lu;
  std::vector<double> vals;
  std::vector<ColIndex> ridx;
  std::vector<char> rlu;
  std::vector<double> rvals;
  for (const int jj : int_cols) {
    const auto j = static_cast<std::size_t>(jj);
    if (free_mask[j] != 0) {
      continue;
    }
    idx.emplace_back(jj);
    lu.push_back('B');
    vals.push_back(round_clamp(candidate[j], lo[j], up[j]));
    ridx.emplace_back(jj);
    rlu.push_back('L');
    rvals.push_back(lo[j]);
    ridx.emplace_back(jj);
    rlu.push_back('U');
    rvals.push_back(up[j]);
  }
  li.set_col_bounds_raw(idx, lu, vals);
  // Undo the fixings and re-relax on every exit (the dive runs on the
  // relaxed LP; an exception must not leave integers fixed or restored).
  const ScopeExit undo {[&]
                        {
                          li.set_col_bounds_raw(ridx, rlu, rvals);
                          (void)li.relax_integers();
                        }};
  li.restore_integers(int_cols);
  std::vector<double> sol;
  try {
    const auto rr = li.resolve(opts);
    (void)rr;  // a time-limited sub-MIP is rarely "optimal"; verify instead
    infeasible = li.is_prim_infeasible();
    const auto s = li.get_col_sol_raw();
    // An interrupted sub-MIP's incumbent is not read (the caller stops).
    if (!mip_start_stop_requested() && s.size() == candidate.size()) {
      sol.assign(s.begin(), s.end());
    }
  } catch (const std::exception& e) {
    SPDLOG_WARN("MIP-start[dive]: repair sub-MIP threw: {}", e.what());
  }
  return sol;
}

}  // namespace

std::optional<std::vector<double>> dive_mip_start(MipStartContext& ctx,
                                                  DiveSummary& summary)
{
  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  const auto secs = [&]
  { return std::chrono::duration<double>(clock::now() - t0).count(); };

  // A stop request ends the stage at once with no start (never "infeasible",
  // never another solve): the MIP solve that follows sees the stop.
  const auto stopped = [&](std::string_view where)
  {
    if (!mip_start_stop_requested()) {
      return false;
    }
    summary.interrupted = true;
    summary.verified = false;
    SPDLOG_WARN(
        "MIP-start[dive]: stop requested ({}); abandoning the MIP start "
        "({:.1f}s)",
        where,
        secs());
    return true;
  };
  if (stopped("before the dive")) {
    return std::nullopt;
  }

  auto& li = ctx.li;
  const auto sol0 =
      ctx.relax_sol.empty() ? li.get_col_sol_raw() : ctx.relax_sol;
  if (sol0.empty()) {
    return std::nullopt;
  }
  const std::vector<double> relax(sol0.begin(), sol0.end());
  const auto ncols = relax.size();
  const auto lo_span = li.get_col_low_raw();
  const auto up_span = li.get_col_upp_raw();
  const std::vector<double> col_lo(lo_span.begin(), lo_span.end());
  const std::vector<double> col_up(up_span.begin(), up_span.end());
  const auto rl_span = li.get_row_low_raw();
  const auto ru_span = li.get_row_upp_raw();
  const std::vector<double> row_lo(rl_span.begin(), rl_span.end());
  const std::vector<double> row_up(ru_span.begin(), ru_span.end());
  const auto& dopts = ctx.opts.dive;
  const double threshold = ctx.opts.round.threshold.value_or(
      DefaultRef<Real> {"monolithic.mip-start.round", "threshold"});
  const double infinity = li.infinity();

  // Targets: the threshold-rounded relaxation (+ an external seed overlay);
  // priority: relaxation confidence (integral cells first).
  std::vector<double> target = relax;
  std::vector<double> priority(ncols, 0.0);
  for (const int jj : ctx.int_cols) {
    const auto j = static_cast<std::size_t>(jj);
    target[j] =
        detail::round_with_threshold(relax[j], threshold, col_lo[j], col_up[j]);
    const double frac = relax[j] - std::floor(relax[j]);
    priority[j] = std::abs(frac - 0.5) * 2.0;
  }
  // External seed overlay (clamped to the column bounds; one summary log).
  (void)detail::apply_commitment_seed(ctx, target, "dive");

  const FlatLinearProblem* flat = ctx.flat_lp;
  const bool have_flat = flat != nullptr && !flat->matbeg.empty()
      && std::cmp_less_equal(flat->ncols, ncols);
  if (!have_flat) {
    SPDLOG_INFO(
        "MIP-start[dive]: no usable flat LP ({}) — dive degrades to round + "
        "domain rules",
        (flat == nullptr) ? "not retained" : "column mismatch");
  }
  const bool propagate = have_flat
      && dopts.propagate.value_or(
          DefaultRef<Bool> {"monolithic.mip-start.dive", "propagate"});
  summary.propagated = propagate;

  if (have_flat) {
    const auto bad = violated_integer_rows(
        *flat, row_lo, row_up, ctx.int_cols, target, infinity);
    summary.violated_int_rows_rounded = static_cast<int>(bad.size());
    log_families(li, bad, "plain rounding");
  }

  const auto run_dive =
      [&](std::span<const double> tgt, std::span<const double> prio)
  {
    if (!propagate) {
      // No matrix: legacy round + domain rules on the target.
      std::vector<double> cand(tgt.begin(), tgt.end());
      const DomainRulePipeline pipeline =
          make_default_domain_rules(ctx.opts.domain_rules);
      (void)pipeline.apply(cand,
                           DomainRuleContext {
                               .commitments = ctx.commitments,
                               .injections = ctx.injections,
                               .col_lower = col_lo,
                               .col_upper = col_up,
                           });
      return cand;
    }
    const DiveInput in {
        .flat = flat,
        .col_low = col_lo,
        .col_upp = col_up,
        .row_low = row_lo,
        .row_upp = row_up,
        .int_cols = ctx.int_cols,
        .target = tgt,
        .priority = prio,
        .infinity = infinity,
    };
    auto out = propagation_dive(in);
    SPDLOG_INFO(
        "MIP-start[dive]: dive fixed={} flipped={} forced={} deferred={} "
        "ignored_rows={} work={}{} ({:.1f}s)",
        out.fixed,
        out.flipped,
        out.forced,
        out.deferred,
        out.ignored_rows,
        out.work,
        out.budget_exhausted ? " (work budget exhausted)" : "",
        secs());
    return std::move(out.values);
  };

  std::vector<double> cand = run_dive(target, priority);
  summary.first_candidate = cand;
  if (have_flat) {
    const auto bad = violated_integer_rows(
        *flat, row_lo, row_up, ctx.int_cols, cand, infinity);
    summary.violated_int_rows_dive = static_cast<int>(bad.size());
    log_families(li, bad, "after dive");
  }
  flush_log();

  if (stopped("after the dive")) {
    return std::nullopt;
  }
  if (!dopts.verify.value_or(
          DefaultRef<Bool> {"monolithic.mip-start.dive", "verify"}))
  {
    return cand;
  }

  // LP options of the elastic solves: no algorithm-fallback ladder, no
  // .prm (the method is chosen here, per solve).
  SolverOptions elastic_base = ctx.relax_opts;
  elastic_base.max_fallbacks = 0;
  elastic_base.param_file.reset();
  elastic_base.algorithm = LPAlgo::dual;
  SolverOptions elastic_opts =
      elastic_lp_options(std::move(elastic_base), dopts);
  // Its own budget (`dive.elastic_time_limit`), not the relaxation's whole
  // `time_limit`: a stalled elastic solve must not eat the MIP's time.
  elastic_opts.time_limit = repair_elastic_lp_time_limit(
      dopts.elastic_time_limit, ctx.relax_seconds, elastic_opts.time_limit);
  // The fixed-integer verify LP (also the sub-MIP's): cold barrier, without
  // crossover unless `dive.verify_crossover` (make_verify_lp_options).
  const SolverOptions lp_opts = make_verify_lp_options(ctx.relax_opts, dopts);
  // Elastic-LP moves at or below this are the barrier's residual, not a
  // repair (`dive.repair_move_tol`).
  const double move_tol = resolve_repair_move_tol(dopts.repair_move_tol);

  // Unset penalty ⇒ pure-feasibility elastic LP (see solve_elastic_lp).
  const double penalty = dopts.penalty.value_or(0.0);

  // The relaxation's optimal basis: re-installed before every elastic
  // solve, for which it is primal feasible (warm primal, no phase 1, with
  // `elastic_algorithm = primal`; a cold barrier ignores it).  Backends
  // without basis I/O return nullopt and simply warm-start from their last
  // basis.
  const auto relax_basis = li.get_basis();
  const auto reset_basis = [&]
  {
    if (relax_basis.has_value()) {
      (void)li.set_basis(*relax_basis);
    }
  };

  // `dive.polish_vertex`: the verified (barrier) start re-solved once by a
  // warm dual simplex from the relaxation basis; an optimal vertex replaces
  // it.  Without a relaxation basis (backend without basis I/O) the polish
  // is skipped: a cold dual simplex is what the verify avoids.
  const bool want_polish = dopts.polish_vertex.value_or(
      DefaultRef<Bool> {"monolithic.mip-start.dive", "polish-vertex"});
  const auto polish_algo = dopts.polish_algorithm.value_or(
      DefaultRef<LPAlgo> {"monolithic.mip-start.dive", "polish-algorithm"});
  const auto polish = [&](std::vector<double> verified) -> std::vector<double>
  {
    if (!want_polish) {
      return verified;
    }
    const bool warm = polish_uses_basis(polish_algo);
    if (warm && !relax_basis.has_value()) {
      SPDLOG_INFO(
          "MIP-start[dive]: vertex polish skipped: no relaxation basis");
      return verified;
    }
    const auto t0 = std::chrono::steady_clock::now();
    if (warm) {
      reset_basis();
    }
    auto px = solve_fixed_integer_lp(
        li,
        ctx.int_cols,
        verified,
        make_polish_lp_options(ctx.relax_opts, polish_algo));
    const double dt =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
            .count();
    summary.polish_seconds = dt;
    if (px.feasible && !px.interrupted) {
      summary.vertex = true;
      summary.start_obj = px.obj;
      // The polished vertex carries a basis (the barrier verify, without
      // crossover, has none): it is the one `reuse_verify_basis` reuses.
      if (px.basis.has_value()) {
        summary.verify_basis = std::move(px.basis);
      }
      // The duals always follow the returned primal.
      summary.verify_duals = std::move(px.duals);
      SPDLOG_INFO("MIP-start[dive]: vertex polish ({}{}): obj={} ({:.1f}s)",
                  warm ? "warm " : "cold ",
                  enum_name(polish_algo),
                  confidential_value(px.obj.value_or(0.0), 10),
                  dt);
      return std::move(px.solution);
    }
    SPDLOG_WARN(
        "MIP-start[dive]: vertex polish did not end optimal ({:.1f}s); "
        "keeping the barrier start",
        dt);
    return verified;
  };

  const int rounds =
      std::max(0,
               static_cast<int>(dopts.repair_rounds.value_or(DefaultRef<Int> {
                   "monolithic.mip-start.dive", "repair-rounds"})));
  std::vector<char> trouble(ncols, 0);
  bool any_trouble = false;
  // Integer cells the elastic LP must leave at the candidate (empty = none).
  std::vector<char> held;
  /// How the repair rounds ended: `done` = the stage is over with `start`
  /// (none after a stop request), else no feasible start yet.
  struct RoundsEnd
  {
    bool done {false};
    std::optional<std::vector<double>> start {};
  };
  // Verify `cand`; while it is infeasible, move it by the elastic LP.
  const auto repair_loop = [&] -> RoundsEnd
  {
    for (int r = 0;; ++r) {
      auto fx = solve_fixed_integer_lp(
          li,
          ctx.int_cols,
          cand,
          lp_opts,
          ctx.opts.dive.verify_unclear_retry.value_or(DefaultRef<Bool> {
              "monolithic.mip-start.dive", "verify-unclear-retry"}),
          ctx.opts.dive.verify_accept_tol.value_or(
              dive_default_verify_accept_tol));
      if (fx.interrupted || stopped("fixed-integer LP")) {
        summary.interrupted = true;
        return RoundsEnd {.done = true};
      }
      if (fx.feasible) {
        summary.verified = true;
        summary.start_obj = fx.obj;
        summary.verify_basis = std::move(fx.basis);
        summary.verify_duals = std::move(fx.duals);
        SPDLOG_INFO(
            "MIP-start[dive]: start VERIFIED feasible after {} repair round(s) "
            "— fixed-integer LP obj={} ({:.1f}s)",
            r,
            confidential_value(fx.obj.value_or(0.0), 10),
            secs());
        return RoundsEnd {.done = true,
                          .start = polish(std::move(fx.solution))};
      }
      SPDLOG_INFO(
          "MIP-start[dive]: fixed-integer LP infeasible (round {}, {:.1f}s)",
          r,
          secs());
      flush_log();
      if (r >= rounds) {
        return RoundsEnd {};
      }
      ++summary.repair_rounds;
      summary.elastic_time_limit = elastic_opts.time_limit;
      reset_basis();
      const auto el = solve_elastic_lp(li,
                                       ctx.int_cols,
                                       cand,
                                       penalty,
                                       elastic_opts,
                                       /*stats=*/nullptr,
                                       ctx.opts.dive.verify_accept_tol.value_or(
                                           dive_default_verify_accept_tol),
                                       held);
      if (stopped("elastic repair LP")) {
        return RoundsEnd {.done = true};
      }
      if (el.size() != ncols) {
        SPDLOG_WARN(
            "MIP-start[dive]: elastic LP failed (time_limit {}); stopping "
            "repair ({:.1f}s)",
            elastic_time_limit_text(elastic_opts.time_limit),
            secs());
        return RoundsEnd {};
      }
      int moved = 0;
      // Largest shift the elastic LP asked for, BEFORE any rounding: a unit
      // pulled from 1 to 0.7 rounds back to 1 (`moved` stays 0) although the
      // candidate is not feasible.
      double max_shift = 0.0;
      // `dive.repair_by_unit` (default): commitment units are rounded as a
      // whole (u rounded, v / w derived), the other cells per cell below.
      std::vector<char> by_unit(ncols, 0);
      int units_rounded = 0;
      if (dopts.repair_by_unit.value_or(
              DefaultRef<Bool> {"monolithic.mip-start.dive", "repair-by-unit"}))
      {
        units_rounded = unit_repair_targets(
            ctx.commitments, cand, el, target, priority, by_unit, move_tol);
      }
      for (const int jj : ctx.int_cols) {
        const auto j = static_cast<std::size_t>(jj);
        const double d = el[j] - cand[j];
        max_shift = std::max(max_shift, std::abs(d));
        if (by_unit[j] != 0) {
          if (std::abs(target[j] - cand[j]) > kIntTol) {
            trouble[j] = 1;
            any_trouble = true;
            ++moved;
          }
          continue;
        }
        target[j] = cand[j];
        if (std::abs(d) <= move_tol) {
          continue;
        }
        target[j] = repair_cell_target(cand[j], el[j], move_tol);
        priority[j] = 2.0 + std::abs(d);  // decide the repaired cells first
        trouble[j] = 1;
        any_trouble = true;
        ++moved;
      }
      SPDLOG_INFO(
          "MIP-start[dive]: repair round {}: elastic LP moves {} integer cells "
          "({} commitment units rounded as a whole, largest shift {:.2g}) "
          "({:.1f}s)",
          r + 1,
          moved,
          units_rounded,
          max_shift,
          secs());
      flush_log();
      if (moved == 0 && max_shift <= 1e-6) {
        // The elastic LP (integrality relaxed, a PURE feasibility objective
        // pulling every integer toward the candidate) kept every integer cell
        // where the candidate has it: its own point is feasible, so the
        // candidate IS feasible and the fixed-integer LP that ended unclear
        // was a numerical non-decision.  Never a sub-MIP over the same
        // candidate.  Re-verify once with barrier + primal crossover (the
        // LP is known feasible, so it cannot spend a phase I on an infeasible
        // LP); if that is unclear too, the proof itself stands.
        SPDLOG_INFO(
            "MIP-start[dive]: the elastic LP moves no integer cell: the "
            "candidate is feasible (proof); re-verifying with crossover "
            "({:.1f}s)",
            secs());
        flush_log();
        reset_basis();
        auto fx = solve_fixed_integer_lp(
            li, ctx.int_cols, cand, lp_opts, /*unclear_retry=*/true);
        if (fx.interrupted || stopped("proof re-verify LP")) {
          summary.interrupted = true;
          return RoundsEnd {.done = true};
        }
        summary.verified = true;
        if (fx.feasible) {
          summary.start_obj = fx.obj;
          summary.verify_basis = std::move(fx.basis);
          summary.verify_duals = std::move(fx.duals);
          SPDLOG_INFO(
              "MIP-start[dive]: start VERIFIED feasible after {} repair "
              "round(s) (elastic proof, crossover verify) — fixed-integer LP "
              "obj={} ({:.1f}s)",
              r + 1,
              confidential_value(fx.obj.value_or(0.0), 10),
              secs());
          return RoundsEnd {.done = true,
                            .start = polish(std::move(fx.solution))};
        }
        SPDLOG_WARN(
            "MIP-start[dive]: start feasible by the elastic proof; its "
            "fixed-integer LP is unclear even with crossover, so no start "
            "objective ({:.1f}s)",
            secs());
        return RoundsEnd {.done = true, .start = cand};
      }
      if (moved == 0) {
        // Fractional shifts that all rounded back: another round would solve
        // the same elastic LP; the repair sub-MIP decides.
        return RoundsEnd {};
      }
      cand = run_dive(target, priority);
    }
  };
  const std::vector<double> first_cand = cand;
  if (auto end = repair_loop(); end.done) {
    return std::move(end.start);
  }

  // Bounded sub-MIP over the cells the elastic LP flagged plus the integer
  // columns of the pure-integer rows the candidate still violates (so the
  // sub-MIP also runs with the elastic rounds disabled), widened by the
  // integer columns sharing a short row with them.
  std::optional<CsrMatrix> csr;
  std::vector<char> is_int(ncols, 0);
  for (const int j : ctx.int_cols) {
    is_int[static_cast<std::size_t>(j)] = 1;
  }
  if (have_flat) {
    csr.emplace(*flat);
    for (const int i : violated_integer_rows(
             *flat, row_lo, row_up, ctx.int_cols, cand, infinity))
    {
      const auto ui = static_cast<std::size_t>(i);
      for (std::size_t q = csr->beg[ui]; q < csr->beg[ui + 1]; ++q) {
        const auto c = static_cast<std::size_t>(csr->ind[q]);
        if (is_int[c] != 0) {
          trouble[c] = 1;
          any_trouble = true;
        }
      }
    }
  }
  if (dopts.sub_mip.value_or(
          DefaultRef<Bool> {"monolithic.mip-start.dive", "sub-mip"})
      && any_trouble)
  {
    std::vector<char> free_mask = trouble;
    if (csr.has_value()) {
      (void)widen_free_cells(*flat, is_int, free_mask);
    }
    const auto count_free = [&]
    { return std::ranges::count(free_mask, char {1}); };
    SolverOptions sub_opts = ctx.relax_opts;
    sub_opts.max_fallbacks = 0;
    sub_opts.time_limit =
        repair_sub_mip_time_limit(dopts.sub_mip_time_limit, ctx.relax_seconds);
    summary.sub_mip_time_limit = sub_opts.time_limit;
    SPDLOG_INFO(
        "MIP-start[dive]: repair sub-MIP over {} free integer cells "
        "(time_limit {:.0f}s{})",
        count_free(),
        sub_opts.time_limit.value_or(0.0),
        dopts.sub_mip_time_limit.has_value()
            ? std::string {}
            : std::format(" = max({:.0f}s, {:.0f} x relaxation {:.1f}s)",
                          kSubMipTimeLimitFloor,
                          kSubMipRelaxFactor,
                          ctx.relax_seconds));
    // Free cells proven too few: one row further, within the same time
    // limit.  Starting one configuration of a combined cycle stops another,
    // whose start-up, shutdown and minimum times are a row further away.
    const auto sub_t0 = clock::now();
    const double sub_budget = sub_opts.time_limit.value_or(0.0);
    bool too_few = false;
    auto sub = solve_repair_sub_mip(
        li, ctx.int_cols, cand, free_mask, sub_opts, too_few);
    while (too_few && csr.has_value() && !mip_start_stop_requested()
           && widen_free_cells(*flat, is_int, free_mask))
    {
      const std::chrono::duration<double> used = clock::now() - sub_t0;
      if (sub_budget > 0.0) {
        if (used.count() >= sub_budget) {
          break;
        }
        sub_opts.time_limit = sub_budget - used.count();
      }
      ++summary.sub_mip_widenings;
      SPDLOG_INFO(
          "MIP-start[dive]: repair sub-MIP proven infeasible; widened to {} "
          "free integer cells ({:.1f}s)",
          count_free(),
          secs());
      flush_log();
      reset_basis();
      sub = solve_repair_sub_mip(
          li, ctx.int_cols, cand, free_mask, sub_opts, too_few);
    }
    if (stopped("repair sub-MIP")) {
      return std::nullopt;
    }
    if (sub.size() == ncols) {
      reset_basis();
      auto fx = solve_fixed_integer_lp(
          li,
          ctx.int_cols,
          sub,
          lp_opts,
          ctx.opts.dive.verify_unclear_retry.value_or(DefaultRef<Bool> {
              "monolithic.mip-start.dive", "verify-unclear-retry"}),
          ctx.opts.dive.verify_accept_tol.value_or(
              dive_default_verify_accept_tol));
      if (fx.interrupted || stopped("sub-MIP fixed-integer LP")) {
        summary.interrupted = true;
        return std::nullopt;
      }
      if (fx.feasible) {
        summary.verified = true;
        summary.sub_mip_used = true;
        summary.start_obj = fx.obj;
        summary.verify_basis = std::move(fx.basis);
        summary.verify_duals = std::move(fx.duals);
        SPDLOG_INFO(
            "MIP-start[dive]: start VERIFIED feasible by the repair sub-MIP — "
            "fixed-integer LP obj={} ({:.1f}s)",
            confidential_value(fx.obj.value_or(0.0), 10),
            secs());
        return polish(std::move(fx.solution));
      }
    }
    if (too_few && rounds > 0) {
      // Proven: the cells the elastic LP moved, with everything tied to them
      // by short rows, hold no feasible start.  It had split a unit between
      // two configurations, say, which no integer choice does.  Put them back
      // and hold them: the elastic LP has to look at the other units.
      SPDLOG_INFO(
          "MIP-start[dive]: no feasible start in these {} integer cells; "
          "holding them and repairing elsewhere ({:.1f}s)",
          count_free(),
          secs());
      flush_log();
      const std::vector<double> last_cand = std::exchange(cand, first_cand);
      summary.held_cells = static_cast<int>(count_free());
      held = std::move(free_mask);
      if (auto end = repair_loop(); end.done) {
        return std::move(end.start);
      }
      cand = last_cand;
    }
    SPDLOG_WARN("MIP-start[dive]: repair sub-MIP found no feasible start");
  }

  if (stopped("before the unverified fallback")) {
    return std::nullopt;
  }
  SPDLOG_WARN(
      "MIP-start[dive]: could not verify a feasible start; injecting the dive "
      "candidate for backend repair ({:.1f}s)",
      secs());
  return cand;
}

}  // namespace gtopt
