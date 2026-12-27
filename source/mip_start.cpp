/**
 * @file      mip_start.cpp
 * @brief     Initial-MIP-solution (warm-start) pipeline implementation
 * @date      2026-06-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#  include <arrow/csv/api.h>
#  include <arrow/io/api.h>
#endif
#include <gtopt/basis.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/csv_reader.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/domain_rules.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/mip_start.hpp>
#include <gtopt/mip_start_dive.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/path_sandbox_arrow.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/scope_exit.hpp>
#include <gtopt/whole_number.hpp>

namespace gtopt
{

namespace detail
{

/// Round a relaxed value to its nearest feasible integer, biased by
/// `threshold`: a relaxed binary at `v` rounds up iff `v >= threshold`
/// (`floor(v + 1 - threshold)`), then clamp to `[lb, ub]`.
[[nodiscard]] double round_with_threshold(double v,
                                          double threshold,
                                          double lb,
                                          double ub) noexcept
{
  const double r = std::floor(v + (1.0 - threshold));
  return std::clamp(r, lb, ub);
}

ProvenStartCheck check_start_proves_mip(std::optional<double> lower_bound,
                                        std::optional<double> start_obj,
                                        std::optional<double> rel_tol,
                                        std::optional<double> abs_tol,
                                        double gap_factor,
                                        double bound_error)
{
  ProvenStartCheck out;
  if (!lower_bound.has_value() || !std::isfinite(*lower_bound)) {
    out.reason = "the relaxation proved no bound";
    return out;
  }
  if (!start_obj.has_value() || !std::isfinite(*start_obj)) {
    out.reason = "no start objective";
    return out;
  }
  const double z_start = *start_obj;
  out.gap_abs = z_start - *lower_bound;
  out.gap_rel = (z_start != 0.0) ? out.gap_abs / std::abs(z_start) : 0.0;
  if (!std::isfinite(gap_factor) || gap_factor <= 0.0 || gap_factor > 1.0) {
    out.reason = std::format("gap_factor {} outside (0, 1]", gap_factor);
    return out;
  }
  if (!std::isfinite(bound_error) || bound_error < 0.0) {
    out.reason = "the error of the relaxation bound is unknown";
    return out;
  }
  out.margin = bound_error;
  const double rel = std::max(0.0, rel_tol.value_or(0.0));
  const double abs_gap = std::max(0.0, abs_tol.value_or(0.0));
  if (rel <= 0.0 && abs_gap <= 0.0) {
    out.reason = "no explicit mip_gap / mip_gap_abs";
    return out;
  }
  // A bound above the start contradicts it: numbers from different LPs.
  // Allow round-off only.
  if (out.gap_abs < -1e-9 * std::max(1.0, std::abs(z_start))) {
    out.reason = "relaxation bound above the start's objective";
    return out;
  }
  out.tolerance = gap_factor * std::max(rel * std::abs(z_start), abs_gap);
  out.proven = out.gap_abs + out.margin <= out.tolerance;
  if (!out.proven) {
    out.reason = out.gap_abs <= out.tolerance
        ? "gap within the tolerance, but not with the error of the approximate "
          "bound"
        : "gap above the tolerance";
  }
  return out;
}

std::size_t adapt_basis_to_values(Basis& basis,
                                  std::span<const double> x,
                                  std::span<const double> lb,
                                  std::span<const double> ub,
                                  double tol)
{
  const auto n =
      std::min({basis.col_status.size(), x.size(), lb.size(), ub.size()});
  std::size_t changed = 0;
  for (std::size_t j = 0; j < n; ++j) {
    auto& st = basis.col_status[j];
    if (st == BasisStatus::basic) {
      continue;
    }
    const double v = x[j];
    const double scale = std::max(1.0, std::abs(v));
    const bool at_lo =
        std::isfinite(lb[j]) && std::abs(v - lb[j]) <= tol * scale;
    const bool at_up =
        std::isfinite(ub[j]) && std::abs(v - ub[j]) <= tol * scale;
    BasisStatus want = st;
    if (at_lo) {
      want = BasisStatus::at_lower;
    } else if (at_up) {
      want = BasisStatus::at_upper;
    }
    if (want != st) {
      st = want;
      ++changed;
    }
  }
  return changed;
}

SolverOptions with_solve_tolerances(SolverOptions relax_opts,
                                    const SolverOptions& solve_opts)
{
  relax_opts.optimal_eps = solve_opts.optimal_eps;
  relax_opts.feasible_eps = solve_opts.feasible_eps;
  relax_opts.barrier_eps = solve_opts.barrier_eps;
  return relax_opts;
}

bool start_matches_incumbent(double start_obj, double incumbent_obj) noexcept
{
  constexpr double tol = 1e-4;
  return std::abs(start_obj - incumbent_obj)
      <= tol * std::max(1.0, std::abs(incumbent_obj));
}

FloorMultiplierCheck check_floor_multipliers(std::span<const int> cols,
                                             std::span<const double> old_low,
                                             std::span<const double> floor,
                                             std::span<const double> col_cost,
                                             double obj_raw,
                                             double max_obj_coeff,
                                             double tol)
{
  FloorMultiplierCheck chk;
  const double price_tol = tol * (1.0 + std::abs(max_obj_coeff));
  const auto n = std::min({cols.size(), old_low.size(), floor.size()});
  for (std::size_t k = 0; k < n; ++k) {
    const auto j = static_cast<std::size_t>(cols[k]);
    if (cols[k] < 0 || j >= col_cost.size() || !(floor[k] > old_low[k])) {
      continue;
    }
    const double multiplier = col_cost[j];
    if (std::isnan(multiplier)) {
      chk.negligible = false;
      ++chk.priced;
      continue;
    }
    if (multiplier <= 0.0) {
      continue;  // at the upper bound, or basic: the floor is not active
    }
    chk.max_multiplier = std::max(chk.max_multiplier, multiplier);
    chk.obj_bound += multiplier * (floor[k] - old_low[k]);
    if (multiplier > price_tol) {
      ++chk.priced;
    }
  }
  if (chk.priced > 0
      || !(chk.obj_bound <= tol * std::max(1.0, std::abs(obj_raw))))
  {
    chk.negligible = false;
  }
  return chk;
}

RelaxationFailure describe_relaxation_failure(
    int status,
    bool prim_infeasible,
    bool dual_infeasible,
    std::string_view solver,
    const std::pair<int, std::string>& raw,
    std::string_view error_message)
{
  RelaxationFailure out;
  out.proven_infeasible = prim_infeasible;
  if (prim_infeasible) {
    out.reason = "is infeasible";
  } else if (dual_infeasible) {
    out.reason = "is unbounded (dual infeasible)";
  } else if (status == 1) {
    out.reason = "was not solved: the solver gave up";
  } else if (status == 2) {
    out.reason = "is infeasible or unbounded";
  } else {
    out.reason = "was not solved to optimality";
  }
  if (raw.first >= 0) {
    out.reason +=
        std::format(" ({} status {} '{}')", solver, raw.first, raw.second);
  }
  if (!error_message.empty()) {
    out.reason += std::format("; {}", error_message);
  }
  return out;
}

/// Stage 1 (round) + stage 2 (domain rules: commitment repair) shared
/// by every base generator.  Rounds the relaxation's integer columns and runs
/// the default `DomainRulePipeline` (min-up/down, … — see
/// domain_rules.hpp) over the result; continuous columns keep their
/// relaxation value.  @return the dense raw candidate start (empty iff the
/// relaxation produced no primal — the caller skips).
/// Stage 2 — apply the seed + domain-rule pipeline in place on `start`.
/// Loads the optional external commitment seed (registered FIRST so it is the
/// base the remaining rules repair) and runs the default `DomainRulePipeline`
/// (min-up/down, commitment-logic v/w, …).  Shared by the round-from-relaxation
/// generator and the seed-only (no-relaxation) path.
namespace
{
void apply_seed_and_domain_rules(const MipStartContext& ctx,
                                 std::vector<double>& start,
                                 std::string_view generator_name)
{
  // The seed runs FIRST (once), then the default pipeline repairs from it —
  // the same order `make_default_domain_rules(opts, seed)` registers.
  const int seeded = apply_commitment_seed(ctx, start, generator_name);
  const auto lb = ctx.li.get_col_low_raw();
  const auto ub = ctx.li.get_col_upp_raw();
  const DomainRulePipeline pipeline =
      make_default_domain_rules(ctx.opts.domain_rules);
  const int flipped = seeded
      + pipeline.apply(start,
                       DomainRuleContext {
                           .commitments = ctx.commitments,
                           .injections = ctx.injections,
                           .col_lower = lb,
                           .col_upper = ub,
                       });
  if (flipped > 0) {
    SPDLOG_INFO("MIP-start[{}]: domain rules flipped {} status values",
                generator_name,
                flipped);
  }
}

/// Seed-only start: no LP relaxation.  Builds a zero base of width `ncols`
/// and lets the seed + commitment-logic domain rules set every integer
/// commitment column directly.  Continuous columns stay at 0 (a
/// sparse-injecting backend like CPLEX drops them and completes the dispatch
/// as its warm root LP).
[[nodiscard]] std::vector<double> seed_only_start(
    const MipStartContext& ctx, std::string_view generator_name)
{
  const auto ncols = static_cast<std::size_t>(ctx.li.get_numcols());
  std::vector<double> start(ncols, 0.0);
  // A zero base honours the integer bounds: a fixed-on column (must-run,
  // fixed_status = 1, the initial carry-over window) starts at its bound.
  const auto lb = ctx.li.get_col_low_raw();
  const auto ub = ctx.li.get_col_upp_raw();
  for (const int i : ctx.int_cols) {
    const auto u = static_cast<std::size_t>(i);
    if (u < start.size() && u < lb.size() && u < ub.size()) {
      start[u] = std::clamp(0.0, lb[u], std::max(lb[u], ub[u]));
    }
  }
  apply_seed_and_domain_rules(ctx, start, generator_name);
  return start;
}

}  // namespace

[[nodiscard]] std::vector<double> rounded_start_with_rules(
    const MipStartContext& ctx, std::string_view generator_name)
{
  const auto& li = ctx.li;
  const auto sol = ctx.relax_sol.empty() ? li.get_col_sol_raw() : ctx.relax_sol;
  std::vector<double> start(sol.begin(), sol.end());
  if (sol.empty()) {
    return start;
  }
  // Stage 1 — generic rounding of the integer columns.
  const auto lb = li.get_col_low_raw();
  const auto ub = li.get_col_upp_raw();
  const double threshold = ctx.opts.round.threshold.value_or(
      DefaultRef<Real> {"monolithic.mip-start.round", "threshold"});
  for (const int i : ctx.int_cols) {
    const auto u = static_cast<std::size_t>(i);
    const double l = (u < lb.size()) ? lb[u] : 0.0;
    const double h = (u < ub.size()) ? ub[u] : 1.0;
    start[u] = round_with_threshold(sol[u], threshold, l, h);
  }
  // Stage 2 — domain rules (power-system knowledge: min-up/down, …).
  apply_seed_and_domain_rules(ctx, start, generator_name);
  return start;
}

int apply_commitment_seed(const MipStartContext& ctx,
                          std::span<double> values,
                          std::string_view generator_name)
{
  const auto& sf = ctx.opts.seed_solution_file;
  if (!sf.has_value() || sf->empty()) {
    return 0;
  }
  auto loaded = load_seed_commitment(*sf);
  if (!loaded) {
    SPDLOG_WARN("MIP-start[{}]: seed_solution_file '{}' not loaded: {}",
                generator_name,
                *sf,
                loaded.error().message);
    return 0;
  }
  const std::size_t n_gen = loaded->by_generator.size();
  const std::size_t n_comm = loaded->by_commitment.size();
  if (n_gen + n_comm == 0) {
    SPDLOG_INFO("MIP-start seed: '{}' holds no statuses", *sf);
    return 0;
  }
  const SeedCommitmentRule rule {std::move(*loaded)};
  const DomainRuleContext rctx {
      .commitments = ctx.commitments,
      .col_lower = ctx.li.get_col_low_raw(),
      .col_upper = ctx.li.get_col_upp_raw(),
  };
  const auto st = rule.stats(rctx);
  const int overrode = rule.apply(values, rctx);
  SPDLOG_INFO(
      "MIP-start seed: loaded {} statuses ({} by generator, {} by commitment), "
      "overrode {} targets",
      n_gen + n_comm,
      n_gen,
      n_comm,
      overrode);
  if (st.generator_unmatched + st.commitment_unknown + st.non_integer > 0) {
    SPDLOG_WARN(
        "MIP-start seed '{}': ignored {} generator-keyed rows matching no "
        "unit/block, {} commitment-keyed rows of an unknown commitment uid / "
        "block, {} commitment-keyed rows of a non-integer (relaxed) commitment",
        *sf,
        st.generator_unmatched,
        st.commitment_unknown,
        st.non_integer);
  }
  return overrode;
}

}  // namespace detail

namespace
{

/// P1 generator: round the integer columns of the solved LP relaxation,
/// leaving the continuous (dispatch) columns at their relaxation value.
/// Storage-safe — operates on the whole-horizon relaxation, no time chunking.
class WarmStartGenerator final : public MipStartGenerator
{
public:
  [[nodiscard]] std::string_view name() const noexcept override
  {
    return "warmstart";
  }

  [[nodiscard]] std::optional<std::vector<double>> generate(
      MipStartContext& ctx) override
  {
    // Stage 1 (round) + stage 2 (domain rules); nothing else.
    auto start = detail::rounded_start_with_rules(ctx, "warmstart");
    if (start.empty()) {
      return std::nullopt;
    }
    return start;
  }
};

/// Default generator: relaxation-guided propagation dive + fixed-integer LP
/// verification + elastic / sub-MIP repair (mip_start_dive.hpp).  Produces a
/// start that is FEASIBLE for the MIP whenever the repair succeeds, with the
/// complete (integer + continuous) solution of its fixed-integer LP.
class DiveGenerator final : public MipStartGenerator
{
public:
  [[nodiscard]] std::string_view name() const noexcept override
  {
    return "dive";
  }

  [[nodiscard]] std::optional<std::vector<double>> generate(
      MipStartContext& ctx) override
  {
    return dive_mip_start(ctx, m_summary_);
  }

  [[nodiscard]] const DiveSummary& summary() const noexcept
  {
    return m_summary_;
  }

private:
  DiveSummary m_summary_ {};
};

/// File generator: replay a solution dumped by a previous solve
/// (`dump_integer_solution`).  The dumped `<index> <value>` lines carry the
/// COMPLETE raw solution (integer AND continuous columns) found by another
/// run; every dumped column overlays the start, so replaying a complete
/// optimal dump reconstructs the exact optimum — a CONSISTENT start that a
/// strict backend feasibility check (CPLEX CHECKFEAS) accepts.  Legacy
/// integer-only dumps still work: columns absent from the file keep this
/// solver's own LP-relaxation primal when one is available (the pre-2026-07
/// behaviour), and a zero base otherwise.  Overlaying optimal integers onto
/// the RELAXATION continuous produced a mutually inconsistent start that
/// CPLEX rejected with "No solution found from 1 MIP starts" even when the
/// integers were the exact optimum — the CEN UC round-trip bug.  Both runs
/// build the identical deterministic flat LP, so raw column indices match
/// 1:1 — validated by the `ncols` header (a mismatched dump is refused).
class FileMipStart final : public MipStartGenerator
{
public:
  [[nodiscard]] std::string_view name() const noexcept override
  {
    return "file";
  }

  [[nodiscard]] std::optional<std::vector<double>> generate(
      MipStartContext& ctx) override
  {
    const auto& path = ctx.opts.from_file;
    if (!path.has_value() || path->empty()) {
      SPDLOG_WARN(
          "MIP-start[file]: no mip_start.from_file configured; nothing to "
          "replay");
      return std::nullopt;
    }
    auto in = sandbox_ifstream(*path);
    if (!in) {
      SPDLOG_ERROR("MIP-start[file]: cannot open '{}' for reading", *path);
      return std::nullopt;
    }
    record_input_file(manifest_role::mip_start, *path);

    const auto ncols = static_cast<std::size_t>(ctx.li.get_numcols());
    const std::unordered_set<int> int_set(ctx.int_cols.begin(),
                                          ctx.int_cols.end());

    // Base for columns the dump does not cover (legacy integer-only dumps):
    // the destination's own relaxation primal when available, zeros
    // otherwise.  MUST NOT bail on an empty primal — the dump itself is the
    // start; bailing here silently dropped the file replay (and the pipeline
    // fell back to the round candidate).  A complete dump overlays every
    // column, so the base then only pads structural gaps.
    const auto sol = ctx.li.get_col_sol_raw();
    std::vector<double> start;
    if (sol.size() == ncols) {
      start.assign(sol.begin(), sol.end());
    } else {
      if (!sol.empty()) {
        SPDLOG_WARN(
            "MIP-start[file]: relaxation primal size {} != ncols {}; using a "
            "zero base under the dumped values",
            sol.size(),
            ncols);
      }
      start.assign(ncols, 0.0);
    }

    std::size_t file_ncols = 0;
    std::size_t placed_int = 0;
    std::size_t placed_cont = 0;
    std::size_t skipped = 0;
    std::string token;
    while (in >> token) {
      if (token == "ncols") {
        in >> file_ncols;
        if (file_ncols != ncols) {
          SPDLOG_ERROR(
              "MIP-start[file]: column-count mismatch (dump ncols={}, this LP "
              "ncols={}); refusing to replay a start built for a different LP",
              file_ncols,
              ncols);
          return std::nullopt;
        }
        continue;
      }
      if (token == "nint") {
        in >> token;  // value consumed, informational only
        continue;
      }
      if (!token.empty() && token.front() == '#') {
        std::getline(in, token);  // comment line — discard remainder
        continue;
      }
      // Otherwise `token` is a column index; the next token is its value.
      double value = 0.0;
      if (token.front() != '-' && (token.front() < '0' || token.front() > '9'))
      {
        continue;  // not an index token; skip
      }
      // The whole token: `std::stoi` read "12abc" as column 12.  A
      // malformed index drops its value too, keeping the pairs aligned.
      const auto parsed = parse_whole_number<int>(token);
      in >> value;
      if (in.fail()) {
        break;
      }
      if (!parsed) {
        ++skipped;
        continue;
      }
      const int idx = *parsed;
      const auto u = static_cast<std::size_t>(idx);
      if (idx < 0 || u >= ncols) {
        ++skipped;
        continue;
      }
      start[u] = value;
      if (int_set.contains(idx)) {
        ++placed_int;
      } else {
        ++placed_cont;
      }
    }

    if (placed_int == 0) {
      SPDLOG_ERROR(
          "MIP-start[file]: dump '{}' yielded no usable integer values "
          "(continuous placed={}, out-of-range skipped={})",
          *path,
          placed_cont,
          skipped);
      return std::nullopt;
    }
    SPDLOG_INFO(
        "MIP-start[file]: replayed {} integer + {} continuous values from "
        "'{}' ({} skipped, {} integer cols in this LP)",
        placed_int,
        placed_cont,
        *path,
        skipped,
        ctx.int_cols.size());
    return start;
  }
};

/// Report the saturated / binding constraints (nonzero dual) of the solved LP
/// relaxation — solver-agnostic, read from the row duals.
void report_saturated_rows(LinearInterface& li, int max_items)
{
  const auto duals = li.get_row_dual_raw();
  if (duals.empty()) {
    SPDLOG_INFO("MIP-start: no row duals available; cannot report saturation");
    return;
  }
  constexpr double tol = 1e-7;

  struct Hit
  {
    double mag {};
    double dual {};
    int row {};
  };
  std::vector<Hit> hits;
  for (std::size_t i = 0; i < duals.size(); ++i) {
    const double d = duals[i];
    if (std::abs(d) > tol) {
      hits.push_back({
          .mag = std::abs(d),
          .dual = d,
          .row = static_cast<int>(i),
      });
    }
  }
  if (hits.empty()) {
    SPDLOG_INFO("MIP-start: LP relaxation has no binding (saturated) rows");
    return;
  }
  std::ranges::sort(hits,
                    [](const Hit& a, const Hit& b) { return a.mag > b.mag; });

  const int n = std::min<int>(static_cast<int>(hits.size()), max_items);
  SPDLOG_INFO(
      "MIP-start: {} binding (saturated) rows in LP relaxation (top {}):",
      hits.size(),
      n);
  for (int k = 0; k < n; ++k) {
    const auto& hit = hits[static_cast<std::size_t>(k)];
    const auto* lbl = li.row_label_at(RowIndex {hit.row});
    if (lbl != nullptr) {
      SPDLOG_INFO("  [{}] {}:{} dual={:.6g}",
                  hit.row,
                  lbl->class_name,
                  lbl->constraint_name,
                  hit.dual);
    } else {
      SPDLOG_INFO("  [{}] row_{} dual={:.6g}", hit.row, hit.row, hit.dual);
    }
  }
}

/// One served-load floor of the unserved-energy guard: the column and its
/// original lower bound (restored by `lift_floors`).
struct ServedLoadFloor
{
  ColIndex col {};
  double old_low {};
};

/// Unserved-energy guard: raise each served-load column's lower bound
/// to its relaxation value minus `tol` (never above its upper bound), so the
/// start may not shed more load than the relaxation does.  Columns already at
/// or below their lower bound are skipped.  @return the floors applied.
[[nodiscard]] std::vector<ServedLoadFloor> apply_served_load_floors(
    LinearInterface& li,
    std::span<const int> cols,
    std::span<const double> relax,
    double tol)
{
  const auto lo = li.get_col_low_raw();
  const auto up = li.get_col_upp_raw();
  std::vector<ServedLoadFloor> floors;
  std::vector<ColIndex> idx;
  std::vector<char> lu;
  std::vector<double> vals;
  for (const int jj : cols) {
    const auto j = static_cast<std::size_t>(jj);
    if (jj < 0 || j >= relax.size() || j >= lo.size() || j >= up.size()) {
      continue;
    }
    const double floor = std::min(up[j], relax[j] - tol);
    if (floor <= lo[j]) {
      continue;
    }
    floors.push_back({
        .col = ColIndex {jj},
        .old_low = lo[j],
    });
    idx.emplace_back(jj);
    lu.push_back('L');
    vals.push_back(floor);
  }
  li.set_col_bounds_raw(idx, lu, vals);
  return floors;
}

/// Whether the duals of the start's verify LP, solved under @p floors (still
/// in place on @p li), hold for the LP without them.
[[nodiscard]] detail::FloorMultiplierCheck check_floors(
    const LinearInterface& li,
    const std::vector<ServedLoadFloor>& floors,
    const FixedLpDuals& duals)
{
  const auto low = li.get_col_low_raw();
  std::vector<int> cols;
  std::vector<double> old_low;
  std::vector<double> floor;
  cols.reserve(floors.size());
  old_low.reserve(floors.size());
  floor.reserve(floors.size());
  for (const auto& f : floors) {
    cols.push_back(static_cast<int>(value_of(f.col)));
    old_low.push_back(f.old_low);
    floor.push_back(low[static_cast<std::size_t>(value_of(f.col))]);
  }
  double max_coeff = 0.0;
  for (const double c : li.get_obj_coeff()) {
    max_coeff = std::max(max_coeff, std::abs(c));
  }
  return detail::check_floor_multipliers(cols,
                                         old_low,
                                         floor,
                                         duals.col_cost,
                                         duals.obj_raw,
                                         max_coeff,
                                         mip_start_floor_multiplier_tolerance);
}

/// Restore the lower bounds `apply_served_load_floors` raised.
void lift_floors(LinearInterface& li, std::vector<ServedLoadFloor>& floors)
{
  if (floors.empty()) {
    return;
  }
  std::vector<ColIndex> idx;
  std::vector<double> vals;
  idx.reserve(floors.size());
  vals.reserve(floors.size());
  for (const auto& f : floors) {
    idx.push_back(f.col);
    vals.push_back(f.old_low);
  }
  const std::vector<char> lu(floors.size(), 'L');
  li.set_col_bounds_raw(idx, lu, vals);
  floors.clear();
}

/// Base options of the guard's elastic LP: the relaxation options without
/// the algorithm-fallback ladder and the `.prm`, dual simplex (the dive's
/// verify / elastic solves use the same).
[[nodiscard]] SolverOptions guard_elastic_base_options(SolverOptions opts)
{
  opts.max_fallbacks = 0;
  opts.param_file.reset();
  opts.algorithm = LPAlgo::dual;
  return opts;
}

/// Options of a fixed-integer verify LP: the dive's verify options (cold
/// barrier, crossover per `dive.verify_crossover`).
[[nodiscard]] SolverOptions guard_verify_lp_options(
    const SolverOptions& relax_opts, const MipStartDive& dopts)
{
  return make_verify_lp_options(relax_opts, dopts);
}

/// Whether a dive without the guard's floors (the live bounds of
/// `ctx.li`, floors lifted) reproduces `guarded_first`, the first candidate
/// of the guarded dive, on every integer column.  Runs the dive only (no
/// verify / repair LP).  False when there is nothing to compare.
[[nodiscard]] bool same_unguarded_dive(MipStartContext& ctx,
                                       std::span<const double> guarded_first)
{
  if (guarded_first.empty()
      || !ctx.opts.dive.enabled.value_or(
          DefaultRef<Bool> {"monolithic.mip-start.dive", "enabled"}))
  {
    return false;
  }
  MipStartOptions probe_opts = ctx.opts;
  probe_opts.dive.verify = false;
  MipStartContext probe {
      .li = ctx.li,
      .relax_opts = ctx.relax_opts,
      .int_cols = ctx.int_cols,
      .opts = probe_opts,
      .commitments = ctx.commitments,
      .injections = ctx.injections,
      .flat_lp = ctx.flat_lp,
      .served_load_cols = ctx.served_load_cols,
      .relax_sol = ctx.relax_sol,
      .relax_seconds = ctx.relax_seconds,
  };
  DiveSummary sm;
  const auto plain = dive_mip_start(probe, sm);
  if (!plain || plain->size() != guarded_first.size()) {
    return false;
  }
  return std::ranges::all_of(ctx.int_cols,
                             [&](int jj)
                             {
                               const auto j = static_cast<std::size_t>(jj);
                               return std::abs((*plain)[j] - guarded_first[j])
                                   <= 0.5;
                             });
}

/// Guard repair of an UNVERIFIED candidate (the legacy `warmstart` one) while
/// the served-load floors are in place: verify it with the fixed-integer LP;
/// when infeasible (the commitment cannot serve the relaxation's load), let a
/// pure-feasibility elastic LP move the fewest integer cells, round the moved
/// cells away from the candidate (a unit the elastic LP partly commits is
/// committed), re-apply the domain rules (run lengths, v/w logic) and retry.
/// @return the verified fixed-LP result, or nullopt after `rounds` repairs.
[[nodiscard]] std::optional<FixedLpResult> guard_repair_candidate(
    const MipStartContext& ctx, std::vector<double> cand, int rounds)
{
  auto& li = ctx.li;
  // Same LP options as the dive's verify / elastic solves.
  const SolverOptions lp_opts =
      guard_verify_lp_options(ctx.relax_opts, ctx.opts.dive);
  SolverOptions elastic_opts = elastic_lp_options(
      guard_elastic_base_options(ctx.relax_opts), ctx.opts.dive);
  // Its own budget, like the dive's elastic rounds (dive.elastic_time_limit).
  elastic_opts.time_limit =
      repair_elastic_lp_time_limit(ctx.opts.dive.elastic_time_limit,
                                   ctx.relax_seconds,
                                   elastic_opts.time_limit);

  const DomainRulePipeline pipeline =
      make_default_domain_rules(ctx.opts.domain_rules);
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
    if (fx.interrupted || mip_start_stop_requested()) {
      return std::nullopt;  // the caller sees the stop and abandons
    }
    if (fx.feasible) {
      SPDLOG_INFO(
          "MIP-start[guard]: start serves the relaxation's load after {} "
          "repair round(s) (fixed-integer LP obj={})",
          r,
          confidential_value(fx.obj.value_or(0.0), 10));
      return fx;
    }
    if (r >= rounds) {
      break;
    }
    const auto el = solve_elastic_lp(li,
                                     ctx.int_cols,
                                     cand,
                                     0.0,
                                     elastic_opts,
                                     /*stats=*/nullptr,
                                     ctx.opts.dive.verify_accept_tol.value_or(
                                         dive_default_verify_accept_tol));
    if (mip_start_stop_requested()) {
      return std::nullopt;
    }
    if (el.size() != cand.size()) {
      SPDLOG_WARN(
          "MIP-start[guard]: elastic LP failed (time_limit {:.0f}s); stopping "
          "repair",
          elastic_opts.time_limit.value_or(0.0));
      break;
    }
    // Moves at or below `dive.repair_move_tol` are the elastic LP's
    // residual (barrier without crossover), not a repair.
    const double move_tol =
        resolve_repair_move_tol(ctx.opts.dive.repair_move_tol);
    int moved = 0;
    for (const int jj : ctx.int_cols) {
      const auto j = static_cast<std::size_t>(jj);
      if (std::abs(el[j] - cand[j]) <= move_tol) {
        continue;
      }
      cand[j] = repair_cell_target(cand[j], el[j], move_tol);
      ++moved;
    }
    SPDLOG_INFO(
        "MIP-start[guard]: repair round {}: elastic LP moves {} "
        "integer cells",
        r + 1,
        moved);
    if (moved == 0) {
      break;
    }
    (void)pipeline.apply(cand,
                         DomainRuleContext {
                             .commitments = ctx.commitments,
                             .injections = ctx.injections,
                         });
  }
  return std::nullopt;
}
}  // namespace

std::unique_ptr<MipStartGenerator> make_mip_start_generator(
    const MipStartOptions& opts)
{
  // `from_file` set → replay a dumped integer solution; otherwise the default
  // round + domain-rules candidate.
  if (opts.from_file.has_value() && !opts.from_file->empty()) {
    return std::make_unique<FileMipStart>();
  }
  if (opts.dive.enabled.value_or(
          DefaultRef<Bool> {"monolithic.mip-start.dive", "enabled"}))
  {
    return std::make_unique<DiveGenerator>();
  }
  return std::make_unique<WarmStartGenerator>();
}

std::expected<void, Error> dump_integer_solution(const LinearInterface& li,
                                                 const std::string& path)
{
  const auto sol = li.get_col_sol_raw();
  if (sol.empty()) {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message = "MIP-start dump: no primal solution to dump",
    });
  }
  const int ncols = static_cast<int>(li.get_numcols());

  // Count the integer columns for the informational `nint` header
  // (integrality must still be intact at the call site — before any
  // dual-recovery relaxation).
  std::size_t nint = 0;
  for (int i = 0; i < ncols; ++i) {
    if (li.is_integer(ColIndex {i})) {
      ++nint;
    }
  }

  // The dump carries the COMPLETE solution — every column, integer AND
  // continuous — so a replay (`FileMipStart`) reconstructs a CONSISTENT
  // start.  Dumping only the integers forced the replay to complete the
  // start with the RELAXATION continuous, a mutually inconsistent vector
  // that strict backend feasibility checks (CPLEX CHECKFEAS) reject even
  // when the integers are the exact optimum.
  std::string text;
  text += "# gtopt mip_start complete solution (index value)\n";
  text += std::format("ncols {}\n", ncols);
  text += std::format("nint {}\n", nint);
  for (int i = 0; i < ncols; ++i) {
    // `{}` renders the shortest round-trippable representation of the double.
    text += std::format("{} {}\n", i, sol[static_cast<std::size_t>(i)]);
  }
  // Atomic: the former ofstream checked the stream before
  // its close, so a full disk at the final flush left a truncated dump.
  if (auto w = fio::write_atomic(path, text, fio::FileClass::bulk); !w) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format("MIP-start dump: {}", w.error().message()),
    });
  }
  SPDLOG_INFO("MIP-start dump: wrote {} columns ({} integer) to '{}'",
              ncols,
              nint,
              path);
  return {};
}

std::expected<CommitmentSeed, Error> load_seed_commitment(
    const std::string& path)
{
  // Reuse the Arrow CSV reader — the same path boundary_cuts.csv takes
  // (`sddp_cut_io.cpp`) — so header detection, CRLF, quoting, blank-line
  // skipping and type inference are handled by a battle-tested reader instead
  // of a bespoke parser.  Columns: `block_uid` (int), `u` (0/1 status) and
  // at least one key column, `generator_uid` and/or `commitment_uid` (int).
  // `x.csv` named but `x.csv.zst` / `x.csv.gz` present reads the
  // compressed file; `.gz` / `.zst` are decompressed (resolve_csv_file).
  const auto resolved = resolve_csv_file(path).string();
  auto text = read_csv_file_text(resolved);
  if (!text) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format(
            "MIP-start seed: cannot open '{}': {}", path, text.error()),
    });
  }
  record_input_file(manifest_role::mip_start, resolved, "seed_csv");

#if GTOPT_USE_ARROW
  const auto read_options = arrow::csv::ReadOptions::Defaults();
  const auto parse_options = arrow::csv::ParseOptions::Defaults();
  auto convert_options = arrow::csv::ConvertOptions::Defaults();
  convert_options.column_types["generator_uid"] = arrow::int32();
  convert_options.column_types["commitment_uid"] = arrow::int32();
  convert_options.column_types["block_uid"] = arrow::int32();
  convert_options.column_types["u"] = arrow::float64();
  convert_options.include_missing_columns = false;

  auto maybe_reader = arrow::csv::TableReader::Make(
      arrow::io::default_io_context(),
      std::make_shared<arrow::io::BufferReader>(
          arrow::Buffer::FromString(std::move(*text))),
      read_options,
      parse_options,
      convert_options);
  if (!maybe_reader.ok()) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format("MIP-start seed: unreadable CSV '{}': {}",
                               path,
                               maybe_reader.status().ToString()),
    });
  }
  const auto& table_reader = *maybe_reader;
  auto maybe_table = table_reader->Read();
  if (!maybe_table.ok()) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format("MIP-start seed: parse failed on '{}': {}",
                               path,
                               maybe_table.status().ToString()),
    });
  }
  // Combine chunks so the columns are single, row-aligned arrays.
  const auto& raw_table = *maybe_table;
  auto maybe_combined = raw_table->CombineChunks();
  if (!maybe_combined.ok()) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format("MIP-start seed: combine failed on '{}': {}",
                               path,
                               maybe_combined.status().ToString()),
    });
  }
  const auto& table = *maybe_combined;

  const auto gcol = table->GetColumnByName("generator_uid");
  const auto ccol = table->GetColumnByName("commitment_uid");
  const auto bcol = table->GetColumnByName("block_uid");
  const auto ucol = table->GetColumnByName("u");
#else
  // The native CSV reader (issue #1053) with the seed's typed columns.
  CsvParseOptions parse_options;
  parse_options.newlines_in_values = false;
  const std::vector<CsvColumnTypeOverride> overrides {
      {.name = "generator_uid", .type = ColumnType::int32},
      {.name = "commitment_uid", .type = ColumnType::int32},
      {.name = "block_uid", .type = ColumnType::int32},
      {.name = "u", .type = ColumnType::float64},
  };
  auto parsed = parse_csv_table(
      std::string_view(*text), parse_options, resolved, overrides);
  if (!parsed) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format(
            "MIP-start seed: parse failed on '{}': {}", path, parsed.error()),
    });
  }
  std::vector<Field> fields;
  fields.reserve(parsed->header.size());
  for (std::size_t i = 0; i < parsed->header.size(); ++i) {
    fields.push_back(
        {.name = std::move(parsed->header[i]), .type = parsed->types[i]});
  }
  const auto table = make_table(std::move(fields), std::move(parsed->columns));

  const auto gcol = table->get_column("generator_uid");
  const auto ccol = table->get_column("commitment_uid");
  const auto bcol = table->get_column("block_uid");
  const auto ucol = table->get_column("u");
#endif
  if ((gcol == nullptr && ccol == nullptr) || bcol == nullptr
      || ucol == nullptr)
  {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message =
            std::format("MIP-start seed '{}': need columns block_uid, u and "
                        "generator_uid and/or commitment_uid",
                        path),
    });
  }

  // Each row is keyed by its commitment uid when set (the more specific key),
  // else by its generator uid; a row with neither (or no block / status) is
  // dropped.
  CommitmentSeed seed;
  const auto nchunks = bcol->num_chunks();
  for (ChunkIndex ci = 0; ci < nchunks; ++ci) {
#if GTOPT_USE_ARROW
    const auto ga = gcol
        ? std::dynamic_pointer_cast<arrow::Int32Array>(gcol->chunk(ci))
        : nullptr;
    const auto ca = ccol
        ? std::dynamic_pointer_cast<arrow::Int32Array>(ccol->chunk(ci))
        : nullptr;
    const auto ba =
        std::dynamic_pointer_cast<arrow::Int32Array>(bcol->chunk(ci));
    const auto ua =
        std::dynamic_pointer_cast<arrow::DoubleArray>(ucol->chunk(ci));
    if (!ba || !ua || (!ga && !ca)) {
      continue;
    }
    for (int64_t i = 0; i < ba->length(); ++i) {
      if (!ba->IsValid(i) || !ua->IsValid(i)) {
        continue;
      }
      if (ca && ca->IsValid(i)) {
        seed.by_commitment[seed_commitment_key(ca->Value(i), ba->Value(i))] =
            ua->Value(i);
      } else if (ga && ga->IsValid(i)) {
        seed.by_generator[seed_commitment_key(ga->Value(i), ba->Value(i))] =
            ua->Value(i);
      }
    }
#else
    const auto ga =
        gcol ? std::dynamic_pointer_cast<Int32Array>(gcol->chunk(ci)) : nullptr;
    const auto ca =
        ccol ? std::dynamic_pointer_cast<Int32Array>(ccol->chunk(ci)) : nullptr;
    const auto ba = std::dynamic_pointer_cast<Int32Array>(bcol->chunk(ci));
    const auto ua = std::dynamic_pointer_cast<DoubleArray>(ucol->chunk(ci));
    if (!ba || !ua || (!ga && !ca)) {
      continue;
    }
    for (int64_t i = 0; i < ba->length(); ++i) {
      if (ba->is_null(i) || ua->is_null(i)) {
        continue;
      }
      if (ca && !ca->is_null(i)) {
        seed.by_commitment[seed_commitment_key(ca->value(i), ba->value(i))] =
            ua->value(i);
      } else if (ga && !ga->is_null(i)) {
        seed.by_generator[seed_commitment_key(ga->value(i), ba->value(i))] =
            ua->value(i);
      }
    }
#endif
  }
  SPDLOG_DEBUG(
      "MIP-start seed: read {} (generator,block) + {} (commitment,block) "
      "statuses from '{}'",
      seed.by_generator.size(),
      seed.by_commitment.size(),
      path);
  return seed;
}

std::expected<MipStartReport, Error> apply_mip_start(
    LinearInterface& li,
    const SolverOptions& base_opts,
    const MipStartOptions& opts,
    std::span<const CommitmentRunInfo> commitments,
    std::span<const PeakInjectionInfo> injections,
    const FlatLinearProblem* flat_lp,
    std::span<const int> served_load_cols)
{
  MipStartReport report;

  const bool enabled = opts.enabled.value_or(
      DefaultRef<bool> {"monolithic.mip-start", "enabled"});
  const bool relax_check = opts.relax.check.value_or(
      DefaultRef<Bool> {"monolithic.mip-start.relax", "check"});
  if (!enabled && !relax_check) {
    return report;  // feature off
  }

  // Snapshot the integer columns BEFORE relaxing — relaxation hides
  // integrality, so this must run first.
  std::vector<int> int_cols;
  const int ncols = static_cast<int>(li.get_numcols());
  for (int i = 0; i < ncols; ++i) {
    if (li.is_integer(ColIndex {i})) {
      int_cols.push_back(i);
    }
  }
  if (int_cols.empty()) {
    return report;  // pure LP — nothing to seed or diagnose
  }
  if (mip_start_stop_requested()) {
    // Stopped before anything ran: no relaxation, no start.
    report.interrupted = true;
    SPDLOG_WARN("MIP-start: stop requested; skipped (no start injected)");
    return report;
  }
  // Restore integrality via the backend's bulk path (one CPXchgprobtype on
  // CPLEX, a per-column loop otherwise).  Done in place (no clone) — cloning
  // the full monolithic LP per scene would re-trigger the known CPXcloneprob
  // global-side-effect crash.
  bool integrality_restored = false;
  const auto restore_integrality = [&]
  {
    li.restore_integers(int_cols);
    integrality_restored = true;
  };

  // ── Fast path: seed / file replay, no throwaway relaxation ──────────────
  // When `skip_relaxation` is set and either a seed CSV fully specifies the
  // integer commitment or a dumped solution is being replayed (`from_file`),
  // skip Stage 0 entirely: the relaxation's only surviving output is the
  // rounded integers, which the seed/dump overrides anyway — so solving it
  // is a throwaway LP the MIP root then repeats.  Build the start directly
  // and inject; a complete dump already carries a consistent continuous
  // dispatch, and a seed-only start lets the backend complete it as its
  // single warm root LP (effort defaults to `solve_fixed` → dual simplex off
  // the fixed integers, no crossover).
  const bool has_from_file =
      opts.from_file.has_value() && !opts.from_file->empty();
  const bool has_seed_file =
      opts.seed_solution_file.has_value() && !opts.seed_solution_file->empty();
  if (enabled
      && opts.skip_relaxation.value_or(
          DefaultRef<Bool> {"monolithic.mip-start", "skip-relaxation"})
      && (has_from_file || has_seed_file))
  {
    MipStartContext ctx {
        .li = li,
        .relax_opts = base_opts,
        .int_cols = int_cols,
        .opts = opts,
        .commitments = commitments,
        .injections = injections,
        .flat_lp = flat_lp,
    };
    std::optional<std::vector<double>> start;
    std::string source;
    if (has_from_file) {
      auto gen = make_mip_start_generator(opts);  // → FileMipStart
      start = gen->generate(ctx);
      source = std::string {gen->name()};
    } else {
      start = detail::seed_only_start(ctx, "seed");
      source = "seed";
    }
    if (!start.has_value()) {
      SPDLOG_WARN(
          "MIP-start[{}]: produced no start under skip_relaxation; skipping "
          "injection",
          source);
      return report;
    }
    const auto effort =
        opts.inject.effort.value_or(MipStartEffort::solve_fixed);
    report.injected = li.set_mip_start(*start, effort);
    report.source = source;
    SPDLOG_INFO(
        "MIP-start[{}]: {} ({} integer cols, effort={}, skip_relaxation — "
        "no relaxation solve)",
        source,
        report.injected ? "injected" : "backend declined",
        int_cols.size(),
        enum_name(effort));
    return report;
  }

  // Relaxation solve options: base overlaid with the relax-specific overrides
  // so the relaxation can use a different algorithm / params than the MIP.
  SolverOptions relax_opts = base_opts;
  if (opts.relax.solver_options.has_value()) {
    relax_opts.overlay(*opts.relax.solver_options);
  }

  // ── Stage A: solve & analyze the LP relaxation ──────────────────────────
  li.relax_integers();
  // Every exit restores integrality, also an exception out of a solve or a
  // generator: the caller solves this same LP as the real MIP next.  The
  // normal paths restore it explicitly (before injecting); the guard then
  // does nothing, so a start already injected is never disturbed.
  const ScopeExit integrality_guard {[&]
                                     {
                                       if (!integrality_restored) {
                                         restore_integrality();
                                       }
                                     }};
  const auto relax_t0 = std::chrono::steady_clock::now();
  const auto rr = solve_relaxation_lp(li, relax_opts);
  report.relax_seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - relax_t0)
          .count();
  report.relaxation_solved = true;
  // A stop request: the pipeline returns at once, no start, no verdict on
  // the relaxation (an interrupted solve is not infeasible, and
  // `on_infeasible = stop` must not turn it into an error).
  const auto abandon_on_stop = [&](std::string_view where)
  {
    if (!mip_start_stop_requested()) {
      return false;
    }
    report.interrupted = true;
    report.injected = false;
    report.start_verified = false;
    report.start_obj.reset();
    SPDLOG_WARN("MIP-start: stop requested ({}); no start injected", where);
    restore_integrality();
    return true;
  };
  if (abandon_on_stop("LP relaxation")) {
    return report;
  }
  // The relaxation only guides the rounding, so its tolerances may be loose.
  // The LPs of the start (verify, polish, elastic) are not guidance: their
  // solution can be the published one.
  relax_opts = detail::with_solve_tolerances(std::move(relax_opts), base_opts);
  const bool feasible = rr.has_value() && li.is_optimal();
  report.relaxation_feasible = feasible;
  if (feasible) {
    report.relax_obj = li.get_obj_value();
    report.relax_bound = li.best_bound();
  }

  if (!feasible) {
    const auto action =
        opts.relax.on_infeasible.value_or(DefaultRef<RelaxInfeasibleAction> {
            "monolithic.mip-start.relax", "on-infeasible"});
    // Name the real outcome: a crossover numerical error or a time limit
    // is not an infeasible relaxation.  The resolve error text is added
    // only for an internal error (the non-optimal one repeats the status).
    const auto failure = detail::describe_relaxation_failure(
        li.get_status(),
        li.is_prim_infeasible(),
        li.is_dual_infeasible(),
        li.solver_name(),
        li.raw_solver_status(),
        (!rr.has_value() && rr.error().code != ErrorCode::SolverError)
            ? std::string_view {rr.error().message}
            : std::string_view {});
    if (action == RelaxInfeasibleAction::feasopt && !failure.proven_infeasible)
    {
      SPDLOG_ERROR(
          "MIP-start: LP relaxation {}: no conflict diagnosis "
          "(on_infeasible=feasopt needs a proven infeasibility)",
          failure.reason);
    } else if (action == RelaxInfeasibleAction::feasopt) {
      if (auto conflicts = li.diagnose_infeasibility()) {
        SPDLOG_ERROR(
            "MIP-start: LP relaxation INFEASIBLE — {} conflicting constraints "
            "(minimal infeasible subsystem):",
            conflicts->size());
        for (const auto& c : *conflicts) {
          SPDLOG_ERROR("  conflict: {}", c);
        }
      } else {
        SPDLOG_ERROR(
            "MIP-start: LP relaxation INFEASIBLE — backend cannot diagnose the "
            "conflict on this solver");
      }
    }
    restore_integrality();
    if (action == RelaxInfeasibleAction::warn) {
      SPDLOG_WARN(
          "MIP-start: LP relaxation {}; proceeding to the MIP solve "
          "anyway (on_infeasible=warn)",
          failure.reason);
      return report;
    }
    return std::unexpected(Error {
        .code = ErrorCode::SolverError,
        .message = std::format("MIP-start: LP relaxation {} (on_infeasible={})",
                               failure.reason,
                               enum_name(action)),
    });
  }

  // The relaxation's optimal basis, for the MIP's first dual bound (`inject.
  // root_basis`).  Captured now: the stages below re-solve LPs on `li` (the
  // dive, the fixed-integer verify), and the backend's start injection may
  // drop the resident basis (HiGHS setSolution clears it).
  const bool want_root_basis =
      enabled && opts.inject.root_basis_for(li.solver_name());
  auto relax_basis = want_root_basis ? li.get_basis() : std::optional<Basis> {};

  // Feasible: optional saturated-row report.
  if (opts.relax.report_saturated.value_or(
          DefaultRef<Bool> {"monolithic.mip-start.relax", "report-saturated"}))
  {
    report_saturated_rows(li, 50);
  }

  // The relaxation's served load: the post-MIP unserved check's reference.
  if (!served_load_cols.empty()) {
    const auto sol = li.get_col_sol_raw();
    report.relax_served_load.reserve(served_load_cols.size());
    for (const int j : served_load_cols) {
      const auto ju = static_cast<std::size_t>(j);
      report.relax_served_load.push_back((j >= 0 && ju < sol.size()) ? sol[ju]
                                                                     : 0.0);
    }
  }

  // ── Stage B: integer-solution generation & injection ────────────────────
  if (!enabled) {
    restore_integrality();  // diagnosis-only run (relax.check)
    return report;
  }

  // Snapshot the relaxation primal: the generators read it from here, so the
  // unserved-energy guard's bound edits below cannot invalidate it.
  const auto relax_span = li.get_col_sol_raw();
  const std::vector<double> relax_sol(relax_span.begin(), relax_span.end());

  MipStartContext ctx {
      .li = li,
      .relax_opts = relax_opts,
      .int_cols = int_cols,
      .opts = opts,
      .commitments = commitments,
      .injections = injections,
      .flat_lp = flat_lp,
      .served_load_cols = served_load_cols,
      .relax_sol = relax_sol,
      .relax_seconds = report.relax_seconds,
  };

  // Build one candidate with a fresh generator; fills the dive fields of the
  // report.  @return {start, generator name, verified}.
  struct Candidate
  {
    std::optional<std::vector<double>> start;
    std::string source;
    bool verified {false};
    bool vertex {false};  ///< verified AND an exact vertex (polish)
    std::vector<double> first_dive {};  ///< the dive's first candidate
    std::optional<Basis> basis {};  ///< the verify LP's basis (if verified)
    std::optional<FixedLpDuals> duals {};  ///< its duals (if it ended optimal)
  };
  const auto run_generator = [&]
  {
    const auto gen = make_mip_start_generator(opts);
    Candidate c {
        .start = gen->generate(ctx),
        .source = std::string {gen->name()},
    };
    if (const auto* dive = dynamic_cast<const DiveGenerator*>(gen.get());
        dive != nullptr)
    {
      const auto& sm = dive->summary();
      c.verified = sm.verified;
      c.vertex = sm.verified && sm.vertex;
      report.start_verified = sm.verified;
      report.start_vertex = c.vertex;
      report.polish_seconds = sm.polish_seconds;
      report.start_obj = sm.start_obj;
      report.repair_rounds = sm.repair_rounds;
      report.sub_mip_used = sm.sub_mip_used;
      report.sub_mip_widenings = sm.sub_mip_widenings;
      report.held_cells = sm.held_cells;
      report.sub_mip_time_limit = sm.sub_mip_time_limit;
      report.violated_int_rows_rounded = sm.violated_int_rows_rounded;
      report.violated_int_rows_dive = sm.violated_int_rows_dive;
      c.first_dive = sm.first_candidate;
      c.basis = sm.verify_basis;
      if (opts.reuse_verify_solution_enabled()) {
        c.duals = sm.verify_duals;
      }
    }
    return c;
  };

  // Stage 3b — unserved-energy guard.  Build the start with every
  // penalised served-load column floored at its relaxation value, so a
  // rounded commitment that is short of capacity cannot be "repaired" by
  // shedding load; the floors are lifted before injection.  A `from_file`
  // replay is the user's explicit start and is never guarded.
  const auto& gopts = opts.unserved_guard;
  auto floors = (gopts.enabled.value_or(DefaultRef<Bool> {
                     "monolithic.mip-start.unserved-guard", "enabled"})
                 && !has_from_file)
      ? apply_served_load_floors(
            li,
            served_load_cols,
            relax_sol,
            gopts.tolerance.value_or(mip_start_default_floor_tolerance))
      : std::vector<ServedLoadFloor> {};
  // The floors are lifted on every exit (`lift_floors` is idempotent: the
  // normal path below lifts them before injecting).
  const ScopeExit floors_guard {[&] { lift_floors(li, floors); }};
  const bool guarding = !floors.empty();
  if (guarding) {
    SPDLOG_INFO(
        "MIP-start[guard]: start may not shed more load than the relaxation "
        "({} served-load columns floored)",
        floors.size());
  }

  auto cand = run_generator();
  if (abandon_on_stop("start generator")) {
    return report;
  }
  if (guarding) {
    // The dive verifies (and repairs) under the floors itself; a legacy
    // `warmstart` candidate (or an unverified dive with verify off) gets the
    // guard's own fixed-LP check + elastic repair.
    const bool dive_verifies = opts.dive.enabled.value_or(DefaultRef<Bool> {
                                   "monolithic.mip-start.dive", "enabled"})
        && opts.dive.verify.value_or(
            DefaultRef<Bool> {"monolithic.mip-start.dive", "verify"});
    if (cand.start && !cand.verified && !dive_verifies) {
      if (auto fx = guard_repair_candidate(
              ctx,
              *cand.start,
              std::max(0,
                       gopts.repair_rounds.value_or(DefaultRef<Int> {
                           "monolithic.mip-start.unserved-guard",
                           "repair-rounds"}))))
      {
        cand.start = std::move(fx->solution);
        cand.verified = true;
        cand.vertex = false;  // the guard's barrier verify, not a vertex
        cand.basis = std::move(fx->basis);
        cand.duals = std::move(fx->duals);
        report.start_verified = true;
        report.start_vertex = false;
        report.start_obj = fx->obj;
      }
    }
    if (cand.verified && cand.duals.has_value()) {
      const auto chk = check_floors(li, floors, *cand.duals);
      SPDLOG_INFO(
          "MIP-start[guard]: {} of {} served-load floor(s) priced by the "
          "verify LP (largest multiplier {:.3g}, objective bound {:.3g} of "
          "{:.3g}, raw LP units): its solution {} the final one",
          chk.priced,
          floors.size(),
          chk.max_multiplier,
          chk.obj_bound,
          std::abs(cand.duals->obj_raw),
          chk.negligible ? "can be" : "is not");
      if (!chk.negligible) {
        cand.duals.reset();
      }
    }
    lift_floors(li, floors);
    if (abandon_on_stop("unserved guard")) {
      return report;
    }
    report.unserved_guard_ok = cand.start.has_value() && cand.verified;
    if (!*report.unserved_guard_ok) {
      if (gopts.drop_on_fail.value_or(DefaultRef<Bool> {
              "monolithic.mip-start.unserved-guard", "drop-on-fail"}))
      {
        SPDLOG_WARN(
            "MIP-start[guard]: no start serving the relaxation's load found; "
            "injecting nothing (unserved_guard.drop_on_fail)");
        restore_integrality();
        return report;
      }
      report.start_verified = false;
      report.start_vertex = false;
      report.start_obj.reset();
      // Before re-running the whole pipeline without the floors, check
      // whether the floors are what broke the guarded start.
      //  1. Its candidate is feasible without the floors ⇒ inject it
      //     (verified; it may shed load, as the rerun's start may).
      //  2. Infeasible, and an unguarded dive reproduces the guarded first
      //     dive ⇒ the floors did not change the dive and the rerun would
      //     repeat it: CEN PCP 2026-11-09 re-ran the same dive, repair
      //     rounds and sub-MIP, failing on the same rows (268 s).
      bool rerun = !cand.start
          || gopts.rerun_unguarded.value_or(DefaultRef<Bool> {
              "monolithic.mip-start.unserved-guard", "rerun-unguarded"});
      if (!rerun) {
        auto fx = solve_fixed_integer_lp(
            li,
            int_cols,
            *cand.start,
            guard_verify_lp_options(relax_opts, opts.dive),
            opts.dive.verify_unclear_retry.value_or(DefaultRef<Bool> {
                "monolithic.mip-start.dive", "verify-unclear-retry"}),
            opts.dive.verify_accept_tol.value_or(
                dive_default_verify_accept_tol));
        if (abandon_on_stop("unserved guard check")) {
          return report;
        }
        if (fx.feasible) {
          SPDLOG_WARN(
              "MIP-start[guard]: no start serving the relaxation's load "
              "found; the guarded candidate is feasible without the floors "
              "(it may shed load): fixed-integer LP obj={}",
              confidential_value(fx.obj.value_or(0.0), 10));
          cand.start = std::move(fx.solution);
          cand.verified = true;
          cand.vertex = false;  // the guard's barrier verify, not a vertex
          cand.basis = std::move(fx.basis);
          cand.duals = std::move(fx.duals);
          report.start_verified = true;
          report.start_vertex = false;
          report.start_obj = fx.obj;
        } else {
          rerun = !same_unguarded_dive(ctx, cand.first_dive);
          if (!rerun) {
            SPDLOG_WARN(
                "MIP-start[guard]: no start serving the relaxation's load "
                "found; the unguarded dive is the guarded one, so the floors "
                "are not the cause: no unguarded rerun, injecting the "
                "candidate for backend repair");
          }
        }
      }
      if (rerun) {
        SPDLOG_WARN(
            "MIP-start[guard]: no start serving the relaxation's load found; "
            "falling back to the unguarded start (it may shed load)");
        if (abandon_on_stop("before the unguarded rerun")) {
          return report;
        }
        report.guard_rerun = true;
        cand = run_generator();
        if (abandon_on_stop("unguarded rerun")) {
          return report;
        }
      }
    }
  }
  auto& start = cand.start;
  auto& source = cand.source;
  const bool verified = cand.verified;
  const bool vertex = verified && cand.vertex;

  if (abandon_on_stop("before injection")) {
    return report;
  }

  // Stage 4 (optional): SCIP repair.  Composable with any base candidate and
  // any active solver — turns the round+rules candidate into a genuinely
  // feasible integer solution via SCIP's completesol/repair.  On failure (no
  // SCIP plugin / no flat LP / nothing feasible) keep the pre-SCIP candidate.
  if (start && !verified
      && opts.scip_repair.enabled.value_or(
          DefaultRef<Bool> {"monolithic.mip-start.scip-repair", "enabled"}))
  {
    if (auto repaired = scip_repair_candidate(ctx, *start)) {
      start = std::move(repaired);
      source += "+scip";
    } else {
      SPDLOG_WARN(
          "MIP-start[scip]: repair stage produced no result; keeping the "
          "round+rules candidate from '{}'",
          source);
    }
  }

  // Re-establish integrality BEFORE injecting: the backend MIP-start API
  // requires the problem to be a MIP (CPXaddmipstarts needs integer columns).
  restore_integrality();

  if (!start) {
    SPDLOG_WARN("MIP-start[{}]: produced no start", source);
    return report;
  }

  // Stage 5 — inject with `effort` ("solver repair").  Default `repair`: the
  // candidate is near-feasible but typically still nicks a few Pmin /
  // user-constraint / reserve rows, so CHECKFEAS would discard it; `repair`
  // lets the active backend mend those residuals (and on CPLEX this composes
  // with the SCIP stage as structural-then-numerical repair).  SystemLP then
  // runs the MIP solve (the "resolve").
  //
  // A VERIFIED dive start is a complete, feasible solution: `solve_fixed`
  // (the default then) lets the backend re-derive the dispatch from the
  // integers alone, which is immune to tolerance noise in the continuous
  // part; an unverified candidate keeps the legacy `repair` default.  A
  // polished VERTEX (`dive.polish_vertex`) is exact to the solver's
  // tolerances: it goes in complete with `check_feasibility`, so the
  // backend runs no fixed-integer LP of its own (CPLEX's single-thread
  // `solve_fixed` start processing takes hours on a national weekly UC).
  const auto default_effort = [&]
  {
    if (vertex) {
      return MipStartEffort::check_feasibility;
    }
    return verified ? MipStartEffort::solve_fixed : MipStartEffort::repair;
  };
  const auto effort = opts.inject.effort.value_or(default_effort());
  report.injected = li.set_mip_start(*start, effort);
  report.source = source;
  // Hand the relaxation basis to the MIP after the start: its dual bound
  // ends the MIP at once if the start is within the gap of it.
  // Installed last, since the backend's start injection may clear a basis.
  if (relax_basis.has_value()) {
    report.root_basis_set = li.set_basis(std::move(*relax_basis));
    SPDLOG_INFO("MIP-start[{}]: relaxation basis {} for the MIP dual bound",
                source,
                report.root_basis_set ? "handed over" : "declined by backend");
  }
  if (verified && li.sos2_set_count() > 0) {
    // The dive verifies its start with a fixed-integer LP, and an SOS
    // declaration is inert in an LP: the start's continuous part (and
    // `start_obj`) may violate the SOS2 sets.  The backend re-solves the
    // fixed problem with the sets (`solve_fixed`), so the MIP stays
    // correct; only the "verified" objective below is a relaxation value.
    SPDLOG_WARN(
        "MIP-start[{}]: the fixed-integer LP ignores the {} SOS2 set(s); "
        "start_obj below is an SOS2-relaxed value, not a verified MIP "
        "objective",
        source,
        li.sos2_set_count());
  }
  // Keep the verified start (and its verify basis) for the final
  // fixed-integer LP, and test whether the relaxation bound proves it
  // within the MIP gap (`skip_proven`).  The relaxation bound was read right
  // after Stage 0, before the guard's floors (it is a bound of the MIP
  // itself).  An SOS2 start's `start_obj` is SOS-relaxed: neither.
  const bool want_skip =
      opts.skip_proven.enabled.value_or(MipStartSkipProven::default_enabled);
  const bool want_reuse = opts.reuse_verify_basis_enabled();
  const bool want_solution = opts.reuse_verify_solution_enabled();
  if (verified && li.sos2_set_count() == 0
      && (want_skip || want_reuse || want_solution)
      && start->size() == static_cast<std::size_t>(ncols))
  {
    report.start_solution = *start;
    if (want_solution) {
      report.start_duals = std::move(cand.duals);
    }
    if (want_reuse && cand.basis.has_value()
        && cand.basis->num_cols() == start->size())
    {
      report.start_basis = std::move(cand.basis);
      // The floors are lifted: these are the MIP's own column bounds.
      const auto moved = detail::adapt_basis_to_values(*report.start_basis,
                                                       *start,
                                                       li.get_col_low_raw(),
                                                       li.get_col_upp_raw());
      SPDLOG_DEBUG(
          "MIP-start[{}]: verify basis kept for the final fixed-integer LP "
          "({} nonbasic column status(es) moved to the start's bound)",
          source,
          moved);
    }
    if (want_skip) {
      const auto chk = detail::check_start_proves_mip(
          report.relax_bound.transform([](const SolverBound& b)
                                       { return b.value; }),
          report.start_obj,
          base_opts.mip_gap,
          base_opts.mip_gap_abs,
          opts.skip_proven.gap_factor.value_or(
              MipStartSkipProven::default_gap_factor),
          report.relax_bound.value_or(SolverBound {}).error);
      report.mip_proven = chk.proven;
      const double start_size = std::abs(report.start_obj.value_or(0.0));
      const auto relative = [start_size](double v)
      { return start_size > 0.0 ? v / start_size : 0.0; };
      report.proven_margin_rel = relative(chk.margin);
      // Only an approximate bound has an error to add.
      const auto margin_text = chk.margin > 0.0
          ? std::format(" + {:.4f}% bound error", 100.0 * relative(chk.margin))
          : std::string {};
      if (report.relax_bound.has_value()) {
        report.proven_gap_rel = chk.gap_rel;
      }
      if (chk.proven) {
        SPDLOG_INFO(
            "MIP-start[{}]: start within the MIP gap of the relaxation bound{} "
            "(gap {:.4f}%{} <= {:.4f}%): the MIP solve can be skipped",
            source,
            report.relax_bound.value_or(SolverBound {}).approximate
                ? " (approx)"
                : "",
            100.0 * chk.gap_rel,
            margin_text,
            100.0 * relative(chk.tolerance));
      } else {
        SPDLOG_INFO(
            "MIP-start[{}]: MIP solve needed ({}{})",
            source,
            chk.reason,
            report.proven_gap_rel.has_value()
                ? std::format(
                      ", gap {:.4f}%{}", 100.0 * chk.gap_rel, margin_text)
                : std::string {});
      }
    }
  }

  if (verified) {
    const double relax = report.relax_obj.value_or(0.0);
    const double sobj = report.start_obj.value_or(0.0);
    // The gap to what the relaxation PROVED, not to its primal objective.
    const auto gap = report.relax_bound.has_value()
        ? bound_gap(report.start_obj, report.relax_bound->value)
        : std::optional<BoundGap> {};
    SPDLOG_INFO(
        "MIP-start[{}]: {} VERIFIED start ({} integer cols, effort={}, "
        "start_obj={}, relax_obj={}, relax_bound={}, gap={}, "
        "repair_rounds={}, "
        "sub_mip={}, vertex={})",
        source,
        report.injected ? "injected" : "backend declined",
        int_cols.size(),
        enum_name(effort),
        confidential_value(sobj, 10),
        confidential_value(relax, 10),
        report.relax_bound.has_value()
            ? std::format("{}{}",
                          confidential_value(report.relax_bound->value, 10),
                          report.relax_bound->approximate ? " (approx)" : "")
            : std::string {"none"},
        gap.has_value() && gap->rel.has_value()
            ? std::format("{:.3f}%", 100.0 * *gap->rel)
            : std::string {"unknown"},
        report.repair_rounds,
        report.sub_mip_used,
        vertex);
    return report;
  }
  SPDLOG_INFO("MIP-start[{}]: {} ({} integer cols, effort={}, relax_obj={})",
              source,
              report.injected ? "injected" : "backend declined",
              int_cols.size(),
              enum_name(effort),
              confidential_value(report.relax_obj.value_or(0.0), 6));
  return report;
}

namespace
{

/// Unserved energy of the live solution below the reference.
struct UnservedMeasure
{
  double mwh {0.0};  ///< excess unserved energy (physical MWh)
  double cost {0.0};  ///< its objective cost (physical units)
};

[[nodiscard]] UnservedMeasure measure_unserved(
    const LinearInterface& li,
    std::span<const int> cols,
    std::span<const double> durations,
    std::span<const double> relax_ref,
    double tol)
{
  const auto x = li.get_col_sol_raw();
  const auto up = li.get_col_upp_raw();
  const bool use_relax = relax_ref.size() == cols.size();
  const auto shed_of = [&](std::size_t k) -> double
  {
    const int jj = cols[k];
    const auto j = static_cast<std::size_t>(jj);
    if (jj < 0 || j >= x.size() || j >= up.size()) {
      return 0.0;
    }
    const double ref = use_relax ? std::min(up[j], relax_ref[k]) : up[j];
    return std::max(0.0, ref - tol - x[j]);
  };
  UnservedMeasure m;
  // The objective coefficients are read only when something is shed (the
  // common shed-free case reads cached primal / bounds alone).
  std::span<const double> cost {};
  for (std::size_t k = 0; k < cols.size(); ++k) {
    const double shed_raw = shed_of(k);
    if (shed_raw <= 0.0) {
      continue;
    }
    if (cost.empty()) {
      cost = li.get_obj_coeff();  // raw objective coefficients
    }
    const int jj = cols[k];
    const auto j = static_cast<std::size_t>(jj);
    const double dur = k < durations.size() ? durations[k] : 1.0;
    m.mwh += shed_raw * li.get_col_scale(ColIndex {jj}) * dur;
    if (j < cost.size()) {
      m.cost += shed_raw * std::max(0.0, -cost[j]);
    }
  }
  m.cost *= li.scale_objective();
  return m;
}

}  // namespace

std::expected<UnservedCheckReport, Error> check_unserved_after_mip(
    LinearInterface& li,
    const SolverOptions& mip_opts,
    const MipUnservedCheck& opts,
    std::span<const int> served_load_cols,
    std::span<const double> durations,
    std::span<const double> relax_ref)
{
  UnservedCheckReport rep;
  if (!opts.enabled.value_or(
          DefaultRef<bool> {"monolithic.mip-start.unserved-check", "enabled"})
      || served_load_cols.empty() || !li.has_integer_cols())
  {
    return rep;
  }
  const double tol = opts.tolerance.value_or(
      DefaultRef<double> {"monolithic.mip-start.unserved-check", "tolerance"});
  const double min_mwh = opts.min_unserved.value_or(
      DefaultRef<Real> {"monolithic.mip-start.unserved-check", "min-unserved"});
  const double fraction = opts.gap_fraction.value_or(
      DefaultRef<Real> {"monolithic.mip-start.unserved-check", "gap-fraction"});
  const double min_gap = opts.min_gap.value_or(
      DefaultRef<Real> {"monolithic.mip-start.unserved-check", "min-gap"});
  const int max_rounds =
      std::max(0,
               opts.max_rounds.value_or(DefaultRef<Int> {
                   "monolithic.mip-start.unserved-check", "max-rounds"}));
  const bool tighten = opts.tighten.value_or(
      DefaultRef<Bool> {"monolithic.mip-start.unserved-check", "tighten"});

  rep.ran = true;
  rep.relaxation_reference = relax_ref.size() == served_load_cols.size();
  const std::string_view ref_name =
      rep.relaxation_reference ? "beyond the LP relaxation" : "in total";

  auto m = measure_unserved(li, served_load_cols, durations, relax_ref, tol);
  rep.initial_unserved_mwh = m.mwh;
  rep.initial_cost = m.cost;

  SolverOptions cur = mip_opts;
  // Relative gap the solver stopped at: the requested one or the backends'
  // common default (CPLEX / HiGHS / Gurobi: 1e-4).
  double gap = cur.mip_gap.value_or(1e-4);
  while (m.mwh > min_mwh && m.cost > 0.0) {
    if (mip_start_stop_requested()) {
      // No tightened re-solve under a stop: keep the interrupted result.
      SPDLOG_WARN(
          "MIP unserved-check: stop requested; no tightened re-solve "
          "({:.3f} MWh unserved {} kept)",
          m.mwh,
          ref_name);
      break;
    }
    const double obj = std::abs(li.get_obj_value());
    const double slack = gap * obj;
    const double target_gap =
        std::max(min_gap, fraction * m.cost / std::max(obj, 1e-12));
    if (target_gap >= gap) {
      // The shedding costs more than the gap can hide: it is economic
      // within the requested tolerance (or the gap cannot go lower).
      SPDLOG_INFO(
          "MIP unserved-check: {:.3f} MWh unserved {} (cost {:.6g}) exceed "
          "what the {:.4g} relative gap can hide (slack {:.6g}); kept",
          m.mwh,
          ref_name,
          m.cost,
          gap,
          slack);
      break;
    }
    if (!tighten || rep.rounds >= max_rounds) {
      rep.accepted_with_unserved = true;
      SPDLOG_WARN(
          "MIP unserved-check: the result sheds {:.3f} MWh {} (cost {:.6g}) "
          "inside the {:.4g} relative MIP gap (slack {:.6g}) — a commitment "
          "serving it may exist; {}",
          m.mwh,
          ref_name,
          m.cost,
          gap,
          slack,
          tighten ? "max_rounds reached"
                  : "not re-solved (unserved_check.tighten=false)");
      break;
    }

    // Re-solve with the gap tightened below the shedding cost, starting
    // from the current incumbent (an upper bound; the MIP is unchanged).
    const auto x0 = li.get_col_sol_raw();
    const std::vector<double> incumbent(x0.begin(), x0.end());
    SPDLOG_WARN(
        "MIP unserved-check: the result sheds {:.3f} MWh {} (cost {:.6g}) "
        "inside the {:.4g} relative MIP gap (slack {:.6g}); re-solving at "
        "gap {:.4g} (round {}/{})",
        m.mwh,
        ref_name,
        m.cost,
        gap,
        slack,
        target_gap,
        rep.rounds + 1,
        max_rounds);
    cur.mip_gap = target_gap;
    if (cur.mip_gap_abs.has_value()) {
      cur.mip_gap_abs = std::min(*cur.mip_gap_abs, fraction * m.cost);
    }
    std::ignore = li.set_mip_start(incumbent, MipStartEffort::solve_fixed);
    ++rep.rounds;
    gap = target_gap;
    rep.final_mip_gap = gap;
    if (auto r = li.resolve(cur); !r || !li.is_optimal()) {
      // Keep the run's verdict: restore the pre-round incumbent under the
      // caller's options (accepted at the root, already within that gap).
      SPDLOG_WARN(
          "MIP unserved-check: the tightened re-solve failed ({}); restoring "
          "the previous incumbent",
          r ? std::string {"non-optimal"} : r.error().message);
      if (mip_start_stop_requested()) {
        // Interrupted on request: no restoring re-solve (it would be
        // interrupted too); the caller sees the stop.
        rep.accepted_with_unserved = true;
        break;
      }
      std::ignore = li.set_mip_start(incumbent, MipStartEffort::solve_fixed);
      if (auto back = li.resolve(mip_opts); !back) {
        return std::unexpected(std::move(back.error()));
      }
      rep.accepted_with_unserved = true;
      m = measure_unserved(li, served_load_cols, durations, relax_ref, tol);
      break;
    }
    m = measure_unserved(li, served_load_cols, durations, relax_ref, tol);
    SPDLOG_INFO(
        "MIP unserved-check: round {} at gap {:.4g}: objective {}, "
        "{:.3f} MWh unserved {}",
        rep.rounds,
        gap,
        confidential_value(li.get_obj_value(), 10),
        m.mwh,
        ref_name);
  }
  rep.final_unserved_mwh = m.mwh;
  rep.final_cost = m.cost;
  return rep;
}

bool start_serves_relaxation_load(const MipStartReport& rep,
                                  std::span<const int> served_load_cols,
                                  double tol) noexcept
{
  if (rep.start_solution.empty()
      || rep.relax_served_load.size() != served_load_cols.size())
  {
    return false;
  }
  for (std::size_t k = 0; k < served_load_cols.size(); ++k) {
    const auto j = static_cast<std::size_t>(served_load_cols[k]);
    if (served_load_cols[k] < 0 || j >= rep.start_solution.size()) {
      return false;
    }
    if (rep.start_solution[j] < rep.relax_served_load[k] - tol) {
      return false;
    }
  }
  return true;
}

}  // namespace gtopt
