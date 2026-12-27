/**
 * @file      user_constraint_lp.cpp
 * @brief     LP element implementation for user-defined constraints
 * @date      Thu Mar 12 00:00:00 2026
 * @author    Marcelo Matus
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <gtopt/battery_lp.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/constraint_expr.hpp>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/element_column_resolver.hpp>
#include <gtopt/input_context.hpp>
#include <gtopt/label_maker.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/operating_map_geometry.hpp>
#include <gtopt/operating_map_lp.hpp>
#include <gtopt/operation_table.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/phase_lp.hpp>
#include <gtopt/planning_enums.hpp>
#include <gtopt/reserve_zone_lp.hpp>
#include <gtopt/scene_lp.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/time_windows.hpp>
#include <gtopt/user_constraint.hpp>
#include <gtopt/user_constraint_lp.hpp>
#include <gtopt/user_param.hpp>
#include <gtopt/warn_once.hpp>

namespace gtopt
{

/// Geometry of the `interp()` tables, one per table name.
struct UcInterpCache
{
  std::mutex mutex;
  std::unordered_map<std::string, std::shared_ptr<const MapGeometry>> tables;
};

namespace
{

// ── Domain check ─────────────────────────────────────────────────────────────

template<typename T>
  requires(strong::is_strong_type<T>::value
           || requires(const T& t) { value_of(t); })
[[nodiscard]] bool in_range(const IndexRange& range, T value)
{
  if (range.is_all) {
    return true;
  }
  return std::ranges::contains(range.values, value_of(value));
}

/// Whether @p stage is of @p kind (no kind = every stage).
[[nodiscard]] bool is_stage_kind(std::optional<StageKind> kind,
                                 const StageLP& stage) noexcept
{
  return !kind.has_value()
      || *kind == stage_kind_of(stage.is_chronological(), stage.is_periodic());
}

// ── User-parameter index ─────────────────────────────────────────────────────

/// Name → parameter index over `System::user_param_array` (pointers, no
/// copies).  Built lazily, on the first named-parameter term of a
/// constraint build: most constraints reference no `param`, and the
/// previous eager copy of every `UserParam` per (constraint, scenario,
/// stage) made the build O(#constraints × #params).
using ParamIndex = std::unordered_map<std::string_view, const UserParam*>;

class LazyParamIndex
{
public:
  explicit LazyParamIndex(const System& system) noexcept
      : m_system_(&system)
  {
  }

  [[nodiscard]] const ParamIndex& get() const
  {
    if (!m_index_.has_value()) {
      auto& idx = m_index_.emplace();
      idx.reserve(m_system_->user_param_array.size());
      for (const auto& p : m_system_->user_param_array) {
        // Last definition wins, as the previous `map[name] = p` did.
        idx.insert_or_assign(std::string_view {p.name}, &p);
      }
    }
    return *m_index_;
  }

private:
  const System* m_system_;
  mutable std::optional<ParamIndex> m_index_ {};
};

/// Resolve a named parameter to its value for the given stage.
/// Returns nullopt if the name is not found in the map.
[[nodiscard]] std::optional<double> resolve_param(const ParamIndex& params,
                                                  std::string_view name,
                                                  const StageLP& stage)
{
  const auto it = params.find(name);
  if (it == params.end()) {
    return std::nullopt;
  }
  const auto& param = *it->second;

  // Monthly-indexed parameter: use stage's calendar month
  if (param.monthly.has_value()) {
    const auto& monthly = *param.monthly;
    const auto month = stage.month();
    if (!month.has_value()) {
      // Fail fast: silently returning january was a hidden source of
      // subtly wrong LPs in constraints like La Invernada that depend
      // on calendar modulation.
      throw std::runtime_error(std::format(
          "UserConstraint monthly parameter '{}' requires stage.month to "
          "be set on stage uid={} but the stage has no calendar month. "
          "Fix: add `.month = MonthType::<jan..dec>` to the Stage in the "
          "Simulation's stage_array, or remove the monthly override from "
          "UserParam '{}'.",
          name,
          stage.uid(),
          name));
    }
    // MonthType is 1-based (january=1), monthly vector is 0-based
    const auto idx = static_cast<std::size_t>(*month) - 1;
    if (idx >= monthly.size()) {
      throw std::runtime_error(std::format(
          "UserConstraint monthly parameter '{}' has {} entries but stage "
          "uid={} has month={} (index {}). Fix: extend the `monthly` "
          "array to 12 entries (january..december) in UserParam '{}'.",
          name,
          monthly.size(),
          stage.uid(),
          std::to_underlying(*month),
          idx,
          name));
    }
    return monthly[idx];
  }

  // Stage-indexed parameter (PAMPL ``param p{S} := uid value ...;``):
  // the stage's entry, else the default (``value``), else an error —
  // a silent 0 would quietly distort the constraint.
  if (param.stage_uids.has_value()) {
    const auto& uids = *param.stage_uids;
    const auto& values = param.stage_values.value_or(std::vector<Real> {});
    const auto stage_uid = value_of(stage.uid());
    const auto it = std::ranges::find(uids, stage_uid);
    if (it != uids.end()) {
      const auto idx = static_cast<std::size_t>(it - uids.begin());
      if (idx >= values.size()) {
        throw std::runtime_error(std::format(
            "UserConstraint stage-indexed parameter '{}' has {} stage_uids "
            "but {} stage_values. Fix: give one value per stage uid.",
            name,
            uids.size(),
            values.size()));
      }
      return values[idx];
    }
    if (param.value.has_value()) {
      return param.value;
    }
    // Joined by hand: libstdc++ 14 has no std::formatter for ranges.
    std::string indexed;
    for (const auto uid : uids) {
      indexed += indexed.empty() ? "" : ", ";
      indexed += std::to_string(uid);
    }
    throw std::runtime_error(std::format(
        "UserConstraint stage-indexed parameter '{}' has no value for stage "
        "uid={} (indexed stages: [{}]). Fix: add `default <value>` to the "
        "PAMPL `param {}{{...}}` declaration (JSON: \"value\"), add stage "
        "{} to its set and data, or restrict the constraint with "
        "`for(stage in {{...}})`.",
        name,
        stage_uid,
        indexed,
        name,
        stage_uid));
  }

  // Scalar parameter
  return param.value.value_or(0.0);
}

// ── SparseRow bounds from ConstraintExpr ─────────────────────────────────────

/// Bounds of one emitted row: the expression's comparison operator and
/// RHS (or range bounds), after the optional per-(stage, block) RHS
/// override and the folded parameter / offset shift.  A few scalars,
/// built per row instead of copying the whole `ConstraintExpr` (terms,
/// names, domain) for every emitted row.
struct RowBounds
{
  ConstraintType constraint_type {ConstraintType::LESS_EQUAL};
  double rhs {0.0};
  std::optional<double> lower_bound {};
  std::optional<double> upper_bound {};
};

/// `expr`'s bounds with `rhs_override` (when set) replacing the RHS and
/// every set range bound, then `shift` subtracted from all of them.
[[nodiscard]] RowBounds shifted_bounds(const ConstraintExpr& expr,
                                       std::optional<double> rhs_override,
                                       double shift) noexcept
{
  RowBounds b {
      .constraint_type = expr.constraint_type,
      .rhs = expr.rhs,
      .lower_bound = expr.lower_bound,
      .upper_bound = expr.upper_bound,
  };
  if (rhs_override.has_value()) {
    b.rhs = *rhs_override;
    if (b.lower_bound) {
      *b.lower_bound = *rhs_override;
    }
    if (b.upper_bound) {
      *b.upper_bound = *rhs_override;
    }
  }
  b.rhs -= shift;
  if (b.lower_bound) {
    *b.lower_bound -= shift;
  }
  if (b.upper_bound) {
    *b.upper_bound -= shift;
  }
  return b;
}

void apply_constraint_bounds(SparseRow& row, const RowBounds& b)
{
  switch (b.constraint_type) {
    case ConstraintType::LESS_EQUAL:
      row.less_equal(b.rhs);
      break;
    case ConstraintType::GREATER_EQUAL:
      row.greater_equal(b.rhs);
      break;
    case ConstraintType::EQUAL:
      row.equal(b.rhs);
      break;
    case ConstraintType::RANGE:
      row.bound(b.lower_bound.value_or(-LinearProblem::DblMax),
                b.upper_bound.value_or(LinearProblem::DblMax));
      break;
  }
}

// ── Row-building helper with F5/F7/F8 support ──────────────────────────────

/// The stages of the simulation as the time windows see them (only built
/// for a constraint with a `rolling`, `week` or `month` window).
struct UcTimeline
{
  std::vector<WindowStage> stages {};
  std::vector<const StageLP*> stage_lps {};  ///< Same positions
  std::size_t current {0};  ///< Position of the stage of the row
};

[[nodiscard]] UcTimeline make_uc_timeline(const SystemContext& sc,
                                          const StageLP& current)
{
  UcTimeline line;
  int phase_number = 0;
  for (const auto& phase : sc.simulation().phases()) {
    for (const auto& stage : phase.stages()) {
      if (stage.uid() == current.uid()) {
        line.current = line.stages.size();
      }
      WindowStage ws {
          .uid = static_cast<int>(value_of(stage.uid())),
          .phase = phase_number,
          .kind = stage_kind_of(stage.is_chronological(), stage.is_periodic()),
          .point_sampling = stage.point_sampling(),
          .in_cycle_group = stage.cycle_group().has_value(),
          .start_hour = stage.start_hour(),
          .start_date = stage.stage().start_date.and_then(
              [](const Name& date) { return parse_iso_date(date); }),
          .month = stage.month(),
          .repetitions = stage.repetitions(),
      };
      ws.hours.reserve(stage.blocks().size());
      for (const auto& block : stage.blocks()) {
        ws.hours.push_back(stage.real_duration(block));
      }
      line.stages.push_back(std::move(ws));
      line.stage_lps.push_back(&stage);
    }
    ++phase_number;
  }
  return line;
}

[[nodiscard]] BlockWindow uc_window_or_throw(
    const UserConstraint& uc, std::expected<BlockWindow, std::string> window)
{
  if (!window) {
    throw std::runtime_error(
        std::format("user_constraint '{}': {}", uc.name, window.error()));
  }
  return *std::move(window);
}

/// Windows (`week` / `month`) whose row is written in the current stage, by
/// the position of the block that holds the row: the last one of the
/// window.  @p in_domain tells whether the constraint holds at a (stage,
/// block) of the timeline; a clause that leaves the last block out would
/// drop the row, so it is an error.
[[nodiscard]] std::map<std::size_t, BlockWindow> uc_calendar_rows(
    const UcTimeline& line,
    const UserConstraint& uc,
    TimeWindow unit,
    const std::function<bool(std::size_t, std::size_t)>& in_domain)
{
  std::map<std::size_t, BlockWindow> rows;
  std::vector<bool> seen(line.stages[line.current].hours.size(), false);
  for (std::size_t k = 0; k < seen.size(); ++k) {
    if (seen[k] || !in_domain(line.current, k)) {
      continue;
    }
    auto window = uc_window_or_throw(
        uc,
        calendar_window(
            line.stages, line.current, k, unit, TimeAggWeight::Mean));
    for (const auto& b : window.blocks) {
      if (b.stage == line.current) {
        seen[b.block] = true;
      }
    }
    const auto last = window.blocks.back();
    if (!in_domain(last.stage, last.block)) {
      throw std::runtime_error(std::format(
          "user_constraint '{}': the constraint holds on a part of a `{}` "
          "window only; its row is written at the last block of the window "
          "(stage uid={}, block uid={}), which the for(...) clause or the "
          "active stages leave out.  Include that block, or select whole "
          "windows",
          uc.name,
          time_window_name(unit),
          line.stages[last.stage].uid,
          line.stage_lps[last.stage]->blocks()[last.block].uid()));
    }
    if (last.stage == line.current) {
      rows.emplace(last.block, std::move(window));
    }
  }
  return rows;
}

// LowerCtx bundles the ambient (scenario, stage, block) references and
// the LP the row-builder writes into.  The const-ref members are
// intentional: this struct is a strictly scoped, stack-allocated
// "context bag" whose lifetime never outlives the single call that
// creates it, so the normal concerns about const/ref data members
// (copy/assign/lifetime surprises) do not apply here.  The NOLINT
// below suppresses the corresponding guideline warning.
// NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members)
struct LowerCtx
{
  const SystemContext& sc;
  const ScenarioLP& scenario;
  const StageLP& stage;
  const BlockLP& block;
  const LazyParamIndex& param_map;
  const UserConstraint& uc;
  ConstraintType ctype {ConstraintType::LESS_EQUAL};
  bool is_debug {false};
  bool is_strict {false};
  LinearProblem& lp;
  /// 0-based position of `block` within the stage's block list.  Selects
  /// the per-block entry of any `ConstraintTerm::coeff_profile` (F9) via
  /// `term.coeff_at(block_ordinal)`.  When a term carries no profile this
  /// is unused and the scalar `coefficient` is applied uniformly.
  std::size_t block_ordinal {0};
  /// Monotonic counter for auxiliary rows / cols emitted while lowering
  /// the current user constraint row.  Threaded through the
  /// `(context, extra)` field of each aux row so abs(x) / min(a,b) /
  /// max(a,b) lowerings produce unique `(class, constraint, uid,
  /// context)` metadata — the eager duplicate detector in
  /// `LinearProblem::add_row` would otherwise fire on the second
  /// aux row, which shares everything but the row contents with the
  /// first.
  int aux_counter {0};
  /// Per-constraint memoisation of the constant parts of element-reference
  /// resolution (id parse, name→uid, AMPL-variable find), keyed by the
  /// `ElementRef` address.  Owned by `add_to_lp` / `build_coarse_row` and
  /// shared across the block loop so each term resolves once, not per block.
  /// Null in contexts with no cache (the resolver then resolves fresh).
  AmplResolveCache* resolve_cache {nullptr};
  /// Lax-mode dedup set for the unreachable-column warning (owned by the
  /// `UserConstraintLP`; null => warn on every occurrence).
  std::unordered_set<std::string>* warned_unreachable {nullptr};
  /// Geometry cache of `interp()` tables (owned by the UserConstraintLP;
  /// null => built per use).
  UcInterpCache* interp_cache {nullptr};
  /// Stages of the time windows; null without such a window.
  const UcTimeline* timeline {nullptr};
};
// NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)

// A term names a scope-restricted element (a coarse-scope or single-block
// DecisionVariable) whose column exists, but not at this row's (scenario,
// stage, block).  Unlike the pmax = 0 implicit-zero leniency this is a
// modelling error the user must see: strict / debug mode throws; normal
// (lax) mode warns once per term reference and the term contributes 0.
/// True when ``ref`` is a ``<attr>_prev`` term evaluated at the FIRST
/// block of a stage whose predecessor stage belongs to an EARLIER phase
/// (another LP): there is no previous-block value, so the row is not
/// emitted at that block.  Independent of the
/// silent-flatten pass, which must rebuild exactly the same rows.
[[nodiscard]] bool is_later_phase_start_prev(const LowerCtx& ctx,
                                             const ElementRef& ref)
{
  if (!ref.attribute.ends_with("_prev")) {
    return false;
  }
  const auto& blocks = ctx.stage.blocks();
  if (blocks.empty() || blocks.front().uid() != ctx.block.uid()) {
    return false;
  }
  return ctx.sc.simulation().prev_stage(ctx.stage).second != nullptr;
}

void report_unreachable_column(const LowerCtx& ctx,
                               std::string_view element_type,
                               std::string_view element_id,
                               std::string_view attribute,
                               const std::string& scope)
{
  // A scope-restricted element that is INACTIVE at this stage has no column
  // by design (an implicit 0, counted like any other inactive element), not
  // a scope mismatch.
  ElementRef ref;
  ref.element_type = std::string {element_type};
  ref.element_id = std::string {element_id};
  ref.attribute = std::string {attribute};
  if (const auto active =
          element_ref_active(ctx.sc, ctx.scenario, ctx.stage, ref);
      active && !*active)
  {
    if (!ctx.sc.silent_flatten_pass()) {
      ctx.sc.simulation().record_dropped_term(
          ctx.uc.name, dropped_term_kind_name(DroppedTermKind::inactive));
    }
    return;
  }
  const auto msg = std::format(
      "user_constraint '{}': term '{}({}).{}' has no LP column at "
      "(scenario {}, stage {}, block {}) — the {} has {}, so its column is "
      "not reachable from this row",
      ctx.uc.name,
      element_type,
      element_id,
      attribute,
      ctx.scenario.uid(),
      ctx.stage.uid(),
      ctx.block.uid(),
      element_type,
      scope);
  if (ctx.is_strict) {
    throw std::runtime_error(
        msg
        + " (constraint_mode=strict; use constraint_mode=normal to drop the "
          "term with a warning)");
  }
  if (ctx.warned_unreachable != nullptr) {
    auto key = std::format(
        "{}({}).{}@{}", element_type, element_id, attribute, ctx.uc.name);
    if (!ctx.warned_unreachable->insert(std::move(key)).second) {
      return;  // already warned for this term reference
    }
  }
  SPDLOG_WARN("{} — term contributes 0 (constraint_mode=normal)", msg);
}

// A KNOWN element reference resolved to no column at this block.  Classify
// it (see `DroppedTermKind`): an intentional absence (inactive element,
// zero capacity, `_prev` at the first block, per-block omission, …) is an
// implicit 0, counted for the per-constraint INFO summary; a registration /
// scope mismatch (element active here, column registered at an earlier
// stage of this LP but not here) is an error in strict / debug mode and a
// once-per-term warning otherwise.
void handle_dropped_term(const LowerCtx& ctx,
                         const ElementRef& ref,
                         bool suppressed)
{
  const auto kind = classify_dropped_term(
      ctx.sc, ctx.scenario, ctx.stage, ctx.block, ref, suppressed);
  if (kind != DroppedTermKind::scope_mismatch) {
    SPDLOG_DEBUG(
        "user_constraint '{}': dropping term '{}({}).{}' (block {}) — {} — "
        "term contributes 0 to LHS",
        ctx.uc.name,
        ref.element_type,
        ref.element_id,
        ref.attribute,
        ctx.block.uid(),
        dropped_term_kind_name(kind));
    if (!ctx.sc.silent_flatten_pass()) {
      ctx.sc.simulation().record_dropped_term(ctx.uc.name,
                                              dropped_term_kind_name(kind));
    }
    return;
  }
  const auto msg = std::format(
      "user_constraint '{}': term '{}({}).{}' has no LP column at (scenario "
      "{}, stage {}, block {}) although the {} is active there and its "
      "column was registered at an earlier stage of this LP — a "
      "registration / scope mismatch, not an implicit 0",
      ctx.uc.name,
      ref.element_type,
      ref.element_id,
      ref.attribute,
      ctx.scenario.uid(),
      ctx.stage.uid(),
      ctx.block.uid(),
      ref.element_type);
  if (ctx.is_strict) {
    throw std::runtime_error(
        msg
        + " (constraint_mode=strict; use constraint_mode=normal to drop the "
          "term with a warning)");
  }
  if (ctx.sc.silent_flatten_pass()) {
    return;
  }
  if (ctx.warned_unreachable != nullptr) {
    auto key = std::format("{}({}).{}@{}#mismatch",
                           ref.element_type,
                           ref.element_id,
                           ref.attribute,
                           ctx.uc.name);
    if (!ctx.warned_unreachable->insert(std::move(key)).second) {
      return;
    }
  }
  SPDLOG_WARN("{} — term contributes 0 (constraint_mode=normal)", msg);
}

// An explicit id inside `sum(...)` that names no known element / attribute.
// A single-term typo throws unconditionally; inside a sum the id list is
// often generated, so it is a warning (once per id and constraint) and the
// id contributes 0.
void warn_unknown_sum_id(const LowerCtx& ctx,
                         std::string_view element_type,
                         std::string_view element_id,
                         std::string_view attribute)
{
  if (ctx.sc.silent_flatten_pass()) {
    return;
  }
  if (ctx.warned_unreachable != nullptr) {
    auto key = std::format("{}({}).{}@{}#unknown",
                           element_type,
                           element_id,
                           attribute,
                           ctx.uc.name);
    if (!ctx.warned_unreachable->insert(std::move(key)).second) {
      return;
    }
  }
  SPDLOG_WARN(
      "user_constraint '{}': sum({}(...).{}) names '{}', which is not a "
      "known {} with an LP attribute '{}' — the id contributes 0 (typo or "
      "deleted element?)",
      ctx.uc.name,
      element_type,
      attribute,
      element_id,
      element_type,
      attribute);
}

/// Sign constraint for an auxiliary lowering column.
enum class AuxSign : std::uint8_t
{
  NonNegative,  ///< `t >= 0`   — used for `abs(x)` (t >= |x|)
  Free,  ///< t free    — used for `min`/`max` auxiliary
};

struct BuildResult
{
  bool has_vars {false};
  double param_shift {0.0};
  /// A `<attr>_prev` term was read at the first block of a LATER phase,
  /// where no previous-block value exists (its predecessor lives in
  /// another LP and the attribute carries no cross-phase state).  The
  /// row is then not emitted at this block: a constant
  /// 0 there turned `gen − gen_prev ≤ R` into `gen ≤ R`, infeasible for
  /// a must-run unit whose floor exceeds R.
  bool missing_prev {false};
  /// A `rolling` / `week` / `month` window goes beyond the known hours and
  /// the row needs them (see `lower_time_window`): it is not emitted.
  bool missing_hours {false};
  /// `operation_table('t').output` terms: (`t.output`, coefficient).  Their
  /// values change between solves, so they are kept apart from
  /// `param_shift` and the `OperationRunner` moves the row's bounds.
  std::vector<std::pair<std::string, double>> operation_terms {};

  void add_operation_terms(const BuildResult& inner, double weight = 1.0)
  {
    for (const auto& [key, coef] : inner.operation_terms) {
      operation_terms.emplace_back(key, weight * coef);
    }
  }
};

/// PAMPL class of an operation table.
constexpr std::string_view uc_operation_class {"operation_table"};

/// Whether @p term reads an operation table; throws when the table output
/// multiplies another element (its value is not known at LP build).
[[nodiscard]] bool reads_operation_table(const LowerCtx& ctx,
                                         const ConstraintTerm& term)
{
  const auto is_table = [](const ElementRef& ref)
  { return ref.element_type == uc_operation_class; };
  const bool first = term.element.has_value() && is_table(*term.element);
  if (!first && !std::ranges::any_of(term.element_param_factors, is_table)) {
    return false;
  }
  if (!first || !term.element_param_factors.empty()
      || term.element->prev_wrapped || term.element->state_wrapped)
  {
    throw std::runtime_error(std::format(
        "user_constraint '{}': an operation_table output is data of the "
        "right-hand side; it may be multiplied by numbers and params only "
        "(not by another element, prev() or state())",
        ctx.uc.name));
  }
  return true;
}

/// `table.output` of an `operation_table` reference; throws on an unknown
/// table or output.
[[nodiscard]] std::string operation_output_key(const LowerCtx& ctx,
                                               const ElementRef& ref)
{
  for (const auto& table : ctx.sc.system().system().operation_table_array) {
    if (ref.element_id != table.name
        && ref.element_id != std::format("uid:{}", table.uid))
    {
      continue;
    }
    if (std::ranges::contains(
            table.outputs, ref.attribute, &OperationOutput::name))
    {
      return std::format("{}.{}", table.name, ref.attribute);
    }
    break;
  }
  throw std::runtime_error(
      std::format("user_constraint '{}': unknown output "
                  "operation_table('{}').{}",
                  ctx.uc.name,
                  ref.element_id,
                  ref.attribute));
}

/// abs / min / max fix the values of their arguments at LP build.
void reject_operation_terms(const LowerCtx& ctx,
                            const BuildResult& inner,
                            std::string_view wrapper)
{
  if (!inner.operation_terms.empty()) {
    throw std::runtime_error(std::format(
        "user_constraint '{}': an operation_table output cannot be used "
        "inside {}(...); compute it as an output of the table",
        ctx.uc.name,
        wrapper));
  }
}

// Evaluate an if-condition atom against the current (scenario, stage, block).
// The operator/value logic lives in `gtopt::detail::eval_if_atom` so it
// can be unit-tested without constructing an LP; this wrapper just
// projects the named coordinate out of the lowering context.
[[nodiscard]] bool eval_if_atom(const LowerCtx& ctx,
                                const IfCondAtom& atom) noexcept
{
  if (atom.stage_kind.has_value()) {
    return is_stage_kind(atom.stage_kind, ctx.stage);
  }
  uid_t coord_val = 0;
  switch (atom.coord) {
    case IfCondAtom::Coord::Scenario:
      coord_val = value_of(ctx.scenario.uid());
      break;
    case IfCondAtom::Coord::Stage:
      coord_val = value_of(ctx.stage.uid());
      break;
    case IfCondAtom::Coord::Block:
      coord_val = value_of(ctx.block.uid());
      break;
  }
  return detail::eval_if_atom(atom, coord_val);
}

// Convert the user-constraint row's BlockContext into a
// BlockExContext with a unique `extra` index so multiple aux rows
// don't collide on the metadata-based duplicate detector.  For
// already-extended contexts, the aux counter is folded into the
// existing extra slot; for other variants (StageContext etc.) we
// return the context unchanged — lowering paths that use them
// create at most one aux row per user constraint row, so there's
// nothing to disambiguate.
[[nodiscard]] LpContext make_aux_context(const LpContext& base, int extra)
{
  return std::visit(
      [extra]<typename T>(const T& c) -> LpContext
      {
        if constexpr (std::is_same_v<T, BlockContext>) {
          return BlockExContext {
              std::get<0>(c),
              std::get<1>(c),
              std::get<2>(c),
              extra,
          };
        } else if constexpr (std::is_same_v<T, BlockExContext>) {
          // Multiple user-constraint block rows may share the same
          // source (scenario, stage, block, outer_extra); we fold
          // the aux counter into the low bits to keep uniqueness.
          return BlockExContext {
              std::get<0>(c),
              std::get<1>(c),
              std::get<2>(c),
              (std::get<3>(c) * 1000) + extra,
          };
        }
        return T {c};
      },
      base);
}

// Fresh SparseRow that inherits identity from `row` but receives a
// unique `(context, extra)` slot from `ctx.aux_counter` so repeated
// aux-row emissions during a single lowering do not collide on the
// metadata-based duplicate detector in `LinearProblem::add_row`.
[[nodiscard]] SparseRow make_aux_row(LowerCtx& ctx, const SparseRow& row)
{
  SparseRow aux;
  aux.class_name = row.class_name;
  aux.constraint_name = row.constraint_name;
  aux.variable_uid = row.variable_uid;
  aux.context = make_aux_context(row.context, ++ctx.aux_counter);
  return aux;
}

// Allocate a new auxiliary column named @p var_name for the user
// constraint at the current block context.  `AuxSign::NonNegative`
// yields a `t >= 0` column (used by `abs(x)` to satisfy `t >= |x|`);
// `AuxSign::Free` yields an unbounded column (used by `min`/`max`).
[[nodiscard]] ColIndex add_aux_col(LowerCtx& ctx,
                                   const SparseRow& row,
                                   std::string_view var_name,
                                   AuxSign sign)
{
  SparseCol col;
  col.lowb = (sign == AuxSign::NonNegative) ? 0.0 : -LinearProblem::DblMax;
  col.uppb = LinearProblem::DblMax;
  col.class_name = UserConstraint::class_name.full_name();
  col.variable_name = var_name;
  col.variable_uid = row.variable_uid;
  col.context = row.context;
  return ctx.lp.add_col(std::move(col));
}

// Negate every coefficient in @p cmap in-place.  Small helper to
// dedupe the `for (k,v) : cmap { negated[k] = -v; }` pattern that
// appears in the abs and min lowerings.  Uses `std::views::values`
// so the same code works across every `flat_map` backend gtopt may
// use (boost, std::flat_map, std::map) regardless of whether the
// iterator dereferences to a proxy pair or a plain one.
void negate_cmap(SparseRow::cmap_t& cmap) noexcept
{
  for (double& v : std::views::values(cmap)) {
    v = -v;
  }
}

// Short, user-facing spelling of a ConstraintType for error messages.
[[nodiscard]] constexpr std::string_view ctype_to_symbol(
    ConstraintType ctype) noexcept
{
  switch (ctype) {
    case ConstraintType::LESS_EQUAL:
      return "<=";
    case ConstraintType::GREATER_EQUAL:
      return ">=";
    case ConstraintType::EQUAL:
      return "=";
    case ConstraintType::RANGE:
      return "range";
  }
  return "?";
}

// Reject nested nonlinear wrappers inside abs/min/max arguments (v1).
void reject_nested_wrappers(const LowerCtx& ctx,
                            const std::vector<ConstraintTerm>& terms,
                            std::string_view outer)
{
  for (const auto& t : terms) {
    if (t.abs_expr || t.minmax_expr || t.if_expr) {
      throw std::runtime_error(
          std::format("user_constraint '{}': nested abs/min/max/if inside "
                      "{}(...) is not supported",
                      ctx.uc.name,
                      outer));
    }
  }
}

// Join a list of candidate names into a comma-separated string for an
// error hint, e.g. {"g1","g2"} → "g1, g2".  Returns empty for an empty
// list so the caller can omit the hint entirely.
[[nodiscard]] std::string join_candidates(
    const std::vector<std::string_view>& names)
{
  std::string out;
  for (const auto& n : names) {
    if (!out.empty()) {
      out += ", ";
    }
    out += n;
  }
  return out;
}

// Build the informative error message for a genuinely-undefined element
// reference inside a user constraint.  Names the UC, the offending
// `class("id").attr` term and block, says what is wrong, and — where
// cheap — appends a "did you mean ...?" hint (closest registered element
// names of the same class) or a "valid attributes are ..." hint (the
// attributes actually registered as LP variables on that element).  The
// caller wraps the returned string in `std::runtime_error` so gtopt
// exits non-zero.
[[nodiscard]] std::string make_unresolved_element_error(const LowerCtx& ctx,
                                                        const ElementRef& ref,
                                                        std::size_t column = 0)
{
  // Does the element NAME/UID resolve at all?  If not → unknown element
  // name; suggest the nearest registered names.  If it does → the name is
  // fine but the attribute is not a registered LP variable / parameter →
  // suggest the valid attribute list.
  // A bare-uid reference (`battery(7)` → "uid:7") is checked against the
  // element collection, not the name registry, so an existing uid gets
  // the attribute diagnostics below instead of "unknown name 'uid:7'".
  const auto uid_opt = existing_element_uid(ctx.sc, ctx.stage, ref);

  std::string what;
  std::string hint;
  if (!uid_opt.has_value()) {
    if (ref.element_id.starts_with("uid:")) {
      what = std::format("unknown {} uid {}",
                         ref.element_type,
                         std::string_view {ref.element_id}.substr(4));
    } else {
      what =
          std::format("unknown {} name '{}'", ref.element_type, ref.element_id);
    }
    const auto cands =
        ctx.sc.ampl_element_name_candidates(ref.element_type, ref.element_id);
    if (!cands.empty()) {
      hint = std::format(" — did you mean: {}?", join_candidates(cands));
    }
  } else if (ctx.sc.find_ampl_param(ref.element_type, ref.attribute) != nullptr)
  {
    // A registered parameter that resolved to no value: an optional
    // input field left unset (e.g. `gas_supply.volume`) — say so rather
    // than calling a valid attribute unknown.
    what = std::format(
        "parameter '{}' of {} '{}' has no value here (optional input "
        "field not set)",
        ref.attribute,
        ref.element_type,
        ref.element_id);
  } else {
    what = std::format("unknown attribute '{}' on {} '{}'",
                       ref.attribute,
                       ref.element_type,
                       ref.element_id);
    // `drain` / `spill` is a column only where StorageLP builds a drain
    // (a spillway); on every other storage it would always be 0.  An LNG
    // terminal never drains liquid: its surplus outlet is the gas-side
    // `flare` (or the cargo `diversion`).
    if (ref.attribute == "drain" || ref.attribute == "spill") {
      what += std::format(
          " ({} has no drain column; only reservoir and junction build "
          "one{})",
          ref.element_type,
          ref.element_type == "lng_terminal"
              ? "; the LNG terminal's outlet is the gas-side 'flare'"
              : "");
    }
    // The class's catalogued LP variables and parameters, falling back to
    // what this element registered (a class missing from the catalogue).
    auto attrs =
        ctx.sc.simulation().ampl_class_attribute_names(ref.element_type);
    if (attrs.empty()) {
      attrs = ctx.sc.ampl_attribute_candidates(ref.element_type, *uid_opt);
    }
    if (!attrs.empty()) {
      hint = std::format(" — valid attributes are: {}", join_candidates(attrs));
    }
  }

  // Source-location prefix (task #55 — P1).  Parser stores the
  // column 1-based on the term (see ``ConstraintTerm::column``), so
  // we use it verbatim.  ``column == 0`` (unset — term not built by
  // ``parse_primary``, e.g. internal lowering of abs/min/max into
  // auxiliary slack columns) omits the location so the message stays
  // clean.
  std::string location;
  if (column > 0) {
    location = std::format(" at column {}", column);
  }

  return std::format(
      "user_constraint '{}'{}: cannot resolve element reference "
      "'{}({}).{}' (block {}) — {}{}",
      ctx.uc.name,
      location,
      ref.element_type,
      ref.element_id,
      ref.attribute,
      ctx.block.uid(),
      what,
      hint);
}

// `battery_flow_mode = single` (battery_flow_mode.hpp): the battery has
// no synthetic `<bat>_gen` / `<bat>_dem` / `<bat>_conv` / `uc_<bat>_gen`
// elements and no `charge` / `discharge` columns, only the signed `flow`.
// A reference to any of them would otherwise be an "unknown element" or,
// next to `split` batteries that do register `charge`, a silent zero.
// Returns the error message for such a reference, else nullopt.
[[nodiscard]] std::optional<std::string> single_flow_battery_ref_error(
    const LowerCtx& ctx,
    std::string_view type,
    std::string_view id,
    std::string_view attr)
{
  static constexpr std::array battery_attrs {
      std::string_view {"charge"},
      std::string_view {"discharge"},
      std::string_view {"finp"},
      std::string_view {"fout"},
  };
  const bool battery_attr = type == "battery"
      && std::ranges::find(battery_attrs, attr) != battery_attrs.end();
  if (!battery_attr && type != "generator" && type != "demand"
      && type != "converter" && type != "commitment")
  {
    return std::nullopt;
  }
  for (const auto& bat : ctx.sc.elements<BatteryLP>()) {
    if (!bat.single_flow()) {
      continue;
    }
    const auto& name = bat.battery().name;
    bool hit = false;
    if (battery_attr) {
      hit = id == name || id == std::format("uid:{}", bat.uid());
    } else if (type == "generator") {
      hit = id == name + "_gen";
    } else if (type == "demand") {
      hit = id == name + "_dem";
    } else if (type == "converter") {
      hit = id == name + "_conv";
    } else {
      hit = id == "uc_" + name + "_gen";
    }
    if (hit) {
      return std::format(
          "user_constraint '{}': reference '{}(\"{}\").{}' targets Battery "
          "'{}', which is under battery_flow_mode=single: it has no "
          "synthetic {}_gen / {}_dem / {}_conv / uc_{}_gen elements and no "
          "charge / discharge columns.  Use battery_flow_mode=split for this "
          "battery (Battery.flow_mode = \"split\"), or the signed single-flow "
          "variable battery(\"{}\").flow (+ = discharge)",
          ctx.uc.name,
          type,
          id,
          attr,
          name,
          name,
          name,
          name,
          name,
          name);
    }
  }
  return std::nullopt;
}

// `commitment("uc_<bat>_gen")` of a split battery that has no discharge
// Commitment: since battery commitment became opt-in, a plain battery
// gets no synthetic `uc_<bat>_gen` (no u column).  Without this check the
// reference would read as a bare "unknown commitment" typo.  Returns the
// error message naming how to get the commitment back, else nullopt.
[[nodiscard]] std::optional<std::string> uncommitted_battery_ref_error(
    const LowerCtx& ctx, std::string_view type, std::string_view id)
{
  if (type != "commitment" || !id.starts_with("uc_") || !id.ends_with("_gen")
      || ctx.sc.lookup_ampl_element_uid(type, id).has_value())
  {
    return std::nullopt;  // not that name, or a real (explicit) commitment
  }
  for (const auto& bat : ctx.sc.elements<BatteryLP>()) {
    const auto& name = bat.battery().name;
    if (bat.single_flow() || id != "uc_" + name + "_gen") {
      continue;
    }
    const bool decomposition =
        ctx.sc.options().method_type_enum() != MethodType::monolithic;
    return std::format(
        "user_constraint '{}': reference 'commitment(\"{}\")' targets the "
        "discharge commitment of Battery '{}', which does not exist: "
        "battery unit commitment is opt-in.  Set Battery.commitment = "
        "true (MIP), add an explicit Commitment with battery = \"{}\" "
        "(mode \"discharge\", relax = true for the old cost-free relaxed "
        "u){}",
        ctx.uc.name,
        id,
        name,
        name,
        decomposition
            ? std::format("; model_options.battery_commitment_synthetic is "
                          "ignored under method = {}",
                          enum_name(ctx.sc.options().method_type_enum()))
            : std::string {", or model_options.battery_commitment_synthetic "
                           "= true (legacy relaxed uc_<bat>_gen for every "
                           "battery)"});
  }
  return std::nullopt;
}

// `reserve_zone(X).up` / `.dn` on a HARD requirement (no shortage cost):
// the requirement is built as `Σ pf · prov ≥ req` with no "requirement
// met" column, so the attribute has nothing to read.  The catalogued-
// attribute fallback would make it an implicit 0 (the documented
// trade-off of issue #529 is an error instead).  Returns the message for
// such a reference, else nullopt.
[[nodiscard]] std::optional<std::string> hard_reserve_zone_ref_error(
    const LowerCtx& ctx, const ElementRef& ref)
{
  if (ref.element_type != "reserve_zone"
      || (ref.attribute != "up" && ref.attribute != "dn"))
  {
    return std::nullopt;
  }
  const auto uid = existing_element_uid(ctx.sc, ctx.stage, ref);
  if (!uid.has_value()) {
    return std::nullopt;  // unknown zone: the generic error reports it
  }
  const bool up = ref.attribute == "up";
  for (const auto& zone : ctx.sc.elements<ReserveZoneLP>()) {
    if (zone.uid() != *uid
        || !zone.hard_requirement_at(
            up, ctx.scenario, ctx.stage, ctx.block.uid()))
    {
      continue;
    }
    return std::format(
        "user_constraint '{}': 'reserve_zone(\"{}\").{}' (block {}) is "
        "unavailable: ReserveZone '{}' has a HARD {} requirement (no "
        "{} shortage cost), built as a row without a \"requirement met\" "
        "column.  Set {} on the zone (or "
        "model_options.reserve_shortage_cost) to make it a column",
        ctx.uc.name,
        ref.element_id,
        ref.attribute,
        ctx.block.uid(),
        zone.reserve_zone().name,
        up ? "up" : "down",
        up ? "urcost" : "drcost",
        up ? "urcost" : "drcost");
  }
  return std::nullopt;
}

// `sum(reserve_zone(...).up|dn)`: the same check per summed zone (every
// zone for an unfiltered `all`), so a hard zone is never a silent 0 term.
[[nodiscard]] std::optional<std::string> hard_reserve_zone_sum_error(
    const LowerCtx& ctx, const SumElementRef& sum_ref)
{
  if (sum_ref.element_type != "reserve_zone") {
    return std::nullopt;
  }
  ElementRef ref;
  ref.element_type = sum_ref.element_type;
  ref.attribute = sum_ref.attribute;
  if (sum_ref.all_elements) {
    if (!sum_ref.filters.empty()) {
      return std::nullopt;
    }
    for (const auto& zone : ctx.sc.elements<ReserveZoneLP>()) {
      ref.element_id = zone.reserve_zone().name;
      if (auto err = hard_reserve_zone_ref_error(ctx, ref)) {
        return err;
      }
    }
    return std::nullopt;
  }
  for (const auto& id : sum_ref.element_ids) {
    ref.element_id = id;
    if (auto err = hard_reserve_zone_ref_error(ctx, ref)) {
      return err;
    }
  }
  return std::nullopt;
}

// A `sum(...)` over single-flow battery leftovers: explicit ids are
// checked one by one; `sum(battery(all).charge|discharge)` is rejected
// when any single-flow battery exists (its term would be a silent 0).
[[nodiscard]] std::optional<std::string> single_flow_battery_sum_error(
    const LowerCtx& ctx, const SumElementRef& sum_ref)
{
  for (const auto& id : sum_ref.element_ids) {
    if (auto err = single_flow_battery_ref_error(
            ctx, sum_ref.element_type, id, sum_ref.attribute))
    {
      return err;
    }
  }
  if (sum_ref.all_elements && sum_ref.element_type == "battery") {
    for (const auto& bat : ctx.sc.elements<BatteryLP>()) {
      if (!bat.single_flow()) {
        continue;
      }
      if (auto err = single_flow_battery_ref_error(
              ctx, "battery", bat.battery().name, sum_ref.attribute))
      {
        return err;
      }
    }
  }
  return std::nullopt;
}

/// Resolve the named user param @p name for the context's stage, or
/// throw: an undefined param is a genuine undefined reference, thrown
/// UNCONDITIONALLY regardless of `constraint_mode` (silent skipping
/// would make the term vanish and quietly distort the constraint).  The
/// message lists the params that ARE defined in `user_param_array`.
/// The name @p name resolves to for the constraint of @p ctx: a
/// constraint of a PAMPL `module` sees its own params first
/// (`<module>.<name>`), then the global names.  Without a module (every
/// case written before `module` existed) the name is unchanged.
[[nodiscard]] std::string_view module_param_name(const LowerCtx& ctx,
                                                 std::string_view name,
                                                 std::string& scratch)
{
  const auto& module = ctx.uc.module;
  if (!module.has_value() || module->empty()) {
    return name;
  }
  scratch = *module;
  scratch += '.';
  scratch += name;
  if (ctx.param_map.get().contains(std::string_view {scratch})) {
    return scratch;
  }
  return name;
}

[[nodiscard]] double resolve_param_or_throw(const LowerCtx& ctx,
                                            std::string_view name)
{
  std::string scratch;
  if (auto pval = resolve_param(ctx.param_map.get(),
                                module_param_name(ctx, name, scratch),
                                ctx.stage))
  {
    return *pval;
  }
  std::vector<std::string_view> defined;
  const auto& params = ctx.param_map.get();
  defined.reserve(params.size());
  for (const auto& [pname, _] : params) {
    defined.push_back(pname);
  }
  std::ranges::sort(defined);  // deterministic hint (hash order)
  std::string hint;
  if (!defined.empty()) {
    hint =
        std::format(" — defined parameters are: {}", join_candidates(defined));
  } else {
    hint =
        " — no user parameters are defined (add one to the system's "
        "user_param_array, or reference an element attribute instead)";
  }
  throw std::runtime_error(
      std::format("user_constraint '{}': unknown parameter '{}'{}",
                  ctx.uc.name,
                  name,
                  hint));
}

/// Product of the term's `param_factors` for the context's stage (1 when
/// it has none), after checking that every param written `p[month]` is a
/// monthly param.
[[nodiscard]] double param_factor_product(const LowerCtx& ctx,
                                          const ConstraintTerm& term)
{
  for (const auto& name : term.month_indexed_params) {
    const auto& params = ctx.param_map.get();
    std::string scratch;
    const auto it = params.find(module_param_name(ctx, name, scratch));
    if (it != params.end() && !it->second->monthly.has_value()) {
      throw std::runtime_error(std::format(
          "user_constraint '{}': parameter '{}' is written '{}[month]' but "
          "it is not a monthly param (no `monthly` values). Fix: drop "
          "'[month]' and reference it by its bare name, or declare it "
          "`param {}[month] = [...];`.",
          ctx.uc.name,
          name,
          name,
          name));
    }
  }
  double product = 1.0;
  for (const auto& name : term.param_factors) {
    const double value = resolve_param_or_throw(ctx, name);
    if (ctx.is_debug) {
      SPDLOG_INFO("  user_constraint '{}' block {}: param factor '{}' = {}",
                  ctx.uc.name,
                  ctx.block.uid(),
                  name,
                  value);
    }
    product *= value;
  }
  return product;
}

/// Product of the term's `interp()` / `pwl()` factors at the context's
/// block (1 when it has none).  The table's weights come from the shared
/// λ helper, so the value equals the native OperatingMap ratio.
[[nodiscard]] double interp_factor_product(const LowerCtx& ctx,
                                           const ConstraintTerm& term)
{
  double product = 1.0;
  for (const auto& call : term.interp_factors) {
    std::shared_ptr<const MapGeometry> geometry;
    const auto build = [&] -> std::shared_ptr<const MapGeometry>
    {
      const auto& sys = ctx.sc.system().system();
      const auto it =
          std::ranges::find(sys.user_table_array, call.table, &UserTable::name);
      if (it == sys.user_table_array.end()) {
        throw std::runtime_error(std::format(
            "user_constraint '{}': interp(): unknown table '{}' (a "
            "multi-dimensional param: PAMPL `param {}{{...}}` / `table`, or "
            "user_table_array)",
            ctx.uc.name,
            call.table,
            call.table));
      }
      auto g = build_user_table_geometry(*it, sys.user_set_array);
      if (!g) {
        throw std::runtime_error(
            std::format("user_constraint '{}': interp(): table '{}': {}",
                        ctx.uc.name,
                        call.table,
                        g.error()));
      }
      return std::make_shared<const MapGeometry>(std::move(*g));
    };
    if (ctx.interp_cache != nullptr) {
      const std::scoped_lock lock {ctx.interp_cache->mutex};
      auto& slot = ctx.interp_cache->tables[call.table];
      if (!slot) {
        slot = build();
      }
      geometry = slot;
    } else {
      geometry = build();
    }
    if (call.args.size() != geometry->num_axes()) {
      throw std::runtime_error(
          std::format("user_constraint '{}': interp(): table '{}' has {} "
                      "dimensions, the call {} arguments",
                      ctx.uc.name,
                      call.table,
                      geometry->num_axes(),
                      call.args.size()));
    }
    std::vector<double> state;
    state.reserve(call.args.size());
    for (const auto& arg : call.args) {
      if (arg.value) {
        state.push_back(*arg.value);
      } else if (arg.param) {
        state.push_back(resolve_param_or_throw(ctx, *arg.param));
      } else if (arg.profile && !arg.profile->empty()) {
        const auto& prof = *arg.profile;
        state.push_back(prof[std::min(ctx.block_ordinal, prof.size() - 1)]);
      } else {
        state.push_back(0.0);
      }
    }
    const auto v = geometry->eval(state, 0);
    if (!v) {
      throw std::runtime_error(
          std::format("user_constraint '{}' block {}: interp(): table '{}': {}",
                      ctx.uc.name,
                      ctx.block.uid(),
                      call.table,
                      v.error()));
    }
    product *= *v;
  }
  return product;
}

/// The variable reference and the parameter multiplier of a term with
/// element-reference factors (`ConstraintTerm::element_param_factors`,
/// e.g. `operating_map('m').ratio_2 * carrier_process('p').capainst`).
/// Among the term's `element` and its factors at most one may be an
/// LP-variable attribute: it is the term's column.  Every other
/// reference must be an element parameter, read for the context's
/// scenario / stage / block exactly like a bare parameter term, and
/// multiplies the coefficient.  Without a variable the term's own
/// `element` stays (a parameter shift).  The returned pointer addresses
/// the term's own `ElementRef` (the resolve cache is keyed by address).
struct ElementFactors
{
  const ElementRef* element {nullptr};
  double multiplier {1.0};
};

[[nodiscard]] ElementFactors resolve_element_factors(const LowerCtx& ctx,
                                                     const ConstraintTerm& term)
{
  ElementFactors out {
      .element = term.element ? &*term.element : nullptr,
  };
  if (term.element_param_factors.empty()) {
    return out;
  }
  // A coefficient is a registered element PARAMETER that is not also a
  // catalogued LP variable (`lng_terminal.delivery` is both: a variable).
  // Anything else -- an LP variable, a `prev(...)` / `state(...)` lag,
  // an unknown attribute -- counts as variable-bearing.
  const auto& sim = ctx.sc.simulation();
  const auto is_var = [&](const ElementRef& r)
  {
    return r.prev_wrapped || r.state_wrapped
        || sim.is_ampl_variable_attribute(r.element_type, r.attribute)
        || ctx.sc.find_ampl_param(r.element_type, r.attribute) == nullptr;
  };
  const auto name_of = [](const ElementRef& r)
  {
    return std::format(
        "{}('{}').{}", r.element_type, r.element_id, r.attribute);
  };

  std::vector<const ElementRef*> refs;
  refs.reserve(1 + term.element_param_factors.size());
  if (term.element) {
    refs.push_back(&*term.element);
  }
  for (const auto& r : term.element_param_factors) {
    refs.push_back(&r);
  }
  // Another variable part of the term (a sum or a wrapper) leaves no
  // room for a variable among the references.
  const bool other_var = term.sum_ref || term.abs_expr || term.minmax_expr
      || term.if_expr || term.time_agg;
  const ElementRef* var_ref = nullptr;
  for (const auto* r : refs) {
    if (!is_var(*r)) {
      continue;
    }
    if (var_ref != nullptr || other_var) {
      throw std::runtime_error(std::format(
          "user_constraint '{}': non-linear product: {} and {} are both "
          "decision variables; a product is linear only when at most one "
          "factor is a variable (element parameters, params and constants "
          "are coefficients)",
          ctx.uc.name,
          var_ref != nullptr ? name_of(*var_ref) : std::string {"a sum"},
          name_of(*r)));
    }
    var_ref = r;
  }
  if (var_ref != nullptr) {
    out.element = var_ref;
  }
  for (const auto* r : refs) {
    if (r == out.element) {
      continue;
    }
    const auto value =
        resolve_single_param(ctx.sc, ctx.scenario, ctx.stage, ctx.block, *r);
    if (!value) {
      throw std::runtime_error(
          make_unresolved_element_error(ctx, *r, term.column));
    }
    if (ctx.is_debug) {
      SPDLOG_INFO("  user_constraint '{}' block {}: element factor {} = {}",
                  ctx.uc.name,
                  ctx.block.uid(),
                  name_of(*r),
                  *value);
    }
    out.multiplier *= *value;
  }
  return out;
}

BuildResult build_row_from_terms(LowerCtx& ctx,
                                 const std::vector<ConstraintTerm>& terms,
                                 double outer_coef,
                                 SparseRow& row);

/// Add a `rolling(H)`, `week` or `month` aggregate to @p row.
///
/// Hours before or after the known ones count as 0.  That only relaxes a
/// limit from above of columns that cannot be negative; in any other row
/// (a minimum, an equality, a signed column) it could cut feasible
/// solutions, and `BuildResult::missing_hours` tells the caller not to
/// write it.  A `mean` over a week or a month is the mean over the known
/// hours, always valid.
void lower_time_window(LowerCtx& ctx,
                       const TimeAggRef& agg,
                       double coef,
                       SparseRow& row,
                       BuildResult& out)
{
  if (ctx.timeline == nullptr) {
    throw std::runtime_error(
        std::format("user_constraint '{}': a `{}` window needs scope block",
                    ctx.uc.name,
                    time_window_name(agg.window)));
  }
  const auto& line = *ctx.timeline;
  const bool calendar = is_calendar_window(agg.window);
  const auto window =
      uc_window_or_throw(ctx.uc,
                         calendar ? calendar_window(line.stages,
                                                    line.current,
                                                    ctx.block_ordinal,
                                                    agg.window,
                                                    agg.weight)
                                  : rolling_window(line.stages,
                                                   line.current,
                                                   ctx.block_ordinal,
                                                   agg.window_hours,
                                                   agg.weight));
  const bool mean = agg.weight == TimeAggWeight::Mean;

  // Apart from the row, to see the signs of the columns of the window.
  SparseRow part;
  part.class_name = row.class_name;
  part.constraint_name = row.constraint_name;
  part.variable_uid = row.variable_uid;
  part.context = row.context;

  for (const auto& b : window.blocks) {
    const auto& stage = *line.stage_lps[b.stage];
    const bool own_stage = b.stage == line.current;
    LowerCtx inner_ctx {
        .sc = ctx.sc,
        .scenario = ctx.scenario,
        .stage = stage,
        .block = stage.blocks()[b.block],
        .param_map = ctx.param_map,
        .uc = ctx.uc,
        .ctype = ctx.ctype,
        .is_debug = ctx.is_debug,
        .is_strict = ctx.is_strict,
        .lp = ctx.lp,
        .block_ordinal = b.block,
        .aux_counter = ctx.aux_counter,
        // The cache holds the columns of the stage of the row.
        .resolve_cache = own_stage ? ctx.resolve_cache : nullptr,
        .warned_unreachable = ctx.warned_unreachable,
        .interp_cache = ctx.interp_cache,
    };
    const double weight = mean ? b.weight / window.hours : b.weight;
    const auto inner =
        build_row_from_terms(inner_ctx, agg.inner, coef * weight, part);
    ctx.aux_counter = inner_ctx.aux_counter;
    if (!own_stage && !inner.operation_terms.empty()) {
      throw std::runtime_error(std::format(
          "user_constraint '{}': an operation_table output cannot be inside "
          "a `{}` window that spans several stages: its value belongs to one "
          "stage",
          ctx.uc.name,
          time_window_name(agg.window)));
    }
    out.has_vars = out.has_vars || inner.has_vars;
    out.missing_prev = out.missing_prev || inner.missing_prev;
    out.param_shift += inner.param_shift;
    out.add_operation_terms(inner);
  }

  if (!window.complete && !(mean && calendar)) {
    const auto relaxes = [&](ColIndex col, double value)
    {
      const bool from_above =
          (ctx.ctype == ConstraintType::LESS_EQUAL && value >= 0.0)
          || (ctx.ctype == ConstraintType::GREATER_EQUAL && value <= 0.0);
      return from_above && ctx.lp.get_col_lowb(col) >= 0.0;
    };
    for (const auto& [col, value] : part.cmap) {
      out.missing_hours = out.missing_hours || !relaxes(col, value);
    }
  }
  if (!window.complete && !out.missing_hours && !ctx.sc.silent_flatten_pass()
      && first_time_key(
          std::format("user_constraint:window_cut:{}", ctx.uc.name)))
  {
    SPDLOG_INFO(
        "user_constraint '{}': at stage {} block {} the `{}` window is cut "
        "by the horizon; its row has the known hours only",
        ctx.uc.name,
        ctx.stage.uid(),
        ctx.block.uid(),
        time_window_name(agg.window));
  }
  for (const auto& [col, value] : part.cmap) {
    row.cmap[col] += value;
  }
}

/// A `week` / `month` row reads the terms outside its windows at one block:
/// they must have the same value in every block of the window.
void check_calendar_row_terms(const LowerCtx& ctx,
                              const ConstraintExpr& expr,
                              const BlockWindow& window)
{
  std::vector<ConstraintTerm> outside;
  for (const auto& t : expr.terms) {
    if (t.abs_expr || t.minmax_expr || t.if_expr) {
      throw std::runtime_error(std::format(
          "user_constraint '{}': abs / min / max / if cannot be in a "
          "constraint with a `week` or `month` window",
          ctx.uc.name));
    }
    if (!t.time_agg) {
      outside.push_back(t);
    }
  }
  if (outside.empty()) {
    return;
  }
  std::optional<std::pair<SparseRow, double>> first;
  for (const auto& b : window.blocks) {
    const auto& stage = *ctx.timeline->stage_lps[b.stage];
    LowerCtx block_ctx {
        .sc = ctx.sc,
        .scenario = ctx.scenario,
        .stage = stage,
        .block = stage.blocks()[b.block],
        .param_map = ctx.param_map,
        .uc = ctx.uc,
        .ctype = ctx.ctype,
        .is_debug = ctx.is_debug,
        .is_strict = ctx.is_strict,
        .lp = ctx.lp,
        .block_ordinal = b.block,
        .resolve_cache =
            b.stage == ctx.timeline->current ? ctx.resolve_cache : nullptr,
        .warned_unreachable = ctx.warned_unreachable,
        .interp_cache = ctx.interp_cache,
    };
    SparseRow row;
    const auto res = build_row_from_terms(block_ctx, outside, 1.0, row);
    if (!first) {
      first.emplace(std::move(row), res.param_shift);
      continue;
    }
    const auto& [row0, shift0] = *first;
    constexpr double tol = 1e-12;
    if (!std::ranges::equal(row0.cmap, row.cmap)
        || std::abs(shift0 - res.param_shift) > tol * (1.0 + std::abs(shift0)))
    {
      throw std::runtime_error(std::format(
          "user_constraint '{}': a term outside the `{}` window changes from "
          "block to block, and the constraint has one row per window.  Put "
          "it inside a `sum{{...}}` or `mean{{...}}` over the same window",
          ctx.uc.name,
          time_window_name(
              expr_calendar_window(expr).value_or(TimeWindow::Month))));
    }
  }
}

// Recursive row-builder.  Handles element / sum / param terms directly
// and lowers `abs`, `min`/`max`, `if` wrappers into auxiliary columns
// and helper rows on the fly.
BuildResult build_row_from_terms(LowerCtx& ctx,
                                 const std::vector<ConstraintTerm>& terms,
                                 double outer_coef,
                                 SparseRow& row)
{
  BuildResult out;

  for (const auto& term : terms) {
    if (reads_operation_table(ctx, term)) {
      out.operation_terms.emplace_back(
          operation_output_key(ctx, *term.element),
          outer_coef * term.coeff_at(ctx.block_ordinal)
              * (term.duration_weighted ? ctx.block.duration() : 1.0)
              * param_factor_product(ctx, term)
              * interp_factor_product(ctx, term));
      continue;
    }
    // Resolve the term's per-block coefficient: when the term carries a
    // `coeff_profile` (F9), `coeff_at` selects the entry for this block's
    // ordinal within the stage; otherwise it returns the scalar
    // `coefficient`.  Backward-compatible — scalar terms are unchanged.
    // A `duration_weighted` term (`... * block.duration`) is additionally
    // scaled by the ambient block's Δt (hours), converting a per-block rate
    // into the energy/volume it contributes — matching the native StorageLP
    // energy balance.  Applies uniformly to the element and the param-shift
    // (RHS) branches below.
    // Named-param coefficient factors (`a * b * x`, `a * b`) multiply the
    // coefficient with their per-stage values (monthly / stage-indexed
    // params resolve to this stage's entry).
    // Element-reference factors (`ratio * capainst`): the variable among
    // them is the column, the element parameters multiply the coefficient.
    const auto factors = resolve_element_factors(ctx, term);
    const double coef = outer_coef * term.coeff_at(ctx.block_ordinal)
        * (term.duration_weighted ? ctx.block.duration() : 1.0)
        * param_factor_product(ctx, term) * interp_factor_product(ctx, term)
        * factors.multiplier;

    if (factors.element != nullptr) {
      const ElementRef& elem = *factors.element;
      const std::size_t before_col = row.size();
      const auto res = resolve_col_to_row(ctx.sc,
                                          ctx.scenario,
                                          ctx.stage,
                                          ctx.block,
                                          elem,
                                          coef,
                                          row,
                                          ctx.lp,
                                          ctx.resolve_cache);
      if (res.emitted) {
        out.has_vars = true;
        // Fold any AMPL offset (Option C demand: load = col + lmax)
        // onto the RHS via the existing `param_shift` accumulator —
        // `apply_constraint_bounds` later subtracts param_shift from
        // the RHS, which is exactly what offset_shift needs too.
        out.param_shift += res.offset_shift;
        if (ctx.is_debug) {
          SPDLOG_INFO(
              "  user_constraint '{}' block {}: "
              "element '{}.{}' added {} col(s), coeff={}, offset_shift={}",
              ctx.uc.name,
              ctx.block.uid(),
              elem.element_type,
              elem.attribute,
              row.size() - before_col,
              coef,
              res.offset_shift);
        }
      } else if (auto sf_err = single_flow_battery_ref_error(
                     ctx, elem.element_type, elem.element_id, elem.attribute))
      {
        throw std::runtime_error(*sf_err);
      } else if (auto uc_err = uncommitted_battery_ref_error(
                     ctx, elem.element_type, elem.element_id))
      {
        throw std::runtime_error(*uc_err);
      } else if (auto rz_err = hard_reserve_zone_ref_error(ctx, elem)) {
        throw std::runtime_error(*rz_err);
      } else if (auto pval = ctx.sc.simulation().is_ampl_variable_attribute(
                                 elem.element_type, elem.attribute)
                     // An LP-variable attribute without a cell here
                     // (inactive, dropped) is an implicit 0, never the
                     // same-named input parameter: `lng_terminal.delivery`
                     // is a rate [m³/h] as a variable but a volume per
                     // stage [m³] as a parameter.
                     ? std::optional<double> {}
                     : resolve_single_param(
                           ctx.sc, ctx.scenario, ctx.stage, ctx.block, elem))
      {
        out.param_shift += coef * *pval;
        if (is_later_phase_start_prev(ctx, elem)) {
          out.missing_prev = true;
          if (!ctx.sc.silent_flatten_pass()) {
            ctx.sc.simulation().record_prev_at_phase_start(
                ctx.uc.name,
                std::format("{}({}).{}",
                            elem.element_type,
                            elem.element_id,
                            elem.attribute));
          }
        }
        if (ctx.is_debug) {
          SPDLOG_INFO(
              "  user_constraint '{}' block {}: "
              "data param value={} coeff={}",
              ctx.uc.name,
              ctx.block.uid(),
              *pval,
              coef);
        }
      } else if (res.unreachable_scope != nullptr) {
        // Scope mismatch — NOT the implicit-zero leniency below.
        report_unreachable_column(ctx,
                                  elem.element_type,
                                  elem.element_id,
                                  elem.attribute,
                                  *res.unreachable_scope);
      } else if (const auto suppression = ctx.sc.find_ampl_suppression(
                     elem.element_type, elem.attribute);
                 suppression.has_value() || res.element_known)
      {
        // ── The DEFINED silent-zero cases ──────────────────────────────
        // The element is known (or the class/attribute is suppressed by
        // the planning mode) but has no LP column at this block.  Typical
        // intentional absences — all an implicit 0, never an error:
        //
        //  (a) suppressed-by-mode: `line` under `use_single_bus`,
        //      `bus.theta` without Kirchhoff, …;
        //  (b) element-known-but-offline: a generator with `pmax = 0` on
        //      this block (GeneratorLP omits the column) or on EVERY block
        //      (LP-attr-dormant), an inactive element, `_prev` at the first
        //      block.  This was the root cause of the CEN PCP weekly LNG
        //      over-dispatch fix and of the strict-resolver throw on
        //      PANGUE_U1 reservoir constraints.
        //
        // These are counted per constraint and reported once at INFO
        // (`SimulationLP::log_dropped_term_summary`).  The one exception
        // is a registration / scope mismatch — the element is active here
        // and its column was registered at an earlier stage of this LP but
        // not here — which `handle_dropped_term` reports as an error
        // (strict) or a warning (normal).  An UNKNOWN / UNDEFINED reference
        // (res.element_known == false AND not suppressed) still falls
        // through to the unconditional throw below.
        handle_dropped_term(ctx, elem, suppression.has_value());
      } else {
        // The element ref resolved neither as an LP column (no matching
        // variable in the AMPL registry) nor as a data parameter — a
        // genuine *undefined* reference: a typo, a deleted element, or
        // an attribute that is not a registered LP variable / parameter
        // on this element.  This is the most insidious failure mode:
        // silently skipping the term makes the constraint vacuously
        // satisfied while the LP still solves.  It is therefore a hard
        // error UNCONDITIONALLY — `constraint_mode` (normal/strict/debug)
        // only governs verbosity for *defined* situations, never whether
        // a genuinely-undefined reference is tolerated.  Note this branch
        // is reached only when `res.element_known == false`; the
        // element-registered-but-offline (pmax==0) case is the
        // `res.element_known` branch above and stays a silent 0.
        throw std::runtime_error(
            make_unresolved_element_error(ctx, elem, term.column));
      }
      continue;
    }

    if (term.sum_ref) {
      const auto& sum_ref = *term.sum_ref;
      if (auto sf_err = single_flow_battery_sum_error(ctx, sum_ref)) {
        throw std::runtime_error(*sf_err);
      }
      if (auto rz_err = hard_reserve_zone_sum_error(ctx, sum_ref)) {
        throw std::runtime_error(*rz_err);
      }
      for (const auto& id : sum_ref.element_ids) {
        if (auto uc_err =
                uncommitted_battery_ref_error(ctx, sum_ref.element_type, id))
        {
          throw std::runtime_error(*uc_err);
        }
      }
      const std::size_t before = row.size();
      std::vector<UnreachableSumElement> unreachable;
      const double sum_offset_shift = collect_sum_cols(ctx.sc,
                                                       ctx.scenario,
                                                       ctx.stage,
                                                       ctx.block,
                                                       sum_ref,
                                                       coef,
                                                       row,
                                                       ctx.lp,
                                                       &unreachable,
                                                       ctx.resolve_cache);
      for (const auto& miss : unreachable) {
        if (miss.scope != nullptr && sum_ref.all_elements) {
          // `sum(class(all).attr)` over a mix of scopes (e.g. block-scoped
          // and single-block DecisionVariables): members with no column at
          // this block are skipped and counted, never an error.
          if (!ctx.sc.silent_flatten_pass()) {
            ctx.sc.simulation().record_dropped_term(
                ctx.uc.name, "scope-restricted member of sum(all)");
          }
          continue;
        }
        if (miss.scope != nullptr) {
          report_unreachable_column(ctx,
                                    sum_ref.element_type,
                                    miss.element_id,
                                    sum_ref.attribute,
                                    *miss.scope);
          continue;
        }
        const bool suppressed =
            ctx.sc
                .find_ampl_suppression(sum_ref.element_type, sum_ref.attribute)
                .has_value();
        if (!miss.element_known && !suppressed && !sum_ref.all_elements) {
          warn_unknown_sum_id(
              ctx, sum_ref.element_type, miss.element_id, sum_ref.attribute);
          continue;
        }
        ElementRef ref;
        ref.element_type = sum_ref.element_type;
        ref.element_id = miss.element_id;
        ref.attribute = sum_ref.attribute;
        handle_dropped_term(ctx, ref, suppressed);
      }
      // Fold the per-element offset sum (Option C demand, values that
      // `lp_reduction` made constant) onto the RHS via the existing
      // param_shift mechanism.  A member can have only a constant, and a
      // column can be in the row already: neither adds an entry to it.
      out.param_shift += sum_offset_shift;
      if (row.size() > before || sum_offset_shift != 0.0) {
        out.has_vars = true;
        if (ctx.is_debug) {
          SPDLOG_INFO(
              "  user_constraint '{}' block {}: "
              "sum resolved {} columns (offset_shift={})",
              ctx.uc.name,
              ctx.block.uid(),
              row.size() - before,
              sum_offset_shift);
        }
      }
      continue;
    }

    if (term.time_agg) {
      // ── `sum{idx in window} [dur[idx]*] inner` — TIME aggregation ─────────
      // Iterate the window's blocks and re-resolve the inner expression at
      // each block, accumulating `coef · weight_b · inner_b` into the row.
      // DISTINCT from element `sum(...)` (handled above): that sums elements
      // at ONE block; this sums over TIME.  Over RATE vars the `Duration`
      // weight applies Δt_b so the time-sum is energy (feedback_stage_avg).
      const auto& agg = *term.time_agg;
      if (is_multi_stage_window(agg.window)) {
        lower_time_window(ctx, agg, coef, row, out);
        continue;
      }
      const std::size_t before = row.size();

      // Collect the window's blocks (chronological), each paired with its
      // 0-based ordinal within the stage so the inner expression's per-block
      // `coeff_profile` (F9) still indexes consistently.
      std::vector<std::pair<const BlockLP*, std::size_t>> window_blocks;
      {
        const auto& blocks = ctx.stage.blocks();
        if (agg.window == TimeWindow::Stage) {
          for (const auto& [ord, blk] : enumerate(blocks)) {
            window_blocks.emplace_back(&blk, ord);
          }
        } else {
          // Day: the 24 h day (cumulative-duration window) that CONTAINS the
          // ambient block `ctx.block` — mirrors `daily_sum`'s boundary logic
          // so `sum{b in day}` subsumes it.  Walk the stage accumulating
          // hours; a day ends when cumulative duration crosses 24 h (or at
          // the last block).  Emit the day that holds `ctx.block`.
          constexpr double kDayHours = 24.0;
          double day_hours = 0.0;
          std::vector<std::pair<const BlockLP*, std::size_t>> cur_day;
          bool found = false;
          for (const auto& [ord, blk] : enumerate(blocks)) {
            cur_day.emplace_back(&blk, ord);
            if (blk.uid() == ctx.block.uid()) {
              found = true;
            }
            day_hours += blk.duration();
            const bool boundary = day_hours >= kDayHours - 1e-9;
            const bool is_last = (ord + 1 == blocks.size());
            if (boundary || is_last) {
              if (found) {
                window_blocks = std::move(cur_day);
                break;
              }
              cur_day.clear();
              day_hours = 0.0;
            }
          }
        }
      }

      // `mean{...}`: hours of the window (not read by the sums).
      const double window_hours =
          std::ranges::fold_left(window_blocks,
                                 0.0,
                                 [](double hours, const auto& b)
                                 { return hours + b.first->duration(); });
      for (const auto& [blk_ptr, ord] : window_blocks) {
        double weight = 1.0;
        if (agg.weight == TimeAggWeight::Duration) {
          weight = blk_ptr->duration();
        } else if (agg.weight == TimeAggWeight::Mean && window_hours > 0.0) {
          weight = blk_ptr->duration() / window_hours;
        }
        LowerCtx inner_ctx {
            .sc = ctx.sc,
            .scenario = ctx.scenario,
            .stage = ctx.stage,
            .block = *blk_ptr,
            .param_map = ctx.param_map,
            .uc = ctx.uc,
            .ctype = ctx.ctype,
            .is_debug = ctx.is_debug,
            .is_strict = ctx.is_strict,
            .lp = ctx.lp,
            .block_ordinal = ord,
            .aux_counter = ctx.aux_counter,
            .resolve_cache = ctx.resolve_cache,
            .warned_unreachable = ctx.warned_unreachable,
            .interp_cache = ctx.interp_cache,
        };
        const auto inner_res =
            build_row_from_terms(inner_ctx, agg.inner, coef * weight, row);
        ctx.aux_counter = inner_ctx.aux_counter;
        if (inner_res.has_vars) {
          out.has_vars = true;
        }
        out.missing_prev = out.missing_prev || inner_res.missing_prev;
        // The inner build already applied `coef * weight` to its param /
        // offset shifts, as it did to the columns.
        out.param_shift += inner_res.param_shift;
        out.add_operation_terms(inner_res);
      }
      if (ctx.is_debug) {
        SPDLOG_INFO(
            "  user_constraint '{}': time-agg sum{{{} in {}}} resolved {} "
            "columns over {} block(s) (weight={})",
            ctx.uc.name,
            agg.index_name,
            agg.window == TimeWindow::Stage ? "stage" : "day",
            row.size() - before,
            window_blocks.size(),
            agg.weight == TimeAggWeight::Duration   ? "duration"
                : agg.weight == TimeAggWeight::Mean ? "mean"
                                                    : "count");
      }
      continue;
    }

    if (term.param_name) {
      // Bind the parameter name to a local up front so subsequent uses
      // never re-dereference the optional (keeps the optional-access
      // checker happy without a NOLINT, which is forbidden for this
      // diagnostic).
      const std::string& param_name = *term.param_name;
      const double pval = resolve_param_or_throw(ctx, param_name);
      out.param_shift += coef * pval;
      if (ctx.is_debug) {
        SPDLOG_INFO(
            "  user_constraint '{}' block {}: "
            "param '{}' = {} coeff={}",
            ctx.uc.name,
            ctx.block.uid(),
            param_name,
            pval,
            coef);
      }
      continue;
    }

    if (term.abs_expr) {
      // abs(x) is a convex upper envelope — same convexity rules as max.
      if (!detail::check_convexity(ConvexKind::UpperEnvelope, ctx.ctype, coef))
      {
        throw std::runtime_error(
            std::format("user_constraint '{}': non-convex use of abs(...) — "
                        "'c*abs(x)' requires c>0 with '<=' or c<0 with '>=' "
                        "(got c={}, constraint='{}')",
                        ctx.uc.name,
                        coef,
                        ctype_to_symbol(ctx.ctype)));
      }
      reject_nested_wrappers(ctx, term.abs_expr->inner, "abs");

      // Resolve inner linear expression into a local row.  This
      // local row is never added to the LP, so it does not need a
      // unique aux context — copy without bumping the counter to
      // avoid wasting indices.
      SparseRow inner_row;
      inner_row.class_name = row.class_name;
      inner_row.constraint_name = row.constraint_name;
      inner_row.variable_uid = row.variable_uid;
      inner_row.context = row.context;
      auto inner_res =
          build_row_from_terms(ctx, term.abs_expr->inner, 1.0, inner_row);
      out.missing_prev = out.missing_prev || inner_res.missing_prev;
      reject_operation_terms(ctx, inner_res, "abs");

      if (inner_row.cmap.empty()) {
        // Inner reduced to a pure constant — contribute |c| directly.
        out.param_shift += coef * std::abs(inner_res.param_shift);
        continue;
      }

      const auto t_idx = add_aux_col(ctx, row, "abs_aux", AuxSign::NonNegative);

      // Row 1: inner_vars − t ≤ −inner_shift
      SparseRow r1 = make_aux_row(ctx, row);
      r1.cmap = inner_row.cmap;
      r1.cmap[t_idx] = -1.0;
      r1.less_equal(-inner_res.param_shift);
      (void)ctx.lp.add_row(std::move(r1));

      // Row 2: −inner_vars − t ≤ inner_shift
      SparseRow r2 = make_aux_row(ctx, row);
      r2.cmap = inner_row.cmap;
      negate_cmap(r2.cmap);
      r2.cmap[t_idx] = -1.0;
      r2.less_equal(inner_res.param_shift);
      (void)ctx.lp.add_row(std::move(r2));

      row.cmap[t_idx] += coef;
      out.has_vars = true;
      if (ctx.is_debug) {
        SPDLOG_INFO(
            "  user_constraint '{}' block {}: abs(...) lowered "
            "(aux col={}, inner_shift={}, coef={})",
            ctx.uc.name,
            ctx.block.uid(),
            value_of(t_idx),
            inner_res.param_shift,
            coef);
      }
      continue;
    }

    if (term.minmax_expr) {
      const bool is_max = term.minmax_expr->kind == MinMaxKind::Max;
      const auto kind =
          is_max ? ConvexKind::UpperEnvelope : ConvexKind::LowerEnvelope;
      if (!detail::check_convexity(kind, ctx.ctype, coef)) {
        const std::string_view op_name = is_max ? "max" : "min";
        const std::string_view ok_op = is_max ? "<=" : ">=";
        const std::string_view bad_op = is_max ? ">=" : "<=";
        throw std::runtime_error(
            std::format("user_constraint '{}': non-convex use of {}(...) — "
                        "'c*{}(...)' requires c>0 with '{}' or c<0 with '{}' "
                        "(got c={}, constraint='{}')",
                        ctx.uc.name,
                        op_name,
                        op_name,
                        ok_op,
                        bad_op,
                        coef,
                        ctype_to_symbol(ctx.ctype)));
      }

      const auto t_idx =
          add_aux_col(ctx, row, is_max ? "max_aux" : "min_aux", AuxSign::Free);

      for (const auto& arg : term.minmax_expr->args) {
        reject_nested_wrappers(ctx, arg, is_max ? "max" : "min");

        SparseRow ar = make_aux_row(ctx, row);
        const auto arg_res = build_row_from_terms(ctx, arg, 1.0, ar);
        out.missing_prev = out.missing_prev || arg_res.missing_prev;
        reject_operation_terms(ctx, arg_res, is_max ? "max" : "min");

        if (is_max) {
          // arg_vars + arg_shift ≤ t  ⟹  arg_vars − t ≤ −arg_shift
          ar.cmap[t_idx] = -1.0;
          ar.less_equal(-arg_res.param_shift);
        } else {
          // t ≤ arg_vars + arg_shift  ⟹  −arg_vars + t ≤ arg_shift
          negate_cmap(ar.cmap);
          ar.cmap[t_idx] = 1.0;
          ar.less_equal(arg_res.param_shift);
        }
        (void)ctx.lp.add_row(std::move(ar));
      }

      row.cmap[t_idx] += coef;
      out.has_vars = true;
      if (ctx.is_debug) {
        SPDLOG_INFO(
            "  user_constraint '{}' block {}: {}(...) lowered "
            "(aux col={}, {} arg(s), coef={})",
            ctx.uc.name,
            ctx.block.uid(),
            is_max ? "max" : "min",
            value_of(t_idx),
            term.minmax_expr->args.size(),
            coef);
      }
      continue;
    }

    if (term.if_expr) {
      const bool cond = std::ranges::all_of(
          term.if_expr->cond,
          [&](const IfCondAtom& atom) { return eval_if_atom(ctx, atom); });
      const auto& branch =
          cond ? term.if_expr->then_branch : term.if_expr->else_branch;
      const auto sub = build_row_from_terms(ctx, branch, coef, row);
      if (sub.has_vars) {
        out.has_vars = true;
      }
      out.missing_prev = out.missing_prev || sub.missing_prev;
      out.param_shift += sub.param_shift;
      out.add_operation_terms(sub);
      if (ctx.is_debug) {
        std::string_view branch_label = "then";
        if (!cond) {
          branch_label = term.if_expr->else_branch.empty() ? "empty" : "else";
        }
        SPDLOG_INFO("  user_constraint '{}' block {}: if-cond {} → {} branch",
                    ctx.uc.name,
                    ctx.block.uid(),
                    cond ? "true" : "false",
                    branch_label);
      }
      continue;
    }

    // Pure constant term (no element/sum/param/wrapper).  Normally
    // folded into RHS at parse time, but may survive inside an if-branch
    // that still resolves to pure constants.
    out.param_shift += coef;
  }

  return out;
}

}  // anonymous namespace

// ── UserConstraintLP implementation ─────────────────────────────────────────

namespace
{

/// Resolve a soft constraint's slack cost for one block.
///
/// The caller supplies the base `penalty` scalar stored on the
/// `UserConstraint` and the `PenaltyClass` parsed at construction; this
/// helper folds in any per-block unit conversion so that the returned
/// value can be plugged directly into the slack column's LP objective
/// coefficient.
///
/// - `PenaltyClass::Raw` — identity (backwards-compatible).
/// - `PenaltyClass::HydroFlow` — `penalty` is $/m³; multiply by
///   `block_duration_hours × 3600` to obtain $/(m³/s), mirroring
///   `source/flow_right_lp.cpp:74` so soft-flow `UserConstraint` rows
///   compose uniformly with element-level `hydro_fail_cost` pricing.
[[nodiscard]] constexpr Real resolve_block_soft_penalty(
    Real base_penalty,
    PenaltyClass penalty_class,
    Real block_duration_hours) noexcept
{
  switch (penalty_class) {
    case PenaltyClass::Raw:
      return base_penalty;
    case PenaltyClass::HydroFlow:
      return base_penalty * block_duration_hours * 3600.0;
  }
  return base_penalty;  // unreachable (switch is exhaustive)
}

/// Objective coefficient of a soft slack on a PER-BLOCK row (P0-16).
///
/// The slack is in row units (a rate, like a generator's MW) and the
/// penalty is $/unit per hour of violation, so it is weighted exactly
/// like every other per-block cost: `rate · prob · discount · Δt_b`
/// (`CostHelper::block_ecost`).  `hydro_flow` converts $/m³ to $/(m³/s)·h
/// first (`× 3600`); the block duration then comes from `block_ecost`, so
/// the coefficient is the historical `penalty · Δt · 3600` times
/// `prob · discount`.
[[nodiscard]] double block_soft_slack_cost(Real penalty,
                                           PenaltyClass penalty_class,
                                           const ScenarioLP& scenario,
                                           const StageLP& stage,
                                           const BlockLP& block)
{
  const Real rate = resolve_block_soft_penalty(
      penalty, penalty_class, /*block_duration_hours=*/1.0);
  return CostHelper::block_ecost(scenario, stage, block, rate);
}

/// Objective coefficient of a soft slack on a row that spans more than one
/// block (a `daily_sum` day row, or a `stage` / `phase` / `global` scope
/// row).  The row is built over the whole span (Δt-weighted energy, or an
/// explicit `sum{...}` aggregate), so its slack is already a span total:
/// it is weighted by `prob · discount` (`CostHelper::cost_factor`, the
/// stage-stock helper), with the `penalty_class` conversion over the span
/// (@p span_hours) as before.  Read back with the Energy basis.
[[nodiscard]] double span_soft_slack_cost(Real penalty,
                                          PenaltyClass penalty_class,
                                          Real span_hours,
                                          const ScenarioLP& scenario,
                                          const StageLP& stage)
{
  return resolve_block_soft_penalty(penalty, penalty_class, span_hours)
      * CostHelper::cost_factor(scenario.probability_factor(),
                                stage.discount_factor());
}

/// Objective coefficient of the slack of a `week` / `month` row.
[[nodiscard]] double calendar_slack_cost(const ConstraintExpr& expr,
                                         const BlockWindow& window,
                                         Real penalty,
                                         PenaltyClass penalty_class,
                                         const ScenarioLP& scenario,
                                         const StageLP& stage)
{
  const bool rate =
      penalty_class == PenaltyClass::Raw
      && std::ranges::all_of(
          expr.terms,
          [](const ConstraintTerm& t)
          { return !t.time_agg || t.time_agg->weight == TimeAggWeight::Mean; });
  return span_soft_slack_cost(
             penalty, penalty_class, window.hours, scenario, stage)
      * (rate ? window.hours : 1.0) * window.occurrences;
}

}  // namespace

namespace
{

/// `UserConstraint.rhs` at (stage, block), or nullopt when unset.  A
/// schedule whose inline matrix lacks the (stage, block) entry used to
/// escape as a bare `vector::_M_range_check`; name the constraint, the
/// key and the expected shape instead (a multi-value PAMPL
/// `rhs [v0, ...]` header gives ONE row: it fits a single-stage case
/// only; a single value is a scalar broadcast).
[[nodiscard]] std::optional<Real> uc_checked_rhs(const OptTBRealSched& rhs,
                                                 const UserConstraint& uc,
                                                 StageUid stage,
                                                 BlockUid block)
{
  if (!rhs.has_value()) {
    return std::nullopt;
  }
  try {
    return rhs.optval(stage, block);
  } catch (const std::out_of_range&) {
    throw std::runtime_error(std::format(
        "user_constraint '{}': the rhs schedule has no value for stage "
        "uid={} block uid={}. An inline rhs matrix needs one row per stage "
        "and one value per block of that stage; a PAMPL `rhs [v0, ...]` "
        "header with several values gives a single row, valid for a "
        "single-stage case only (a single value `rhs [v]` applies to every "
        "stage; otherwise write one row per stage: PAMPL `rhs [[stage 1 "
        "blocks], [stage 2 blocks], ...]` or the same matrix in JSON, or "
        "use a param in the expression).",
        uc.name,
        stage,
        block));
  }
}

}  // namespace
std::shared_ptr<const ConstraintExpr> UcExpressionCache::get_or_parse(
    std::string_view name,
    std::string_view expression,
    const PamplLimits& limits)
{
  std::string key;
  key.reserve(name.size() + 1 + expression.size());
  key.append(name);
  key.push_back('\0');
  key.append(expression);
  {
    const std::scoped_lock lock(m_mutex_);
    if (const auto it = m_map_.find(key); it != m_map_.end()) {
      return it->second;
    }
  }
  // Parse outside the lock: a slow parse must not stall the other cells.
  const auto parsed = std::make_shared<const ConstraintExpr>(
      ConstraintParser::parse(name, expression, limits));
  m_parses_.fetch_add(1, std::memory_order_relaxed);
  const std::scoped_lock lock(m_mutex_);
  return m_map_.try_emplace(std::move(key), parsed).first->second;
}

std::size_t UcExpressionCache::size() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_map_.size();
}

std::shared_ptr<const ConstraintExpr> parse_shared_uc_expression(
    UcExpressionCache* cache,
    std::string_view name,
    std::string_view expression,
    const PamplLimits& limits)
{
  if (cache == nullptr) {
    return std::make_shared<const ConstraintExpr>(
        ConstraintParser::parse(name, expression, limits));
  }
  return cache->get_or_parse(name, expression, limits);
}

UcExpressionCache& SimulationLP::uc_expression_cache() const
{
  std::call_once(m_uc_expr_cache_flag_,
                 [this]
                 { m_uc_expr_cache_ = std::make_shared<UcExpressionCache>(); });
  return *m_uc_expr_cache_;
}

UserConstraintLP::UserConstraintLP(const UserConstraint& uc, InputContext& ic)
    : ObjectLP<UserConstraint>(uc, ic, Element::class_name)
    , m_scale_type_(enum_from_name<ConstraintScaleType>(
                        uc.constraint_type.value_or("power"))
                        .value_or(ConstraintScaleType::Power))
    , m_interp_cache_(std::make_shared<UcInterpCache>())
    , m_rhs_(ic, Element::class_name, id(), std::move(object().rhs))
    , m_active_stages_(
          ic, Element::class_name, id(), std::move(object().active_stages))
{
  // Parse `penalty_class` at construction so the hot per-block loop can
  // dispatch on a plain enum.  An unrecognised value is a hard error —
  // silently falling back to `raw` was the exact class of bug that the
  // 2026-04 fail-fast audit was meant to eliminate.
  if (uc.penalty_class.has_value() && !uc.penalty_class->empty()) {
    const auto parsed = enum_from_name<PenaltyClass>(*uc.penalty_class);
    if (!parsed.has_value()) {
      throw std::runtime_error(
          std::format("user_constraint '{}': unknown penalty_class '{}' — "
                      "valid values are: raw, hydro_flow",
                      uc.name,
                      *uc.penalty_class));
    }
    m_penalty_class_ = *parsed;
  }

  // Hard / soft (#1104): the directive's penalty overrides the scalar;
  // the mode word decides, never a 0 cost.  Invalid combinations (a bare
  // `penalty: 0`, a cost under "hard", "soft" without a cost, a negative
  // or non-finite cost) are input errors.
  {
    const OptReal cost = uc.directive.has_value()
        ? uc.directive->effective_penalty(uc.penalty)
        : uc.penalty;
    auto resolved = resolve_slack(std::format("user_constraint '{}'", uc.name),
                                  {.mode = "penalty_mode", .cost = "penalty"},
                                  uc.penalty_mode,
                                  cost);
    if (!resolved.has_value()) {
      throw std::runtime_error(resolved.error());
    }
    m_penalty_slack_ = *resolved;
  }

  // Parse the time-granularity `scope` at construction so the build path can
  // dispatch on a plain enum.  Unset ⇒ Block (legacy behaviour).  An
  // unrecognised value is a hard error (same fail-fast policy as
  // `penalty_class`) — a silent fallback to Block would quietly turn a
  // coarse-scope constraint into a per-block one.
  if (uc.scope.has_value() && !uc.scope->empty()) {
    const auto parsed = enum_from_name<ConstraintScope>(*uc.scope);
    if (!parsed.has_value()) {
      throw std::runtime_error(
          std::format("user_constraint '{}': unknown scope '{}' — "
                      "valid values are: block, stage, phase, global",
                      uc.name,
                      *uc.scope));
    }
    m_scope_ = *parsed;
  }

  // A statically inactive constraint (`active: false`, PAMPL `inactive
  // constraint ...`) is never built: `add_to_lp` and the planning passes
  // skip it in every stage (`is_stage_active`), `add_to_output` sees no
  // rows, and the AMPL `rhs` param reads `m_rhs_`, not the expression.  So
  // its expression is neither parsed nor validated, matching the PAMPL
  // loader (which skips the validation of inactive constraints).  Parsing
  // it here applied `pampl_limits` (`reject_trivial_constraints`) to a
  // constraint that is never built and failed inactive stubs such as
  // `inactive constraint s: 0 <= 0;`.
  const bool statically_inactive = !uc.active.value_or(true);
  if (!uc.expression.empty() && !statically_inactive) {
    try {
      const auto& sc = ic.system_context();
      m_expr_ = parse_shared_uc_expression(
          sc.options().input_options().effective_uc_expression_cache()
              ? &sc.simulation().uc_expression_cache()
              : nullptr,
          uc.name,
          uc.expression,
          sc.options().pampl_limits());
    } catch (const std::exception& ex) {
      // A malformed expression is a genuine *undefined* situation: the
      // constraint the user wrote cannot be turned into LP rows.  Silently
      // skipping it (the historical behaviour) made the LP vacuously omit a
      // constraint the user demanded — the most insidious failure mode.
      // Re-throw with the UC name + the parser's caret/hint diagnostic so
      // gtopt exits non-zero with a fully informative message.  This is
      // unconditional: `constraint_mode` only governs verbosity for genuine
      // *unresolved-reference* situations at row-assembly time, never whether
      // a parse error is tolerated.
      throw std::runtime_error(
          std::format("user_constraint '{}': expression parse error: {}\n"
                      "  expression: {}\n"
                      "  fix the expression syntax (see the user-constraint "
                      "documentation)",
                      uc.name,
                      ex.what(),
                      uc.expression));
    }
  }

  m_references_commitment_ =
      m_expr_ != nullptr && expr_references_class(*m_expr_, "commitment");

  // `rolling`, `week` and `month` choose their own rows: one per block, or
  // one per window.  A coarse scope or `daily_sum` would add a second rule.
  if (m_expr_ != nullptr && expr_has_multi_stage_window(*m_expr_)) {
    const bool daily = uc.daily_sum.value_or(false)
        || (uc.directive.has_value() && uc.directive->implies_daily_sum());
    if (m_scope_ != ConstraintScope::Block || daily) {
      throw std::runtime_error(std::format(
          "user_constraint '{}': a rolling / week / month window cannot be "
          "combined with {}; remove it (`week` and `month` already write one "
          "row per window)",
          uc.name,
          daily ? std::string {"daily_sum"}
                : std::format("scope {}", scope_name(m_scope_))));
    }
  }

  // ── G11 no-silent-collapse guard ──────────────────────────────────────────
  // A coarse scope (`stage`/`phase`/`global`) builds ONE representative LP row
  // (see `build_coarse_row`), so a `sum{...}` time-aggregation window FINER
  // than the scope only ever aggregates the representative sub-unit and
  // SILENTLY drops the rest (e.g. `stage` scope + `sum{b in day}` keeps just
  // the rep block's day, dropping every other day in the stage).  Reject the
  // lossy combination outright rather than emit a quietly-wrong LP.  Scanned
  // here at construction (after both `m_scope_` and `m_expr_` are parsed)
  // because the parsed AST is available and the throw surfaces before any LP
  // row is built.  `block`-scope never triggers this — it builds one row per
  // block, so no window is finer (see `scope_granularity`).
  if (m_expr_ != nullptr && m_scope_ != ConstraintScope::Block) {
    if (const auto finest = expr_finest_time_window(*m_expr_);
        finest.has_value() && time_window_finer_than_scope(*finest, m_scope_))
    {
      throw std::runtime_error(std::format(
          "user_constraint '{}': time-aggregation window '{}' is FINER than "
          "the '{}' scope, which builds a single representative row — the "
          "window would aggregate only the representative {} and SILENTLY "
          "drop the rest (no-silent-collapse). "
          "Fix: for a per-{} budget use block scope with `daily_sum` "
          "(or `sum{{b in day}}`); to aggregate the whole scope use a "
          "window that matches it (e.g. `scope=\"stage\"` with "
          "`sum{{b in stage}}`).",
          uc.name,
          time_window_name(*finest),
          scope_name(m_scope_),
          time_window_name(*finest),
          time_window_name(*finest)));
    }
  }

  // Resolve the user-supplied slack column label (the AMPL-style
  // ``var slack_<NAME>;`` declaration in PAMPL, or an explicit JSON
  // ``slack_name`` field).  Stable storage on the LP instance lets us
  // hand a ``string_view`` to ``SparseCol::variable_name`` without
  // worrying about lifetime — the strings live as long as this LP.
  //
  // For EQUALITY constraints the LP creates a pair of slack columns
  // (``_pos`` / ``_neg``); we synthesise the matching suffixed labels
  // here once so the hot per-block loop in ``add_to_lp`` just reaches
  // into the member without any allocation.  One-sided constraints
  // (LE / GE) use ``m_slack_label_`` directly.
  if (uc.slack_name.has_value() && !uc.slack_name->empty()) {
    m_slack_label_ = *uc.slack_name;
    m_slack_pos_label_ = m_slack_label_ + "_pos";
    m_slack_neg_label_ = m_slack_label_ + "_neg";
  }
}

bool UserConstraintLP::skipped_by_level(const SystemContext& sc) const
{
  if (!m_references_commitment_
      || !sc.options().model_options().skip_commitment.value_or(
          DefaultRef<Bool> {"model", "skip-commitment"}))
  {
    return false;
  }
  if (!sc.silent_flatten_pass()) {
    sc.simulation().record_skipped_constraint(user_constraint().name,
                                              "skip_commitment");
  }
  return true;
}

bool UserConstraintLP::add_to_lp(const SystemContext& sc,
                                 const ScenarioLP& scenario,
                                 const StageLP& stage,
                                 LinearProblem& lp)
{
  if (m_expr_ == nullptr) {
    return true;
  }

  // Phase/global-scoped constraints are built ONCE per (scene, phase) cell by
  // the planning passes (`add_to_phase_lp` / `add_to_global_lp`), NOT in this
  // per-(scenario, stage) operational sweep.  Skip them here so they are not
  // double-emitted.
  if (scope_is_planning(m_scope_)) {
    return true;
  }

  if (!is_stage_active(stage)) {
    return true;
  }

  const auto& expr = *m_expr_;
  const auto& domain = expr.domain;

  // Check domain filters for this (scenario, stage)
  if (!in_range(domain.scenarios, scenario.uid())) {
    return true;
  }
  if (!in_range(domain.stages, stage.uid())
      || !is_stage_kind(domain.stage_kind, stage))
  {
    return true;
  }

  if (skipped_by_level(sc)) {
    return true;
  }

  const auto& uc = user_constraint();

  // Per-constraint resolve cache: resolve each term's constant parts (id
  // parse, name→uid lookup, AMPL-variable find) ONCE and reuse them across
  // the per-block builds below — all constant per (class, id, attribute)
  // for this fixed (scenario, stage).  Threaded into every LowerCtx so the
  // resolver memoises by ElementRef address (see element_column_resolver).
  AmplResolveCache resolve_cache;

  // Stage-scope: emit ONE LP row per (scenario, stage), keyed at the
  // stage's first in-domain block, instead of one row per block.  Per-block
  // references inside the expression resolve at that representative block;
  // a stage-level constraint typically references stage-level attributes
  // (eini/efin/capainst) — which share the same LP column across all
  // blocks — or wraps per-block variables in a `sum{b in stage}`
  // time-aggregator (piece-4 step 2).  Built here in the operational sweep
  // (not the planning pass) because it is still per-(scenario, stage).
  if (m_scope_ == ConstraintScope::Stage) {
    for (const auto& block : stage.blocks()) {
      if (!in_range(domain.blocks, block.uid())) {
        continue;
      }
      const auto row_ctx = make_stage_context(scenario.uid(), stage.uid());
      return build_coarse_row(sc, scenario, stage, block, row_ctx, lp);
    }
    return true;  // no in-domain block in this stage
  }

  // Build param map for named parameter resolution
  const LazyParamIndex param_map {sc.system().system()};
  const auto mode = sc.options().constraint_mode();
  const bool is_debug = (mode == ConstraintMode::debug);
  const bool is_strict = (mode == ConstraintMode::strict || is_debug);

  // Soft-constraint sugar: when `penalty` is set on the underlying
  // UserConstraint, the LP row gets one or two auto-created slack
  // columns folded in so the constraint can be relaxed at that
  // per-unit cost.  RANGE form is not yet supported.
  //
  // ``directive`` (when present) wins over the scalar ``penalty``: the
  // typed-schema constraint family decides the soft tier so policy lives
  // in one auditable place instead of regex-detection + hardcoded
  // ladders inside the plexos2gtopt converter.  Falls back to the
  // scalar when the directive omits ``penalty`` (e.g. ``DailyBudget``
  // intentionally leaves the cost choice to the constraint author).
  const bool is_soft = m_penalty_slack_.is_soft();
  const double penalty = m_penalty_slack_.cost;
  if (is_soft && expr.constraint_type == ConstraintType::RANGE) {
    throw std::runtime_error(
        std::format("user_constraint '{}': `penalty` is not supported on RANGE "
                    "(`lower <= expr <= upper`) constraints — split into two "
                    "one-sided constraints instead",
                    uc.name));
  }
  const bool soft_needs_neg =
      is_soft && expr.constraint_type == ConstraintType::EQUAL;

  // Resolved slack column labels.  When the underlying ``UserConstraint``
  // ships a ``slack_name`` (set by JSON or by a PAMPL ``var slack_<NAME>;``
  // declaration) we use the per-UC label so CPLEX logs and LP dumps name
  // the slack column after the constraint instead of the generic
  // ``slack``.  Output stays aggregated at the class level — the AMPL
  // registry and the parquet writer still use the static names, so the
  // ``UserConstraint/slack_sol.parquet`` schema is unchanged.
  const std::string_view slack_col_name =
      m_slack_label_.empty() ? SlackName : std::string_view {m_slack_label_};
  const std::string_view slack_pos_col_name = m_slack_pos_label_.empty()
      ? SlackPosName
      : std::string_view {m_slack_pos_label_};
  const std::string_view slack_neg_col_name = m_slack_neg_label_.empty()
      ? SlackNegName
      : std::string_view {m_slack_neg_label_};

  // Δt-weighting flag for `daily_sum`: an "energy" scale hint makes each
  // block contribute `coeff · Δt_b · col_b` so the daily LHS is energy
  // [MWh]; "power"/"raw" leave the sum unweighted (a per-day count).
  const bool daily_energy = (m_scale_type_ == ConstraintScaleType::Energy);

  BIndexHolder<RowIndex> block_rows;
  BIndexHolder<ColIndex> block_slack_cols;
  BIndexHolder<ColIndex> block_slack_neg_cols;
  map_reserve(block_rows, stage.blocks().size());
  if (is_soft) {
    map_reserve(block_slack_cols, stage.blocks().size());
    if (soft_needs_neg) {
      map_reserve(block_slack_neg_cols, stage.blocks().size());
    }
  }

  // ── daily_sum path ───────────────────────────────────────────────────────
  // Accumulate the (optionally Δt-weighted) per-block terms into a running
  // `day_row` and flush ONE LP row per 24 h day.  A day ends when the
  // cumulative block duration crosses a 24 h boundary, or at the stage's
  // last in-domain block (blocks are chronological and never straddle a
  // day on the real data, so cumulative-duration detection is exact).  A
  // `daily_cycle`-style collapsed stage (stage.duration() > 24 representing
  // a single day) flushes once at its final block; a stage ≤ 24 h is a
  // single window = the whole stage.
  // Directive can promote a non-daily-sum constraint to the daily-sum
  // path (``DailyBudget`` always; ``MaxStartsWindow`` with
  // ``window_hours = 24``).  The underlying ``uc.daily_sum`` field is
  // not mutated — the override is purely a build-time decision.
  const bool daily_sum_effective = uc.daily_sum.value_or(false)
      || (uc.directive.has_value() && uc.directive->implies_daily_sum());

  if (daily_sum_effective) {
    constexpr double kDayHours = 24.0;

    // Index of the last in-domain block, used to force a final flush.
    std::optional<BlockUid> last_in_domain;
    for (const auto& block : stage.blocks()) {
      if (in_range(domain.blocks, block.uid())) {
        last_in_domain = block.uid();
      }
    }
    if (!last_in_domain.has_value()) {
      return true;  // nothing in-domain — no rows
    }

    // A fresh, identity-stamped accumulator row for one day window.  A
    // factory (rather than reusing a single object via reset) keeps the
    // post-flush state obviously moved-from + reassigned, so no
    // use-after-move can arise across loop iterations.
    const auto fresh_day_row = [&] -> SparseRow
    {
      SparseRow r;
      r.class_name = uc.name;
      r.constraint_name = ConstraintName;
      r.variable_uid = uid();
      return r;
    };

    SparseRow day_row = fresh_day_row();
    bool day_has_vars = false;
    double day_param_shift = 0.0;
    BuildResult day_operations;
    bool day_missing_prev = false;
    double day_hours = 0.0;
    BlockUid day_end_block {};  // day-ending block for this window
    bool day_open = false;

    // 0-based block ordinal within the stage (see the per-block path);
    // selects the entry of any per-block `coeff_profile` (F9).
    std::size_t block_ordinal = 0;
    for (const auto& block : stage.blocks()) {
      const std::size_t this_ordinal = block_ordinal++;
      if (!in_range(domain.blocks, block.uid())) {
        continue;
      }

      const double dt = block.duration();
      const double weight = daily_energy ? dt : 1.0;

      // Open the window on the first contributing block — its context
      // carries the day-row's metadata; the day-ending block becomes
      // the storage / dual-output key below.
      if (!day_open) {
        day_row.context =
            make_block_context(scenario.uid(), stage.uid(), block.uid());
        day_open = true;
      }
      day_end_block = block.uid();

      // Build this block's terms into a scratch row, then merge with the
      // per-block weight into the running day_row.
      SparseRow block_row;
      block_row.class_name = uc.name;
      block_row.constraint_name = ConstraintName;
      block_row.variable_uid = uid();
      block_row.context =
          make_block_context(scenario.uid(), stage.uid(), block.uid());

      LowerCtx lctx {
          .sc = sc,
          .scenario = scenario,
          .stage = stage,
          .block = block,
          .param_map = param_map,
          .uc = uc,
          .ctype = expr.constraint_type,
          .is_debug = is_debug,
          .is_strict = is_strict,
          .lp = lp,
          .block_ordinal = this_ordinal,
          .resolve_cache = &resolve_cache,
          .warned_unreachable = &m_warned_unreachable_,
          .interp_cache = m_interp_cache_.get(),
      };
      const auto build_res =
          build_row_from_terms(lctx, expr.terms, 1.0, block_row);
      if (build_res.has_vars) {
        day_has_vars = true;
        for (const auto& [col, coeff] : block_row.cmap) {
          day_row.cmap[col] += weight * coeff;
        }
      }
      // param_shift is folded into the day's RHS accumulation with the
      // same per-block weight as the LHS terms.
      day_param_shift += weight * build_res.param_shift;
      day_operations.add_operation_terms(build_res, weight);
      day_missing_prev = day_missing_prev || build_res.missing_prev;
      day_hours += dt;

      // Day-ending block: cumulative duration reaches a 24 h window, or
      // this is the stage's last in-domain block.
      const bool boundary = day_hours >= kDayHours - 1e-9;
      const bool is_last = block.uid() == *last_in_domain;
      if (!boundary && !is_last) {
        continue;
      }

      if (!day_has_vars || day_missing_prev) {
        SPDLOG_DEBUG(
            "user_constraint '{}': no LP columns resolved (or a _prev term "
            "without a previous-block value) for day ending at block {} — "
            "skipping",
            uc.name,
            day_end_block);
        day_row = fresh_day_row();
        day_has_vars = false;
        day_missing_prev = false;
        day_param_shift = 0.0;
        day_operations = {};
        day_hours = 0.0;
        day_open = false;
        continue;
      }

      // RHS for the day-row: the per-(stage, block) override at the
      // day-ending block when present, else the expression scalar —
      // same precedence as the per-block path.
      const auto adjusted_bounds =
          shifted_bounds(expr,
                         uc_checked_rhs(m_rhs_, uc, stage.uid(), day_end_block),
                         day_param_shift);

      // Soft-slack folding: ONE slack column per day-row (not per block),
      // keyed at the day-ending block.  The conversion mirrors the
      // per-block path but uses the whole day's duration for HydroFlow.
      if (is_soft) {
        const auto day_penalty = span_soft_slack_cost(
            penalty, m_penalty_class_, day_hours, scenario, stage);
        const auto day_ctx =
            make_block_context(scenario.uid(), stage.uid(), day_end_block);
        const auto slack_col = lp.add_col(SparseCol {
            .cost = day_penalty,
            .cost_scale_type = ConstraintScaleType::Energy,
            .class_name = Element::class_name.full_name(),
            .variable_name =
                soft_needs_neg ? slack_pos_col_name : slack_col_name,
            .variable_uid = uid(),
            .context = day_ctx,
        });
        double pos_coeff = 0.0;
        switch (expr.constraint_type) {
          case ConstraintType::LESS_EQUAL:
            pos_coeff = -1.0;
            break;
          case ConstraintType::GREATER_EQUAL:
          case ConstraintType::EQUAL:
            pos_coeff = +1.0;
            break;
          case ConstraintType::RANGE:
            break;  // rejected at the top of add_to_lp
        }
        day_row.cmap[slack_col] = pos_coeff;
        block_slack_cols[day_end_block] = slack_col;

        if (soft_needs_neg) {
          const auto slack_neg_col = lp.add_col(SparseCol {
              .cost = day_penalty,
              .cost_scale_type = ConstraintScaleType::Energy,
              .class_name = Element::class_name.full_name(),
              .variable_name = slack_neg_col_name,
              .variable_uid = uid(),
              .context = day_ctx,
          });
          day_row.cmap[slack_neg_col] = -1.0;
          block_slack_neg_cols[day_end_block] = slack_neg_col;
        }
      }

      apply_constraint_bounds(day_row, adjusted_bounds);
      const auto row_nterms = day_row.size();
      auto debug_row_name = is_debug
          ? LabelMaker {LpNamesLevel::all}.make_row_label(day_row)
          : std::string {};
      const auto row_idx = lp.add_row(std::move(day_row));
      block_rows[day_end_block] = row_idx;
      if (!day_operations.operation_terms.empty()) {
        m_operation_rows_[{scenario.uid(), stage.uid()}].push_back({
            .row = row_idx,
            .terms = std::move(day_operations.operation_terms),
        });
      }
      if (is_debug) {
        SPDLOG_INFO(
            "  user_constraint '{}': daily row '{}' added (idx={}, "
            "{} terms, day_hours={}, param_shift={})",
            uc.name,
            debug_row_name,
            row_idx,
            row_nterms,
            day_hours,
            day_param_shift);
      }

      // Start a fresh window.  `day_row` was just moved into `add_row`;
      // reassign it from the factory so the moved-from state never leaks
      // into the next iteration.
      day_row = fresh_day_row();
      day_has_vars = false;
      day_missing_prev = false;
      day_param_shift = 0.0;
      day_operations = {};
      day_hours = 0.0;
      day_open = false;
    }

    if (!block_rows.empty()) {
      m_rows_[{scenario.uid(), stage.uid()}] = std::move(block_rows);
    }
    if (is_soft && !block_slack_cols.empty()) {
      static constexpr auto ampl_name = Element::class_name.snake_case();
      const auto st_key = std::tuple {scenario.uid(), stage.uid()};
      sc.add_ampl_variable(ampl_name,
                           uid(),
                           soft_needs_neg ? SlackPosName : SlackName,
                           scenario,
                           stage,
                           block_slack_cols);
      m_slack_cols_[st_key] = std::move(block_slack_cols);
      if (soft_needs_neg && !block_slack_neg_cols.empty()) {
        sc.add_ampl_variable(ampl_name,
                             uid(),
                             SlackNegName,
                             scenario,
                             stage,
                             block_slack_neg_cols);
        m_slack_neg_cols_[st_key] = std::move(block_slack_neg_cols);
      }
    }
    return true;
  }

  // Time windows: the stages they may span, and for `week` / `month` the
  // blocks of this stage that hold a row.
  std::optional<UcTimeline> timeline;
  std::map<std::size_t, BlockWindow> calendar_rows;
  const auto calendar = expr_calendar_window(expr);
  if (expr_has_multi_stage_window(expr)) {
    timeline = make_uc_timeline(sc, stage);
    if (calendar) {
      const auto in_domain = [&](std::size_t s, std::size_t b)
      {
        const auto& st = *timeline->stage_lps[s];
        return is_stage_active(st) && in_range(domain.stages, st.uid())
            && is_stage_kind(domain.stage_kind, st)
            && in_range(domain.blocks, st.blocks()[b].uid());
      };
      calendar_rows = uc_calendar_rows(*timeline, uc, *calendar, in_domain);
    }
  }

  // 0-based ordinal of the current block within the stage's full block
  // list (incremented for every block, not just in-domain ones) so a
  // per-block `coeff_profile` indexes consistently with the stage's
  // chronological block order — matching the positional `rhs [...]`
  // schedule semantics.
  std::size_t block_ordinal = 0;
  for (const auto& block : stage.blocks()) {
    const std::size_t this_ordinal = block_ordinal++;
    if (!in_range(domain.blocks, block.uid())) {
      continue;
    }
    const auto calendar_row = calendar_rows.find(this_ordinal);
    if (calendar && calendar_row == calendar_rows.end()) {
      continue;  // not the last block of a week / month
    }

    SparseRow row;
    row.class_name = uc.name;
    row.constraint_name = ConstraintName;
    // Labelled rows / auxiliary cols inheriting this row's uid must
    // carry a concrete `variable_uid` — `add_aux_col` propagates
    // `row.variable_uid` to each `abs_aux` / `max_aux` / `min_aux`
    // column, and an `unknown_uid = -1` there serialises as
    // `UserConstraint_abs_aux_-1_…`, rejected by
    // `LinearProblem::add_col`'s validator (post-2026-04-23) and by
    // CoinLpIO's LP-writer name check.
    row.variable_uid = uid();
    row.context = make_block_context(scenario.uid(), stage.uid(), block.uid());

    LowerCtx lctx {
        .sc = sc,
        .scenario = scenario,
        .stage = stage,
        .block = block,
        .param_map = param_map,
        .uc = uc,
        .ctype = expr.constraint_type,
        .is_debug = is_debug,
        .is_strict = is_strict,
        .lp = lp,
        .block_ordinal = this_ordinal,
        .resolve_cache = &resolve_cache,
        .warned_unreachable = &m_warned_unreachable_,
        .interp_cache = m_interp_cache_.get(),
        .timeline = timeline ? &*timeline : nullptr,
    };
    if (calendar) {
      check_calendar_row_terms(lctx, expr, calendar_row->second);
    }

    const auto build_res = build_row_from_terms(lctx, expr.terms, 1.0, row);
    const bool has_vars = build_res.has_vars;
    const double param_shift = build_res.param_shift;

    if (build_res.missing_prev) {
      SPDLOG_DEBUG(
          "user_constraint '{}': a _prev term has no previous-block value "
          "at block {} (first block of a later phase) — row not emitted",
          uc.name,
          block.uid());
      continue;
    }

    if (build_res.missing_hours) {
      if (!sc.silent_flatten_pass()) {
        warn_once_per_key(
            std::format("user_constraint:window:{}", uc.name),
            "user_constraint '{}': no row at stage {} block {} (and other "
            "windows cut by the horizon): the window has hours before or "
            "after the known ones, and only a limit from above of "
            "non-negative variables holds without them.  `mean{{b in week}}` "
            "and `mean{{b in month}}` are valid on a cut window",
            uc.name,
            stage.uid(),
            block.uid());
      }
      continue;
    }

    if (!has_vars) {
      SPDLOG_DEBUG(
          "user_constraint '{}': no LP columns resolved "
          "for block {} — skipping",
          uc.name,
          block.uid());
      continue;
    }

    // Move parameter terms to the RHS: vars + params [op] rhs
    // becomes vars [op] rhs - params.  ``UserConstraint.rhs`` (the TB
    // schedule in ``m_rhs_``) overrides the expression's scalar RHS
    // where it has a value for this (stage, block).
    const auto adjusted_bounds =
        shifted_bounds(expr,
                       uc_checked_rhs(m_rhs_, uc, stage.uid(), block.uid()),
                       param_shift);

    // Soft-constraint relaxation — fold one or two slack columns into
    // the row before sealing it.  Each slack carries `cost = block_penalty`,
    // is non-negative, and is registered through `add_ampl_variable`
    // so other constraints / reports can reference it by the canonical
    // names `slack`, `slack_pos`, `slack_neg`.
    //
    // `block_penalty` is resolved inside the block loop (not hoisted)
    // because `PenaltyClass::HydroFlow` converts $/m³ → $/(m³/s) via
    // `× duration[h] × 3600`, and block duration is per-block.
    if (is_soft) {
      // One slack per week / month: a total of the window, like a day row.
      // The slack of a `mean` is a rate and costs over its hours.
      const auto block_penalty = calendar
          ? calendar_slack_cost(expr,
                                calendar_row->second,
                                penalty,
                                m_penalty_class_,
                                scenario,
                                stage)
          : block_soft_slack_cost(
                penalty, m_penalty_class_, scenario, stage, block);
      const auto cost_scale =
          calendar ? ConstraintScaleType::Energy : ConstraintScaleType::Power;
      const auto block_ctx =
          make_block_context(scenario.uid(), stage.uid(), block.uid());
      const auto slack_col = lp.add_col(SparseCol {
          .cost = block_penalty,
          .cost_scale_type = cost_scale,
          .class_name = Element::class_name.full_name(),
          .variable_name = soft_needs_neg ? slack_pos_col_name : slack_col_name,
          .variable_uid = uid(),
          .context = block_ctx,
      });
      // LE: row gets `−1·slack` so the optimizer can absorb overage.
      // GE: row gets `+1·slack` so the optimizer can absorb shortfall.
      // EQ (slack_pos): row gets `+1·slack_pos`, paired with slack_neg.
      double pos_coeff = 0.0;
      switch (expr.constraint_type) {
        case ConstraintType::LESS_EQUAL:
          pos_coeff = -1.0;
          break;
        case ConstraintType::GREATER_EQUAL:
        case ConstraintType::EQUAL:
          pos_coeff = +1.0;
          break;
        case ConstraintType::RANGE:
          // Already rejected at the top of add_to_lp.
          break;
      }
      row.cmap[slack_col] = pos_coeff;
      block_slack_cols[block.uid()] = slack_col;

      if (soft_needs_neg) {
        const auto slack_neg_col = lp.add_col(SparseCol {
            .cost = block_penalty,
            .cost_scale_type = cost_scale,
            .class_name = Element::class_name.full_name(),
            .variable_name = slack_neg_col_name,
            .variable_uid = uid(),
            .context = block_ctx,
        });
        row.cmap[slack_neg_col] = -1.0;
        block_slack_neg_cols[block.uid()] = slack_neg_col;
      }
    }

    apply_constraint_bounds(row, adjusted_bounds);
    const auto row_nterms = row.size();
    // Compute row_name lazily only when debug logging is enabled — otherwise
    // we pay the label formatting cost for a string that is immediately
    // dropped.  Using LpNamesLevel::all ensures the debug line is
    // always populated even when solver row labels are disabled.
    auto debug_row_name = is_debug
        ? LabelMaker {LpNamesLevel::all}.make_row_label(row)
        : std::string {};
    const auto row_idx = lp.add_row(std::move(row));
    block_rows[block.uid()] = row_idx;
    if (!build_res.operation_terms.empty()) {
      m_operation_rows_[{scenario.uid(), stage.uid()}].push_back({
          .row = row_idx,
          .terms = build_res.operation_terms,
      });
    }
    if (is_debug) {
      SPDLOG_INFO(
          "  user_constraint '{}': row '{}' added (idx={}, "
          "{} terms, param_shift={})",
          uc.name,
          debug_row_name,
          row_idx,
          row_nterms,
          param_shift);
    }
  }

  if (!block_rows.empty()) {
    const auto n_rows = block_rows.size();
    m_rows_[{scenario.uid(), stage.uid()}] = std::move(block_rows);
    if (is_debug) {
      SPDLOG_INFO("user_constraint '{}': {} rows for s{}_t{}",
                  uc.name,
                  n_rows,
                  scenario.uid(),
                  stage.uid());
    }
  }

  // Publish auto-created slack columns to the AMPL registry so other
  // user constraints / reports can reference them, and stash the per-
  // (scenario, stage) holders for `add_to_output`.
  if (is_soft && !block_slack_cols.empty()) {
    static constexpr auto ampl_name = Element::class_name.snake_case();
    const auto st_key = std::tuple {scenario.uid(), stage.uid()};
    sc.add_ampl_variable(ampl_name,
                         uid(),
                         soft_needs_neg ? SlackPosName : SlackName,
                         scenario,
                         stage,
                         block_slack_cols);
    m_slack_cols_[st_key] = std::move(block_slack_cols);

    if (soft_needs_neg && !block_slack_neg_cols.empty()) {
      sc.add_ampl_variable(ampl_name,
                           uid(),
                           SlackNegName,
                           scenario,
                           stage,
                           block_slack_neg_cols);
      m_slack_neg_cols_[st_key] = std::move(block_slack_neg_cols);
    }
  }

  return true;
}

bool UserConstraintLP::build_coarse_row(const SystemContext& sc,
                                        const ScenarioLP& scenario,
                                        const StageLP& stage,
                                        const BlockLP& block,
                                        const LpContext& row_ctx,
                                        LinearProblem& lp)
{
  // Shared builder for the COARSE-scope paths (`stage`/`phase`/`global`).
  // It resolves the (already domain-checked) expression at the supplied
  // representative (scenario, stage, block), folds in the RHS override and
  // an optional soft slack, stamps the row with @p row_ctx (so a `stage`
  // row carries `StageContext` and a `phase`/`global` row carries
  // `PhaseContext` — never colliding with per-block rows nor with each
  // other in `LinearProblem::add_row`'s metadata dedup), and records it
  // under the (scenario, stage) key at @p block so `add_to_output` reads it
  // uniformly with the per-block path.  Per-block element references inside
  // the expression resolve at the representative block; per-block variables
  // that must be time-aggregated are wrapped in a `sum{...}` time-aggregator
  // (piece-4 step 2).
  if (m_expr_ == nullptr) {
    return true;
  }
  const auto& expr = *m_expr_;
  const auto& uc = user_constraint();

  const LazyParamIndex param_map {sc.system().system()};
  const auto mode = sc.options().constraint_mode();
  const bool is_debug = (mode == ConstraintMode::debug);
  const bool is_strict = (mode == ConstraintMode::strict || is_debug);

  const bool is_soft = m_penalty_slack_.is_soft();
  const double penalty = m_penalty_slack_.cost;
  if (is_soft && expr.constraint_type == ConstraintType::RANGE) {
    throw std::runtime_error(
        std::format("user_constraint '{}': `penalty` is not supported on RANGE "
                    "(`lower <= expr <= upper`) constraints — split into two "
                    "one-sided constraints instead",
                    uc.name));
  }
  const bool soft_needs_neg =
      is_soft && expr.constraint_type == ConstraintType::EQUAL;

  const std::string_view slack_col_name =
      m_slack_label_.empty() ? SlackName : std::string_view {m_slack_label_};
  const std::string_view slack_pos_col_name = m_slack_pos_label_.empty()
      ? SlackPosName
      : std::string_view {m_slack_pos_label_};
  const std::string_view slack_neg_col_name = m_slack_neg_label_.empty()
      ? SlackNegName
      : std::string_view {m_slack_neg_label_};

  SparseRow row;
  row.class_name = uc.name;
  row.constraint_name = ConstraintName;
  row.variable_uid = uid();
  row.context = row_ctx;

  LowerCtx lctx {
      .sc = sc,
      .scenario = scenario,
      .stage = stage,
      .block = block,
      .param_map = param_map,
      .uc = uc,
      .ctype = expr.constraint_type,
      .is_debug = is_debug,
      .is_strict = is_strict,
      .lp = lp,
      .block_ordinal = 0,
      .warned_unreachable = &m_warned_unreachable_,
  };

  const auto build_res = build_row_from_terms(lctx, expr.terms, 1.0, row);
  if (!build_res.operation_terms.empty() && m_scope_ != ConstraintScope::Stage)
  {
    // The planning-pass rows are built after the tables of the cell.
    throw std::runtime_error(
        std::format("user_constraint '{}': operation_table outputs need "
                    "scope block or stage",
                    uc.name));
  }
  if (!build_res.has_vars || build_res.missing_prev) {
    SPDLOG_DEBUG(
        "user_constraint '{}': no LP columns resolved for coarse-scope row "
        "(rep block {}) — skipping",
        uc.name,
        block.uid());
    return true;
  }

  // Move parameter terms to the RHS, honouring the per-(stage, block)
  // override at the representative block when present.
  const auto adjusted_bounds =
      shifted_bounds(expr,
                     uc_checked_rhs(m_rhs_, uc, stage.uid(), block.uid()),
                     build_res.param_shift);

  BIndexHolder<ColIndex> block_slack_cols;
  BIndexHolder<ColIndex> block_slack_neg_cols;

  if (is_soft) {
    const auto block_penalty = span_soft_slack_cost(
        penalty, m_penalty_class_, block.duration(), scenario, stage);
    const auto block_ctx =
        make_block_context(scenario.uid(), stage.uid(), block.uid());
    const auto slack_col = lp.add_col(SparseCol {
        .cost = block_penalty,
        .cost_scale_type = ConstraintScaleType::Energy,
        .class_name = Element::class_name.full_name(),
        .variable_name = soft_needs_neg ? slack_pos_col_name : slack_col_name,
        .variable_uid = uid(),
        .context = block_ctx,
    });
    double pos_coeff = 0.0;
    switch (expr.constraint_type) {
      case ConstraintType::LESS_EQUAL:
        pos_coeff = -1.0;
        break;
      case ConstraintType::GREATER_EQUAL:
      case ConstraintType::EQUAL:
        pos_coeff = +1.0;
        break;
      case ConstraintType::RANGE:
        break;  // rejected above
    }
    row.cmap[slack_col] = pos_coeff;
    block_slack_cols[block.uid()] = slack_col;

    if (soft_needs_neg) {
      const auto slack_neg_col = lp.add_col(SparseCol {
          .cost = block_penalty,
          .cost_scale_type = ConstraintScaleType::Energy,
          .class_name = Element::class_name.full_name(),
          .variable_name = slack_neg_col_name,
          .variable_uid = uid(),
          .context = block_ctx,
      });
      row.cmap[slack_neg_col] = -1.0;
      block_slack_neg_cols[block.uid()] = slack_neg_col;
    }
  }

  apply_constraint_bounds(row, adjusted_bounds);
  const auto row_idx = lp.add_row(std::move(row));

  BIndexHolder<RowIndex> block_rows;
  block_rows[block.uid()] = row_idx;
  m_rows_[{scenario.uid(), stage.uid()}] = std::move(block_rows);
  if (!build_res.operation_terms.empty()) {
    m_operation_rows_[{scenario.uid(), stage.uid()}].push_back({
        .row = row_idx,
        .terms = build_res.operation_terms,
    });
  }

  if (is_soft && !block_slack_cols.empty()) {
    static constexpr auto ampl_name = Element::class_name.snake_case();
    const auto st_key = std::tuple {scenario.uid(), stage.uid()};
    sc.add_ampl_variable(ampl_name,
                         uid(),
                         soft_needs_neg ? SlackPosName : SlackName,
                         scenario,
                         stage,
                         block_slack_cols);
    m_slack_cols_[st_key] = std::move(block_slack_cols);
    if (soft_needs_neg && !block_slack_neg_cols.empty()) {
      sc.add_ampl_variable(ampl_name,
                           uid(),
                           SlackNegName,
                           scenario,
                           stage,
                           block_slack_neg_cols);
      m_slack_neg_cols_[st_key] = std::move(block_slack_neg_cols);
    }
  }

  return true;
}

bool UserConstraintLP::add_to_phase_lp(const SystemContext& sc,
                                       const SceneLP& scene,
                                       const PhaseLP& phase,
                                       LinearProblem& lp)
{
  // Only `phase`-scope is built here; `global` routes through
  // `add_to_global_lp`.  Everything else (block/stage) was already built in
  // the per-(scenario, stage) operational sweep (`add_to_lp`).
  if (m_scope_ != ConstraintScope::Phase) {
    return true;
  }
  return build_phase_cell_row(sc, scene, phase, lp);
}

bool UserConstraintLP::add_to_global_lp(const SystemContext& sc,
                                        const SceneLP& scene,
                                        const PhaseLP& phase,
                                        LinearProblem& lp)
{
  // Only `global`-scope is built here.  Runs in the global sweep, which the
  // planning pass executes after the phase sweep so a global row can
  // reference state columns the phase sweep registered.
  if (m_scope_ != ConstraintScope::Global) {
    return true;
  }
  return build_phase_cell_row(sc, scene, phase, lp);
}

bool UserConstraintLP::build_phase_cell_row(const SystemContext& sc,
                                            const SceneLP& scene,
                                            const PhaseLP& phase,
                                            LinearProblem& lp)
{
  // Planning-level (phase/global) rows carry a `PhaseContext` stamped with
  // the cell's (scene, phase) UIDs plus this element's own uid as the
  // discriminator, so distinct global rows in the same cell never collide in
  // `LinearProblem::add_row`'s metadata dedup.
  const LpContext row_ctx = make_phase_context(scene.uid(), phase.uid(), uid());
  // Build ONE LP row per (scene, phase) cell for `phase`/`global`-scoped
  // constraints.  The representative point is the cell's LAST stage / LAST
  // block under the FIRST in-domain scenario — matching the FCF terminal-cut
  // shape (a single row anchored at the end of the horizon on a scalar
  // quantity).  Per-block references resolve at that terminal block; coarse
  // rows over per-block variables wrap them in `sum{...}` (piece-4 step 2).
  if (m_expr_ == nullptr || skipped_by_level(sc)) {
    return true;
  }
  const auto& expr = *m_expr_;
  const auto& domain = expr.domain;

  const auto& stages = phase.stages();
  if (stages.empty()) {
    return true;
  }
  // Last in-domain stage with at least one in-domain block.
  for (const auto& stage : std::ranges::reverse_view(stages)) {
    if (!is_stage_active(stage) || !in_range(domain.stages, stage.uid())
        || !is_stage_kind(domain.stage_kind, stage))
    {
      continue;
    }
    const BlockLP* rep_block = nullptr;
    for (const auto& block : std::ranges::reverse_view(stage.blocks())) {
      if (in_range(domain.blocks, block.uid())) {
        rep_block = &block;
        break;
      }
    }
    if (rep_block == nullptr) {
      continue;
    }
    for (const auto& scenario : scene.scenarios()) {
      if (!in_range(domain.scenarios, scenario.uid())) {
        continue;
      }
      // One row for the whole cell: first in-domain scenario wins.
      return build_coarse_row(sc, scenario, stage, *rep_block, row_ctx, lp);
    }
  }
  return true;  // nothing in-domain in this cell
}

bool UserConstraintLP::add_to_output(OutputContext& out) const
{
  if (m_rows_.empty()) {
    return true;
  }

  const Id pid {uid(), user_constraint().name};

  if (m_scale_type_ == ConstraintScaleType::Raw) {
    // Raw / unitless constraints: scale by discount factor only
    // (scale_obj / discount[t]), no probability and no block duration.
    out.add_row_dual_raw(
        Element::class_name.full_name(), ConstraintName, pid, m_rows_);
  } else {
    // Power and Energy constraints: standard block_cost_factors scaling
    // (scale_obj / (prob × discount × Δt)).
    // "power"  → dual in $/MW;  "energy" → dual in $/MWh.
    out.add_row_dual(
        Element::class_name.full_name(), ConstraintName, pid, m_rows_);
  }

  // Auto-created slack columns from soft-constraint sugar.  The
  // visible-slack contract requires both the primal value and the
  // realized cost to land in the standard output stream.
  const auto slack_name = m_slack_neg_cols_.empty() ? SlackName : SlackPosName;
  if (!m_slack_cols_.empty()) {
    out.add_col_sol(
        Element::class_name.full_name(), slack_name, pid, m_slack_cols_);
    out.add_col_cost(
        Element::class_name.full_name(), slack_name, pid, m_slack_cols_);
  }
  if (!m_slack_neg_cols_.empty()) {
    out.add_col_sol(
        Element::class_name.full_name(), SlackNegName, pid, m_slack_neg_cols_);
    out.add_col_cost(
        Element::class_name.full_name(), SlackNegName, pid, m_slack_neg_cols_);
  }

  return true;
}

}  // namespace gtopt
