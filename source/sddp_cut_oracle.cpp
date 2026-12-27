/**
 * @file      sddp_cut_oracle.cpp
 * @brief     Independent cut-validity oracle for the SDDP method
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See `sddp_cut_oracle.hpp` for the truth model and the checks.  Nothing
 * here calls the SDDP cut code: the model is read from the solver
 * backends and from the state-variable registry.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <span>
#include <stdexcept>
#include <utility>
#include <variant>

#include <gtopt/aperture.hpp>
#include <gtopt/aperture_data_cache.hpp>
#include <gtopt/decision_variable_lp.hpp>
#include <gtopt/future_cost_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/lp_write_capture.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_cut_oracle.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/solver_monitor.hpp>
#include <gtopt/state_variable.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>
#include <gtopt/work_pool.hpp>

namespace gtopt
{

/// Data types held by SddpCutOracle::Impl.  They live in a named namespace,
/// not the anonymous one below: a named class with a field of an
/// internal-linkage type is rejected by g++ (-Wsubobject-linkage) when this
/// file is compiled through a unity batch.
namespace sddp_cut_oracle_detail
{

constexpr double oracle_inf = std::numeric_limits<double>::infinity();
constexpr double oracle_dbl_max = std::numeric_limits<double>::max();

using OracleCoefs = std::vector<std::pair<int, double>>;

/// Raw (solver-unit) copy of one phase LP, or of one aperture variant.
struct OracleCell  // NOLINT(misc-use-internal-linkage): see above
{
  int ncols {0};
  std::vector<double> collb {};
  std::vector<double> colub {};
  std::vector<double> obj {};
  std::vector<double> col_scale {};
  std::vector<double> rowlb {};
  std::vector<double> rowub {};
  std::vector<OracleCoefs> rows {};
  double obj_constant_raw {0.0};
};

/// State link `phase t (source column) -> phase t+1 (dependent column)`.
struct OracleLink  // NOLINT(misc-use-internal-linkage): see above
{
  int src_col {-1};
  int dep_col {-1};
  double src_scale {1.0};
  double dep_scale {1.0};
  double src_low {-oracle_inf};  ///< physical
  double src_upp {oracle_inf};  ///< physical
  std::string name {};
};

/// A future-cost column of a cell.
struct OracleAlpha  // NOLINT(misc-use-internal-linkage): see above
{
  int col {-1};
  int source_scene {-1};  ///< scene whose phase t+1 value it bounds
  double price {1.0};  ///< physical objective coefficient
  double scale {1.0};  ///< column scale (physical = raw x scale)
};

struct OracleVariant  // NOLINT(misc-use-internal-linkage): see above
{
  double weight {1.0};
  OracleCell cell {};
};

/// Everything the oracle knows about one (scene, phase) cell.
struct OracleNode  // NOLINT(misc-use-internal-linkage): see above
{
  bool captured {false};
  OracleCell own {};  ///< The scene's own data (forward LP)
  /// Backward tree branches of this phase; empty = the own cell.
  std::vector<OracleVariant> variants {};
  /// Future-cost columns with their meaning: the scene whose next-phase
  /// value the column stands for and the physical price it carries in
  /// this cell's objective.
  std::vector<OracleAlpha> alphas {};
  std::vector<OracleLink> out_links {};  ///< to the next phase
  int base_rows {0};
  double scale_objective {1.0};
  std::string skip_reason {};
  /// Outgoing state of the last forward solve seen at capture time
  /// (physical, one per out-link); empty when no solution was available.
  std::vector<double> trial_state {};
};

}  // namespace sddp_cut_oracle_detail

namespace
{

using sddp_cut_oracle_detail::oracle_dbl_max;
using sddp_cut_oracle_detail::oracle_inf;
using sddp_cut_oracle_detail::OracleAlpha;
using sddp_cut_oracle_detail::OracleCell;
using sddp_cut_oracle_detail::OracleCoefs;
using sddp_cut_oracle_detail::OracleLink;
using sddp_cut_oracle_detail::OracleNode;
using sddp_cut_oracle_detail::OracleVariant;

/// One branch of the backward tree of a phase: a weight and the scenario
/// whose data the aperture applies (null = the scene's own data).
struct OracleBranch
{
  double weight {1.0};
  /// Source scenario when it is one of the planning's scenarios.
  const ScenarioLP* scenario {nullptr};
  /// Source scenario uid when its data come from the aperture cache.
  std::optional<ScenarioUid> cache_uid {};

  /// False for the scene's own data (no aperture to apply).
  [[nodiscard]] bool is_aperture() const noexcept
  {
    return scenario != nullptr || cache_uid.has_value();
  }
};

/// Where a state value lives in the deterministic equivalent:
/// `x_physical = scale * y[col]`.
struct OracleStateRef
{
  int col {-1};
  double scale {1.0};
};

/// Row-wise builder of a deterministic equivalent in raw units.
class OracleDe
{
public:
  [[nodiscard]] int add_col(double lb, double ub, double cost)
  {
    m_collb_.push_back(lb);
    m_colub_.push_back(ub);
    m_obj_.push_back(cost);
    return static_cast<int>(m_collb_.size()) - 1;
  }

  void add_row(OracleCoefs coefs, double lb, double ub)
  {
    m_rows_.push_back(std::move(coefs));
    m_rowlb_.push_back(lb);
    m_rowub_.push_back(ub);
  }

  /// Append a whole cell; returns its column offset.
  [[nodiscard]] int add_cell(const OracleCell& cell, double weight)
  {
    const int off = static_cast<int>(m_collb_.size());
    for (int c = 0; c < cell.ncols; ++c) {
      const auto ci = static_cast<std::size_t>(c);
      m_collb_.push_back(cell.collb[ci]);
      m_colub_.push_back(cell.colub[ci]);
      m_obj_.push_back(weight * cell.obj[ci]);
    }
    for (std::size_t r = 0; r < cell.rows.size(); ++r) {
      OracleCoefs coefs;
      coefs.reserve(cell.rows[r].size());
      for (const auto& [c, v] : cell.rows[r]) {
        coefs.emplace_back(off + c, v);
      }
      add_row(std::move(coefs), cell.rowlb[r], cell.rowub[r]);
    }
    m_constant_ += weight * cell.obj_constant_raw;
    ++m_nodes_;
    return off;
  }

  [[nodiscard]] double constant() const noexcept { return m_constant_; }
  [[nodiscard]] std::size_t nodes() const noexcept { return m_nodes_; }
  [[nodiscard]] const std::vector<double>& objective() const noexcept
  {
    return m_obj_;
  }

  [[nodiscard]] FlatLinearProblem flatten() const
  {
    FlatLinearProblem flat;
    const auto ncols = m_collb_.size();
    flat.ncols = static_cast<FlatLinearProblem::index_t>(ncols);
    flat.nrows = static_cast<FlatLinearProblem::index_t>(m_rows_.size());
    std::vector<FlatLinearProblem::index_t> count(ncols + 1, 0);
    for (const auto& row : m_rows_) {
      for (const auto& [c, v] : row) {
        if (v != 0.0) {
          ++count[static_cast<std::size_t>(c) + 1];
        }
      }
    }
    for (std::size_t c = 0; c < ncols; ++c) {
      count[c + 1] += count[c];
    }
    flat.matbeg = count;
    flat.matind.resize(static_cast<std::size_t>(count[ncols]));
    flat.matval.resize(static_cast<std::size_t>(count[ncols]));
    auto next = count;
    for (std::size_t r = 0; r < m_rows_.size(); ++r) {
      for (const auto& [c, v] : m_rows_[r]) {
        if (v == 0.0) {
          continue;
        }
        const auto pos =
            static_cast<std::size_t>(next[static_cast<std::size_t>(c)]++);
        flat.matind[pos] = static_cast<FlatLinearProblem::index_t>(r);
        flat.matval[pos] = v;
      }
    }
    flat.collb = m_collb_;
    flat.colub = m_colub_;
    flat.objval = m_obj_;
    flat.rowlb = m_rowlb_;
    flat.rowub = m_rowub_;
    return flat;
  }

private:
  std::vector<double> m_collb_ {};
  std::vector<double> m_colub_ {};
  std::vector<double> m_obj_ {};
  std::vector<OracleCoefs> m_rows_ {};
  std::vector<double> m_rowlb_ {};
  std::vector<double> m_rowub_ {};
  double m_constant_ {0.0};
  std::size_t m_nodes_ {0};
};

[[nodiscard]] double oracle_norm_bound(double v, double inf) noexcept
{
  if (v >= inf || v >= oracle_dbl_max) {
    return oracle_dbl_max;
  }
  if (v <= -inf || v <= -oracle_dbl_max) {
    return -oracle_dbl_max;
  }
  return v;
}

[[nodiscard]] bool oracle_is_free_side(double v) noexcept
{
  return std::abs(v) >= oracle_dbl_max;
}

/// Overlay captured bound writes (raw, solver-normalised) on @p lb / @p ub.
template<typename Key>
void oracle_overlay_bounds(
    const std::map<Key,
                   std::pair<std::optional<double>, std::optional<double>>>&
        writes,
    std::vector<double>& lb,
    std::vector<double>& ub)
{
  for (const auto& [idx, b] : writes) {
    const auto i = static_cast<std::size_t>(static_cast<Index>(idx));
    if (i >= lb.size()) {
      continue;
    }
    if (b.first) {
      lb[i] = *b.first;
    }
    if (b.second) {
      ub[i] = *b.second;
    }
  }
}

/// Overlay captured coefficient writes of row @p r on @p row (columns
/// ascending; a 0 write removes the entry).
void oracle_overlay_row(const LpWriteCapture& cap, int r, OracleCoefs& row)
{
  const auto lo = cap.coeffs.lower_bound(
      std::pair {RowIndex {static_cast<Index>(r)}, ColIndex {0}});
  for (auto it = lo; it != cap.coeffs.end()
       && static_cast<Index>(it->first.first) == static_cast<Index>(r);
       ++it)
  {
    const auto c = static_cast<int>(static_cast<Index>(it->first.second));
    const double v = it->second;
    const auto pos =
        std::ranges::lower_bound(row, c, {}, &std::pair<int, double>::first);
    if (pos != row.end() && pos->first == c) {
      if (v == 0.0) {
        row.erase(pos);
      } else {
        pos->second = v;
      }
    } else if (v != 0.0) {
      row.insert(pos, std::pair {c, v});
    }
  }
}

/// Copy the first @p nrows rows of @p li — bounds and costs (one bulk
/// read each), the matrix from gtopt's own model data
/// (`LinearInterface::get_rows_raw`: snapshot + recorded overrides,
/// never entry by entry from the solver) — with @p overlay, the writes
/// captured on @p li by an element-level update (an aperture), on top.
[[nodiscard]] OracleCell oracle_extract_cell(
    const LinearInterface& li,
    int nrows,
    std::size_t max_entries,
    const LpWriteCapture* overlay = nullptr)
{
  OracleCell cell;
  cell.ncols = static_cast<int>(li.get_numcols());
  const auto ncols = static_cast<std::size_t>(cell.ncols);
  if (ncols * static_cast<std::size_t>(nrows) > max_entries) {
    throw std::runtime_error(
        std::format("SddpCutOracle: cell of {} rows x {} cols exceeds "
                    "max_probe_entries = {}",
                    nrows,
                    ncols,
                    max_entries));
  }
  const double inf = li.infinity();
  // Copies: the raw spans may point into backend scratch that a later
  // backend call reuses.
  const auto to_vector = [](std::span<const double> v)
  { return std::vector<double>(v.begin(), v.end()); };
  auto collb = to_vector(li.get_col_low_raw());
  auto colub = to_vector(li.get_col_upp_raw());
  const auto obj = to_vector(li.get_obj_coeff());
  auto rowlb = to_vector(li.get_row_low_raw());
  auto rowub = to_vector(li.get_row_upp_raw());
  if (overlay != nullptr) {
    oracle_overlay_bounds(overlay->col_bounds, collb, colub);
    oracle_overlay_bounds(overlay->row_bounds, rowlb, rowub);
  }
  cell.collb.resize(ncols);
  cell.colub.resize(ncols);
  cell.obj.resize(ncols);
  cell.col_scale.resize(ncols);
  for (std::size_t c = 0; c < ncols; ++c) {
    cell.collb[c] = oracle_norm_bound(collb[c], inf);
    cell.colub[c] = oracle_norm_bound(colub[c], inf);
    cell.obj[c] = obj[c];
    cell.col_scale[c] = li.get_col_scale(ColIndex {static_cast<Index>(c)});
  }
  const auto nr = static_cast<std::size_t>(nrows);
  cell.rowlb.resize(nr);
  cell.rowub.resize(nr);
  cell.rows.resize(nr);
  for (std::size_t r = 0; r < nr; ++r) {
    cell.rowlb[r] = oracle_norm_bound(rowlb[r], inf);
    cell.rowub[r] = oracle_norm_bound(rowub[r], inf);
  }
  if (nrows > 0) {
    const auto rows = li.get_rows_raw(0, nrows);
    for (std::size_t r = 0; r < nr && r < rows.size(); ++r) {
      const auto cols = rows.cols(r);
      const auto vals = rows.vals(r);
      auto& row = cell.rows[r];
      row.reserve(cols.size());
      for (std::size_t k = 0; k < cols.size(); ++k) {
        row.emplace_back(cols[k], vals[k]);
      }
      if (overlay != nullptr) {
        oracle_overlay_row(*overlay, static_cast<int>(r), row);
      }
    }
  }
  cell.obj_constant_raw = li.get_obj_constant_raw();
  return cell;
}

/// One row of the live LP as (col, raw coefficient) pairs.
[[nodiscard]] OracleCoefs oracle_extract_row(const LinearInterface& li, int row)
{
  OracleCoefs coefs;
  const auto rows = li.get_rows_raw(row, row + 1);
  if (rows.size() == 1) {
    const auto cols = rows.cols(0);
    const auto vals = rows.vals(0);
    coefs.reserve(cols.size());
    for (std::size_t k = 0; k < cols.size(); ++k) {
      coefs.emplace_back(cols[k], vals[k]);
    }
  }
  return coefs;
}

/// Apply one aperture's data to the phase LP @p clone: the same
/// element-level `update_aperture` the LP assembly exposes, driven by
/// the source scenario's own values (or by the aperture cache when the
/// source scenario is not one of the planning's scenarios).  Called on
/// the live LP inside a `LinearInterface::WriteCaptureScope`: the writes
/// are captured, the LP is not changed.
void oracle_apply_aperture(SystemLP& sys,
                           const PhaseLP& phase_lp,
                           const ScenarioLP& base_scenario,
                           const OracleBranch& branch,
                           const ApertureDataCache* cache,
                           LinearInterface& clone)
{
  const auto visitor = [&](auto& e) -> bool
  {
    using E = std::remove_cvref_t<decltype(e)>;
    if constexpr (HasUpdateAperture<E>) {
      for (const auto& stage : phase_lp.stages()) {
        if (branch.scenario != nullptr) {
          const auto& ap_scen = *branch.scenario;
          [[maybe_unused]] const auto ok = e.update_aperture(
              clone,
              base_scenario,
              [&e, &ap_scen](StageUid st, BlockUid bl) -> std::optional<double>
              { return e.aperture_value(ap_scen.uid(), st, bl); },
              stage);
        } else if (branch.cache_uid && cache != nullptr) {
          const auto ap_uid = *branch.cache_uid;
          [[maybe_unused]] const auto ok = e.update_aperture(
              clone,
              base_scenario,
              [&e, cache, ap_uid](StageUid st,
                                  BlockUid bl) -> std::optional<double>
              {
                return cache->lookup(E::Element::class_name.full_name(),
                                     e.id().second,
                                     ap_uid,
                                     st,
                                     bl);
              },
              stage);
        }
      }
    }
    return true;
  };
  visit_elements(sys.collections(), visitor);
}

struct OracleRowTag
{
  std::string origin {};
  int iteration_uid {-1};
  int extra {-1};
};

[[nodiscard]] OracleRowTag oracle_row_tag(const LinearInterface& li, int row)
{
  OracleRowTag tag;
  const auto* label = li.row_label_at(RowIndex {static_cast<Index>(row)});
  if (label == nullptr) {
    tag.origin = "unlabelled";
    return tag;
  }
  tag.origin = std::format("{}:{}", label->class_name, label->constraint_name);
  if (const auto* ctx = std::get_if<IterationContext>(&label->context)) {
    tag.iteration_uid = static_cast<int>(std::get<2>(*ctx).value());
    tag.extra = std::get<3>(*ctx);
  }
  return tag;
}

}  // namespace

// ─── Report ─────────────────────────────────────────────────────────────────

std::size_t CutOracleReport::violation_count(
    std::optional<CutOracleDomain> domain) const noexcept
{
  return static_cast<std::size_t>(std::ranges::count_if(
      records,
      [&](const CutOracleRecord& r)
      { return r.violated && (!domain || r.domain == *domain); }));
}

double CutOracleReport::max_violation(
    std::optional<CutOracleDomain> domain) const noexcept
{
  double worst = 0.0;
  for (const auto& r : records) {
    if (r.violated && (!domain || r.domain == *domain)) {
      worst = std::max(worst, -r.min_gap);
    }
  }
  return worst;
}

std::string CutOracleReport::describe_violations(std::size_t max_lines) const
{
  std::string out;
  std::size_t n = 0;
  for (const auto& r : records) {
    if (!r.violated) {
      continue;
    }
    if (n++ >= max_lines) {
      out += "  ...\n";
      break;
    }
    std::string state;
    for (const double v : r.state) {
      state += std::format("{}{:.6g}", state.empty() ? "" : ", ", v);
    }
    out += std::format(
        "  {} [{}] scene={} phase={} row={} origin={} iter={} extra={}: "
        "min(Q - cut) = {:.6g} (Q = {:.6g}, cut = {:.6g}) at x = [{}]\n",
        to_string(r.kind),
        to_string(r.domain),
        r.scene_uid,
        r.phase_uid,
        r.row,
        r.origin,
        r.iteration_uid,
        r.extra,
        r.min_gap,
        r.q_value,
        r.cut_value,
        state);
  }
  return out;
}

// ─── Implementation ─────────────────────────────────────────────────────────

struct SddpCutOracle::Impl
{
  PlanningLP* planning_lp {nullptr};
  const SDDPOptions* sddp_options {nullptr};
  CutOracleOptions options {};
  /// nodes[scene][phase]
  std::vector<std::vector<OracleNode>> nodes {};
  std::size_t lps_solved {0};
  std::size_t tree_nodes {0};

  [[nodiscard]] int num_scenes() const
  {
    return static_cast<int>(planning_lp->simulation().scene_count());
  }
  [[nodiscard]] int num_phases() const
  {
    return static_cast<int>(planning_lp->simulation().phase_count());
  }

  [[nodiscard]] OracleNode& node(int scene, int phase)
  {
    return nodes[static_cast<std::size_t>(scene)]
                [static_cast<std::size_t>(phase)];
  }
  [[nodiscard]] const OracleNode& node(int scene, int phase) const
  {
    return nodes[static_cast<std::size_t>(scene)]
                [static_cast<std::size_t>(phase)];
  }

  /// Cells whose backend this oracle had to rebuild (low-memory modes):
  /// released again by `release_reopened` so an audit leaves the memory
  /// state as it found it.
  mutable std::vector<std::pair<int, int>> reopened {};

  [[nodiscard]] LinearInterface& live_li(int scene, int phase) const
  {
    auto& sys = planning_lp->system(SceneIndex {scene}, PhaseIndex {phase});
    if (sys.linear_interface().is_backend_released()
        && !std::ranges::contains(reopened, std::pair {scene, phase}))
    {
      reopened.emplace_back(scene, phase);
    }
    sys.ensure_lp_built();
    return sys.linear_interface();
  }

  void release_reopened() const
  {
    const auto cells = std::exchange(reopened, {});
    for (const auto& [scene, phase] : cells) {
      planning_lp->system(SceneIndex {scene}, PhaseIndex {phase})
          .release_backend();
    }
  }

  [[nodiscard]] std::string solver_name(int scene) const
  {
    if (!options.solver.empty()) {
      return options.solver;
    }
    return std::string {live_li(scene, 0).solver_name()};
  }

  void ensure_sized()
  {
    if (nodes.empty()) {
      nodes.assign(
          static_cast<std::size_t>(num_scenes()),
          std::vector<OracleNode>(static_cast<std::size_t>(num_phases())));
    }
  }

  void capture_cell(int scene, int phase);

  /// Branches of the backward tree of (scene, phase), weights normalised
  /// over all of them.  A single branch with a null scenario = the
  /// scene's own data (no apertures).
  [[nodiscard]] std::vector<OracleBranch> resolve_branches(int scene,
                                                           int phase) const;

  /// Neutralise what the tree replaces: free the incoming state columns
  /// and (on non-terminal phases) remove the future-cost columns.
  void prepare_cell(OracleCell& cell, int scene, int phase) const;

  /// Add the subtree of phases `phase..T` hanging from @p in_state.
  void add_tail(OracleDe& de,
                int scene,
                int phase,
                const std::vector<OracleStateRef>& in_state,
                double prob) const;

  /// Add everything the future-cost columns of (scene, phase) stand for:
  /// one subtree per priced column, weighted by its price.
  void add_future(OracleDe& de,
                  int scene,
                  int phase,
                  const std::vector<OracleStateRef>& out_state,
                  double prob) const;

  /// Add the scene's OWN data chain of phases `first_phase..T` with zero
  /// cost, hanging from @p in_state: the path the forward pass follows.
  /// A forward feasibility cut protects that path, so a state is only
  /// "feasible" for a feasibility row when this chain is feasible too.
  void add_own_chain(OracleDe& de,
                     int scene,
                     int first_phase,
                     std::vector<OracleStateRef> in_state) const;

  /// True when some phase after @p phase branches over apertures (the
  /// scene's own chain is then not part of the backward tree).
  [[nodiscard]] bool has_aperture_branches_after(int scene, int phase) const;

  /// Add the scene's own chain of phases `0..last_phase` with zero cost
  /// and return the state refs leaving `last_phase`.
  [[nodiscard]] std::vector<OracleStateRef> add_prefix(OracleDe& de,
                                                       int scene,
                                                       int last_phase) const;

  struct TailProblem
  {
    LinearInterface li;
    std::vector<double> base_obj {};  ///< tail objective (raw)
    std::vector<int> x_cols {};  ///< one per out-link of the cut phase
    double constant {0.0};  ///< raw objective constant of the tail
  };

  /// Deterministic equivalent of the future of (scene, phase) with the
  /// outgoing state of `phase` as free variables on @p domain.
  /// @p child_scene < 0: the whole future (every priced future-cost
  /// column, weighted by its price).  Otherwise only the next-phase
  /// subtree of that scene with weight 1 — the value ONE future-cost
  /// column must underestimate.
  [[nodiscard]] TailProblem build_tail_problem(int scene,
                                               int phase,
                                               CutOracleDomain domain,
                                               int child_scene);

  struct SolveResult
  {
    bool optimal {false};
    bool unbounded {false};
    bool infeasible {false};
    double value {0.0};  ///< raw objective (without constants)
    std::vector<double> x {};
  };

  [[nodiscard]] SolveResult solve(TailProblem& tp,
                                  const std::vector<double>& obj);

  void audit_cell(int scene,
                  int phase,
                  CutOracleDomain domain,
                  std::optional<int> iteration_uid,
                  CutOracleReport& report);

  /// Expected value of the live phase LPs of (scene, phase) at each of
  /// the incoming @p states (physical), over all backward branches.
  /// `+inf` where a branch is infeasible.
  /// @p own_data: solve the scene's own data only (the forward path)
  /// instead of the backward branches.
  [[nodiscard]] std::vector<double> one_step_values(
      int scene,
      int phase,
      const std::vector<std::vector<double>>& states,
      bool own_data);

  void audit_cell_one_step(int scene,
                           int phase,
                           std::optional<int> iteration_uid,
                           int random_samples,
                           CutOracleReport& report);
};

std::vector<OracleBranch> SddpCutOracle::Impl::resolve_branches(int scene,
                                                                int phase) const
{
  std::vector<OracleBranch> branches;
  const auto scene_index = SceneIndex {scene};
  const auto phase_index = PhaseIndex {phase};
  const auto& sim = planning_lp->simulation();
  const auto& scene_scenarios = sim.scenes()[scene_index].scenarios();
  if (phase < 1 || !sddp_options->apertures_requested()
      || scene_scenarios.empty())
  {
    return {OracleBranch {}};
  }
  Array<Aperture> owned;
  const auto effective = resolve_effective_apertures(sim.apertures(),
                                                     sim.scenarios(),
                                                     sddp_options->apertures,
                                                     owned,
                                                     "SddpCutOracle");
  if (!effective.has_value()) {
    return {OracleBranch {}};
  }
  const auto& phase_lp = sim.phases()[phase_index];
  const auto selected = in_phase_list_order(
      ordered_phase_aperture_list(phase_lp.apertures(),
                                  phase_lp.aperture_probabilities(),
                                  sddp_options->num_apertures,
                                  sddp_options->aperture_selection_mode,
                                  ApertureSolveOrder::given,
                                  *effective,
                                  sddp_options->aperture_quantile,
                                  phase_lp.aperture_wet_order(),
                                  phase_lp.aperture_wet_energy()),
      phase_lp.apertures());
  const auto entries = build_effective_apertures(
      *effective, selected.uids, selected.probabilities);
  if (entries.empty()) {
    return {OracleBranch {}};
  }
  auto& sys = planning_lp->system(scene_index, phase_index);
  if (!sys.aperture_collections_resident()) {
    sys.rebuild_collections_if_needed();
  }
  sys.restore_aperture_state();
  const auto& all_scenarios = sim.scenarios();
  double total = 0.0;
  for (const auto& entry : entries) {
    const auto& aperture = entry.aperture.get();
    const auto scen_it = std::ranges::find_if(
        all_scenarios,
        [&aperture](const auto& scen)
        { return Uid {scen.uid()} == aperture.source_scenario; });
    const bool cached = scen_it == all_scenarios.end();
    if (cached
        && (options.aperture_cache == nullptr
            || options.aperture_cache->empty()))
    {
      // No source for this aperture: the backward pass skips it too.
      continue;
    }
    const double weight = entry.weight();
    branches.push_back(OracleBranch {
        .weight = weight,
        .scenario = cached ? nullptr : &*scen_it,
        .cache_uid = cached ? std::optional<ScenarioUid> {make_uid<Scenario>(
                                  aperture.source_scenario)}
                            : std::optional<ScenarioUid> {},
    });
    total += weight;
  }
  if (branches.empty()) {
    return {OracleBranch {}};
  }
  for (auto& br : branches) {
    br.weight /= total;
  }
  return branches;
}

void SddpCutOracle::Impl::capture_cell(int scene, int phase)
{
  ensure_sized();
  auto& nd = node(scene, phase);
  nd = OracleNode {};
  const auto scene_index = SceneIndex {scene};
  const auto phase_index = PhaseIndex {phase};
  auto& sim = planning_lp->simulation();
  auto& sys = planning_lp->system(scene_index, phase_index);
  sys.ensure_lp_built();
  const auto& li = sys.linear_interface();
  const int last_phase = num_phases() - 1;
  const int nrows_live = static_cast<int>(li.get_numrows());
  const int base = static_cast<int>(li.base_numrows());
  nd.base_rows = (base > 0 && base <= nrows_live) ? base : nrows_live;
  nd.scale_objective = li.scale_objective();
  // Terminal phase: every row is model data (boundary cuts included).
  const int model_rows = (phase == last_phase) ? nrows_live : nd.base_rows;

  if (li.has_integer_cols()) {
    nd.skip_reason =
        "the phase LP has integer columns (the oracle compares with LP "
        "value functions only)";
  }

  // Scales of the incoming state columns (this LP's own column scales).
  if (phase >= 1) {
    for (auto& link : node(scene, phase - 1).out_links) {
      link.dep_scale =
          li.get_col_scale(ColIndex {static_cast<Index>(link.dep_col)});
    }
  }

  // Future-cost columns and outgoing state links, from the registry.
  const std::optional<Uid> user_alpha_uid =
      gtopt::active_user_alpha_uid(*planning_lp);
  for (const auto& [key, svar] : sim.state_variables(scene_index, phase_index))
  {
    if (key.class_name == sddp_alpha_lp_class) {
      const auto col = svar.col();
      const double col_scale = li.get_col_scale(col);
      // multicut: one column per source scene (uid offset); otherwise
      // the column stands for the cell's own scene.
      int source = scene;
      if (sddp_options->cut_sharing == CutSharingMode::multicut) {
        source = static_cast<int>(key.uid - sddp_alpha_uid);
      } else if (sddp_options->cut_sharing == CutSharingMode::markov) {
        nd.skip_reason =
            "cut_sharing = markov: a future-cost column stands for a set "
            "of scenes (not modelled by the oracle)";
      }
      if (phase == last_phase && sim.terminal_alpha_scenarios(scene_index) > 1)
      {
        nd.skip_reason =
            "the last phase has one future-cost column per scenario (not "
            "modelled by the oracle)";
      }
      if (source < 0 || source >= num_scenes()) {
        nd.skip_reason = std::format(
            "future-cost column uid {} does not map to a scene", key.uid);
        source = scene;
      }
      nd.alphas.push_back(OracleAlpha {
          .col = static_cast<int>(col.value_of()),
          .source_scene = source,
          .price = li.get_obj_coeff()[to_size(col)] * li.scale_objective()
              / col_scale,
          .scale = col_scale,
      });
      continue;
    }
    // The active user-authored future-cost column is a cost-to-go
    // estimator, not a forward state (same skip as the SDDP link scan).
    if (user_alpha_uid && key.class_name == DecisionVariableLP::StateClassName
        && key.uid == *user_alpha_uid)
    {
      continue;
    }
    if (phase == last_phase) {
      continue;
    }
    for (const auto& dep : svar.dependent_variables()) {
      if (dep.phase_index() != PhaseIndex {phase + 1}
          || dep.scene_index() != scene_index)
      {
        continue;
      }
      OracleLink link;
      link.src_col = static_cast<int>(svar.col().value_of());
      link.dep_col = static_cast<int>(dep.col().value_of());
      link.src_scale = li.get_col_scale(svar.col());
      const double inf = li.infinity();
      const double lo =
          oracle_norm_bound(li.get_col_low_raw()[to_size(svar.col())], inf);
      const double hi =
          oracle_norm_bound(li.get_col_upp_raw()[to_size(svar.col())], inf);
      link.src_low =
          oracle_is_free_side(lo) ? -oracle_inf : lo * link.src_scale;
      link.src_upp = oracle_is_free_side(hi) ? oracle_inf : hi * link.src_scale;
      link.name = std::format(
          "{}:{}:{}", key.class_name.full_name(), key.uid, key.col_name);
      nd.out_links.push_back(std::move(link));
    }
  }

  // Trial state: where the forward pass left this phase.
  if (li.has_usable_solution()) {
    const auto sol = li.get_col_sol_raw();
    nd.trial_state.reserve(nd.out_links.size());
    for (const auto& link : nd.out_links) {
      nd.trial_state.push_back(sol[static_cast<std::size_t>(link.src_col)]
                               * link.src_scale);
    }
  }

  if (!options.matrices) {
    nd.captured = true;
    return;
  }

  nd.own = oracle_extract_cell(li, model_rows, options.max_probe_entries);

  // Backward tree branches of this phase.
  const auto branches = resolve_branches(scene, phase);
  if (branches.size() > 1
      || (!branches.empty() && branches.front().is_aperture()))
  {
    const auto& phase_lp = sim.phases()[phase_index];
    const auto& base_scenario = sim.scenes()[scene_index].scenarios().front();
    auto& live = sys.linear_interface();
    for (const auto& br : branches) {
      // The aperture's writes are captured, not applied: the variant is
      // the live LP (model data) with the capture on top — no LP clone.
      LpWriteCapture cap;
      if (br.is_aperture()) {
        const LinearInterface::WriteCaptureScope scope(live, cap);
        oracle_apply_aperture(
            sys, phase_lp, base_scenario, br, options.aperture_cache, live);
      }
      nd.variants.push_back(OracleVariant {
          .weight = br.weight,
          .cell = oracle_extract_cell(
              live, model_rows, options.max_probe_entries, &cap),
      });
    }
  }

  prepare_cell(nd.own, scene, phase);
  for (auto& v : nd.variants) {
    prepare_cell(v.cell, scene, phase);
  }
  nd.captured = true;
}

void SddpCutOracle::Impl::prepare_cell(OracleCell& cell,
                                       int scene,
                                       int phase) const
{
  const auto& nd = node(scene, phase);
  if (phase < num_phases() - 1) {
    for (const auto& alpha : nd.alphas) {
      const auto ai = static_cast<std::size_t>(alpha.col);
      cell.collb[ai] = 0.0;
      cell.colub[ai] = 0.0;
      cell.obj[ai] = 0.0;
    }
  }
  if (phase >= 1) {
    for (const auto& link : node(scene, phase - 1).out_links) {
      const auto di = static_cast<std::size_t>(link.dep_col);
      cell.collb[di] = -oracle_dbl_max;
      cell.colub[di] = oracle_dbl_max;
    }
  }
}

void SddpCutOracle::Impl::add_tail(OracleDe& de,
                                   int scene,
                                   int phase,
                                   const std::vector<OracleStateRef>& in_state,
                                   double prob) const
{
  const auto& nd = node(scene, phase);
  if (!nd.captured || !nd.skip_reason.empty()) {
    throw std::runtime_error(
        std::format("scene {} phase {}: {}",
                    planning_lp->simulation().uid_of(SceneIndex {scene}),
                    planning_lp->simulation().uid_of(PhaseIndex {phase}),
                    nd.captured ? nd.skip_reason : "model not captured"));
  }
  const auto& in_links = node(scene, phase - 1).out_links;
  if (in_links.size() != in_state.size()) {
    throw std::runtime_error(
        std::format("scene {} phase {}: {} incoming state links, {} expected",
                    planning_lp->simulation().uid_of(SceneIndex {scene}),
                    planning_lp->simulation().uid_of(PhaseIndex {phase}),
                    in_links.size(),
                    in_state.size()));
  }
  const auto add_one = [&](const OracleCell& cell, double weight)
  {
    if (de.nodes() >= options.max_tree_nodes) {
      throw std::runtime_error(std::format(
          "SddpCutOracle: scenario tree exceeds max_tree_nodes = {}",
          options.max_tree_nodes));
    }
    const int off = de.add_cell(cell, prob * weight);
    for (std::size_t l = 0; l < in_links.size(); ++l) {
      de.add_row(
          OracleCoefs {
              {off + in_links[l].dep_col, in_links[l].dep_scale},
              {in_state[l].col, -in_state[l].scale},
          },
          0.0,
          0.0);
    }
    if (phase < num_phases() - 1) {
      std::vector<OracleStateRef> out_state;
      out_state.reserve(nd.out_links.size());
      for (const auto& link : nd.out_links) {
        out_state.push_back(OracleStateRef {
            .col = off + link.src_col,
            .scale = link.src_scale,
        });
      }
      add_future(de, scene, phase, out_state, prob * weight);
    }
  };
  if (nd.variants.empty()) {
    add_one(nd.own, 1.0);
  } else {
    for (const auto& v : nd.variants) {
      add_one(v.cell, v.weight);
    }
  }
}

void SddpCutOracle::Impl::add_future(
    OracleDe& de,
    int scene,
    int phase,
    const std::vector<OracleStateRef>& out_state,
    double prob) const
{
  const auto& nd = node(scene, phase);
  if (nd.alphas.empty()) {
    add_tail(de, scene, phase + 1, out_state, prob);
    return;
  }
  for (const auto& alpha : nd.alphas) {
    if (alpha.price != 0.0) {
      add_tail(
          de, alpha.source_scene, phase + 1, out_state, prob * alpha.price);
    }
  }
}

bool SddpCutOracle::Impl::has_aperture_branches_after(int scene,
                                                      int phase) const
{
  for (int p = phase + 1; p < num_phases(); ++p) {
    if (!node(scene, p).variants.empty()) {
      return true;
    }
  }
  return false;
}

void SddpCutOracle::Impl::add_own_chain(
    OracleDe& de,
    int scene,
    int first_phase,
    std::vector<OracleStateRef> in_state) const
{
  for (int p = first_phase; p < num_phases(); ++p) {
    const auto& nd = node(scene, p);
    const int off = de.add_cell(nd.own, 0.0);
    const auto& in_links = node(scene, p - 1).out_links;
    for (std::size_t l = 0; l < in_links.size(); ++l) {
      de.add_row(
          OracleCoefs {
              {off + in_links[l].dep_col, in_links[l].dep_scale},
              {in_state[l].col, -in_state[l].scale},
          },
          0.0,
          0.0);
    }
    in_state.clear();
    for (const auto& link : nd.out_links) {
      in_state.push_back(OracleStateRef {
          .col = off + link.src_col,
          .scale = link.src_scale,
      });
    }
  }
}

std::vector<OracleStateRef> SddpCutOracle::Impl::add_prefix(
    OracleDe& de, int scene, int last_phase) const
{
  std::vector<OracleStateRef> state;
  for (int p = 0; p <= last_phase; ++p) {
    const auto& nd = node(scene, p);
    const int off = de.add_cell(nd.own, 0.0);
    if (p >= 1) {
      const auto& in_links = node(scene, p - 1).out_links;
      for (std::size_t l = 0; l < in_links.size(); ++l) {
        de.add_row(
            OracleCoefs {
                {off + in_links[l].dep_col, in_links[l].dep_scale},
                {state[l].col, -state[l].scale},
            },
            0.0,
            0.0);
      }
    }
    state.clear();
    for (const auto& link : nd.out_links) {
      state.push_back(OracleStateRef {
          .col = off + link.src_col,
          .scale = link.src_scale,
      });
    }
  }
  return state;
}

SddpCutOracle::Impl::TailProblem SddpCutOracle::Impl::build_tail_problem(
    int scene, int phase, CutOracleDomain domain, int child_scene)
{
  const auto& nd = node(scene, phase);
  OracleDe de;
  std::vector<OracleStateRef> prefix_state;
  if (domain == CutOracleDomain::reachable) {
    prefix_state = add_prefix(de, scene, phase);
  }
  // Explicit state variables x (physical units), one per out-link.
  std::vector<int> x_cols;
  std::vector<OracleStateRef> x_state;
  for (std::size_t l = 0; l < nd.out_links.size(); ++l) {
    const auto& link = nd.out_links[l];
    const double lo =
        std::isfinite(link.src_low) ? link.src_low : -oracle_dbl_max;
    const double hi =
        std::isfinite(link.src_upp) ? link.src_upp : oracle_dbl_max;
    const int xc = de.add_col(lo, hi, 0.0);
    x_cols.push_back(xc);
    x_state.push_back(OracleStateRef {.col = xc, .scale = 1.0});
    if (domain == CutOracleDomain::reachable) {
      de.add_row(
          OracleCoefs {
              {xc, 1.0},
              {prefix_state[l].col, -prefix_state[l].scale},
          },
          0.0,
          0.0);
    }
  }
  const std::size_t prefix_nodes = de.nodes();
  if (child_scene < 0) {
    add_future(de, scene, phase, x_state, 1.0);
    if (has_aperture_branches_after(scene, phase)) {
      add_own_chain(de, scene, phase + 1, x_state);
    }
  } else {
    add_tail(de, child_scene, phase + 1, x_state, 1.0);
  }
  tree_nodes += de.nodes() - prefix_nodes;
  const auto flat = de.flatten();
  return TailProblem {
      .li = LinearInterface {solver_name(scene), flat},
      .base_obj = de.objective(),
      .x_cols = std::move(x_cols),
      .constant = de.constant(),
  };
}

SddpCutOracle::Impl::SolveResult SddpCutOracle::Impl::solve(
    TailProblem& tp, const std::vector<double>& obj)
{
  SolveResult res;
  tp.li.set_obj_coeffs_raw(obj);
  if (tp.li.get_log_tag().empty()) {
    tp.li.set_log_tag("SDDP cut oracle (tail LP)");
  }
  auto opts = options.solver_options;
  opts.log_level = 0;
  const auto status = tp.li.initial_solve(opts);
  ++lps_solved;
  if (status.has_value() && tp.li.is_optimal()) {
    res.optimal = true;
    res.value = tp.li.get_obj_value_raw();
    const auto sol = tp.li.get_col_sol_raw();
    res.x.reserve(tp.x_cols.size());
    for (const int xc : tp.x_cols) {
      res.x.push_back(sol[static_cast<std::size_t>(xc)]);
    }
    return res;
  }
  res.infeasible = tp.li.is_prim_infeasible();
  res.unbounded = !res.infeasible && tp.li.is_dual_infeasible();
  if (!res.infeasible && !res.unbounded && opts.presolve) {
    // "Infeasible or unbounded" from presolve: ask again without it.
    opts.presolve = false;
    const auto retry = tp.li.initial_solve(opts);
    ++lps_solved;
    if (retry.has_value() && tp.li.is_optimal()) {
      res.optimal = true;
      res.value = tp.li.get_obj_value_raw();
      const auto sol = tp.li.get_col_sol_raw();
      res.x.reserve(tp.x_cols.size());
      for (const int xc : tp.x_cols) {
        res.x.push_back(sol[static_cast<std::size_t>(xc)]);
      }
      return res;
    }
    res.infeasible = tp.li.is_prim_infeasible();
    res.unbounded = !res.infeasible && tp.li.is_dual_infeasible();
  }
  return res;
}

void SddpCutOracle::Impl::audit_cell(int scene,
                                     int phase,
                                     CutOracleDomain domain,
                                     std::optional<int> iteration_uid,
                                     CutOracleReport& report)
{
  const auto& nd = node(scene, phase);
  const auto& sim = planning_lp->simulation();
  const auto scene_uid = sim.uid_of(SceneIndex {scene});
  const auto phase_uid = sim.uid_of(PhaseIndex {phase});
  const auto& li = live_li(scene, phase);
  const int nrows_live = static_cast<int>(li.get_numrows());
  const double so = nd.scale_objective;
  const double inf = li.infinity();
  const bool has_rows = nrows_live > nd.base_rows;
  if (nd.alphas.empty() && !has_rows) {
    return;
  }

  std::map<int, std::size_t> link_of_col;
  for (std::size_t l = 0; l < nd.out_links.size(); ++l) {
    link_of_col[nd.out_links[l].src_col] = l;
  }
  std::map<int, std::size_t> alpha_of_col;
  for (std::size_t a = 0; a < nd.alphas.size(); ++a) {
    alpha_of_col[nd.alphas[a].col] = a;
  }
  const double tol_abs = options.abs_tol;
  const double tol_rel = options.rel_tol;
  const auto is_violation = [&](double gap, double lhs, double rhs)
  { return gap < -(tol_abs + (tol_rel * (std::abs(lhs) + std::abs(rhs)))); };

  const auto record_base = [&](CutOracleKind kind)
  {
    CutOracleRecord rec;
    rec.kind = kind;
    rec.domain = domain;
    rec.scene_uid = scene_uid;
    rec.phase_uid = phase_uid;
    return rec;
  };

  // ── Parse the installed rows once ─────────────────────────────────────
  struct ParsedRow
  {
    int row {-1};
    OracleRowTag tag {};
    int alpha {-1};  ///< index into nd.alphas, -1 = feasibility row
    double a_alpha {0.0};
    double rhs {0.0};
    std::vector<double> x_coef {};
  };
  std::vector<ParsedRow> rows;
  for (int row = nd.base_rows; row < nrows_live; ++row) {
    ParsedRow pr;
    pr.row = row;
    pr.tag = oracle_row_tag(li, row);
    if (iteration_uid && pr.tag.iteration_uid != *iteration_uid) {
      continue;
    }
    pr.x_coef.assign(nd.out_links.size(), 0.0);
    const auto coefs = oracle_extract_row(li, row);
    const double rlb = oracle_norm_bound(
        li.get_row_low_raw()[static_cast<std::size_t>(row)], inf);
    const double rub = oracle_norm_bound(
        li.get_row_upp_raw()[static_cast<std::size_t>(row)], inf);
    bool supported = !oracle_is_free_side(rlb) && oracle_is_free_side(rub);
    for (const auto& [c, v] : coefs) {
      if (const auto ia = alpha_of_col.find(c); ia != alpha_of_col.end()) {
        if (pr.alpha >= 0) {
          supported = false;  // two future-cost columns in one row
        }
        pr.alpha = static_cast<int>(ia->second);
        pr.a_alpha = v;
      } else if (const auto il = link_of_col.find(c); il != link_of_col.end()) {
        // y_src = x / scale_src
        pr.x_coef[il->second] = v / nd.out_links[il->second].src_scale;
      } else {
        supported = false;
      }
    }
    if (!supported) {
      report.skipped.push_back(
          std::format("scene {} phase {} row {} ({}): not a '>=' row over one "
                      "future-cost column and the state columns",
                      scene_uid,
                      phase_uid,
                      row,
                      pr.tag.origin));
      continue;
    }
    pr.rhs = rlb;
    rows.push_back(std::move(pr));
  }

  // ── Exact repeats (reported once per domain pass: reachable first) ───
  if (domain == CutOracleDomain::reachable || !options.check_reachable) {
    const auto same = [](double u, double v)
    { return std::abs(u - v) <= 1.0e-12 * (std::abs(u) + std::abs(v)); };
    for (std::size_t i = 1; i < rows.size(); ++i) {
      for (std::size_t j = 0; j < i; ++j) {
        const auto& ri = rows[i];
        const auto& rj = rows[j];
        // Only rows of one iteration: a converged run legitimately
        // rebuilds the same cut in later iterations.
        if (ri.alpha != rj.alpha
            || ri.tag.iteration_uid != rj.tag.iteration_uid)
        {
          continue;
        }
        // Compare the rows normalised by their future-cost coefficient
        // (or as they are, for feasibility rows).
        const double ni = ri.alpha >= 0 ? ri.a_alpha : 1.0;
        const double nj = rj.alpha >= 0 ? rj.a_alpha : 1.0;
        bool equal = same(ri.rhs / ni, rj.rhs / nj);
        for (std::size_t l = 0; equal && l < ri.x_coef.size(); ++l) {
          equal = same(ri.x_coef[l] / ni, rj.x_coef[l] / nj);
        }
        if (equal) {
          report.duplicates.push_back(std::format(
              "scene {} phase {}: row {} ({}, iter {}) repeats row {} ({}, "
              "iter {})",
              scene_uid,
              phase_uid,
              ri.row,
              ri.tag.origin,
              ri.tag.iteration_uid,
              rj.row,
              rj.tag.origin,
              rj.tag.iteration_uid));
          break;
        }
      }
    }
  }

  // ── Optimality rows and floors, one future-cost column at a time ─────
  for (std::size_t a = 0; a < nd.alphas.size(); ++a) {
    const auto& alpha = nd.alphas[a];
    const double lb = oracle_norm_bound(
        li.get_col_low_raw()[static_cast<std::size_t>(alpha.col)], inf);
    const bool has_floor =
        options.check_alpha_floor && !oracle_is_free_side(lb);
    const bool any_row = std::ranges::any_of(
        rows, [&](const ParsedRow& r) { return std::cmp_equal(r.alpha, a); });
    if (!has_floor && !any_row) {
      continue;
    }
    // What this column must underestimate: the next-phase value of its
    // source scene, in raw objective units (unit price).
    auto tp = build_tail_problem(scene, phase, domain, alpha.source_scene);
    // alpha_phys = alpha_raw * scale;  raw objective = physical / so.
    const double unit = alpha.scale / so;

    const auto floor_res = solve(tp, tp.base_obj);
    if (floor_res.infeasible) {
      report.skipped.push_back(std::format(
          "scene {} phase {} [{}]: the future of scene {} is infeasible for "
          "every state",
          scene_uid,
          phase_uid,
          to_string(domain),
          sim.uid_of(SceneIndex {alpha.source_scene})));
      continue;
    }
    if (floor_res.unbounded) {
      report.skipped.push_back(std::format(
          "scene {} phase {} [{}]: the future cost is unbounded below",
          scene_uid,
          phase_uid,
          to_string(domain)));
      continue;
    }
    if (!floor_res.optimal) {
      report.skipped.push_back(std::format(
          "scene {} phase {} [{}]: the future-cost LP ended without an "
          "optimal, infeasible or unbounded status",
          scene_uid,
          phase_uid,
          to_string(domain)));
      continue;
    }
    if (has_floor) {
      auto rec = record_base(CutOracleKind::alpha_floor);
      rec.origin = std::format("alpha[{}]", a);
      rec.q_value = (floor_res.value + tp.constant) * so;
      rec.cut_value = unit * lb * so;
      rec.min_gap = rec.q_value - rec.cut_value;
      rec.state = floor_res.x;
      rec.violated = is_violation(rec.min_gap, rec.q_value, rec.cut_value);
      report.records.push_back(std::move(rec));
    }

    // Q at the forward trial state (tightness of this column's cuts).
    double q_trial = std::numeric_limits<double>::quiet_NaN();
    if (any_row && nd.trial_state.size() == tp.x_cols.size()
        && !nd.trial_state.empty())
    {
      std::vector<std::pair<double, double>> saved;
      saved.reserve(tp.x_cols.size());
      for (std::size_t l = 0; l < tp.x_cols.size(); ++l) {
        const auto xc = static_cast<std::size_t>(tp.x_cols[l]);
        saved.emplace_back(tp.li.get_col_low_raw()[xc],
                           tp.li.get_col_upp_raw()[xc]);
      }
      for (std::size_t l = 0; l < tp.x_cols.size(); ++l) {
        tp.li.set_col_raw(ColIndex {static_cast<Index>(tp.x_cols[l])},
                          nd.trial_state[l]);
      }
      if (const auto res = solve(tp, tp.base_obj); res.optimal) {
        q_trial = (res.value + tp.constant) * so;
      }
      for (std::size_t l = 0; l < tp.x_cols.size(); ++l) {
        const auto xc = ColIndex {static_cast<Index>(tp.x_cols[l])};
        tp.li.set_col_low_raw(xc, saved[l].first);
        tp.li.set_col_upp_raw(xc, saved[l].second);
      }
    }

    for (const auto& pr : rows) {
      if (std::cmp_not_equal(pr.alpha, a)) {
        continue;
      }
      // cut(x) = (unit / A_alpha) (b - a.x);  minimise  Q(x) - cut(x).
      const double scale = unit / pr.a_alpha;
      auto obj = tp.base_obj;
      for (std::size_t l = 0; l < pr.x_coef.size(); ++l) {
        obj[static_cast<std::size_t>(tp.x_cols[l])] += scale * pr.x_coef[l];
      }
      const auto res = solve(tp, obj);
      auto rec = record_base(CutOracleKind::optimality);
      rec.row = pr.row;
      rec.origin = pr.tag.origin;
      rec.iteration_uid = pr.tag.iteration_uid;
      rec.extra = pr.tag.extra;
      if (res.optimal) {
        rec.state = res.x;
        double ax = 0.0;
        for (std::size_t l = 0; l < pr.x_coef.size(); ++l) {
          ax += pr.x_coef[l] * res.x[l];
        }
        rec.cut_value = scale * (pr.rhs - ax) * so;
        rec.q_value = (res.value - (scale * ax) + tp.constant) * so;
        rec.min_gap = rec.q_value - rec.cut_value;
        rec.violated = is_violation(rec.min_gap, rec.q_value, rec.cut_value);
        if (std::isfinite(q_trial)) {
          double ax_trial = 0.0;
          for (std::size_t l = 0; l < pr.x_coef.size(); ++l) {
            ax_trial += pr.x_coef[l] * nd.trial_state[l];
          }
          rec.trial_gap = q_trial - (scale * (pr.rhs - ax_trial) * so);
        }
      } else if (res.unbounded) {
        rec.min_gap = -oracle_inf;
        rec.violated = true;
      } else {
        // Infeasible cannot happen here (the floor solve was feasible):
        // the solver gave no usable status.
        report.skipped.push_back(std::format(
            "scene {} phase {} row {} ({}) [{}]: the check LP ended without "
            "an optimal, infeasible or unbounded status",
            scene_uid,
            phase_uid,
            pr.row,
            pr.tag.origin,
            to_string(domain)));
        continue;
      }
      report.records.push_back(std::move(rec));
    }
  }

  // ── Feasibility rows: must keep every state with a feasible future ───
  if (std::ranges::any_of(rows, [](const ParsedRow& r) { return r.alpha < 0; }))
  {
    auto tp = build_tail_problem(scene, phase, domain, -1);
    for (const auto& pr : rows) {
      if (pr.alpha >= 0) {
        continue;
      }
      std::vector<double> obj(tp.base_obj.size(), 0.0);
      for (std::size_t l = 0; l < pr.x_coef.size(); ++l) {
        obj[static_cast<std::size_t>(tp.x_cols[l])] = pr.x_coef[l];
      }
      const auto res = solve(tp, obj);
      auto rec = record_base(CutOracleKind::feasibility);
      rec.row = pr.row;
      rec.origin = pr.tag.origin;
      rec.iteration_uid = pr.tag.iteration_uid;
      rec.extra = pr.tag.extra;
      if (res.optimal) {
        rec.state = res.x;
        rec.q_value = res.value;  // min a.x
        rec.cut_value = pr.rhs;
        rec.min_gap = res.value - pr.rhs;
        rec.violated = is_violation(rec.min_gap, res.value, pr.rhs);
      } else if (res.unbounded) {
        rec.min_gap = -oracle_inf;
        rec.violated = true;
      } else if (res.infeasible) {
        continue;  // no state has a feasible future
      } else {
        report.skipped.push_back(std::format(
            "scene {} phase {} row {} ({}) [{}]: the check LP ended without "
            "an optimal, infeasible or unbounded status",
            scene_uid,
            phase_uid,
            pr.row,
            pr.tag.origin,
            to_string(domain)));
        continue;
      }
      report.records.push_back(std::move(rec));
    }
  }
}

std::vector<double> SddpCutOracle::Impl::one_step_values(
    int scene,
    int phase,
    const std::vector<std::vector<double>>& states,
    bool own_data)
{
  std::vector<double> values(states.size(), 0.0);
  const auto scene_index = SceneIndex {scene};
  const auto phase_index = PhaseIndex {phase};
  const auto& sim = planning_lp->simulation();
  auto& sys = planning_lp->system(scene_index, phase_index);
  const auto& li = live_li(scene, phase);
  const auto& in_links = node(scene, phase - 1).out_links;
  const auto branches = own_data ? std::vector<OracleBranch> {OracleBranch {}}
                                 : resolve_branches(scene, phase);
  auto clone = li.clone();
  // The clone carries the live LP's tag ("SDDP Forward [...]"): its
  // solves are the oracle's, and the log must say so.
  clone.set_log_tag(std::format("SDDP cut oracle [s{} p{}]",
                                sim.uid_of(scene_index),
                                sim.uid_of(phase_index)));
  auto opts = options.solver_options;
  opts.log_level = 0;
  const double so = li.scale_objective();
  for (const auto& br : branches) {
    if (br.is_aperture()) {
      oracle_apply_aperture(sys,
                            sim.phases()[phase_index],
                            sim.scenes()[scene_index].scenarios().front(),
                            br,
                            options.aperture_cache,
                            clone);
    }
    for (std::size_t k = 0; k < states.size(); ++k) {
      if (!std::isfinite(values[k])) {
        continue;
      }
      for (std::size_t l = 0; l < in_links.size(); ++l) {
        const auto dep = ColIndex {static_cast<Index>(in_links[l].dep_col)};
        clone.set_col_raw(dep, states[k][l] / clone.get_col_scale(dep));
      }
      const auto status = clone.resolve(opts);
      ++lps_solved;
      if (status.has_value() && clone.is_optimal()) {
        values[k] += br.weight * clone.get_obj_value_raw() * so;
      } else {
        values[k] = oracle_inf;
      }
    }
  }
  return values;
}

void SddpCutOracle::Impl::audit_cell_one_step(int scene,
                                              int phase,
                                              std::optional<int> iteration_uid,
                                              int random_samples,
                                              CutOracleReport& report)
{
  const auto& nd = node(scene, phase);
  const auto& sim = planning_lp->simulation();
  const auto scene_uid = sim.uid_of(SceneIndex {scene});
  const auto phase_uid = sim.uid_of(PhaseIndex {phase});
  const auto& li = live_li(scene, phase);
  const int nrows_live = static_cast<int>(li.get_numrows());
  const double inf = li.infinity();
  if (nrows_live <= nd.base_rows) {
    return;
  }
  if (nd.alphas.empty()) {
    report.skipped.push_back(std::format(
        "scene {} phase {}: no future-cost column is registered (user "
        "alpha): rows not checked",
        scene_uid,
        phase_uid));
    return;
  }

  // ── Rows over the future-cost and state columns ───────────────────────
  struct Row
  {
    int row {-1};
    OracleRowTag tag {};
    int alpha {-1};
    double a_alpha {0.0};
    double rhs {0.0};
    std::vector<double> x_coef {};
  };
  std::vector<Row> rows;
  for (int row = nd.base_rows; row < nrows_live; ++row) {
    Row pr;
    pr.row = row;
    pr.tag = oracle_row_tag(li, row);
    if (iteration_uid && pr.tag.iteration_uid != *iteration_uid) {
      continue;
    }
    const auto ri = RowIndex {static_cast<Index>(row)};
    const double rlb = oracle_norm_bound(
        li.get_row_low_raw()[static_cast<std::size_t>(row)], inf);
    const double rub = oracle_norm_bound(
        li.get_row_upp_raw()[static_cast<std::size_t>(row)], inf);
    int alphas_in_row = 0;
    for (std::size_t a = 0; a < nd.alphas.size(); ++a) {
      const double v =
          li.get_coeff_raw(ri, ColIndex {static_cast<Index>(nd.alphas[a].col)});
      if (v != 0.0) {
        pr.alpha = static_cast<int>(a);
        pr.a_alpha = v;
        ++alphas_in_row;
      }
    }
    if (oracle_is_free_side(rlb) || !oracle_is_free_side(rub)
        || alphas_in_row > 1)
    {
      report.skipped.push_back(
          std::format("scene {} phase {} row {} ({}): not a '>=' row over one "
                      "future-cost column and the state columns",
                      scene_uid,
                      phase_uid,
                      row,
                      pr.tag.origin));
      continue;
    }
    pr.rhs = rlb;
    pr.x_coef.reserve(nd.out_links.size());
    for (const auto& link : nd.out_links) {
      pr.x_coef.push_back(
          li.get_coeff_raw(ri, ColIndex {static_cast<Index>(link.src_col)})
          / link.src_scale);
    }
    rows.push_back(std::move(pr));
  }
  if (rows.empty()) {
    return;
  }

  // ── Sampled states ────────────────────────────────────────────────────
  const auto n = nd.out_links.size();
  std::vector<std::vector<double>> states;
  const auto bounded = [&](std::size_t l, bool high)
  {
    const auto& link = nd.out_links[l];
    const double v = high ? link.src_upp : link.src_low;
    if (std::isfinite(v)) {
      return v;
    }
    return l < nd.trial_state.size() ? nd.trial_state[l] : 0.0;
  };
  if (nd.trial_state.size() == n) {
    states.push_back(nd.trial_state);
  }
  for (const bool high : {false, true}) {
    std::vector<double> x(n);
    for (std::size_t l = 0; l < n; ++l) {
      x[l] = bounded(l, high);
    }
    states.push_back(std::move(x));
  }
  // Deterministic low-discrepancy points (no shared RNG state).
  std::uint64_t seed = 0x9E3779B97F4A7C15ULL
      ^ (static_cast<std::uint64_t>(scene) << 32U)
      ^ static_cast<std::uint64_t>(phase);
  const auto next_unit = [&seed]
  {
    seed ^= seed << 13U;
    seed ^= seed >> 7U;
    seed ^= seed << 17U;
    return static_cast<double>(seed >> 11U) / 9007199254740992.0;
  };
  for (int k = 0; k < random_samples; ++k) {
    std::vector<double> x(n);
    for (std::size_t l = 0; l < n; ++l) {
      const double lo = bounded(l, false);
      const double hi = bounded(l, true);
      x[l] = lo + ((hi - lo) * next_unit());
    }
    states.push_back(std::move(x));
  }

  // ── Next-phase expected values, one per future-cost column ───────────
  std::vector<std::vector<double>> values(nd.alphas.size());
  for (std::size_t a = 0; a < nd.alphas.size(); ++a) {
    values[a] = one_step_values(
        nd.alphas[a].source_scene, phase + 1, states, /*own_data=*/false);
  }
  // The forward pass follows the scene's own data: a feasibility row may
  // also exclude a state that is infeasible on that path.
  std::vector<double> own_values;
  if (std::ranges::any_of(rows, [](const Row& r) { return r.alpha < 0; })) {
    own_values = one_step_values(scene, phase + 1, states, /*own_data=*/true);
  }
  report.sampled_states += states.size();
  for (std::size_t k = 0; k < states.size(); ++k) {
    const bool infeasible =
        std::ranges::any_of(values,
                            [k](const std::vector<double>& v)
                            { return !std::isfinite(v[k]); })
        || (!own_values.empty() && !std::isfinite(own_values[k]));
    if (infeasible) {
      ++report.infeasible_states;
    }
  }

  const auto is_violation = [&](double gap, double lhs, double rhs)
  {
    return gap < -(options.abs_tol
                   + (options.rel_tol * (std::abs(lhs) + std::abs(rhs))));
  };
  for (const auto& pr : rows) {
    CutOracleRecord rec;
    rec.domain = CutOracleDomain::sampled;
    rec.scene_uid = scene_uid;
    rec.phase_uid = phase_uid;
    rec.row = pr.row;
    rec.origin = pr.tag.origin;
    rec.iteration_uid = pr.tag.iteration_uid;
    rec.extra = pr.tag.extra;
    rec.min_gap = oracle_inf;
    bool any = false;
    for (std::size_t k = 0; k < states.size(); ++k) {
      double ax = 0.0;
      for (std::size_t l = 0; l < n; ++l) {
        ax += pr.x_coef[l] * states[k][l];
      }
      double q = 0.0;
      double cut = 0.0;
      if (pr.alpha >= 0) {
        rec.kind = CutOracleKind::optimality;
        const auto a = static_cast<std::size_t>(pr.alpha);
        q = values[a][k];
        if (!std::isfinite(q)) {
          continue;  // infeasible future: any cut is valid here
        }
        cut = nd.alphas[a].scale * (pr.rhs - ax) / pr.a_alpha;
      } else {
        rec.kind = CutOracleKind::feasibility;
        // The row must keep a state whose whole future is feasible.
        const bool feasible = std::isfinite(own_values[k])
            && std::ranges::all_of(values,
                                   [k](const std::vector<double>& v)
                                   { return std::isfinite(v[k]); });
        if (!feasible) {
          continue;
        }
        q = ax;
        cut = pr.rhs;
      }
      any = true;
      if (q - cut < rec.min_gap) {
        rec.min_gap = q - cut;
        rec.q_value = q;
        rec.cut_value = cut;
        rec.state = states[k];
      }
    }
    if (!any) {
      ++report.unchecked_rows;
      continue;
    }
    rec.violated = is_violation(rec.min_gap, rec.q_value, rec.cut_value);
    report.records.push_back(std::move(rec));
  }
}

// ─── Public interface ───────────────────────────────────────────────────────

SddpCutOracle::SddpCutOracle(PlanningLP& planning_lp,
                             const SDDPOptions& sddp_options,
                             CutOracleOptions options)
    : m_impl_(std::make_unique<Impl>())
{
  m_impl_->planning_lp = &planning_lp;
  m_impl_->sddp_options = &sddp_options;
  m_impl_->options = std::move(options);
}

SddpCutOracle::~SddpCutOracle() = default;
SddpCutOracle::SddpCutOracle(SddpCutOracle&&) noexcept = default;
SddpCutOracle& SddpCutOracle::operator=(SddpCutOracle&&) noexcept = default;

void SddpCutOracle::capture()
{
  m_impl_->ensure_sized();
  // Links of phase t-1 are needed to prepare phase t: ascending order.
  for (int s = 0; s < m_impl_->num_scenes(); ++s) {
    for (int p = 0; p < m_impl_->num_phases(); ++p) {
      m_impl_->capture_cell(s, p);
    }
  }
}

void SddpCutOracle::capture_cell(SceneIndex scene_index, PhaseIndex phase_index)
{
  m_impl_->capture_cell(static_cast<int>(scene_index.value_of()),
                        static_cast<int>(phase_index.value_of()));
}

void SddpCutOracle::prepare()
{
  m_impl_->ensure_sized();
}

CutOracleReport SddpCutOracle::audit(std::optional<int> iteration_uid)
{
  CutOracleReport report;
  auto& impl = *m_impl_;
  impl.ensure_sized();
  impl.lps_solved = 0;
  impl.tree_nodes = 0;
  const auto& sim = impl.planning_lp->simulation();
  for (int s = 0; s < impl.num_scenes(); ++s) {
    bool scene_ok = true;
    for (int p = 0; p < impl.num_phases(); ++p) {
      const auto& nd = impl.node(s, p);
      if (!nd.captured || !nd.skip_reason.empty()) {
        report.skipped.push_back(
            std::format("scene {}: {}",
                        sim.uid_of(SceneIndex {s}),
                        nd.captured ? nd.skip_reason : "model not captured"));
        scene_ok = false;
        break;
      }
    }
    if (!scene_ok) {
      continue;
    }
    for (int p = 0; p + 1 < impl.num_phases(); ++p) {
      try {
        if (impl.options.check_reachable) {
          impl.audit_cell(
              s, p, CutOracleDomain::reachable, iteration_uid, report);
        }
        if (impl.options.check_box) {
          impl.audit_cell(s, p, CutOracleDomain::box, iteration_uid, report);
        }
      } catch (const std::exception& ex) {
        report.skipped.push_back(std::format("scene {} phase {}: {}",
                                             sim.uid_of(SceneIndex {s}),
                                             sim.uid_of(PhaseIndex {p}),
                                             ex.what()));
      }
      impl.release_reopened();
    }
  }
  report.lps_solved = impl.lps_solved;
  report.tree_nodes = impl.tree_nodes;
  impl.release_reopened();
  return report;
}

CutOracleReport SddpCutOracle::audit_one_step(std::optional<int> iteration_uid,
                                              int random_samples)
{
  CutOracleReport report;
  auto& impl = *m_impl_;
  impl.ensure_sized();
  impl.lps_solved = 0;
  const auto& sim = impl.planning_lp->simulation();
  for (int s = 0; s < impl.num_scenes(); ++s) {
    for (int p = 0; p + 1 < impl.num_phases(); ++p) {
      const auto& nd = impl.node(s, p);
      if (!nd.captured || !nd.skip_reason.empty()) {
        report.skipped.push_back(
            std::format("scene {} phase {}: {}",
                        sim.uid_of(SceneIndex {s}),
                        sim.uid_of(PhaseIndex {p}),
                        nd.captured ? nd.skip_reason : "model not captured"));
        continue;
      }
      try {
        impl.audit_cell_one_step(s, p, iteration_uid, random_samples, report);
      } catch (const std::exception& ex) {
        report.skipped.push_back(std::format("scene {} phase {}: {}",
                                             sim.uid_of(SceneIndex {s}),
                                             sim.uid_of(PhaseIndex {p}),
                                             ex.what()));
      }
      impl.release_reopened();
    }
  }
  report.lps_solved = impl.lps_solved;
  impl.release_reopened();
  return report;
}

double SddpCutOracle::tail_value(SceneIndex scene_index,
                                 PhaseIndex phase_index,
                                 const std::vector<double>& state)
{
  auto& impl = *m_impl_;
  const int s = static_cast<int>(scene_index.value_of());
  const int p = static_cast<int>(phase_index.value_of());
  if (p < 1) {
    throw std::invalid_argument(
        "SddpCutOracle::tail_value: phase must be >= 1");
  }
  auto tp = impl.build_tail_problem(s, p - 1, CutOracleDomain::box, s);
  if (state.size() != tp.x_cols.size()) {
    throw std::invalid_argument(std::format(
        "SddpCutOracle::tail_value: {} state values given, {} links",
        state.size(),
        tp.x_cols.size()));
  }
  for (std::size_t l = 0; l < state.size(); ++l) {
    tp.li.set_col_raw(ColIndex {static_cast<Index>(tp.x_cols[l])}, state[l]);
  }
  const auto res = impl.solve(tp, tp.base_obj);
  if (!res.optimal) {
    return oracle_inf;
  }
  return (res.value + tp.constant) * impl.node(s, p).scale_objective;
}

double SddpCutOracle::true_optimum()
{
  auto& impl = *m_impl_;
  double total = 0.0;
  // The tree of one scene may reach every other scene (multicut).
  for (int s = 0; s < impl.num_scenes(); ++s) {
    for (int p = 0; p < impl.num_phases(); ++p) {
      if (const auto& nd = impl.node(s, p);
          !nd.captured || !nd.skip_reason.empty())
      {
        return std::numeric_limits<double>::quiet_NaN();
      }
    }
  }
  for (int s = 0; s < impl.num_scenes(); ++s) {
    OracleDe de;
    const auto& root = impl.node(s, 0);
    const int off = de.add_cell(root.own, 1.0);
    if (impl.num_phases() > 1) {
      std::vector<OracleStateRef> out_state;
      out_state.reserve(root.out_links.size());
      for (const auto& link : root.out_links) {
        out_state.push_back(OracleStateRef {
            .col = off + link.src_col,
            .scale = link.src_scale,
        });
      }
      impl.add_future(de, s, 0, out_state, 1.0);
    }
    const auto flat = de.flatten();
    Impl::TailProblem tp {
        .li = LinearInterface {impl.solver_name(s), flat},
        .base_obj = de.objective(),
        .x_cols = {},
        .constant = de.constant(),
    };
    const auto res = impl.solve(tp, tp.base_obj);
    if (!res.optimal) {
      return oracle_inf;
    }
    total += (res.value + tp.constant) * root.scale_objective;
  }
  return total;
}

std::vector<std::string> SddpCutOracle::state_names(
    SceneIndex scene_index, PhaseIndex phase_index) const
{
  std::vector<std::string> names;
  for (const auto& link : m_impl_
                              ->node(static_cast<int>(scene_index.value_of()),
                                     static_cast<int>(phase_index.value_of()))
                              .out_links)
  {
    names.push_back(link.name);
  }
  return names;
}

std::vector<std::pair<double, double>> SddpCutOracle::state_box(
    SceneIndex scene_index, PhaseIndex phase_index) const
{
  std::vector<std::pair<double, double>> box;
  for (const auto& link : m_impl_
                              ->node(static_cast<int>(scene_index.value_of()),
                                     static_cast<int>(phase_index.value_of()))
                              .out_links)
  {
    box.emplace_back(link.src_low, link.src_upp);
  }
  return box;
}

std::optional<double> SddpCutOracle::cut_value(SceneIndex scene_index,
                                               PhaseIndex phase_index,
                                               Index row,
                                               const std::vector<double>& state)
{
  auto& impl = *m_impl_;
  const int s = static_cast<int>(scene_index.value_of());
  const int p = static_cast<int>(phase_index.value_of());
  const auto& nd = impl.node(s, p);
  const auto& li = impl.live_li(s, p);
  const auto coefs = oracle_extract_row(li, static_cast<int>(row));
  double a_alpha = 0.0;
  double alpha_scale = 1.0;
  double ax = 0.0;
  for (const auto& [c, v] : coefs) {
    const auto ia = std::ranges::find_if(
        nd.alphas, [c](const OracleAlpha& a) { return a.col == c; });
    if (ia != nd.alphas.end()) {
      if (a_alpha != 0.0) {
        return std::nullopt;
      }
      a_alpha = v;
      alpha_scale = ia->scale;
      continue;
    }
    const auto it = std::ranges::find_if(
        nd.out_links, [c](const OracleLink& l) { return l.src_col == c; });
    if (it == nd.out_links.end()) {
      return std::nullopt;
    }
    const auto l = static_cast<std::size_t>(it - nd.out_links.begin());
    if (l >= state.size()) {
      return std::nullopt;
    }
    ax += (v / it->src_scale) * state[l];
  }
  if (a_alpha == 0.0) {
    return std::nullopt;
  }
  const double rlb = li.get_row_low_raw()[static_cast<std::size_t>(row)];
  // alpha_phys >= scale_alpha (b - a.x) / A_alpha
  return alpha_scale * (rlb - ax) / a_alpha;
}

// ─── Scene exchangeability (cut_sharing = one_phi) ──────────────────────────

namespace
{

[[nodiscard]] bool ex_differ(double u, double v) noexcept
{
  constexpr double rel_tol = 1.0e-9;
  if (oracle_is_free_side(u) || oracle_is_free_side(v)) {
    return u != v;
  }
  return std::abs(u - v) > rel_tol * (1.0 + std::abs(u) + std::abs(v));
}

[[nodiscard]] double ex_phys_bound(double raw, double scale) noexcept
{
  return oracle_is_free_side(raw) ? raw : raw * scale;
}

/// One scene's phase LP as built (no aperture), read once, plus the
/// writes of each compared aperture captured on the live LP.
struct ExCell
{
  OracleCell cell {};  ///< every row's bounds; the matrix when has_matrix
  std::vector<double> row_scale {};
  std::vector<bool> skip_col {};
  bool has_matrix {false};
  double inf {oracle_dbl_max};
  double scale_objective {1.0};
  std::vector<LpWriteCapture> caps {};  ///< one per compared aperture
  int flat_nrows {0};  ///< rows past it are kept in physical units
  /// The cell cannot be rebuilt from gtopt's model data (a structural
  /// write was not mirrored); it is reported as different, never read
  /// from the solver.
  std::string unavailable {};  ///< why; empty = available
};

/// Captured writes are raw; rows past the snapshot are physical in the
/// model view, so undo their row scale there.
void ex_capture_to_view_units(const LinearInterface& li,
                              int flat_nrows,
                              LpWriteCapture& cap)
{
  const auto to_phys = [&](RowIndex r, double v)
  {
    return (static_cast<Index>(r) < flat_nrows || li.is_pos_inf(v)
            || li.is_neg_inf(v))
        ? v
        : v * li.get_row_scale(r);
  };
  for (auto& [r, b] : cap.row_bounds) {
    if (b.first) {
      b.first = to_phys(r, *b.first);
    }
    if (b.second) {
      b.second = to_phys(r, *b.second);
    }
  }
  for (auto& [rc, v] : cap.coeffs) {
    if (static_cast<Index>(rc.first) >= flat_nrows) {
      v *= li.get_row_scale(rc.first);
    }
  }
}

/// Raw bounds of column @p c with @p cap (may be null) applied.
[[nodiscard]] std::pair<double, double> ex_col_bounds(const ExCell& x,
                                                      const LpWriteCapture* cap,
                                                      std::size_t c)
{
  double lb = x.cell.collb[c];
  double ub = x.cell.colub[c];
  if (cap != nullptr) {
    if (const auto it = cap->col_bounds.find(ColIndex {static_cast<Index>(c)});
        it != cap->col_bounds.end())
    {
      if (it->second.first) {
        lb = oracle_norm_bound(*it->second.first, x.inf);
      }
      if (it->second.second) {
        ub = oracle_norm_bound(*it->second.second, x.inf);
      }
    }
  }
  return {lb, ub};
}

/// Raw bounds of row @p r with @p cap (may be null) applied.
[[nodiscard]] std::pair<double, double> ex_row_bounds(const ExCell& x,
                                                      const LpWriteCapture* cap,
                                                      std::size_t r)
{
  double lb = x.cell.rowlb[r];
  double ub = x.cell.rowub[r];
  if (cap != nullptr) {
    if (const auto it = cap->row_bounds.find(RowIndex {static_cast<Index>(r)});
        it != cap->row_bounds.end())
    {
      if (it->second.first) {
        lb = oracle_norm_bound(*it->second.first, x.inf);
      }
      if (it->second.second) {
        ub = oracle_norm_bound(*it->second.second, x.inf);
      }
    }
  }
  return {lb, ub};
}

/// Physical entries of row @p r (raw x row_scale / col_scale), without
/// the cell's skipped columns, columns ascending.
void ex_phys_row(const ExCell& x,
                 const LpWriteCapture* cap,
                 std::size_t r,
                 OracleCoefs& scratch,
                 OracleCoefs& out)
{
  scratch = x.cell.rows[r];
  if (cap != nullptr) {
    oracle_overlay_row(*cap, static_cast<int>(r), scratch);
  }
  out.clear();
  for (const auto& [c, v] : scratch) {
    const auto ci = static_cast<std::size_t>(c);
    if (!x.skip_col[ci]) {
      out.emplace_back(c, v * x.row_scale[r] / x.cell.col_scale[ci]);
    }
  }
}

/// Sorted, de-duplicated union of @p base and the indices @p cap writes.
template<typename Fn>
[[nodiscard]] std::vector<std::size_t> ex_union(
    const std::vector<std::size_t>& base,
    std::size_t limit,
    const Fn& add_written)
{
  std::vector<std::size_t> out = base;
  add_written(out);
  std::ranges::sort(out);
  const auto [first, last] = std::ranges::unique(out);
  out.erase(first, last);
  while (!out.empty() && out.back() >= limit) {
    out.pop_back();
  }
  return out;
}

/// Branches compared in a phase of @p n: all, or (sample) at most @p k:
/// first, last and evenly spaced between.
[[nodiscard]] std::vector<std::size_t> ex_select_branches(
    std::size_t n, ExchangeabilityCheck mode, std::size_t k)
{
  std::vector<std::size_t> sel;
  if (mode != ExchangeabilityCheck::sample || n <= k || k == 0) {
    sel.resize(n);
    std::ranges::iota(sel, std::size_t {0});
    return sel;
  }
  if (k == 1) {
    return {0};
  }
  for (std::size_t i = 0; i < k; ++i) {
    const auto idx = static_cast<std::size_t>(
        std::llround(static_cast<double>(i) * static_cast<double>(n - 1)
                     / static_cast<double>(k - 1)));
    if (sel.empty() || sel.back() != idx) {
      sel.push_back(idx);
    }
  }
  return sel;
}

/// One candidate scene in one phase.
struct ExSceneOutcome
{
  bool compared {false};
  bool size_ok {false};
  bool both_matrix {false};
  int diff_branch {-1};  ///< position in the phase's selection; -1 = none
  std::vector<std::string> lines {};
};

}  // namespace

SceneExchangeability SddpCutOracle::check_scene_exchangeability(
    PlanningLP& planning_lp,
    const SDDPOptions& sddp_options,
    std::size_t max_probe_entries,
    const ApertureDataCache* aperture_cache)
{
  ExchangeabilityCheckOptions check_options;
  check_options.max_probe_entries = max_probe_entries;
  check_options.aperture_cache = aperture_cache;
  return check_scene_exchangeability(planning_lp, sddp_options, check_options);
}

SceneExchangeability SddpCutOracle::check_scene_exchangeability(
    PlanningLP& planning_lp,
    const SDDPOptions& sddp_options,
    const ExchangeabilityCheckOptions& check_options)
{
  const auto t_start = std::chrono::steady_clock::now();
  SceneExchangeability out;
  constexpr std::size_t max_differences = 8;
  const std::size_t max_probe_entries = check_options.max_probe_entries;

  CutOracleOptions oracle_opts;
  oracle_opts.matrices = false;
  oracle_opts.aperture_cache = check_options.aperture_cache;
  SddpCutOracle oracle(planning_lp, sddp_options, oracle_opts);
  auto& impl = *oracle.m_impl_;
  impl.ensure_sized();
  auto& sim = planning_lp.simulation();
  const int num_scenes = impl.num_scenes();
  const int num_phases = impl.num_phases();
  if (num_scenes < 2) {
    out.group.assign(static_cast<std::size_t>(num_scenes), 0);
    return out;
  }
  const auto masses = scene_probability_masses(sim);
  const auto poll_stop = [&check_options]
  { return check_options.stop_requested && check_options.stop_requested(); };

  /// Read one (scene, phase) cell once and capture the writes of the
  /// selected apertures.  @p sel null: select from this scene's own
  /// branch count and return the selection in @p sel_out.
  const auto load_cell = [&](int scene,
                             int phase,
                             const std::vector<std::size_t>* sel,
                             std::vector<std::size_t>* sel_out) -> ExCell
  {
    ExCell x;
    const auto scene_index = SceneIndex {scene};
    const auto phase_index = PhaseIndex {phase};
    auto& sys = planning_lp.system(scene_index, phase_index);
    auto& li = sys.linear_interface();
    // `own_data_only`: the scene's own data, no aperture applied.
    const auto branches = check_options.own_data_only
        ? decltype(impl.resolve_branches(scene, phase)) {}
        : impl.resolve_branches(scene, phase);
    // gtopt's own model data only: the snapshot it built, the rows and
    // columns it added and the writes it recorded.  No backend is
    // built and nothing is read back from the solver.
    auto view = li.model_view(max_probe_entries);
    if (!view) {
      x.unavailable = view.error();
      return x;
    }
    const auto nrows = view->nrows;
    const auto ncols = static_cast<std::size_t>(view->ncols);
    x.has_matrix = view->has_matrix;
    x.inf = li.infinity();
    x.scale_objective = li.scale_objective();
    x.flat_nrows = view->flat_nrows;
    x.cell.ncols = view->ncols;
    x.cell.col_scale.resize(ncols);
    for (std::size_t c = 0; c < ncols; ++c) {
      x.cell.col_scale[c] = li.get_col_scale(ColIndex {static_cast<Index>(c)});
    }
    x.cell.obj = view->obj;
    x.cell.obj_constant_raw = li.get_obj_constant_raw();
    x.cell.rowlb = view->rowlb;
    x.cell.rowub = view->rowub;
    x.row_scale = view->row_scale;
    const auto nr = static_cast<std::size_t>(nrows);
    x.cell.rows.resize(x.has_matrix ? nr : 0);
    if (x.has_matrix) {
      for (std::size_t r = 0; r < nr; ++r) {
        const auto cols = view->rows.cols(r);
        const auto vals = view->rows.vals(r);
        auto& row = x.cell.rows[r];
        row.reserve(cols.size());
        for (std::size_t k = 0; k < cols.size(); ++k) {
          row.emplace_back(cols[k], vals[k]);
        }
      }
    }
    view->rows = {};
    // Incoming-state and future-cost columns carry trial values / cuts.
    x.skip_col.assign(ncols, false);
    for (const auto& [key, svar] :
         sim.state_variables(scene_index, phase_index))
    {
      if (key.class_name == sddp_alpha_lp_class
          && !check_options.compare_future_cost)
      {
        x.skip_col[to_size(svar.col())] = true;
      }
    }
    // Phase 0 has no incoming state links (its initial state is data).
    if (phase > 0) {
      for (const auto& [key, svar] :
           sim.state_variables(scene_index, PhaseIndex {phase - 1}))
      {
        for (const auto& dep : svar.dependent_variables()) {
          if (dep.phase_index() == phase_index
              && dep.scene_index() == scene_index)
          {
            x.skip_col[to_size(dep.col())] = true;
          }
        }
      }
    }
    std::vector<std::size_t> own_sel;
    if (sel == nullptr) {
      own_sel = check_options.own_data_only
          ? std::vector<std::size_t> {0}
          : ex_select_branches(branches.size(),
                               check_options.mode,
                               check_options.sample_apertures);
      sel = &own_sel;
    }
    // Each aperture: its writes captured on the live LP, nothing applied.
    // Each aperture: its writes captured, nothing applied; reads of the
    // column bounds (the cross-phase AR lag) are served from the view.
    x.caps.resize(sel->size());
    const auto& base_scenario = sim.scenes()[scene_index].scenarios().front();
    for (std::size_t k = 0; k < sel->size(); ++k) {
      const auto b = (*sel)[k];
      if (b < branches.size() && branches[b].is_aperture()) {
        {
          const LinearInterface::WriteCaptureScope scope(
              li, x.caps[k], view->collb, view->colub);
          oracle_apply_aperture(sys,
                                sim.phases()[phase_index],
                                base_scenario,
                                branches[b],
                                check_options.aperture_cache,
                                li);
        }
        ex_capture_to_view_units(li, x.flat_nrows, x.caps[k]);
      }
    }
    x.cell.collb = std::move(view->collb);
    x.cell.colub = std::move(view->colub);
    for (auto* bounds :
         {&x.cell.collb, &x.cell.colub, &x.cell.rowlb, &x.cell.rowub})
    {
      for (auto& b : *bounds) {
        b = oracle_norm_bound(b, x.inf);
      }
    }
    if (sel_out != nullptr) {
      *sel_out = *sel;
    }
    return x;
  };

  /// Compare @p cur with the reference @p ref over the selected
  /// apertures: the shared data once, then per aperture only the
  /// entries that differ there or that either aperture writes.  Lines in
  /// the serial order: columns ascending (bounds, then cost), then rows
  /// ascending (bounds, then coefficients).
  const auto compare = [&](const ExCell& ref,
                           const ExCell& cur,
                           int ref_scene,
                           int scene,
                           int phase,
                           bool record,
                           std::size_t& comparisons) -> ExSceneOutcome
  {
    ExSceneOutcome res;
    res.compared = true;
    const auto phase_uid = sim.uid_of(PhaseIndex {phase});
    const auto scene_uid = sim.uid_of(SceneIndex {scene});
    const auto ref_uid = sim.uid_of(SceneIndex {ref_scene});
    if (!cur.unavailable.empty() || !ref.unavailable.empty()) {
      ++comparisons;
      res.diff_branch = 0;
      if (record) {
        const bool cur_bad = !cur.unavailable.empty();
        res.lines.push_back(
            std::format("phase {} scene {}: the LP of scene {} cannot be "
                        "rebuilt from gtopt's model data ({}); treated as "
                        "different",
                        phase_uid,
                        scene_uid,
                        cur_bad ? scene_uid : ref_uid,
                        cur_bad ? cur.unavailable : ref.unavailable));
      }
      return res;
    }
    if (cur.cell.ncols != ref.cell.ncols
        || cur.cell.rowlb.size() != ref.cell.rowlb.size())
    {
      ++comparisons;
      res.diff_branch = 0;
      if (record) {
        res.lines.push_back(
            std::format("phase {} scene {}: LP size {}x{} differs from "
                        "scene {}'s {}x{}",
                        phase_uid,
                        scene_uid,
                        cur.cell.rowlb.size(),
                        cur.cell.ncols,
                        ref_uid,
                        ref.cell.rowlb.size(),
                        ref.cell.ncols));
      }
      return res;
    }
    res.size_ok = true;
    res.both_matrix = cur.has_matrix && ref.has_matrix;
    const double so = ref.scale_objective;
    const double mass_ref = masses[static_cast<std::size_t>(ref_scene)];
    const double ratio = mass_ref > 0.0
        ? masses[static_cast<std::size_t>(scene)] / mass_ref
        : 1.0;
    const auto ncols = static_cast<std::size_t>(ref.cell.ncols);
    const auto nrows = ref.cell.rowlb.size();

    const auto check_col = [&](std::size_t c,
                               const LpWriteCapture* rc,
                               const LpWriteCapture* cc,
                               std::vector<std::string>* lines) -> bool
    {
      if (ref.skip_col[c] || cur.skip_col[c]) {
        return false;
      }
      bool d = false;
      const double cs_ref = ref.cell.col_scale[c];
      const double cs_cur = cur.cell.col_scale[c];
      const auto [rlb, rub] = ex_col_bounds(ref, rc, c);
      const auto [clb, cub] = ex_col_bounds(cur, cc, c);
      if (ex_differ(ex_phys_bound(clb, cs_cur), ex_phys_bound(rlb, cs_ref))
          || ex_differ(ex_phys_bound(cub, cs_cur), ex_phys_bound(rub, cs_ref)))
      {
        d = true;
        if (lines != nullptr) {
          lines->push_back(std::format(
              "phase {} scene {}: bounds of column {} differ ([{}, {}] vs "
              "[{}, {}])",
              phase_uid,
              scene_uid,
              c,
              ex_phys_bound(clb, cs_cur),
              ex_phys_bound(cub, cs_cur),
              ex_phys_bound(rlb, cs_ref),
              ex_phys_bound(rub, cs_ref)));
        }
      }
      const double obj_cur = cur.cell.obj[c] * so / cs_cur;
      const double obj_ref = ref.cell.obj[c] * so / cs_ref;
      if (ex_differ(obj_cur, ratio * obj_ref)) {
        d = true;
        if (lines != nullptr) {
          lines->push_back(std::format(
              "phase {} scene {}: cost of column {} is {} against {} x {} "
              "(probability ratio x scene {}'s cost)",
              phase_uid,
              scene_uid,
              c,
              obj_cur,
              ratio,
              obj_ref,
              ref_uid));
        }
      }
      return d;
    };

    OracleCoefs scratch;
    OracleCoefs m_ref;
    OracleCoefs m_cur;
    const auto check_row = [&](std::size_t r,
                               const LpWriteCapture* rc,
                               const LpWriteCapture* cc,
                               std::vector<std::string>* lines) -> bool
    {
      bool d = false;
      const double rs_ref = ref.row_scale[r];
      const double rs_cur = cur.row_scale[r];
      const auto [rlb, rub] = ex_row_bounds(ref, rc, r);
      const auto [clb, cub] = ex_row_bounds(cur, cc, r);
      if (ex_differ(ex_phys_bound(clb, rs_cur), ex_phys_bound(rlb, rs_ref))
          || ex_differ(ex_phys_bound(cub, rs_cur), ex_phys_bound(rub, rs_ref)))
      {
        d = true;
        if (lines != nullptr) {
          lines->push_back(std::format(
              "phase {} scene {}: bounds of row {} differ ([{}, {}] vs "
              "[{}, {}])",
              phase_uid,
              scene_uid,
              r,
              ex_phys_bound(clb, rs_cur),
              ex_phys_bound(cub, rs_cur),
              ex_phys_bound(rlb, rs_ref),
              ex_phys_bound(rub, rs_ref)));
        }
      }
      if (!res.both_matrix) {
        return d;
      }
      ex_phys_row(ref, rc, r, scratch, m_ref);
      ex_phys_row(cur, cc, r, scratch, m_cur);
      bool same = m_ref.size() == m_cur.size();
      for (std::size_t k = 0; same && k < m_ref.size(); ++k) {
        same = m_ref[k].first == m_cur[k].first
            && !ex_differ(m_ref[k].second, m_cur[k].second);
      }
      if (!same) {
        d = true;
        if (lines != nullptr) {
          lines->push_back(
              std::format("phase {} scene {}: coefficients of row {} differ",
                          phase_uid,
                          scene_uid,
                          r));
        }
      }
      return d;
    };

    // Shared data, once: the entries that differ with no aperture.
    std::vector<std::size_t> diff_cols;
    std::vector<std::size_t> diff_rows;
    for (std::size_t c = 0; c < ncols; ++c) {
      if (check_col(c, nullptr, nullptr, nullptr)) {
        diff_cols.push_back(c);
      }
    }
    for (std::size_t r = 0; r < nrows; ++r) {
      if (check_row(r, nullptr, nullptr, nullptr)) {
        diff_rows.push_back(r);
      }
    }

    // Per aperture: those entries plus every entry either one writes.
    std::vector<std::string> lines;
    for (std::size_t k = 0; k < ref.caps.size(); ++k) {
      ++comparisons;
      const auto* rc = &ref.caps[k];
      const auto* cc = k < cur.caps.size() ? &cur.caps[k] : nullptr;
      const auto cols = ex_union(
          diff_cols,
          ncols,
          [&](std::vector<std::size_t>& v)
          {
            for (const auto* cap : {rc, cc}) {
              if (cap == nullptr) {
                continue;
              }
              for (const auto& [c, b] : cap->col_bounds) {
                v.push_back(static_cast<std::size_t>(static_cast<Index>(c)));
              }
            }
          });
      const auto rows = ex_union(
          diff_rows,
          nrows,
          [&](std::vector<std::size_t>& v)
          {
            for (const auto* cap : {rc, cc}) {
              if (cap == nullptr) {
                continue;
              }
              for (const auto& [r, b] : cap->row_bounds) {
                v.push_back(static_cast<std::size_t>(static_cast<Index>(r)));
              }
              for (const auto& [rcol, val] : cap->coeffs) {
                v.push_back(
                    static_cast<std::size_t>(static_cast<Index>(rcol.first)));
              }
            }
          });
      lines.clear();
      bool d = false;
      for (const auto c : cols) {
        d = check_col(c, rc, cc, record ? &lines : nullptr) || d;
      }
      for (const auto r : rows) {
        d = check_row(r, rc, cc, record ? &lines : nullptr) || d;
      }
      if (d) {
        res.diff_branch = static_cast<int>(k);
        res.lines = std::move(lines);
        return res;
      }
    }
    return res;
  };

  std::unique_ptr<AdaptiveWorkPool> pool;
  // Phases compared: [first_phase, end_phase).
  const int first_phase = std::clamp(check_options.first_phase, 0, num_phases);
  const int end_phase = check_options.end_phase < 0
      ? num_phases
      : std::clamp(check_options.end_phase, first_phase, num_phases);
  const int phases_compared = end_phase - first_phase;
  if (check_options.pool_cpu_factor > 0.0 && phases_compared > 1) {
    pool = make_solver_work_pool(check_options.pool_cpu_factor,
                                 /*cpu_threshold_override=*/0.0,
                                 std::chrono::milliseconds(50),
                                 check_options.pool_memory_limit_mb,
                                 "SDDP exchangeability pool");
  }
  const auto elapsed_s = [&t_start]
  {
    return std::chrono::duration<double>(std::chrono::steady_clock::now()
                                         - t_start)
        .count();
  };
  std::mutex log_mutex;
  double last_log_s = 0.0;

  // Groups: the first ungrouped scene is the reference of a new group;
  // every other ungrouped scene with no difference from it joins.
  int forming_group = 0;
  out.group.assign(static_cast<std::size_t>(num_scenes), -1);
  for (int ref_scene = 0; ref_scene < num_scenes; ++ref_scene) {
    if (out.group[static_cast<std::size_t>(ref_scene)] >= 0) {
      continue;
    }
    out.group[static_cast<std::size_t>(ref_scene)] = forming_group;
    std::vector<int> cands;
    for (int scene = ref_scene + 1; scene < num_scenes; ++scene) {
      if (out.group[static_cast<std::size_t>(scene)] < 0) {
        cands.push_back(scene);
      }
    }
    if (!cands.empty() && phases_compared > 0) {
      const bool record = forming_group == 0;
      const auto nc = cands.size();
      std::vector<std::vector<ExSceneOutcome>> outcomes(
          static_cast<std::size_t>(num_phases));
      // First phase at which a candidate differs (lets later phases skip
      // it, as the serial walk does).
      std::vector<std::atomic<int>> min_diff_phase(nc);
      for (auto& m : min_diff_phase) {
        m.store(std::numeric_limits<int>::max());
      }
      std::atomic<bool> stopped {false};
      std::atomic<std::size_t> phases_done {0};
      std::atomic<std::size_t> comparisons {0};

      const auto run_phase = [&](int phase)
      {
        if (stopped.load() || poll_stop()) {
          stopped.store(true);
          return;
        }
        auto& slot = outcomes[static_cast<std::size_t>(phase)];
        slot.resize(nc);
        std::vector<std::size_t> sel;
        const ExCell ref = load_cell(ref_scene, phase, nullptr, &sel);
        std::size_t local_comparisons = 0;
        for (std::size_t k = 0; k < nc; ++k) {
          if (min_diff_phase[k].load() < phase) {
            continue;
          }
          if (poll_stop()) {
            stopped.store(true);
            return;
          }
          const ExCell cur = load_cell(cands[k], phase, &sel, nullptr);
          slot[k] = compare(
              ref, cur, ref_scene, cands[k], phase, record, local_comparisons);
          if (slot[k].diff_branch >= 0) {
            int prev = min_diff_phase[k].load();
            while (phase < prev
                   && !min_diff_phase[k].compare_exchange_weak(prev, phase))
            {}
          }
        }
        comparisons += local_comparisons;
        const auto done = ++phases_done;
        if (check_options.progress_interval_s > 0.0) {
          const std::scoped_lock lock(log_mutex);
          const double now = elapsed_s();
          if (now - last_log_s >= check_options.progress_interval_s) {
            last_log_s = now;
            SPDLOG_INFO(
                "SDDP: exchangeability check: reference scene {} vs {} "
                "scene(s): {}/{} phases compared ({:.1f} s)",
                sim.uid_of(SceneIndex {ref_scene}),
                nc,
                done,
                phases_compared,
                now);
          }
        }
      };

      if (pool) {
        std::vector<std::future<void>> futures;
        futures.reserve(static_cast<std::size_t>(num_phases));
        for (int phase = first_phase; phase < end_phase; ++phase) {
          futures.push_back(submit_or_run_inline(
              *pool, [&run_phase, phase] { run_phase(phase); }));
        }
        get_all_futures(futures);
      } else {
        for (int phase = first_phase; phase < end_phase; ++phase) {
          run_phase(phase);
        }
      }
      out.comparisons += comparisons.load();
      if (stopped.load()) {
        out.stopped = true;
        out.exchangeable = false;
        out.seconds = elapsed_s();
        return out;
      }

      // Merge in the serial order: phase, then aperture, then scene.
      std::vector<bool> differs(nc, false);
      for (int phase = first_phase; phase < end_phase; ++phase) {
        const auto& slot = outcomes[static_cast<std::size_t>(phase)];
        std::vector<std::pair<int, std::size_t>> hits;
        for (std::size_t k = 0; k < nc && k < slot.size(); ++k) {
          const auto& o = slot[k];
          if (differs[k] || !o.compared) {
            continue;
          }
          if (o.size_ok) {
            out.matrix_checked = out.matrix_checked && o.both_matrix;
          }
          if (o.diff_branch >= 0) {
            hits.emplace_back(o.diff_branch, k);
          }
        }
        std::ranges::sort(hits);
        for (const auto& [branch, k] : hits) {
          differs[k] = true;
          out.exchangeable = false;
          for (const auto& line : slot[k].lines) {
            if (out.differences.size() < max_differences) {
              out.differences.push_back(line);
            }
          }
        }
      }
      for (std::size_t k = 0; k < nc; ++k) {
        if (!differs[k]) {
          out.group[static_cast<std::size_t>(cands[k])] = forming_group;
        }
      }
    }
    ++forming_group;
  }
  out.seconds = elapsed_s();
  return out;
}

}  // namespace gtopt
