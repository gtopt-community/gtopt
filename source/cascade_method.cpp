/**
 * @file      cascade_method.cpp
 * @brief     Multi-level cascade method implementation
 * @date      2026-03-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>  // mkdtemp
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <daw/daw_read_file.h>
#include <daw/json/daw_json_link.h>
#include <gtopt/ampl_options.hpp>
#include <gtopt/arrow_index_cache.hpp>
#include <gtopt/as_label.hpp>
#include <gtopt/atomic_file.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_model_options.hpp>
#include <gtopt/cascade_progress.hpp>
#include <gtopt/case_file_filter.hpp>
#include <gtopt/constraint_names.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/cut_audit_lp.hpp>
#include <gtopt/cut_seal.hpp>
#include <gtopt/demand_loss_estimate.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/fmap.hpp>
#include <gtopt/future_cost_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_null_visible.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/label_maker.hpp>
#include <gtopt/line_losses.hpp>
#include <gtopt/log_async.hpp>
#include <gtopt/log_flush.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/option_defaults.hpp>
#include <gtopt/output_write_status.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/run_control.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_common.hpp>  // gtopt::format_si
#include <gtopt/sddp_convergence_check.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/secure_file.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/std_compat.hpp>
#include <gtopt/system_file_loader.hpp>
#include <gtopt/temp_registry.hpp>
#include <gtopt/utils.hpp>
#include <unistd.h>

namespace gtopt::cascade_summary_detail
{

/// `inherited_cuts` of `level_summary.json`.
// external linkage is required so the daw::json::json_data_contract
// specialization below can bind to it.
// NOLINTNEXTLINE(misc-use-internal-linkage)
struct InheritedCutsFile
{
  int rows_read {};
  int installed {};
  int lost {};
  std::optional<double> lost_fraction {};
  int coeffs_total {};
  int coeffs_identity {};
  int coeffs_by_name {};
  int coeffs_mapped {};
  int coeffs_unmapped {};
  int alpha_remapped {};
  int key_mismatches {};
  std::optional<double> first_lower_bound {};
  std::optional<double> first_upper_bound {};
  bool lb_check_failed {};
  bool purged {};
};

/// `level_summary.json` of one finished cascade level.  Every key is
/// written; a non-finite number is `null` (JSON has no inf / nan).
// NOLINTNEXTLINE(misc-use-internal-linkage)
struct LevelSummaryFile
{
  std::size_t level {};
  std::string name {};
  std::string system_file {};
  int iterations {};
  std::optional<double> lower_bound {};
  std::optional<double> upper_bound {};
  std::optional<double> gap {};
  bool converged {};
  int cuts_added {};
  std::optional<double> elapsed_s {};
  std::optional<InheritedCutsFile> inherited_cuts {};
};

}  // namespace gtopt::cascade_summary_detail

namespace daw::json
{

template<>
struct json_data_contract<gtopt::cascade_summary_detail::InheritedCutsFile>
{
  using type =
      json_member_list<json_link<"rows_read", int>,
                       json_link<"installed", int>,
                       json_link<"lost", int>,
                       gtopt::json_null_visible<"lost_fraction", double>,
                       json_link<"coeffs_total", int>,
                       json_link<"coeffs_identity", int>,
                       json_link<"coeffs_by_name", int>,
                       json_link<"coeffs_mapped", int>,
                       json_link<"coeffs_unmapped", int>,
                       json_link<"alpha_remapped", int>,
                       json_link<"key_mismatches", int>,
                       gtopt::json_null_visible<"first_lower_bound", double>,
                       gtopt::json_null_visible<"first_upper_bound", double>,
                       json_link<"lb_check_failed", bool>,
                       json_link<"purged", bool>>;

  [[nodiscard]] static auto to_json_data(
      gtopt::cascade_summary_detail::InheritedCutsFile const& v)
  {
    return std::forward_as_tuple(v.rows_read,
                                 v.installed,
                                 v.lost,
                                 v.lost_fraction,
                                 v.coeffs_total,
                                 v.coeffs_identity,
                                 v.coeffs_by_name,
                                 v.coeffs_mapped,
                                 v.coeffs_unmapped,
                                 v.alpha_remapped,
                                 v.key_mismatches,
                                 v.first_lower_bound,
                                 v.first_upper_bound,
                                 v.lb_check_failed,
                                 v.purged);
  }
};

template<>
struct json_data_contract<gtopt::cascade_summary_detail::LevelSummaryFile>
{
  // Every key is always written: `inherited_cuts` is `null` when the
  // level inherited nothing, a non-finite number is `null`
  // (json_null_visible: daw 3.31 drops empty optionals even with
  // JsonNullable::NullVisible).
  using type =
      json_member_list<json_link<"level", std::size_t>,
                       json_link<"name", std::string>,
                       json_link<"system_file", std::string>,
                       json_link<"iterations", int>,
                       gtopt::json_null_visible<"lower_bound", double>,
                       gtopt::json_null_visible<"upper_bound", double>,
                       gtopt::json_null_visible<"gap", double>,
                       json_link<"converged", bool>,
                       json_link<"cuts_added", int>,
                       gtopt::json_null_visible<"elapsed_s", double>,
                       gtopt::json_null_visible<
                           "inherited_cuts",
                           gtopt::cascade_summary_detail::InheritedCutsFile>>;

  [[nodiscard]] static auto to_json_data(
      gtopt::cascade_summary_detail::LevelSummaryFile const& v)
  {
    return std::forward_as_tuple(v.level,
                                 v.name,
                                 v.system_file,
                                 v.iterations,
                                 v.lower_bound,
                                 v.upper_bound,
                                 v.gap,
                                 v.converged,
                                 v.cuts_added,
                                 v.elapsed_s,
                                 v.inherited_cuts);
  }
};

}  // namespace daw::json

namespace gtopt
{

// ─── Constructor ────────────────────────────────────────────────────────────

CascadePlanningMethod::CascadePlanningMethod(
    SDDPOptions base_opts, CascadeOptions cascade_opts) noexcept
    : m_base_opts_(std::move(base_opts))
    , m_cascade_opts_(std::move(cascade_opts))
{
  if (m_cascade_opts_.level_array.empty()) {
    // Empty cascade = single level with default model/solver options.
    // Equivalent to running the base SDDP solver directly.
    m_cascade_opts_.level_array = {
        CascadeLevel {
            .name = OptName {"default"},
        },
    };
  }
}

// ─── A level's own cut file ─────────────────────────────────────────────────

namespace
{

/// drop an inherited `line_losses_mode = "none"` that
/// would defeat the `use_line_losses = true` of @p declared, with a WARN
/// when @p log.
[[nodiscard]] auto repair_inherited_line_loss_mode(const ModelOptions& declared,
                                                   ModelOptions merged,
                                                   std::string_view level_name,
                                                   bool log) -> ModelOptions
{
  if (!inherited_line_loss_mode_defeats(declared, merged)) {
    // Still drops an inherited `lossless = true` the level contradicts.
    return resolve_inherited_line_loss_mode(declared, std::move(merged));
  }
  if (log) {
    SPDLOG_WARN("Cascade [{}]: {}",
                level_name,
                inherited_line_loss_mode_message(level_name));
  }
  return resolve_inherited_line_loss_mode(declared, std::move(merged));
}

/// Load `CascadeLevel.sddp_options.cuts_input_file` into @p solver: the
/// path resolves like the base `cuts_input_file` (relative → joined onto
/// `input_directory`), goes through the same hot-start audit / splice,
/// and its cuts are installed past the solver's current iteration offset.
/// State keys that do not resolve in this level's system follow the
/// hot-start rule (`missing_key_mode = drop`: the coefficient is dropped,
/// reported in the transfer warning).  Returns the installed cut count.
[[nodiscard]] auto load_level_cuts_input(SDDPMethod& solver,
                                         const PlanningLP& level_lp,
                                         const std::string& file,
                                         std::string_view level_name)
    -> std::expected<int, Error>
{
  const auto fail = [&](ErrorCode code, std::string_view what)
  {
    return std::unexpected(Error {
        .code = code,
        .message =
            std::format("Cascade [{}]: sddp_options.cuts_input_file '{}': {}",
                        level_name,
                        file,
                        what),
    });
  };
  auto path = resolve_future_cost_path(level_lp, file);
  if (!std::filesystem::exists(path)) {
    return fail(ErrorCode::FileIOError,
                std::format("file not found (resolved to '{}')", path));
  }
  if (auto init = solver.ensure_initialized(); !init.has_value()) {
    return std::unexpected(std::move(init.error()));
  }
  auto prepared = cuts::prepare_hot_start_cuts_file(level_lp, path);
  if (!prepared) {
    return fail(prepared.error().code, prepared.error().message);
  }
  const CutLoadOptions opts {
      .iteration_shift = solver.iteration_offset(),
  };
  auto result = solver.load_cuts(
      *prepared,
      opts,
      std::format("Cascade [{}]: cuts_input_file", level_name));
  if (!result.has_value()) {
    return fail(result.error().code, result.error().message);
  }
  SPDLOG_INFO("Cascade [{}]: loaded {} cut(s) from cuts_input_file '{}'",
              level_name,
              result->count,
              *prepared);
  return result->count;
}

/// The cut file level @p lvl loads itself: its own non-empty
/// `sddp_options.cuts_input_file`; without one, the base file when the
/// SDDP hot start loads it (`recovery_mode >= cuts`).
[[nodiscard]] auto level_cut_file(const CascadeLevel& lvl,
                                  const SDDPOptions& base) -> std::string
{
  if (lvl.sddp_options && lvl.sddp_options->cuts_input_file) {
    return *lvl.sddp_options->cuts_input_file;
  }
  return base.recovery_mode >= RecoveryMode::cuts ? base.cuts_input_file
                                                  : std::string {};
}

/// `transition.inherit_optimality_cuts` (0 = none, -1 = keep, N > 0 =
/// forget after N iterations).
[[nodiscard]] int inherit_opt_mode(const CascadeTransition& tr)
{
  return tr.inherit_optimality_cuts.value_or(
      default_cascade_inherit_optimality_cuts);
}

/// `transition.inherit_feasibility_cuts` (same values; default 0).
[[nodiscard]] int inherit_feas_mode(const CascadeTransition& tr)
{
  return tr.inherit_feasibility_cuts.value_or(
      default_cascade_inherit_feasibility_cuts);
}

/// The transition hands over at least one cut type.
[[nodiscard]] bool inherits_cuts(const CascadeTransition& tr)
{
  return inherit_opt_mode(tr) != 0 || inherit_feas_mode(tr) != 0;
}

/// The transition hands over cuts of @p type.
[[nodiscard]] bool inherits_cut_type(const CascadeTransition& tr, CutType type)
{
  return type == CutType::Feasibility ? inherit_feas_mode(tr) != 0
                                      : inherit_opt_mode(tr) != 0;
}

/// True when the cuts of @p file already reach level @p idx through cut
/// inheritance: an unbroken chain of `inherit_optimality_cuts = -1`
/// (kept, never forgotten) transitions between active levels on the same
/// `system_file` back to a level that loaded @p file.  Loading it again
/// would install every cut twice.  Paths compare as written.
[[nodiscard]] auto cut_file_inherited(std::span<const CascadeLevel> levels,
                                      std::size_t idx,
                                      const SDDPOptions& base,
                                      std::string_view file) -> bool
{
  for (auto j = idx; j > 0 && !file.empty(); --j) {
    const auto& to = levels[j];
    const auto& from = levels[j - 1];
    const bool keeps = to.transition
        && to.transition->inherit_optimality_cuts.value_or(
               default_cascade_inherit_optimality_cuts)
            == -1;
    if (!keeps || !from.active.value_or(true)
        || to.system_file.value_or("") != from.system_file.value_or(""))
    {
      return false;
    }
    if (level_cut_file(from, base) == file) {
      return true;
    }
  }
  return false;
}

/// A forward-only level: the level's `simulation_mode`,
/// else the cascade-wide one.
[[nodiscard]] bool level_simulation_mode(
    const SddpOptions& cascade_sddp,
    const std::optional<CascadeLevelMethod>& level_solver)
{
  return (level_solver ? level_solver->simulation_mode : OptBool {})
      .value_or(cascade_sddp.simulation_mode.value_or(
          DefaultRef<Bool> {"sddp", "simulation-mode"}));
}

/// `transition.inherit_cuts_lb_failed` of a level;
/// unset (or no transition) is `warn`.
[[nodiscard]] auto cascade_lb_failed_mode(
    const std::optional<CascadeTransition>& transition)
    -> InheritCutsLbFailedMode
{
  if (!transition) {
    return DefaultRef<InheritCutsLbFailedMode> {"cascade",
                                                "inherit-cuts-lb-failed"};
  }
  return transition->inherit_cuts_lb_failed
      .transform(
          [](const Name& name)
          {
            return gtopt::require_enum<InheritCutsLbFailedMode>(
                "inherit_cuts_lb_failed", name);
          })
      .value_or(DefaultRef<InheritCutsLbFailedMode> {"cascade",
                                                     "inherit-cuts-lb-failed"});
}

/// What the cascade does after a failed inherited-bound check.
[[nodiscard]] constexpr auto inherited_lb_action_text(
    InheritCutsLbFailedMode mode, bool act_point) noexcept -> std::string_view
{
  switch (mode) {
    case InheritCutsLbFailedMode::purge:
      return act_point
          ? "inherit_cuts_lb_failed = purge: every cut of the level "
            "is removed and the level re-solves with its own cuts "
            "only"
          : "inherit_cuts_lb_failed = purge could not act (the "
            "level ran no separate first iteration)";
    case InheritCutsLbFailedMode::warn:
      break;
  }
  return "inherit_cuts_lb_failed = warn: the cuts are kept and the "
         "level iterates on (its gap may be negative)";
}

/// The WARNING banner of a failed inherited-bound check.
void log_inherited_lb_failure(std::string_view level_name,
                              double lower_bound,
                              double upper_bound,
                              double excess,
                              double lb_tol,
                              const CutLoadResult& lr,
                              std::string_view action)
{
  SPDLOG_WARN(
      "Cascade [{}]: ======== INHERITED CUTS PUT LB ABOVE UB "
      "========\n    first iteration: LB {} > UB {} "
      "(excess {:.3g} relative, tolerance {:.1g})\n    the {} "
      "inherited cut(s) raise this level's LB above its UB "
      "({} coefficient(s) by uid, {} by name, {} through the "
      "state map, {} dropped)\n    likely causes: a missing-key "
      "'drop', a state map whose coarse level is not a relaxation "
      "of this one, or a previous level that is not a relaxation "
      "(more expensive model, different costs or discounting).  "
      "Exception: foreign boundary cuts give a negative gap by "
      "design\n    {}",
      level_name,
      format_si(lower_bound),
      format_si(upper_bound),
      excess,
      lb_tol,
      lr.count,
      lr.coeffs_identity,
      lr.coeffs_by_name,
      lr.coeffs_mapped,
      lr.coeffs_dropped,
      action);
}

/// How a level acts on its inherited-bound check.
struct InheritedLbPlan
{
  InheritCutsLbFailedMode mode {InheritCutsLbFailedMode::warn};
  double tol {1e-4};
  /// Run the first iteration alone (a probe, no simulation pass).
  bool probe_split {false};
  /// The check can act (purge): the level stops after its first
  /// iteration(s), a probe or a forget pass.
  bool act_point {false};
};

[[nodiscard]] auto plan_inherited_lb_check(
    const std::optional<CascadeTransition>& transition,
    int inherited_cut_count,
    int forget_threshold,
    const SDDPOptions& level_opts) -> InheritedLbPlan
{
  InheritedLbPlan plan {
      .mode = cascade_lb_failed_mode(transition),
      .tol = transition
          ? transition->inherit_cuts_lb_tol.value_or(
                DefaultRef<double> {"cascade", "inherit-cuts-lb-tol"})
          : DefaultRef<double> {"cascade", "inherit-cuts-lb-tol"}.value(),
  };
  const bool lb_probe = plan.mode != InheritCutsLbFailedMode::warn
      && inherited_cut_count > 0 && plan.tol >= 0.0;
  plan.probe_split = lb_probe && forget_threshold == 0
      && level_opts.max_iterations > 1
      && !level_opts.iteration_cap_base.has_value();
  plan.act_point =
      plan.probe_split || (inherited_cut_count > 0 && forget_threshold > 0);
  return plan;
}

/// A probe runs the level's first iteration alone, without its
/// simulation pass (the level continues after the check).
void start_inherited_lb_probe(SDDPMethod& solver, const InheritedLbPlan& plan)
{
  if (plan.probe_split) {
    auto& probe_opts = solver.mutable_options();
    probe_opts.max_iterations = 1;
    probe_opts.skip_simulation_pass = true;
  }
}

/// A probe continuation keeps the level's own iteration budget (the
/// forget pass gives phase 2 a fresh one, its documented semantics).
[[nodiscard]] constexpr auto phase2_iteration_budget(int budget,
                                                     bool probe_continuation,
                                                     int phase1_iters) noexcept
    -> int
{
  return probe_continuation ? std::max(0, budget - phase1_iters) : budget;
}

/// The per-level WARN after a failed inherited-bound check.
void log_inherited_lb_note(std::string_view level_name,
                           const InheritedCutStats& stats)
{
  if (stats.lb_check_failed) {
    SPDLOG_WARN(
        "Cascade [{}]: {}", level_name, inherited_lb_check_note(stats.purged));
  }
}

/// The first iteration's bounds and the inherited-bound verdict.
struct InheritedLbCheck
{
  std::optional<double> first_lb {};
  std::optional<double> first_ub {};
  bool failed {false};
};

/// An inherited cut set is a lower bound of the level's cost-to-go only
/// when it was valid for the previous level AND transferred onto the
/// right states.  After the first iteration LB must not exceed UB: if it
/// does, the inherited cuts over-tighten (a coefficient lost in `drop`
/// mode, a wrong state map, a level that is not a relaxation of this
/// one).  The known exception is foreign boundary cuts
/// (`boundary_cuts_file` from another system), whose negative gap is
/// expected.
[[nodiscard]] auto check_inherited_bound(
    const std::optional<CutLoadResult>& inherited_load,
    const std::vector<SDDPIterationResult>& result,
    const InheritedLbPlan& plan,
    std::string_view level_name) -> InheritedLbCheck
{
  InheritedLbCheck check;
  if (!inherited_load || result.empty()) {
    return check;
  }
  const auto& first = result.front();
  check.first_lb = first.lower_bound;
  check.first_ub = first.upper_bound;
  if (const auto excess = inherited_bound_excess(
          first.lower_bound, first.upper_bound, plan.tol);
      excess && inherited_load->count > 0)
  {
    check.failed = true;
    log_inherited_lb_failure(
        level_name,
        first.lower_bound,
        first.upper_bound,
        *excess,
        plan.tol,
        *inherited_load,
        inherited_lb_action_text(plan.mode, plan.act_point));
  }
  return check;
}

/// `inherit_cuts_lb_failed = purge`: forget the inherited cuts and every
/// cut stored since @p counts_before (built on them).
void purge_level_cuts(SDDPMethod& solver,
                      const std::set<CutKey>& inherited_keys,
                      const std::vector<std::ptrdiff_t>& counts_before,
                      std::string_view level_name,
                      int iterations)
{
  auto purge_keys = inherited_keys;
  purge_keys.merge(solver.cut_manager().stored_cut_keys_since(counts_before));
  SPDLOG_WARN(
      "Cascade [{}]: purging {} cut(s) (the {} inherited ones that "
      "failed the bound check and the ones built on them in {} "
      "iteration(s))",
      level_name,
      purge_keys.size(),
      inherited_keys.size(),
      iterations);
  std::ignore = solver.forget_cuts(purge_keys);
}

/// What happens to the cuts after the first phase of a two-phase level.
struct Phase1CutAction
{
  bool purge {false};  ///< inherit_cuts_lb_failed = purge acted
  bool forget {false};  ///< inherited-cut forget pass
  const std::set<CutKey>* inherited_keys {};
  const std::set<CutKey>* purge_inherited_keys {};
  const std::vector<std::ptrdiff_t>* counts_before {};
  int iterations {0};
};

/// Purge, forget the inherited cuts, or just continue.
void end_phase1_cuts(SDDPMethod& solver,
                     const Phase1CutAction& action,
                     std::string_view level_name)
{
  if (action.purge) {
    purge_level_cuts(solver,
                     *action.purge_inherited_keys,
                     *action.counts_before,
                     level_name,
                     action.iterations);
  } else if (action.forget) {
    SPDLOG_INFO("Cascade [{}]: forgetting {} inherited cuts after {} iters",
                level_name,
                action.inherited_keys->size(),
                action.iterations);
    // Exactly the inherited cuts: `forget_first_cuts(count)` is a
    // per-scene cap, so with several scenes the total count also took
    // the level's own cuts.
    std::ignore = solver.forget_cuts(*action.inherited_keys);
  } else {
    SPDLOG_INFO(
        "Cascade [{}]: inherited cuts pass the bound check after the "
        "first iteration; continuing",
        level_name);
  }
}

/// True when the active level before @p level_idx keeps one
/// representative scene (`sddp_options.forward_scenes`).
[[nodiscard]] bool previous_level_single_scene(
    const Array<CascadeLevel>& levels, std::size_t level_idx)
{
  for (auto i = level_idx; i > 0; --i) {
    const auto& prev = levels[i - 1];
    if (!prev.active.value_or(true)) {
      continue;
    }
    return prev.sddp_options.has_value()
        && prev.sddp_options->forward_scenes.has_value();
  }
  return false;
}

/// Which cuts a level's phase-2 re-solve runs with.
[[nodiscard]] constexpr auto phase2_cut_set_text(bool purged,
                                                 bool forgot) noexcept
    -> std::string_view
{
  if (purged) {
    return "with the level's own cuts only";
  }
  return forgot ? "without inherited cuts" : "with the inherited cuts";
}

}  // namespace

// ─── Build SDDPOptions for one level ────────────────────────────────────────

auto CascadePlanningMethod::build_level_sddp_opts(
    const std::optional<CascadeLevelMethod>& level_solver,
    int remaining_budget,
    std::size_t level_index) const -> SDDPOptions
{
  auto opts = m_base_opts_;

  // Apply cascade-global SDDP options as per-level defaults.
  // max_iterations is special: it's a global budget applied via
  // remaining_budget, not a per-level default.  `value_or(current)` is
  // the `double ← optional<double>` equivalent of `merge_opt`
  // (which only handles optional → optional).
  const auto& cs = m_cascade_opts_.sddp_options;
  opts.convergence_tol = cs.convergence_tol.value_or(opts.convergence_tol);
  opts.min_iterations = cs.min_iterations.value_or(opts.min_iterations);
  opts.elastic_penalty = cs.elastic_penalty.value_or(opts.elastic_penalty);
  opts.scale_alpha = cs.scale_alpha.value_or(opts.scale_alpha);
  opts.stationary_tol = cs.stationary_tol.value_or(opts.stationary_tol);
  opts.stationary_lb_tol =
      cs.stationary_lb_tol.value_or(opts.stationary_lb_tol);
  opts.stationary_stop_with_fcuts =
      cs.stationary_stop_with_fcuts.value_or(opts.stationary_stop_with_fcuts);
  opts.stationary_gap_floor =
      cs.stationary_gap_floor.value_or(opts.stationary_gap_floor);
  opts.stationary_bound = cs.stationary_bound.value_or(opts.stationary_bound);
  opts.stationary_ub_best_filter =
      cs.stationary_ub_best_filter.value_or(opts.stationary_ub_best_filter);
  if (cs.stationary_ub_best_filter.has_value()) {
    opts.stationary_ub_best_filter_user_set = true;
  }
  opts.stationary_ub_best_max_gap =
      cs.stationary_ub_best_max_gap.value_or(opts.stationary_ub_best_max_gap);
  opts.stationary_window_scope =
      cs.stationary_window_scope.value_or(opts.stationary_window_scope);
  opts.shared_root_phase =
      cs.shared_root_phase.value_or(opts.shared_root_phase);
  if (cs.strengthened_mip_time_limit.has_value()) {
    opts.strengthened_mip_time_limit = cs.strengthened_mip_time_limit;
  }
  opts.algorithm_switch_iteration =
      cs.algorithm_switch_iteration.value_or(opts.algorithm_switch_iteration);
  opts.algorithm_after_switch =
      cs.algorithm_after_switch.value_or(opts.algorithm_after_switch);
  // Cut-reduction (dominance filter) options: the cascade-wide
  // `sddp_options` serves as the per-level default, exactly like the
  // fields above.  Before this overlay a `cut_filter_mode` set only in
  // `cascade_options.sddp_options` was silently dropped (agent-75,
  // follow-up): `m_base_opts_` carries the top-level
  // `options.sddp_options` values, but the cascade-global object was
  // never consulted for these five fields.
  if (cs.cut_filter_mode.has_value()) {
    opts.cut_filter_mode = *cs.cut_filter_mode;
  }
  opts.cut_filter_interval =
      cs.cut_filter_interval.value_or(opts.cut_filter_interval);
  opts.cut_filter_keep_recent_iters = cs.cut_filter_keep_recent_iters.value_or(
      opts.cut_filter_keep_recent_iters);
  opts.cut_filter_min_cell_cuts =
      cs.cut_filter_min_cell_cuts.value_or(opts.cut_filter_min_cell_cuts);
  opts.cut_filter_tol = cs.cut_filter_tol.value_or(opts.cut_filter_tol);
  // Aperture selection: the cascade-wide rule (set by hand, or the
  // cascade default `stride` that `make_planning_method` installs when no
  // rule is set anywhere, gtopt 1.5.0) is every level's default.  Like a
  // level's own mode, it wins over an inherited quantile.
  if (cs.aperture_selection_mode.has_value()) {
    opts.aperture_selection_mode = gtopt::require_enum<ApertureSelectionMode>(
        "aperture_selection_mode", *cs.aperture_selection_mode);
    opts.aperture_quantile.reset();
  }
  if (cs.aperture_quantile.has_value()) {
    opts.aperture_quantile =
        PlanningOptionsLP::checked_aperture_quantile(cs.aperture_quantile);
  }

  // Apply per-level overrides
  if (level_solver) {
    if (level_solver->max_iterations.has_value()) {
      opts.max_iterations = *level_solver->max_iterations;
    } else if (level_index == 0 && !cs.max_iterations.has_value()) {
      // level 0 of a cascade builds the global lower
      // bound from scratch.  With neither a per-level cap nor a global
      // iteration budget, give it a larger default budget than later
      // levels (which inherit a converged envelope from their
      // predecessor and keep the plain base default).
      opts.max_iterations =
          PlanningOptionsLP::default_sddp_max_iterations_level0;
    }
    if (level_solver->apertures.has_value()) {
      opts.apertures = level_solver->apertures;
    }
    if (level_solver->num_apertures.has_value()) {
      opts.num_apertures = level_solver->num_apertures;
    }
    if (level_solver->aperture_selection_mode.has_value()) {
      opts.aperture_selection_mode = gtopt::require_enum<ApertureSelectionMode>(
          "aperture_selection_mode", *level_solver->aperture_selection_mode);
      // The level's own mode wins over an inherited quantile.
      opts.aperture_quantile.reset();
    }
    if (level_solver->aperture_quantile.has_value()) {
      opts.aperture_quantile = PlanningOptionsLP::checked_aperture_quantile(
          level_solver->aperture_quantile);
    }
    if (level_solver->forward_scenes.has_value() && opts.apertures_requested())
    {
      // A representative-scene level samples its forward pass from the
      // selected apertures, so forward and backward see the same inflows
      // (the deterministic L0 design).
      opts.forward_sampling = ForwardSamplingMode::apertures;
    }
    if (level_solver->aperture_solve_mode.has_value()) {
      opts.aperture_solve_mode = gtopt::require_enum<ApertureSolveMode>(
          "aperture_solve_mode", *level_solver->aperture_solve_mode);
    }
    apply_aperture_chunk_override(
        opts,
        level_solver->aperture_chunk_mode.transform(
            [](const std::string& name)
            {
              return gtopt::require_enum<ApertureChunkMode>(
                  "aperture_chunk_mode", name);
            }),
        level_solver->aperture_chunk_size);
    opts.aperture_screen_count = level_solver->aperture_screen_count.value_or(
        opts.aperture_screen_count);
    opts.aperture_seed_basis =
        level_solver->aperture_seed_basis.value_or(opts.aperture_seed_basis);
    if (level_solver->aperture_infeasibility.has_value()) {
      opts.aperture_infeasibility =
          gtopt::require_enum<ApertureInfeasibilityMode>(
              "aperture_infeasibility", *level_solver->aperture_infeasibility);
    }
    opts.aperture_fcut_sharing = level_solver->aperture_fcut_sharing.value_or(
        opts.aperture_fcut_sharing);
    opts.aperture_fcut_after_drops =
        level_solver->aperture_fcut_after_drops.value_or(
            opts.aperture_fcut_after_drops);
    opts.aperture_fcut_reduced_iterations =
        level_solver->aperture_fcut_reduced_iterations.value_or(
            opts.aperture_fcut_reduced_iterations);
    if (level_solver->aperture_timeout_retry.has_value()) {
      opts.aperture_timeout_retry = gtopt::require_enum<ApertureTimeoutRetry>(
          "aperture_timeout_retry", *level_solver->aperture_timeout_retry);
    }
    opts.aperture_timeout_barrier_factor =
        level_solver->aperture_timeout_barrier_factor.value_or(
            opts.aperture_timeout_barrier_factor);
    opts.aperture_barrier_after_timeouts =
        level_solver->aperture_barrier_after_timeouts.value_or(
            opts.aperture_barrier_after_timeouts);
    opts.aperture_timeout_floor = level_solver->aperture_timeout_floor.value_or(
        opts.aperture_timeout_floor);
    opts.aperture_barrier_reset = level_solver->aperture_barrier_reset.value_or(
        opts.aperture_barrier_reset);
    opts.min_iterations =
        level_solver->min_iterations.value_or(opts.min_iterations);
    opts.convergence_tol =
        level_solver->convergence_tol.value_or(opts.convergence_tol);
    opts.stationary_tol =
        level_solver->stationary_tol.value_or(opts.stationary_tol);
    opts.stationary_lb_tol =
        level_solver->stationary_lb_tol.value_or(opts.stationary_lb_tol);
    opts.stationary_stop_with_fcuts =
        level_solver->stationary_stop_with_fcuts.value_or(
            opts.stationary_stop_with_fcuts);
    opts.stationary_window =
        level_solver->stationary_window.value_or(opts.stationary_window);
    if (level_solver->stationary_bound.has_value()) {
      opts.stationary_bound = gtopt::require_enum<StationaryBound>(
          "stationary_bound", *level_solver->stationary_bound);
    }
    if (level_solver->stationary_ub_best_filter.has_value()) {
      opts.stationary_ub_best_filter = gtopt::require_enum<UbBestFilter>(
          "stationary_ub_best_filter",
          *level_solver->stationary_ub_best_filter);
      opts.stationary_ub_best_filter_user_set = true;
    }
    opts.stationary_ub_best_max_gap =
        level_solver->stationary_ub_best_max_gap.value_or(
            opts.stationary_ub_best_max_gap);
    if (level_solver->stationary_window_scope.has_value()) {
      opts.stationary_window_scope = gtopt::require_enum<StationaryWindowScope>(
          "stationary_window_scope", *level_solver->stationary_window_scope);
    }
    if (level_solver->shared_root_phase.has_value()) {
      opts.shared_root_phase = gtopt::require_enum<SharedRootPhase>(
          "shared_root_phase", *level_solver->shared_root_phase);
    }
    if (level_solver->elastic_mode.has_value()) {
      opts.elastic_filter_mode = gtopt::require_enum<ElasticFilterMode>(
          "elastic_mode", *level_solver->elastic_mode);
    }
    opts.elastic_penalty =
        level_solver->elastic_penalty.value_or(opts.elastic_penalty);
    opts.algorithm_switch_iteration =
        level_solver->algorithm_switch_iteration.value_or(
            opts.algorithm_switch_iteration);
    if (level_solver->algorithm_after_switch.has_value()) {
      opts.algorithm_after_switch = gtopt::require_enum<LPAlgo>(
          "algorithm_after_switch", *level_solver->algorithm_after_switch);
    }
    // Per-level solver options: the level's optional fields win over the
    // base (already pre-merged with the global solver_options).
    CascadeLevelMethod::merge_solver_opts(opts.forward_solver_options,
                                          level_solver->forward_solver_options);
    CascadeLevelMethod::merge_solver_opts(
        opts.backward_solver_options, level_solver->backward_solver_options);
    // A level with its own `cuts_input_file` (even "") does not get the
    // base one: the cascade loads the level file itself (step 4b).
    if (level_solver->cuts_input_file.has_value()) {
      opts.cuts_input_file.clear();
    }
  }

  // Forward-only level: the level's `simulation_mode`,
  // else the cascade-wide one.  Same effect as the global
  // `sddp_options.simulation_mode` on the SDDP options (no training, no
  // per-iteration / simulation cut saving); the level still inherits and
  // loads cuts and runs its simulation pass.
  if (level_simulation_mode(cs, level_solver)) {
    opts.max_iterations = 0;
    opts.save_per_iteration = false;
    opts.save_simulation_cuts = false;
  }

  // Cap max_iterations to the remaining global budget
  if (remaining_budget >= 0) {
    opts.max_iterations = std::min(opts.max_iterations, remaining_budget);
  }

  return opts;
}

auto CascadePlanningMethod::level_fingerprint(const CascadeLevel& level,
                                              std::size_t level_index) const
    -> CascadeLevelFingerprint
{
  // The level's own cap: no global budget (it changes from run to run).
  // Pass the level index so the conditional level-0 iteration default
  // is fingerprinted too (a checkpoint from before the default sees a
  // changed cap and re-enters the level for further training).
  const auto opts = build_level_sddp_opts(level.sddp_options, -1, level_index);
  return CascadeLevelFingerprint {
      .max_iterations = opts.max_iterations,
      .min_iterations = opts.min_iterations,
      .convergence_tol = opts.convergence_tol,
      .stationary_tol = opts.stationary_tol,
      .stationary_window = opts.stationary_window,
      .stationary_lb_tol = opts.stationary_lb_tol,
      .stationary_stop_with_fcuts = opts.stationary_stop_with_fcuts,
      .simulation_mode = level_simulation_mode(m_cascade_opts_.sddp_options,
                                               level.sddp_options),
  };
}

// ─── Clone Planning with LP overrides ───────────────────────────────────────
//
// `resolve_system_file` / `load_system_from_file` now live in
// `gtopt/system_file_loader.hpp` (shared with the SDDP aperture-system
// feature).  The cascade `system_file` path keeps using the system-only
// loader; its own `model_options` overlay remains authoritative.

auto CascadePlanningMethod::clone_planning_with_overrides(
    const Planning& source, const ModelOptions& model_opts) -> Planning
{
  Planning copy = source;

  copy.options.model_options = model_opts;
  return copy;
}

// ─── Clear all cuts ─────────────────────────────────────────────────────────

void CascadePlanningMethod::clear_all_cuts(PlanningLP& planning_lp,
                                           const SDDPMethod& solver)
{
  int total_removed = 0;

  for (auto&& [scene, _sc] :
       enumerate<SceneIndex>(planning_lp.simulation().scenes()))
  {
    const auto& states = solver.phase_states(scene);

    for (auto&& [phase, _ph] :
         enumerate<PhaseIndex>(planning_lp.simulation().phases()))
    {
      auto& li = planning_lp.system(scene, phase).linear_interface();
      const auto base = static_cast<int>(states[phase].base_nrows);
      const auto current = li.get_numrows();

      if (current > base) {
        auto indices = std::ranges::to<std::vector>(iota_range(base, current));
        li.delete_rows(indices);
        // Drop the rows from the replay journal too, or a released
        // cell's next reconstruct replays the deleted cuts.
        li.record_cut_deletion(indices);
        total_removed += current - base;
      }
    }
  }

  SPDLOG_INFO("Cascade: cleared {} cut rows from LPs", total_removed);
}

// ─── Nonanticipative merge vs cascade levels ────────────────────────────────

auto CascadePlanningMethod::validate_nonanticipative_levels(
    const SimulationLP& sim, int remaining_budget) const -> std::optional<Error>
{
  const auto& merge = sim.scene_merge();
  if (!merge.has_value()) {
    return std::nullopt;
  }
  for (std::size_t i = 0; i < m_cascade_opts_.level_array.size(); ++i) {
    const auto& level = m_cascade_opts_.level_array[i];
    if (!level.active.value_or(true)) {
      continue;
    }
    const auto level_name = level.name.value_or(as_label("level", i));
    const auto opts =
        build_level_sddp_opts(level.sddp_options, remaining_budget, i);
    if (auto err = validate_nonanticipative_sddp(sim, opts)) {
      err->message = std::format("cascade level '{}' (level_array[{}]): {}",
                                 level_name,
                                 i,
                                 err->message);
      return err;
    }
    if (i > 0 && level.transition && inherits_cuts(*level.transition)) {
      return Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "cascade level '{}' (level_array[{}]): decision_variable "
              "'{}': `nonanticipative: true` merges {} scenes into one LP "
              "scene, which is incompatible with "
              "transition.inherit_optimality_cuts = {} / "
              "inherit_feasibility_cuts = {} — inherited cuts are "
              "stored per (class, variable, uid) without the scenario and "
              "cannot address the per-scenario state columns of the merged "
              "scene (not supported; set both to 0 or drop the flag)",
              level_name,
              i,
              merge->variables.front(),
              merge->original_scenes.size(),
              inherit_opt_mode(*level.transition),
              inherit_feas_mode(*level.transition)),
      };
    }
  }
  return std::nullopt;
}

// ─── Scenes with several scenarios vs cascade levels ────────────────────────

auto CascadePlanningMethod::validate_multi_scenario_levels(
    const SimulationLP& sim,
    std::size_t first_level,
    int remaining_budget) const -> std::optional<Error>
{
  if (!find_per_scenario_state_scene(sim).has_value()) {
    return std::nullopt;
  }
  const auto& levels = m_cascade_opts_.level_array;
  bool has_previous = false;
  for (std::size_t i = 0; i < levels.size(); ++i) {
    const auto& level = levels[i];
    if (!level.active.value_or(true)) {
      continue;
    }
    const bool inherits =
        has_previous && level.transition && inherits_cuts(*level.transition);
    has_previous = true;
    if (i < first_level) {
      continue;
    }
    const auto where = std::format("cascade level '{}' (level_array[{}])",
                                   level.name.value_or(as_label("level", i)),
                                   i);
    if (inherits) {
      auto err = multi_scenario_cut_load_error(
          sim,
          std::format("{}: transition.inherit_optimality_cuts = {} / "
                      "inherit_feasibility_cuts = {}",
                      where,
                      inherit_opt_mode(*level.transition),
                      inherit_feas_mode(*level.transition)));
      if (err) {
        err->message += "; or set both to 0 to solve the level without them";
      }
      return err;
    }
    const auto level_file = level.sddp_options
        ? level.sddp_options->cuts_input_file.value_or("")
        : std::string {};
    if (!level_file.empty()) {
      return multi_scenario_cut_load_error(
          sim, std::format("{}: cuts_input_file '{}'", where, level_file));
    }
    if (auto err = multi_scenario_hot_start_error(
            sim,
            build_level_sddp_opts(level.sddp_options, remaining_budget, i)))
    {
      err->message = std::format("{}: {}", where, err->message);
      return err;
    }
  }
  return std::nullopt;
}

// ─── Main solve orchestration ───────────────────────────────────────────────

/// `cascade_levels.csv` (one row per finished level) as a `CsvTable`.
CsvTable cascade_levels_csv_table(const std::vector<CascadeLevelStats>& stats)
{
  CsvTable table {{
      {.name = "level", .kind = CsvKind::number},
      {.name = "name", .kind = CsvKind::text},
      {.name = "iterations", .kind = CsvKind::number},
      {.name = "lower_bound", .kind = CsvKind::number},
      {.name = "upper_bound", .kind = CsvKind::number},
      {.name = "gap", .kind = CsvKind::number},
      {.name = "converged", .kind = CsvKind::number},
      {.name = "cuts_added", .kind = CsvKind::number},
      {.name = "elapsed_s", .kind = CsvKind::number},
      {.name = "aperture_solves", .kind = CsvKind::number},
      {.name = "aperture_infeasible", .kind = CsvKind::number},
      {.name = "aperture_failed", .kind = CsvKind::number},
      {.name = "aperture_dropped_last_iteration", .kind = CsvKind::number},
      {.name = "aperture_fcuts_last_iteration", .kind = CsvKind::number},
      {.name = "inherited_installed", .kind = CsvKind::number},
      {.name = "inherited_lost", .kind = CsvKind::number},
      {.name = "inherited_coeffs_unmapped", .kind = CsvKind::number},
      {.name = "inherited_lb_check_failed", .kind = CsvKind::number},
      {.name = "inherited_purged", .kind = CsvKind::number},
  }};
  for (const auto& [i, ls] : gtopt::compat::enumerate(stats)) {
    table.add_row({
        std::format("{}", i),
        ls.name,
        std::format("{}", ls.iterations),
        std::format("{:.17g}", ls.lower_bound),
        std::format("{:.17g}", ls.upper_bound),
        std::format("{:.17g}", ls.gap),
        ls.converged ? "1" : "0",
        std::format("{}", ls.cuts_added),
        std::format("{:.3f}", ls.elapsed_s),
        std::format("{}", ls.apertures.solves),
        std::format("{}", ls.apertures.infeasible),
        std::format("{}", ls.apertures.failed),
        std::format("{}", ls.apertures.dropped_in_last_iteration),
        std::format("{}", ls.apertures.fcuts_in_last_iteration()),
        std::format("{}", ls.inherited.installed),
        std::format("{}", ls.inherited.lost),
        std::format("{}", ls.inherited.coeffs_unmapped),
        ls.inherited.lb_check_failed ? "1" : "0",
        ls.inherited.purged ? "1" : "0",
    });
  }
  return table;
}

namespace
{

[[nodiscard]] std::optional<double> finite_or_none(double v) noexcept
{
  return std::isfinite(v) ? std::optional<double> {v} : std::nullopt;
}

/// `inherited_cuts` object of `level_summary.json` (`null` when the
/// level inherited nothing).
[[nodiscard]] auto inherited_cuts_file(const InheritedCutStats& s)
    -> std::optional<cascade_summary_detail::InheritedCutsFile>
{
  if (!s.loaded) {
    return std::nullopt;
  }
  return cascade_summary_detail::InheritedCutsFile {
      .rows_read = s.rows_read,
      .installed = s.installed,
      .lost = s.lost,
      .lost_fraction = finite_or_none(s.lost_fraction),
      .coeffs_total = s.coeffs_total,
      .coeffs_identity = s.coeffs_identity,
      .coeffs_by_name = s.coeffs_by_name,
      .coeffs_mapped = s.coeffs_mapped,
      .coeffs_unmapped = s.coeffs_unmapped,
      .alpha_remapped = s.alpha_remapped,
      .key_mismatches = s.key_mismatches,
      .first_lower_bound = finite_or_none(s.first_lower_bound),
      .first_upper_bound = finite_or_none(s.first_upper_bound),
      .lb_check_failed = s.lb_check_failed,
      .purged = s.purged,
  };
}

/// Write `<dir>/level_summary.json` for one finished cascade level
/// (daw_json_link: user strings are escaped by the library).
void write_level_summary_json(const std::filesystem::path& dir,
                              const CascadeLevelStats& ls,
                              std::size_t level_idx,
                              std::string_view system_file)
{
  const cascade_summary_detail::LevelSummaryFile summary {
      .level = level_idx,
      .name = ls.name,
      .system_file = std::string {system_file},
      .iterations = ls.iterations,
      .lower_bound = finite_or_none(ls.lower_bound),
      .upper_bound = finite_or_none(ls.upper_bound),
      .gap = finite_or_none(ls.gap),
      .converged = ls.converged,
      .cuts_added = ls.cuts_added,
      .elapsed_s = finite_or_none(ls.elapsed_s),
      .inherited_cuts = inherited_cuts_file(ls.inherited),
  };
  std::string json;
  try {
    namespace opts = daw::json::options;
    json = gtopt::to_json_text(
        summary,
        "cascade summary",
        opts::output_flags<opts::SerializationFormat::Pretty,
                           opts::IndentationType::Space2>);
  } catch (const std::exception& e) {
    SPDLOG_WARN("Cascade: cannot serialise level_summary.json: {}", e.what());
    return;
  }
  json += '\n';
  // Atomic (unique temporary, fsync, rename): a full disk never leaves a
  // truncated summary, and a failure is recorded, not lost
  //.
  if (auto written = write_file_atomic(dir / "level_summary.json", json);
      !written)
  {
    record_output_write_failure("level_summary.json", written.error());
  }
}

/// (Re)write `<dir>/cascade_levels.csv` with one row per finished level.
void write_cascade_levels_csv(const std::filesystem::path& dir,
                              const std::vector<CascadeLevelStats>& stats)
{
  std::error_code ec;
  sandbox_create_directories(dir, ec);
  const auto table = cascade_levels_csv_table(stats);
  if (auto written = table.write(dir / "cascade_levels.csv"); !written) {
    SPDLOG_WARN("Cascade: cannot write cascade_levels.csv: {}",
                written.error());
  }
}

/// Every (scene, phase) cell of @p lp recorded what a
/// `demand_loss_estimate` needs.
[[nodiscard]] bool has_demand_loss_plans(const PlanningLP& lp)
{
  return !lp.systems().empty()
      && std::ranges::all_of(
          lp.systems(),
          [](const auto& scene)
          {
            return std::ranges::all_of(
                scene,
                [](const SystemLP& system)
                { return system.demand_loss_plan() != nullptr; });
          });
}

/// `demand_loss_estimate_<level dir>.csv`: the factors of one level.
[[nodiscard]] std::string demand_loss_file_name(std::string_view level_dir)
{
  return std::format("demand_loss_estimate_{}.csv", level_dir);
}

/// Write the factors of a level to @p path (a WARNING on failure).
void write_demand_loss_estimate(const DemandLossEstimate& estimate,
                                const std::filesystem::path& path,
                                std::string_view level_name)
{
  std::error_code ec;
  if (path.has_parent_path()) {
    sandbox_create_directories(path.parent_path(), ec);
  }
  if (auto written = estimate.write_csv(path); !written) {
    SPDLOG_WARN("Cascade [{}]: cannot write the demand loss estimate '{}': {}",
                level_name,
                path.string(),
                written.error());
  }
}

/// The analytic line losses of the level @p lp just solved: every cell
/// captured in its last forward (or simulation) pass.
[[nodiscard]] DemandLossEstimate collect_demand_losses(const PlanningLP& lp)
{
  DemandLossEstimate estimate;
  for (const auto& scene_systems : lp.systems()) {
    for (const auto& system : scene_systems) {
      estimate.add(system.demand_loss_cells());
    }
  }
  return estimate;
}

/// Lines of @p system that get a loss model under @p options (a level with
/// any of them already books its losses).
[[nodiscard]] std::size_t count_lossy_lines(const System& system,
                                            const PlanningOptions& options)
{
  const PlanningOptionsLP opts {options};
  if (opts.use_single_bus()) {
    return 0;
  }
  const auto positive = [](const auto& field)
  {
    if (!field) {
      return false;
    }
    const auto* scalar = std::get_if<Real>(&*field);
    return scalar == nullptr || *scalar > 0.0;
  };
  return static_cast<std::size_t>(std::ranges::count_if(
      system.line_array,
      [&](const Line& line)
      {
        return (positive(line.resistance) || positive(line.lossfactor))
            && line_losses::resolve_mode(line, opts, /*has_expansion=*/false)
            != LineLossesMode::none;
      }));
}

/// The estimate of the previous level as level @p level_name applies it
/// (its scale, logged); null when it does not apply: no previous level, no
/// line flows, or a level whose own lines model losses.
[[nodiscard]] std::shared_ptr<const DemandLossEstimate>
resolve_demand_loss_estimate(const std::optional<DemandLossEstimate>& previous,
                             double scale,
                             const Planning& planning,
                             std::string_view level_name)
{
  if (!previous || previous->empty() || !previous->has_flows()) {
    SPDLOG_WARN(
        "Cascade [{}]: demand_loss_estimate = previous_level, but {}: the "
        "loss factor is 0",
        level_name,
        !previous || previous->empty()
            ? "no previous level was solved with a forward pass"
            : "the previous level has no line flows (single bus)");
    return nullptr;
  }
  if (const auto lossy = count_lossy_lines(planning.system, planning.options);
      lossy > 0)
  {
    SPDLOG_WARN(
        "Cascade [{}]: demand_loss_estimate = previous_level IGNORED: {} "
        "line(s) of this level model their own losses and the losses would "
        "count twice.  Set use_line_losses = false (with "
        "line_losses_override = true when lines carry their own setting) or "
        "drop the estimate",
        level_name,
        lossy);
    return nullptr;
  }
  auto estimate =
      std::make_shared<const DemandLossEstimate>(previous->with_scale(scale));
  // A lossless transport level (no Kirchhoff rows) may circulate power
  // around a mesh loop up to the line limits at no cost, and R·f² then
  // counts flows that serve nobody.  Checked before the user's scale.
  constexpr double max_plausible_factor = 0.10;
  if (const double raw = previous->with_scale(1.0).summary().max;
      raw > max_plausible_factor)
  {
    SPDLOG_WARN(
        "Cascade [{}]: the analytic losses of the previous level reach "
        "{:.1f} % of the demand (more than {:.0f} %), which is not "
        "plausible for a transmission network: its lossless flows probably "
        "circulate around loops at zero cost.  Give the lines a small "
        "tcost, or take the estimate from a level with use_kirchhoff = true",
        level_name,
        100.0 * raw,
        100.0 * max_plausible_factor);
  }
  const auto own = std::ranges::count_if(planning.system.demand_array,
                                         [](const Demand& d)
                                         { return d.lossfactor.has_value(); });
  const auto s = estimate->summary();
  SPDLOG_INFO(
      "Cascade [{}]: demand loss estimate from the previous level's line "
      "flows (scale {}): mean {:.3f} %, min {:.3f} %, max {:.3f} % of the "
      "demand, over {} block(s); battery-charge and pump loads excluded{}",
      level_name,
      estimate->scale(),
      100.0 * s.mean,
      100.0 * s.min,
      100.0 * s.max,
      estimate->entries().size(),
      own > 0
          ? std::format("; added to the own lossfactor of {} demand(s)", own)
          : std::string {});
  return estimate;
}

/// Create a fresh private (0700) directory `<parent>/gtopt_cascade_XXXXXX`
/// with mkdtemp(3).  The name is unpredictable and creation is atomic, so a
/// pre-planted file or symlink cannot be reused.  Returns an empty path on
/// failure.
[[nodiscard]] std::filesystem::path make_private_temp_dir(
    const std::filesystem::path& parent)
{
  std::error_code ec;
  std::filesystem::create_directories(parent, ec);
  // The pid in the name lets the start-up sweep (fio::sweep_stale) remove
  // the directory of a run that died without cleaning up (SIGKILL).
  auto templ =
      (parent / std::format("gtopt_cascade_{}_XXXXXX", ::getpid())).string();
  if (::mkdtemp(templ.data()) == nullptr) {
    const int err = errno;
    SPDLOG_WARN("Cascade: cannot create a private temp directory in {}: {}",
                parent.string(),
                std::error_code {err, std::generic_category()}.message());
    return {};
  }
  // removed on every exit path (temp_registry.hpp)
  temp_registry::track(templ, temp_registry::TempKind::directory);
  return std::filesystem::path {templ};
}

/// Removes the cascade's private temp directory when solve() returns.
class CascadeTempDirCleanup
{
public:
  explicit CascadeTempDirCleanup(std::filesystem::path& dir) noexcept
      : m_dir_(dir)
  {
  }
  ~CascadeTempDirCleanup() noexcept
  {
    if (!m_dir_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(m_dir_, ec);
      temp_registry::untrack(m_dir_);
      m_dir_.clear();
    }
  }
  CascadeTempDirCleanup(const CascadeTempDirCleanup&) = delete;
  CascadeTempDirCleanup(CascadeTempDirCleanup&&) = delete;
  auto operator=(const CascadeTempDirCleanup&)
      -> CascadeTempDirCleanup& = delete;
  auto operator=(CascadeTempDirCleanup&&) -> CascadeTempDirCleanup& = delete;

private:
  std::filesystem::path& m_dir_;
};

/// Wipes the cascade's per-run seal key when solve() returns.
class CascadeSealKeyReset
{
public:
  explicit CascadeSealKeyReset(std::optional<CutSealKey>& key) noexcept
      : m_key_(key)
  {
  }
  ~CascadeSealKeyReset() noexcept { m_key_.reset(); }
  CascadeSealKeyReset(const CascadeSealKeyReset&) = delete;
  CascadeSealKeyReset(CascadeSealKeyReset&&) = delete;
  auto operator=(const CascadeSealKeyReset&) -> CascadeSealKeyReset& = delete;
  auto operator=(CascadeSealKeyReset&&) -> CascadeSealKeyReset& = delete;

private:
  std::optional<CutSealKey>& m_key_;
};

}  // namespace

bool CascadePlanningMethod::is_owned_temp_file(const std::string& path) const
{
  if (m_tmp_dir_.empty() || path.empty()) {
    return false;
  }
  return std::filesystem::path {path}.parent_path() == m_tmp_dir_;
}

// NOLINTNEXTLINE(readability-function-size)
auto CascadePlanningMethod::solve(PlanningLP& planning_lp,
                                  const SolverOptions& opts)
    -> std::expected<int, Error>
{
  // Per-level output routing (`cascade_options.write_level_outputs`):
  // capture the caller's output directory once — the caller LP's own
  // directory is temporarily redirected while it serves as an
  // intermediate level and restored afterwards.
  const bool write_levels = m_cascade_opts_.write_level_outputs.value_or(
      PlanningOptionsLP::default_cascade_write_level_outputs);
  const std::filesystem::path base_output_dir {
      std::string(planning_lp.options().output_directory()),
  };
  // Private temp dir for level-to-level cut files: created on first use
  // (see below), removed when solve() returns.
  const CascadeTempDirCleanup tmp_dir_cleanup {m_tmp_dir_};
  // Per-run ephemeral HMAC key + run id for the level-to-level cut files:
  // in memory only, wiped when solve() returns.
  const auto& integrity = planning_lp.planning().options.integrity_options;
  if (integrity.cascade_cut_seal.value_or(
          DefaultRef<Bool> {"integrity", "cascade-cut-seal"}))
  {
    // digest kind (`cascade_cut_seal_digest`): `file` (default, keyed
    // BLAKE2b of the bytes in a 0600 sidecar) or `rows` (row digest +
    // HMAC in the Parquet metadata); an unknown name is an error.
    const auto digest = gtopt::require_enum<CutSealDigest>(
        "integrity_options.cascade_cut_seal_digest",
        integrity.cascade_cut_seal_digest.value_or(DefaultRef<std::string> {
            "integrity",
            "cascade-cut-seal-digest",
        }));
    m_seal_key_ = CutSealKey::generate(digest);
  } else {
    m_seal_key_.reset();
  }
  const CascadeSealKeyReset seal_key_reset {m_seal_key_};
  PlanningLP* current_lp = nullptr;
  // One arrow-index cache shared across every per-level PlanningLP so the
  // (cname, fname, uid) -> (Stage, Block) input index is built once for the
  // whole cascade and reused, instead of rebuilt cold each level (each level
  // owns a fresh SimulationLP by value, so the per-run index-cache fix would
  // otherwise be scoped to a single level).  Seeded by the first level that
  // builds, then handed to every subsequent level's constructor.  Levels
  // build sequentially, so there is no cross-level concurrency on the cache.
  std::shared_ptr<ArrowIndexCache> shared_index_cache;
  std::unique_ptr<SDDPMethod> current_solver;
  ModelOptions prev_effective_model = m_cascade_opts_.model_options;
  // Cascade base for `model_options_inherit = base` levels, and the
  // level that last set each option (named in the inherited-override
  // warning of cumulative levels).
  const ModelOptions& base_model = m_cascade_opts_.model_options;
  std::map<std::string, std::string, std::less<>> model_option_origin;
  // Validate every level's inheritance mode up front, so a typo fails
  // before level 0 solves rather than hours later.
  for (const auto& [i, lvl] :
       gtopt::compat::enumerate(m_cascade_opts_.level_array))
  {
    if (auto err = cascade_level_name_error(lvl, static_cast<std::size_t>(i))) {
      throw std::invalid_argument(*err);
    }
    std::ignore = resolve_model_options_inherit(lvl, m_cascade_opts_);
    if (lvl.transition && lvl.transition->inherit_cuts_missing_key) {
      std::ignore = gtopt::require_enum<CutMissingKeyMode>(
          "inherit_cuts_missing_key",
          *lvl.transition->inherit_cuts_missing_key);
    }
    std::ignore = cascade_lb_failed_mode(lvl.transition);
    if (lvl.transition && lvl.transition->demand_loss_estimate) {
      std::ignore = gtopt::require_enum<DemandLossEstimateMode>(
          "demand_loss_estimate", *lvl.transition->demand_loss_estimate);
    }
    // A level's own cut file must exist before level 0 solves.
    if (const auto file = lvl.sddp_options
            ? lvl.sddp_options->cuts_input_file.value_or("")
            : std::string {};
        lvl.active.value_or(true) && !file.empty())
    {
      const auto path = resolve_future_cost_path(planning_lp, file);
      if (!std::filesystem::exists(path)) {
        return std::unexpected(Error {
            .code = ErrorCode::FileIOError,
            .message = std::format(
                "cascade level_array[{}]: sddp_options.cuts_input_file "
                "'{}' not found (resolved to '{}')",
                i,
                file,
                path),
        });
      }
    }
  }
  // Effective model options of @p lvl (cumulative or base), advancing the
  // cumulative state.  With @p warn, a cumulative level names every
  // option it inherits from an earlier level's override (the silent
  // "lossless level makes the final MIP lossless" trap).
  // A level that sets `use_line_losses = true` without a mode is not
  // defeated by an inherited `line_losses_mode = "none"`:
  // the repaired options are also what a later cumulative level inherits.
  // @p log_trap: say so (false while replaying levels done on --recover).
  const auto advance_model = [&](const CascadeLevel& lvl,
                                 std::string_view lvl_name,
                                 bool warn,
                                 bool log_trap = true)
  {
    const auto mode = resolve_model_options_inherit(lvl, m_cascade_opts_);
    if (warn && mode == ModelOptionsInherit::cumulative) {
      const auto inherited = inherited_model_options(
          base_model, prev_effective_model, lvl.model_options);
      if (!inherited.empty()) {
        std::string list;
        for (const auto& opt : inherited) {
          const auto origin = model_option_origin.find(opt.key);
          list += std::format("{}{}={} (from {}, base {})",
                              list.empty() ? "" : ", ",
                              opt.key,
                              opt.value,
                              origin != model_option_origin.end()
                                  ? origin->second
                                  : std::string {"an earlier level"},
                              opt.base_value);
        }
        SPDLOG_WARN(
            "Cascade [{}]: model_options inherited from earlier levels "
            "(model_options_inherit = cumulative): {}.  Restate them on "
            "this level or set model_options_inherit = base",
            lvl_name,
            list);
      }
    }
    auto effective = resolve_level_model_options(
        base_model, prev_effective_model, lvl.model_options, mode);
    if (lvl.model_options.has_value()) {
      effective = repair_inherited_line_loss_mode(
          *lvl.model_options, std::move(effective), lvl_name, log_trap);
    }
    if (lvl.model_options.has_value()) {
      for (const auto& key :
           model_option_values(*lvl.model_options) | std::views::keys)
      {
        model_option_origin.insert_or_assign(key, std::string {lvl_name});
      }
    }
    prev_effective_model = effective;
    return effective;
  };

  // Global iteration budget: cascade sddp_options.max_iterations applies
  // to the sum of all level iterations.  -1 means no global cap.
  const auto& cascade_max_iter = m_cascade_opts_.sddp_options.max_iterations;
  int remaining_budget = cascade_max_iter.has_value() ? *cascade_max_iter : -1;

  // Running iteration index at which the NEXT level should start.
  // Fed into each level's SDDPOptions::iteration_offset_hint so that level
  // N's iteration indices start strictly past level N-1's — giving every
  // level a disjoint range in m_cut_store_ (no collisions on
  // save_cuts_for_iteration) and a globally monotonic `[i{}]` in logs.
  IterationIndex global_iter_index {};

  SPDLOG_INFO("Cascade: starting with {} levels (global budget={})",
              m_cascade_opts_.level_array.size(),
              remaining_budget);

  // Locate the LAST ACTIVE level — its SDDP sim pass keeps writing
  // per-cell outputs; every earlier active level skips its sim-pass
  // write_out (the cells would be overwritten anyway).  Returns
  // `size()` when every level is inactive (loop body below never
  // executes, so the value is irrelevant).
  const std::size_t last_active_level_idx = [&]
  {
    for (std::size_t i = m_cascade_opts_.level_array.size(); i-- > 0;) {
      if (m_cascade_opts_.level_array[i].active.value_or(true)) {
        return i;
      }
    }
    return m_cascade_opts_.level_array.size();
  }();

  // ── Cascade checkpoint / resume bookkeeping ──
  //
  // Sidecar `cascade_progress.json` next to the per-level cut directories
  // tracks which levels have finished.  When a previous run died mid-
  // cascade, `--recover` (= `recovery_mode != none`) loads this file,
  // identifies the first non-done level, and skips earlier ones by
  // reusing their persisted cuts — no LP rebuild for the completed prefix.
  const std::filesystem::path progress_path = [&] -> std::filesystem::path
  {
    if (m_base_opts_.cuts_output_file.empty()) {
      return {};  // no output dir → checkpointing disabled
    }
    return std::filesystem::path(m_base_opts_.cuts_output_file).parent_path()
        / "cascade_progress.json";
  }();
  const bool progress_enabled = !progress_path.empty();

  CascadeProgress progress;
  progress.run_id = std::format(
      "{}", std::chrono::system_clock::now().time_since_epoch().count());
  progress.levels.resize(m_cascade_opts_.level_array.size());
  for (std::size_t i = 0; i < m_cascade_opts_.level_array.size(); ++i) {
    auto& slot = progress.levels[i];
    slot.index = i;
    slot.name = std::string(
        m_cascade_opts_.level_array[i].name.value_or(as_label("level", i)));
  }

  std::size_t resume_idx = 0;
  std::string resume_inherited_cuts_file;  // → m_prev_cuts_file_
  const bool recovery_enabled =
      m_base_opts_.recovery_mode != RecoveryMode::none;
  if (recovery_enabled && progress_enabled
      && std::filesystem::exists(progress_path))
  {
    auto loaded = load_cascade_progress(progress_path);
    if (loaded.has_value()) {
      // Hydrate our in-memory progress with the persisted state, keyed by
      // index.  Levels added/removed since the previous run are simply
      // ignored: name+index drift is recovery's only safety net for now.
      for (const auto& lp : loaded->levels) {
        if (lp.index < progress.levels.size()
            && progress.levels[lp.index].name == lp.name)
        {
          auto& slot = progress.levels[lp.index];
          slot.status = lp.status;
          slot.converged = lp.converged;
          slot.iters = lp.iters;
          slot.global_iter_after = lp.global_iter_after;
          slot.cuts_file = lp.cuts_file;
          slot.options = lp.options;
        }
      }
      // A `done` level that ran with other stopping options than it has
      // now: `--set...max_iterations=0` on a finished
      // cascade means "simulate the last level again", a raised cap
      // "train it further".  Such a level is re-entered as an
      // interrupted one (its own cut checkpoint, `iteration_cap_base`),
      // unless `reenter_changed_levels = false`.  A checkpoint written
      // before the fingerprint cannot tell: it keeps the skip, with a
      // warning.
      const bool reenter = m_cascade_opts_.reenter_changed_levels.value_or(
          PlanningOptionsLP::default_cascade_reenter_changed_levels);
      bool legacy_warned = false;
      for (std::size_t i = 0; i < progress.levels.size(); ++i) {
        auto& slot = progress.levels[i];
        const auto& cfg = m_cascade_opts_.level_array[i];
        if (slot.status != CascadeLevelStatus::done
            || !cfg.active.value_or(true))
        {
          continue;
        }
        if (!slot.options.has_value()) {
          if (!legacy_warned) {
            SPDLOG_WARN(
                "Cascade --recover: checkpoint '{}' has no level options "
                "(written by an older gtopt): a changed max_iterations / "
                "simulation_mode / stopping option of a done level cannot be "
                "detected, done levels are skipped",
                progress_path.string());
            legacy_warned = true;
          }
          continue;
        }
        const auto now = level_fingerprint(cfg, i);
        if (*slot.options == now) {
          continue;
        }
        const auto change = describe_fingerprint_change(*slot.options, now);
        if (!reenter) {
          SPDLOG_WARN(
              "Cascade [{}]: options changed since the checkpoint ({}); "
              "skipped as done (cascade_options.reenter_changed_levels = "
              "false)",
              slot.name,
              change);
          continue;
        }
        SPDLOG_WARN(
            "Cascade [{}]: options changed since the checkpoint ({}); "
            "re-entering the done level with its own cuts",
            slot.name,
            change);
        slot.status = CascadeLevelStatus::in_progress;
        break;  // later levels re-run after it anyway
      }
      // First ACTIVE level that isn't `done`.  Inactive levels are
      // configured-out, never counted as a resume target — otherwise an
      // `[L0 done, L1 inactive, L2 done]` checkpoint would resume at L1,
      // fall through to the inactive-skip, and then re-solve L2 from
      // scratch.  If every active level is done, resume_idx == size() and
      // the loop below exits without doing any work.
      //
      // `last_done_idx` walks alongside: it's the most recent active+done
      // level whose cuts_file we should feed into the resume level's
      // transition.
      resume_idx = progress.levels.size();
      std::size_t last_done_idx = progress.levels.size();
      for (std::size_t i = 0; i < progress.levels.size(); ++i) {
        const auto& cfg = m_cascade_opts_.level_array[i];
        if (!cfg.active.value_or(true)) {
          continue;
        }
        if (progress.levels[i].status != CascadeLevelStatus::done) {
          resume_idx = i;
          break;
        }
        last_done_idx = i;
      }
      // Restore global_iter_index from the latest done level's checkpoint so
      // future cuts/iterations land past every iter the previous run
      // already consumed.
      if (last_done_idx < progress.levels.size()) {
        const auto& last_done = progress.levels[last_done_idx];
        if (last_done.global_iter_after >= 0) {
          global_iter_index = IterationIndex {last_done.global_iter_after};
        }
        if (!last_done.cuts_file.empty()
            && std::filesystem::exists(last_done.cuts_file))
        {
          resume_inherited_cuts_file = last_done.cuts_file;
        }
      }
      if (resume_idx >= progress.levels.size()) {
        SPDLOG_WARN(
            "Cascade --recover: all {} level(s) already complete in '{}' — "
            "no level is solved, no simulation runs and NO output is "
            "written; to simulate / write output again change the last "
            "level's options (e.g. --set cascade_options.level_array.N."
            "sddp_options.max_iterations=0) or remove the checkpoint",
            progress.levels.size(),
            progress_path.string());
      } else {
        SPDLOG_INFO(
            "Cascade --recover: resuming from level [{}] (index {}/{}), "
            "global_iter_index={}",
            progress.levels[resume_idx].name,
            resume_idx,
            progress.levels.size(),
            value_of(global_iter_index));
      }
    } else {
      SPDLOG_WARN(
          "Cascade --recover: progress file '{}' present but "
          "unreadable: {} — cold start",
          progress_path.string(),
          loaded.error().message);
    }
  } else if (recovery_enabled && progress_enabled) {
    SPDLOG_INFO("Cascade --recover: no checkpoint at '{}' — cold start",
                progress_path.string());
  }

  // Loop-scoped kappa carry-forward.  Captured BEFORE the per-level
  // ``current_solver.reset()`` at the end of each iteration, so the
  // next level can seed its solver's ``m_seed_max_kappa_`` with the
  // previous level's value — keeps the ``kappa=…`` clause in the iter
  // log alive across cascade levels even when CPLEX barrier without
  // crossover leaves the new level's LPs without a queryable basis.
  // Sentinel ``-1.0`` = "no observation yet" (first level).
  double carry_kappa = -1.0;

  // Carried last-N (UB, LB) pairs from the previous cascade level,
  // installed on each new ``SDDPMethod`` via :func:`seed_prior_bounds`.
  // Lets iter 1 of L1+ exercise a real ``stationary_window``-iter
  // lookback against the previous level's tail instead of the
  // no-lookback 1.0 sentinel (or a 1-iter degraded lookback when the
  // seed was a single point).  Oldest-first ordering: the last
  // element is the previous level's most recent iter.  Empty for L0
  // (no prior level).  See the setter docstring on ``SDDPMethod`` for
  // the convergence-safety pairing with ``min_iterations >= 2``.
  std::vector<SDDPMethod::PriorIterBounds> carry_bounds {};

  // Seed the per-level transition state from the recovered checkpoint so
  // the first resumed level (resume_idx) sees the same `m_prev_cuts_file_`
  // it would have seen in the original run.  No-op when resume_idx == 0
  // (cold start).
  if (!resume_inherited_cuts_file.empty()) {
    m_prev_cuts_file_ = std::move(resume_inherited_cuts_file);
  }

  // ── Nonanticipative scene merge: fail fast, before level 0 solves ──
  // Every level's effective SDDP options (incl. per-level aperture
  // overrides) and every cut transition are audited against the merged
  // scene of the caller's LP.  Levels that swap the system are re-checked
  // at their own start (their merge may differ).
  if (auto err = validate_nonanticipative_levels(planning_lp.simulation(),
                                                 remaining_budget))
  {
    return std::unexpected(std::move(*err));
  }
  bool prev_level_merged = false;
  // the level that last set `use_line_losses` (the loss-off guard;
  // empty: the global options, which warn on their own)
  std::string loss_off_source;
  // Portable, unique sub-directory name of each level (#988): the level
  // name with file-system-hostile characters replaced.
  const auto level_dirs = cascade_level_dir_names(m_cascade_opts_.level_array);
  // Analytic line losses of the previous active level, unscaled
  // (`transition.demand_loss_estimate` of the next one).  Also kept next to
  // cascade_progress.json, for a restart that skips the previous level.
  std::optional<DemandLossEstimate> prev_line_losses;
  const auto loss_checkpoint = [&](std::size_t idx)
  {
    return progress_path.parent_path() / demand_loss_file_name(level_dirs[idx]);
  };

  for (std::size_t level_idx = 0;
       level_idx < m_cascade_opts_.level_array.size();
       ++level_idx)
  {
    const auto& level = m_cascade_opts_.level_array[level_idx];
    const auto level_name = level.name.value_or(as_label("level", level_idx));

    // ── 0a. Skip already-completed level on --recover ──
    // Cuts were persisted by the previous run.  We rely on the disk
    // artifacts for the transition into the resume level: cut inheritance
    // points at the most recent done level's cuts file via
    // `m_prev_cuts_file_`.
    if (level_idx < resume_idx) {
      // Keep the cumulative model state in step with the original run.
      std::ignore =
          advance_model(level, level_name, /*warn=*/false, /*log_trap=*/false);
      if (level.model_options && level.model_options->use_line_losses) {
        loss_off_source = level_name;
      }
      SPDLOG_INFO(
          "Cascade [{}]: skipping (already complete in checkpoint, "
          "iters={}, converged={})",
          level_name,
          progress.levels[level_idx].iters,
          progress.levels[level_idx].converged ? "yes" : "no");
      continue;
    }

    // ── 0. Skip inactive level ──
    // `active = false` disables the level entirely: no LP build, no solve,
    // no state/cut production.  State and cut files left over from prior
    // active levels are preserved untouched so a later active level still
    // sees the latest upstream data.
    if (!level.active.value_or(true)) {
      SPDLOG_INFO("Cascade [{}]: inactive (active=false), skipping",
                  level_name);
      continue;
    }

    // ── 1. Build LP for each level ──
    // Intermediate/final levels always build a fresh LP to ensure clean
    // state (no leftover alpha variables from previous levels).  The
    // first level reuses the caller-supplied
    // PlanningLP when the caller's options already cover the level-0
    // effective model — the caller pre-merges cascade level-0 overrides in
    // build_solve_and_output(), so the initial LP is normally compatible.
    const auto effective_model =
        advance_model(level, level_name, /*warn=*/level_idx > 0);
    if (const auto err = cascade_inherited_loss_off(
            level_name,
            level.model_options.value_or(ModelOptions {}),
            effective_model,
            loss_off_source))
    {
      SPDLOG_ERROR("Cascade [{}]: {}", level_name, *err);
    }
    // (The inherited-losses trap is already repaired, with its WARN, in
    // advance_model, so a later cumulative level inherits the repair.)
    if (level.model_options && level.model_options->use_line_losses) {
      loss_off_source = level_name;
    }

    // The level's complete model options: the run's own options (NOT the
    // caller's level-0 pre-merge) ⊕ the level's effective
    // overrides.  An inherited top-level `line_losses_mode = "none"` does
    // not defeat a `use_line_losses = true` the cascade declared.
    const auto& caller_model = planning_lp.planning().options.model_options;
    auto level_model =
        planning_lp.cascade_base_model_options().value_or(caller_model);
    level_model.merge(effective_model);
    level_model = repair_inherited_line_loss_mode(
        effective_model, std::move(level_model), level_name, /*log=*/true);

    // A non-empty system_file always forces a fresh LP build for this
    // level — the network topology is being swapped wholesale, so the
    // caller's pre-built PlanningLP cannot be reused.
    const bool has_system_swap =
        level.system_file.has_value() && !level.system_file->empty();
    // `exclude_files` / `only_files`: the level's LP leaves out the
    // elements of some case files, so it is always built fresh too.
    const bool has_file_filter =
        !level.exclude_files.empty() || !level.only_files.empty();
    // A level `ampl` map changes param values of this level's system copy
    // (coefficients / rhs only, same columns and rows): built fresh.
    const bool has_level_ampl = level.ampl.has_value() && !level.ampl->empty();

    // `forward_scenes = 1`: the level keeps ONE representative scene
    // (the deterministic L0 of a cascade); its LP is always rebuilt.
    std::optional<std::size_t> forward_scene;
    if (level.sddp_options.has_value()
        && level.sddp_options->forward_scenes.has_value())
    {
      const auto& lso = *level.sddp_options;
      if (*lso.forward_scenes != 1) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format(
                "cascade level '{}': sddp_options.forward_scenes = {} is not "
                "supported (only 1: one representative scene; leave it "
                "unset for every scene)",
                level_name,
                *lso.forward_scenes),
        });
      }
      // The level's resolved selection (base -> cascade-wide -> level),
      // the same the level's backward pass uses.
      const auto sel = build_level_sddp_opts(level.sddp_options, -1, level_idx);
      forward_scene =
          cascade_forward_scene_position(planning_lp.planning().simulation,
                                         sel.num_apertures,
                                         sel.aperture_selection_mode,
                                         sel.aperture_quantile,
                                         &planning_lp.simulation());
    }

    // The next level serves this level's analytic line losses.
    const bool capture_losses = successor_wants_demand_loss_estimate(
        m_cascade_opts_.level_array, level_idx);

    // A deferred caller shell (`cascade_options.lazy_base_build`) has no
    // cells to reuse: the level builds its own LP below.  `covers` ignores
    // an unset mode, so the resolved loss mode is compared on its own.
    if (level_idx == 0 && !has_system_swap && !has_file_filter
        && !has_level_ampl && !forward_scene.has_value()
        && !planning_lp.cells_deferred() && caller_model.covers(level_model)
        && PlanningOptionsLP::line_losses_mode_of(caller_model)
            == PlanningOptionsLP::line_losses_mode_of(level_model)
        // a caller LP built without the loss plan cannot give the losses
        && (!capture_losses || has_demand_loss_plans(planning_lp)))
    {
      current_lp = &planning_lp;
      current_solver.reset();
      // Adopt the caller LP's (already-warm) index cache so downstream
      // fresh-built levels reuse it instead of rebuilding it cold.
      if (!shared_index_cache) {
        shared_index_cache = planning_lp.simulation().arrow_index_cache_ptr();
      }
      SPDLOG_INFO("Cascade [{}]: reusing caller PlanningLP", level_name);
    } else {
      auto modified_planning =
          clone_planning_with_overrides(planning_lp.planning(), level_model);
      modified_planning.options.capture_demand_losses = capture_losses;
      if (forward_scene.has_value()) {
        auto& scenes = modified_planning.simulation.scene_array;
        for (std::size_t i = 0; i < scenes.size(); ++i) {
          if (i != *forward_scene) {
            scenes[i].active = false;
          }
        }
        SPDLOG_INFO(
            "Cascade [{}]: forward_scenes = 1, solving scene uid={} only "
            "(forward pass on the selected aperture hydrology)",
            level_name,
            scenes[*forward_scene].uid);
      }

      if (has_system_swap) {
        const auto& input_dir =
            planning_lp.planning().options.input_directory.value_or(
                std::string {});
        // The loader runs the same post-load expansion as the main case
        // (`finish_loading_system`): the level file's
        // `user_constraint_file(s)` are parsed into user constraints under
        // the run's options.  They used to be dropped silently.
        auto loaded = load_system_with_model_options(
            *level.system_file, input_dir, modified_planning.options);
        modified_planning.system = std::move(loaded.system);
        SPDLOG_INFO(
            "Cascade level {}: loaded {} user constraints from {} PAMPL "
            "file(s)",
            level_name,
            loaded.summary.user_constraints,
            loaded.summary.constraint_files);
        SPDLOG_INFO(
            "Cascade [{}]: swapped system from '{}' "
            "({} buses, {} lines, {} generators, {} demands)",
            level_name,
            *level.system_file,
            modified_planning.system.bus_array.size(),
            modified_planning.system.line_array.size(),
            modified_planning.system.generator_array.size(),
            modified_planning.system.demand_array.size());
      }

      // ── Case-file filter (exclude_files / only_files) ──
      // On this level's own copy of the system only: the next level starts
      // again from the full case.
      if (has_file_filter) {
        auto filtered = apply_case_file_filter(
            modified_planning.system, level.exclude_files, level.only_files);
        if (!filtered) {
          return std::unexpected(Error {
              .code = ErrorCode::InvalidInput,
              .message = std::format(
                  "cascade level '{}': {}", level_name, filtered.error()),
          });
        }
        SPDLOG_INFO(
            "Cascade [{}]: {} {} -> {} element(s) left out of this level",
            level_name,
            level.exclude_files.empty() ? "only_files" : "exclude_files",
            std::ranges::to<std::string>(std::views::join_with(
                level.exclude_files.empty() ? level.only_files
                                            : level.exclude_files,
                std::string_view {", "})),
            filtered->total);
        for (const auto& line : format_case_file_filter_report(*filtered)) {
          SPDLOG_INFO("Cascade [{}]:   dropped {}", level_name, line);
        }
      }

      // ── PAMPL run-time options of this level (`level.ampl`) ──
      // After the file filter (a module it dropped is a warning), on this
      // level's copy only.  Values resolved at LP build pick them up; a
      // param folded at parse time is an error naming the use.
      // TODO(ampl tighten): a level override that relaxes the model can
      // make inherited cuts over-estimate; a `tighten up|down` attribute
      // would let this warn (docs/irrigation-agreements.md).
      if (has_level_ampl) {
        auto applied = apply_level_ampl_options(modified_planning.system,
                                                planning_lp.planning().system,
                                                *level.ampl,
                                                level_name);
        if (!applied) {
          return std::unexpected(Error {
              .code = ErrorCode::InvalidInput,
              .message = applied.error(),
          });
        }
        SPDLOG_INFO("Cascade [{}]: {} AMPL option(s) set for this level",
                    level_name,
                    *applied);
      }

      // ── Network losses served as demand ──
      // Attached to this level's own copy of the options only: the next
      // level starts again from the caller's planning, so it never gets
      // them.
      if (wants_demand_loss_estimate(level)) {
        const double scale = level.transition->demand_loss_scale.value_or(
            DefaultRef<Real> {"cascade", "demand-loss-scale"});
        // The level that produced the losses was done in a previous run.
        if (!prev_line_losses && level_idx == resume_idx
            && std::ranges::any_of(
                std::span(m_cascade_opts_.level_array).first(level_idx),
                [](const CascadeLevel& l) { return l.active.value_or(true); }))
        {
          auto loaded =
              DemandLossEstimate::load_csv(loss_checkpoint(level_idx), 1.0);
          if (!loaded) {
            return std::unexpected(Error {
                .code = loaded.error().code,
                .message = std::format(
                    "Cascade [{}]: resuming needs the losses of the previous "
                    "level: {}.  Restart without --recover / --hot-start, or "
                    "set transition.demand_loss_estimate = none",
                    level_name,
                    loaded.error().message),
            });
          }
          SPDLOG_INFO("Cascade [{}]: demand loss estimate restored from '{}'",
                      level_name,
                      loss_checkpoint(level_idx).string());
          prev_line_losses = std::move(*loaded);
        }
        auto estimate = resolve_demand_loss_estimate(
            prev_line_losses, scale, modified_planning, level_name);
        if (estimate) {
          const auto out_dir =
              write_levels && level_idx != last_active_level_idx
              ? base_output_dir / level_dirs[level_idx]
              : base_output_dir;
          write_demand_loss_estimate(
              *estimate,
              out_dir / demand_loss_file_name(level_dirs[level_idx]),
              level_name);
        }
        modified_planning.options.demand_loss_estimate = std::move(estimate);
      }

      // State variable transfer uses structured keys — no LP names needed.
      // Pass the shared arrow-index cache so this level's per-cell builds
      // reuse the warm (Stage, Block) index instead of rebuilding it cold;
      // seed the cache from this level when it is the first to build.
      // Inherit the caller's full LP build options (solver, eps, LP names
      // for lp_file / lp_debug / lp_error, compute_stats, equilibration,
      // …).  An empty LpMatrixOptions{} here silently dropped them all on
      // every rebuilt level; equilibration left unset still resolves from
      // the level's own model_options (SystemLP::create_lp).
      const auto& level_flat_opts = planning_lp.flat_options();
      auto new_lp = std::make_unique<PlanningLP>(
          std::move(modified_planning), level_flat_opts, shared_index_cache);
      if (!shared_index_cache) {
        shared_index_cache = new_lp->simulation().arrow_index_cache_ptr();
      }
      current_lp = new_lp.get();
      m_owned_lps_.push_back(std::move(new_lp));
      current_solver.reset();

      SPDLOG_INFO("Cascade [{}]: built new PlanningLP", level_name);
    }

    // Intermediate level with its own output set → route every write
    // (sim-pass cells, write_out, cuts) into `<output>/<level name>/`.
    // The last active level always writes to the base directory.
    const bool write_this_level =
        write_levels && level_idx != last_active_level_idx;
    const auto level_output_dir = base_output_dir / level_dirs[level_idx];
    if (write_levels) {
      current_lp->set_output_directory(write_this_level
                                           ? level_output_dir.string()
                                           : base_output_dir.string());
      if (write_this_level) {
        sandbox_create_directories_or_throw(level_output_dir);
        SPDLOG_INFO("Cascade [{}]: level output -> {}",
                    level_name,
                    level_output_dir.string());
      }
    }

    // ── 3. Build SDDPOptions and create solver ──
    auto level_opts =
        build_level_sddp_opts(level.sddp_options, remaining_budget, level_idx);
    // The accepted elastic repair is priced at THIS level's VOLL (a level
    // may override `demand_fail_cost` or swap in another system), the
    // same `elastic_voll()` its elastic slacks use.
    level_opts.forward_accept_price = current_lp->options().elastic_voll();
    if (!level_opts.cuts_input_file.empty()
        && level_opts.recovery_mode >= RecoveryMode::cuts
        && cut_file_inherited(m_cascade_opts_.level_array,
                              level_idx,
                              m_base_opts_,
                              level_opts.cuts_input_file))
    {
      SPDLOG_INFO(
          "Cascade [{}]: base cuts_input_file '{}' not reloaded (its cuts "
          "are inherited from the previous level)",
          level_name,
          level_opts.cuts_input_file);
      level_opts.cuts_input_file.clear();
    }
    if (has_system_swap && !level_opts.cuts_input_file.empty()
        && level_opts.recovery_mode >= RecoveryMode::cuts)
    {
      SPDLOG_WARN(
          "Cascade [{}]: the base sddp_options.cuts_input_file '{}' is "
          "loaded into a level with its own system_file — cuts of another "
          "network may not be valid lower bounds here.  Give the level its "
          "own sddp_options.cuts_input_file (\"\" for none)",
          level_name,
          level_opts.cuts_input_file);
    }

    // Backstop for levels whose (swapped) system merges differently from
    // the caller's: inherited cuts cannot cross a merged scene layout.
    {
      const auto& merge = current_lp->simulation().scene_merge();
      const bool inherits =
          level_idx > 0 && level.transition && inherits_cuts(*level.transition);
      if (inherits && (merge.has_value() || prev_level_merged)) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format(
                "cascade level '{}': transition.inherit_optimality_cuts / "
                "inherit_feasibility_cuts crosses a nonanticipative scene "
                "merge (this level {}, "
                "previous level {}) — inherited cuts are stored per "
                "(class, variable, uid) without the scenario and cannot "
                "address a merged scene (not supported; set "
                "both to 0 or drop the flag)",
                level_name,
                merge.has_value() ? "merged" : "not merged",
                prev_level_merged ? "merged" : "not merged"),
        });
      }
      prev_level_merged = merge.has_value();
    }

    // Before anything is solved with this level's LP; at the first level
    // this covers every level of the cascade.
    if (auto err = validate_multi_scenario_levels(
            current_lp->simulation(), level_idx, remaining_budget))
    {
      return std::unexpected(std::move(*err));
    }

    // Route each level's output to a level-specific subdirectory so
    // per-scene cut files and state files don't collide between levels.
    // Final level keeps the original path for backward compatibility.
    const bool is_last_level =
        level_idx == m_cascade_opts_.level_array.size() - 1;
    if (!m_base_opts_.cuts_output_file.empty()) {
      const auto base_dir =
          std::filesystem::path(m_base_opts_.cuts_output_file).parent_path();
      const auto base_name =
          std::filesystem::path(m_base_opts_.cuts_output_file).filename();
      if (is_last_level) {
        level_opts.cuts_output_file = m_base_opts_.cuts_output_file;
      } else if (write_this_level) {
        // Keep the level's cuts inside its own output directory.
        const auto level_cut_dir = level_output_dir / "cuts";
        sandbox_create_directories_or_throw(level_cut_dir);
        level_opts.cuts_output_file = (level_cut_dir / base_name).string();
      } else {
        const auto level_dir = base_dir / level_dirs[level_idx];
        sandbox_create_directories_or_throw(level_dir);
        level_opts.cuts_output_file = (level_dir / base_name).string();
      }
    }

    // Intermediate levels save per-iteration so that their cuts and
    // state are available for cascade hot-start.  Final level uses
    // the base option.
    level_opts.save_per_iteration =
        is_last_level ? m_base_opts_.save_per_iteration : true;

    // Skip the post-training simulation pass at every non-final-active
    // level: the sim pass at an intermediate level produces NOTHING
    // the cascade subsequently consumes — optimality cuts come
    // from the training backward passes, and the per-cell write_out
    // output (the sim pass's only persistent side-effect) would be
    // overwritten by the next level's sim pass anyway (per-element
    // output paths are shared across levels).  The last active level
    // keeps `skip_simulation_pass = false` so its simulation runs end-
    // to-end and its outputs land on disk under the configured
    // `output_directory`.  Filed as issue #479 for the
    // accompanying feature flag that routes per-level output to
    // separate subdirectories — opting back in to the previous
    // behaviour will then require a config flip rather than a code
    // change here.
    level_opts.skip_simulation_pass =
        level_idx != last_active_level_idx && !write_this_level;

    // The next level serves this level's analytic line losses: keep the
    // losses of every cell's last solve.  A level without training
    // iterations then needs its simulation pass for the flows.
    const auto next_active =
        next_active_cascade_level(m_cascade_opts_.level_array, level_idx);
    level_opts.capture_demand_losses = capture_losses;
    if (level_opts.capture_demand_losses && level_opts.max_iterations <= 0) {
      level_opts.skip_simulation_pass = false;
    }

    // Seed the level's iteration counter past all iterations that prior
    // levels consumed.  Hot-start cuts loaded below (via load_cuts) may
    // raise this further through std::max in initialize_solver.
    level_opts.iteration_offset_hint = global_iter_index;

    // ── Resume: feed this level its own intra-level cuts checkpoint ──
    // When `--recover` lands on level_idx == resume_idx, the previous
    // run already persisted per-iteration cuts at
    // `level_opts.cuts_output_file`. Point the SDDP solver's `cuts_input_file`
    // at that path so its `initialize_solver` auto-loads the cuts and advances
    // the iteration counter past every iter the previous run consumed — the
    // saving continues seamlessly because `save_cuts_parquet` appends.
    //
    // We only override `cuts_input_file` when the user hasn't already
    // supplied one (rare for cascade) and the level's own checkpoint
    // exists on disk.
    bool resumed_from_checkpoint = false;
    const bool has_checkpoint = recovery_enabled && level_idx == resume_idx
        && level_opts.cuts_input_file.empty()
        && !level_opts.cuts_output_file.empty()
        && std::filesystem::exists(level_opts.cuts_output_file);
    // gtopt chose this file, not the user: a refused one is a warning and
    // the level starts cold.
    const auto refused = has_checkpoint
        ? multi_scenario_cut_load_error(
              current_lp->simulation(),
              std::format("Cascade [{}]: intra-level checkpoint '{}' ignored",
                          level_name,
                          level_opts.cuts_output_file))
        : std::nullopt;
    if (refused) {
      SPDLOG_WARN("{}; the level starts without cuts", refused->message);
    } else if (has_checkpoint) {
      level_opts.cuts_input_file = level_opts.cuts_output_file;
      resumed_from_checkpoint = true;
      // The iterations the previous run did on this level (the
      // checkpoint's cuts push the start index past them) count against
      // the level's max_iterations: the resumed level runs only the rest.
      level_opts.iteration_cap_base = global_iter_index;
      SPDLOG_INFO("Cascade [{}]: hot-starting from intra-level checkpoint '{}'",
                  level_name,
                  level_opts.cuts_input_file);
    }

    // A level that receives the previous level's cuts through its
    // transition gets them from that hand-off, not from a directory hot
    // start: `--hot-start` (cut_recovery_mode != none, no cuts_input_file)
    // would otherwise load the level's cut directory, i.e. a previous
    // run's cuts of this level that already include its inherited cuts,
    // and the transition then installs those cuts again ("Duplicate LP
    // row metadata", or silent copies under other keys).
    // The first level a run solves (level 0 / the resumed level) keeps
    // its hot start.
    if (!resumed_from_checkpoint && level.transition && level_idx > 0
        && !m_prev_cuts_file_.empty() && level_opts.cuts_input_file.empty()
        && level_opts.cut_recovery_mode != HotStartMode::none
        && level_opts.recovery_mode >= RecoveryMode::cuts
        && inherits_cuts(*level.transition))
    {
      SPDLOG_INFO(
          "Cascade [{}]: no directory hot start (cut_recovery_mode = {}): "
          "the level inherits the previous level's cuts",
          level_name,
          enum_name(level_opts.cut_recovery_mode));
      level_opts.recovery_mode = RecoveryMode::none;
    }

    // Record the level's cuts file path in the progress object now (so a
    // mid-solve crash leaves the next --recover with a working pointer
    // even before the level marks itself done).
    if (progress_enabled) {
      progress.levels[level_idx].cuts_file = level_opts.cuts_output_file;
      progress.levels[level_idx].status = CascadeLevelStatus::in_progress;
      progress.levels[level_idx].options = level_fingerprint(level, level_idx);
      if (auto save = save_cascade_progress(progress, progress_path);
          !save.has_value())
      {
        SPDLOG_WARN("Cascade: could not flush progress file '{}': {}",
                    progress_path.string(),
                    save.error().message);
      }
    }
    // Always create a fresh solver for each level, ensuring clean state.
    current_solver = std::make_unique<SDDPMethod>(*current_lp, level_opts);
    if (m_level_iteration_callback_) {
      // A `true` from the observer is a stop request for this level
      // (the solver's programmatic stop), so the level is reported and
      // checkpointed exactly like a signal stop.
      current_solver->set_iteration_callback(
          [cb = m_level_iteration_callback_,
           solver = current_solver.get(),
           level_idx](const SDDPIterationResult& r) -> bool
          {
            if (cb(level_idx, r)) {
              solver->request_stop();
              return true;
            }
            return false;
          });
    }
    // ``carry_kappa`` deliberately does NOT seed the new solver's kappa
    // baseline: under CPLEX barrier without crossover the per-iter LP
    // solve never refreshes it, so every later level would display the
    // warm-up LP's stale value.  An empty kappa column is more honest.
    (void)carry_kappa;

    // Seed the new solver's Δgap lookback with the prior level's
    // last-N (UB, LB) so its iter 1 exercises a real windowed
    // lookback instead of the 1.0 sentinel.  See the
    // :func:`SDDPMethod::seed_prior_bounds` docstring for the
    // seed-array semantics and convergence-safety pairing with
    // min_iterations.
    if (!carry_bounds.empty()) {
      current_solver->seed_prior_bounds(carry_bounds);
    }

    // Aperture count to display:
    //   * explicit aperture list set     → its size
    //   * `num_apertures = N` set        → N (the per-phase cap)
    //   * neither set                    → -1 (use full per-phase list)
    const int aperture_log_count = level_opts.apertures.has_value()
        ? static_cast<int>(level_opts.apertures->size())
        : level_opts.num_apertures.value_or(-1);

    SPDLOG_INFO(
        "Cascade [{}]: new solver (max_iters={}, "
        "apertures={}, tol={})",
        level_name,
        level_opts.max_iterations,
        aperture_log_count,
        level_opts.convergence_tol);

    // ── 4. Load inherited cuts (after solver init, so alpha cols exist) ──
    // Cuts were pre-filtered and serialized at the end of the previous
    // level (step 5) so that the previous level's LP/solver could be
    // released before this level built its own LP.  Here we just load
    // the resulting file into the new solver.
    int inherited_cut_count = 0;
    // Keys of the inherited cuts (in every scene), for the forget step.
    std::set<CutKey> inherited_keys;
    std::optional<CutLoadResult> inherited_load;
    // A level resumed from its intra-level checkpoint already holds the
    // cuts it inherited in the interrupted run: the store is saved with
    // them (none left when that run was past a forget).  Reloading the
    // previous level's file installed them a second time: the loader
    // re-encodes a stored cut's `extra`, so the copies carry other keys
    // than the checkpoint's and no key dedup catches them; the ones that
    // did coincide collided on their row label ("Duplicate LP row
    // metadata"). Skip the reload and take the
    // checkpoint's inherited cuts (the optimality cuts from before this
    // level's first iteration) as the level's inherited set.
    if (resumed_from_checkpoint && level.transition && level_idx > 0
        && !m_prev_cuts_file_.empty())
    {
      if (auto init_err = current_solver->ensure_initialized();
          !init_err.has_value())
      {
        return std::unexpected(init_err.error());
      }
      const auto level_base =
          level_opts.iteration_cap_base.value_or(global_iter_index);
      for (const auto& key :
           current_solver->cut_manager().stored_cut_keys_since({}))
      {
        // The inherited set of the interrupted run: the cut types this
        // transition hands over (optimality, and feasibility under
        // `inherit_feasibility_cuts`), from before the level's first
        // iteration.
        if (key.iteration_index < level_base
            && inherits_cut_type(*level.transition, key.type))
        {
          inherited_keys.insert(key);
        }
      }
      inherited_cut_count = static_cast<int>(std::ssize(inherited_keys));
      SPDLOG_INFO(
          "Cascade [{}]: {} inherited cut(s) restored from the intra-level "
          "checkpoint; '{}' not reloaded",
          level_name,
          inherited_cut_count,
          m_prev_cuts_file_);
      if (is_owned_temp_file(m_prev_cuts_file_)) {
        std::error_code ec;
        std::filesystem::remove(m_prev_cuts_file_, ec);
      }
      m_prev_cuts_file_.clear();
    }
    if (level.transition && level_idx > 0 && !m_prev_cuts_file_.empty()
        && std::filesystem::exists(m_prev_cuts_file_))
    {
      // Ensure alpha variables are added before resolving cut column names
      if (auto init_err = current_solver->ensure_initialized();
          !init_err.has_value())
      {
        return std::unexpected(init_err.error());
      }
      // The level's hot start just installed the base cuts_input_file
      // (under --recover) and the previous level installed the same file
      // the same way: its copies arrive again in the inherited file under
      // the same cut keys.  Skip them (the hot-start copy is the one
      // resolved against this level's own system).  Same-system chains
      // never get here: the base file is not reloaded there at all.
      std::set<CutKey> hot_start_keys;
      if (const auto& prev = m_cascade_opts_.level_array[level_idx - 1];
          !resumed_from_checkpoint && !level_opts.cuts_input_file.empty()
          && level_opts.recovery_mode >= RecoveryMode::cuts
          && level_opts.cuts_input_file == m_base_opts_.cuts_input_file
          && prev.active.value_or(true)
          && !(prev.sddp_options && prev.sddp_options->cuts_input_file))
      {
        hot_start_keys =
            current_solver->cut_manager().stored_cut_keys_since({});
      }
      // Route through the new solver so that state-variable resolution
      // (including the alpha column, which is registered as a state
      // variable by initialize_alpha_variables) runs against the new
      // level's sv_map.
      // Unresolved state keys (renumbered / aggregated / dropped
      // elements in this level's system): `skip_cut` (default) leaves
      // the cut out, `drop` (the pre-2026-11 behaviour) keeps the cut
      // without the coefficient, `error` fails the level.  The load itself
      // warns with the counts and the first keys.
      const auto missing_key_mode =
          level.transition->inherit_cuts_missing_key
              .transform(
                  [](const std::string& name)
                  {
                    return gtopt::require_enum<CutMissingKeyMode>(
                        "inherit_cuts_missing_key", name);
                  })
              .value_or(default_cascade_inherit_cuts_missing_key);
      // A hand-off file this run wrote is sealed: refuse a stale file of
      // another run or an edited / forged one.  A resumed run's persisted
      // cuts (--recover) are user artifacts and carry no seal.
      const CutSealKey* expect_seal =
          m_seal_key_ && is_owned_temp_file(m_prev_cuts_file_) ? &*m_seal_key_
                                                               : nullptr;
      const auto& tr = *level.transition;
      // Optional explicit state map of the transition: x_prev = M x_this.
      std::optional<StateMap> state_map;
      if (tr.inherit_cuts_state_map_file
          && !tr.inherit_cuts_state_map_file->empty())
      {
        std::filesystem::path map_path {*tr.inherit_cuts_state_map_file};
        if (map_path.is_relative() && !std::filesystem::exists(map_path)) {
          map_path =
              std::filesystem::path {
                  planning_lp.planning().options.input_directory.value_or(
                      std::string {})}
              / map_path;
        }
        auto loaded = load_state_map_csv(map_path.string());
        if (!loaded) {
          return std::unexpected(Error {
              .code = loaded.error().code,
              .message = std::format(
                  "Cascade [{}]: {}", level_name, loaded.error().message),
          });
        }
        SPDLOG_INFO("Cascade [{}]: state map {} ({} row(s))",
                    level_name,
                    map_path.string(),
                    loaded->size());
        state_map = std::move(*loaded);
      }
      const CutLoadOptions load_opts {
          .missing_key_mode = missing_key_mode,
          .key_match = tr.inherit_cuts_key_match
                           .transform(
                               [](const std::string& name)
                               {
                                 return gtopt::require_enum<CutKeyMatchMode>(
                                     "inherit_cuts_key_match", name);
                               })
                           .value_or(DefaultRef<CutKeyMatchMode> {
                               "cascade", "inherit-cuts-key-match"}),
          .key_mismatch =
              tr.inherit_cuts_key_mismatch
                  .transform(
                      [](const std::string& name)
                      {
                        return gtopt::require_enum<CutKeyMismatchMode>(
                            "inherit_cuts_key_mismatch", name);
                      })
                  .value_or(DefaultRef<CutKeyMismatchMode> {
                      "cascade", "inherit-cuts-key-mismatch"}),
          .state_map = state_map ? &*state_map : nullptr,
          .max_lost_fraction = tr.inherit_cuts_max_loss.value_or(
              DefaultRef<Real> {"cascade", "inherit-cuts-max-loss"}),
          .skip_keys = hot_start_keys.empty() ? nullptr : &hot_start_keys,
          // The previous active level ran ONE representative scene: its
          // cuts go to every scene of this level.
          .broadcast_to_all_scenes = previous_level_single_scene(
              m_cascade_opts_.level_array, level_idx),
      };
      const auto counts_before =
          current_solver->cut_manager().stored_cut_counts();
      auto load_result = current_solver->load_cuts(
          m_prev_cuts_file_,
          load_opts,
          std::format("Cascade [{}]: inherited cuts", level_name),
          expect_seal);
      if (!load_result.has_value() && expect_seal != nullptr
          && load_result.error().message.contains("cut seal: "))
      {
        // an authentication failure is never downgraded to a warning
        return std::unexpected(Error {
            .code = load_result.error().code,
            .message = std::format(
                "Cascade [{}]: {}", level_name, load_result.error().message),
        });
      }
      if (load_result.has_value()) {
        inherited_cut_count = load_result->count;
        inherited_keys =
            current_solver->cut_manager().stored_cut_keys_since(counts_before);
        inherited_load = *load_result;
        SPDLOG_INFO(
            "Cascade [{}]: transferred {} cuts from {} ({} already "
            "installed by the hot start, skipped)",
            level_name,
            load_result->count,
            m_prev_cuts_file_,
            load_result->duplicates_skipped);
      } else if (missing_key_mode == CutMissingKeyMode::error
                 || load_result.error().status == cut_transfer_refused_status)
      {
        // `error` mode, a reused uid (key mismatch) or a corrupt /
        // non-physical cut file: never continue silently.
        return std::unexpected(Error {
            .code = load_result.error().code,
            .message = std::format(
                "Cascade [{}]: {}", level_name, load_result.error().message),
        });
      } else {
        SPDLOG_WARN("Cascade [{}]: cut load failed: {}",
                    level_name,
                    load_result.error().message);
      }
      // Only delete the hand-off file when gtopt created it in its own
      // private temp directory.  On --recover the inherited file is the
      // previous level's persisted cuts output (a user-visible artifact
      // that may also be named explicitly in the options): keep it.
      if (is_owned_temp_file(m_prev_cuts_file_)) {
        std::error_code ec;
        std::filesystem::remove(m_prev_cuts_file_, ec);
      }
      m_prev_cuts_file_.clear();
    }

    // ── 4b. The level's own cut file (`sddp_options.cuts_input_file`) ──
    // Loaded after the inherited cuts (the forget step removes only the
    // inherited cuts, by key) with the iteration indices
    // shifted past every cut already in the LP: the two sets never share
    // a `CutKey` / row label.  A resumed level's checkpoint already holds
    // these cuts (the store is saved with them), so it is not reloaded.
    int input_cut_count = 0;
    if (const auto& lvl_file = level.sddp_options
            ? level.sddp_options->cuts_input_file
            : OptName {};
        lvl_file && !lvl_file->empty())
    {
      if (resumed_from_checkpoint
          || cut_file_inherited(
              m_cascade_opts_.level_array, level_idx, m_base_opts_, *lvl_file))
      {
        SPDLOG_INFO(
            "Cascade [{}]: cuts_input_file '{}' not reloaded (its cuts "
            "are already in the {})",
            level_name,
            *lvl_file,
            resumed_from_checkpoint ? "intra-level checkpoint"
                                    : "inherited cuts");
      } else if (auto loaded = load_level_cuts_input(
                     *current_solver, *current_lp, *lvl_file, level_name);
                 loaded.has_value())
      {
        input_cut_count = *loaded;
      } else {
        return std::unexpected(std::move(loaded.error()));
      }
    }

    // What an `inherit_cuts_lb_failed = purge` removes: every inherited
    // cut (both types) and every cut the level builds before the check
    // acts (they were computed against them).  The level's own
    // `cuts_input_file` cuts stay.
    const auto purge_inherited_keys = inherited_keys;

    // ── Cut forgetting: iteration-aware inherited cut lifecycle ──
    // inherit_optimality_cuts semantics:
    //   0 or absent: do not inherit
    //   -1:          inherit and keep forever
    //   N > 0:       inherit but forget after N training iterations,
    //                then re-solve with only self-generated cuts
    //
    // Feasibility cuts follow `inherit_feasibility_cuts` (same values).
    // Only the cut types with a positive mode are forgotten; when both are
    // positive they are equal (checked at the level start), so one forget
    // pass serves both.
    int forget_threshold = 0;
    if (level.transition) {
      const int opt_mode = inherit_opt_mode(*level.transition);
      const int feas_mode = inherit_feas_mode(*level.transition);
      if (opt_mode > 0 && feas_mode > 0 && opt_mode != feas_mode) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format(
                "cascade level '{}': transition.inherit_optimality_cuts = {} "
                "and inherit_feasibility_cuts = {} forget after a different "
                "number of iterations (one forget pass drops both sets): "
                "give them the same N, or keep one with -1",
                level_name,
                opt_mode,
                feas_mode),
        });
      }
    }
    if (level.transition && inherited_cut_count > 0) {
      const int opt_mode = inherit_opt_mode(*level.transition);
      const int feas_mode = inherit_feas_mode(*level.transition);
      if (opt_mode > 0) {
        forget_threshold = opt_mode;
      } else if (feas_mode > 0) {
        forget_threshold = feas_mode;
      }
      if (forget_threshold > 0) {
        // Keep the types that are inherited for good (mode -1).
        std::erase_if(inherited_keys,
                      [&](const CutKey& key)
                      {
                        const int mode = key.type == CutType::Feasibility
                            ? feas_mode
                            : opt_mode;
                        return mode <= 0;
                      });
        if (inherited_keys.empty()) {
          forget_threshold = 0;
        }
      }
    }

    // ── Inherited-bound check action ──
    // `purge` / `error` act on the check of the level's FIRST iteration.
    // A forget pass already stops after its phase 1; otherwise the level
    // runs that first iteration alone (a probe, no simulation pass) and
    // then continues with the rest of its budget.
    const auto lb_plan = plan_inherited_lb_check(
        level.transition, inherited_cut_count, forget_threshold, level_opts);
    start_inherited_lb_probe(*current_solver, lb_plan);
    const auto counts_before_solve =
        current_solver->cut_manager().stored_cut_counts();

    // If forget_threshold > 0, cap phase-1 to that many iterations.
    // Only update max_iterations — do NOT reassign the full options,
    // as that would overwrite auto-computed fields (e.g. scale_alpha
    // auto-set during initialize_solver()).
    //
    // Phase 1 of a forget pass also skips the simulation pass: its
    // policy still carries the inherited cuts, so its simulation is
    // pure overhead, and under low_memory != off the simulation pass
    // drops every cell's flat-LP snapshot (`drop_sim_snapshots`).  The
    // forget below must then delete rows on released cells whose
    // snapshot is gone, and `ensure_backend` cannot reconstruct them
    // ("snapshot reconstruct returned without restoring the backend").
    // Phase 2 restores the level's own `skip_simulation_pass`.
    if (forget_threshold > 0) {
      auto& phase1_opts = current_solver->mutable_options();
      phase1_opts.max_iterations =
          std::min(level_opts.max_iterations, forget_threshold);
      phase1_opts.skip_simulation_pass = true;
    }

    // Iterations a previous (stopped or killed) run already did on this
    // level: loading its intra-level checkpoint moved the start index past
    // them, `iteration_cap_base` marks the level's first index.
    int resumed_iters = 0;
    if (level_opts.iteration_cap_base.has_value()) {
      if (auto init = current_solver->ensure_initialized(); !init.has_value()) {
        return std::unexpected(init.error());
      }
      resumed_iters = std::max(0,
                               static_cast<int>(iteration_relative(
                                   current_solver->iteration_offset(),
                                   *level_opts.iteration_cap_base)));
      SPDLOG_INFO(
          "Cascade [{}]: resuming after {} iteration(s) already in the "
          "checkpoint, {} of max_iterations={} left",
          level_name,
          resumed_iters,
          std::max(0, level_opts.max_iterations - resumed_iters),
          level_opts.max_iterations);
    }
    // The level's iteration cap, over every run of it (resumed iterations
    // included); a forget pass adds its phase-2 budget below.
    int level_iter_cap = level_opts.max_iterations;

    const auto t_level = std::chrono::steady_clock::now();
    auto result = current_solver->solve(opts);

    if (!result.has_value()) {
      return std::unexpected(result.error());
    }
    // Backward-pass aperture statistics of this level (the tracker is
    // reset by every solve(), so a phase-2 re-solve is accumulated below).
    auto level_apertures = current_solver->aperture_drop_tracker().summary();

    // ── Inherited-cut bound check (on the level's FIRST iteration) ──
    // `inherit_cuts_lb_failed` decides what happens next.
    const auto lb_check =
        check_inherited_bound(inherited_load, *result, lb_plan, level_name);
    const bool purge_now = lb_check.failed && lb_plan.act_point
        && lb_plan.mode == InheritCutsLbFailedMode::purge;

    // Phase-1 accumulators — folded into level_iterations / total_cuts
    // below so the per-level summary log reports the FULL level work
    // (phase-1 + phase-2), not just phase-2's tail.  Without this the
    // ``Cascade [X]: N iters, new_cuts=M`` line under-reports at every
    // level that ran a forget pass.
    int phase1_cuts_added = 0;
    int phase1_iter_count_for_stats = 0;

    // Forget inherited cuts if any inherit mode was positive (N > 0).
    // Phase-1 was already capped to N iterations; now we delete the
    // inherited cuts from the LP and re-solve with remaining ones.
    //
    // `result->size()` = N_train + (sim_pass ? 1 : 0).  Intermediate
    // cascade levels set `skip_simulation_pass = true` so the trailing
    // simulation entry is absent — without this guard the count was
    // off by one and the "forgetting X cuts after N iters" log read
    // ``after 0 iters`` whenever a level skipped its sim pass.
    // A forget pass skips phase 1's simulation pass (see above), so its
    // result holds training iterations only.
    const bool should_forget = inherited_cut_count > 0 && forget_threshold > 0;
    // A probe (purge / error, no forget pass) also ran one iteration
    // without its simulation pass: the level continues below.
    const bool two_phase = should_forget || lb_plan.probe_split;
    const auto phase1_iters = (two_phase || level_opts.skip_simulation_pass)
        ? static_cast<int>(result->size())
        : static_cast<int>(result->size()) - 1;

    if (two_phase) {
      end_phase1_cuts(*current_solver,
                      Phase1CutAction {
                          .purge = purge_now,
                          .forget = should_forget,
                          .inherited_keys = &inherited_keys,
                          .purge_inherited_keys = &purge_inherited_keys,
                          .counts_before = &counts_before_solve,
                          .iterations = phase1_iters,
                      },
                      level_name);

      // Deduct phase-1 iterations from budget
      if (remaining_budget >= 0) {
        remaining_budget = std::max(0, remaining_budget - phase1_iters);
      }

      // Keep phase-1 results.  Track its cut count + iter count so the
      // per-level summary log below reports the FULL level (phase-1 +
      // phase-2), not just phase-2 — otherwise ``new_cuts=N`` and
      // ``N iters`` under-report at every level that ran a forget pass.
      phase1_cuts_added =
          std::ranges::fold_left(*result,
                                 0,
                                 [](int sum, const SDDPIterationResult& r)
                                 { return sum + r.cuts_added; });
      phase1_iter_count_for_stats = phase1_iters;
      m_all_results_.insert(
          m_all_results_.end(), result->begin(), result->end());

      // Update solver options with remaining budget for phase-2.
      // Preserve auto-computed fields (scale_alpha, etc.) by updating
      // only the fields that need to change, not the full struct.
      auto phase2_opts = build_level_sddp_opts(
          level.sddp_options, remaining_budget, level_idx);
      // A probe continuation keeps the level's own iteration budget (the
      // forget pass gives phase 2 a fresh one, its documented semantics).
      phase2_opts.max_iterations =
          phase2_iteration_budget(phase2_opts.max_iterations,
                                  lb_plan.probe_split && !should_forget,
                                  phase1_iters);
      auto& solver_opts = current_solver->mutable_options();
      solver_opts.max_iterations = phase2_opts.max_iterations;
      solver_opts.save_per_iteration = level_opts.save_per_iteration;
      // Phase 2 runs the level's own simulation pass (skipped in phase 1).
      solver_opts.skip_simulation_pass = level_opts.skip_simulation_pass;
      // Phase 2 has its own budget, counted from its first iteration.
      solver_opts.iteration_cap_base.reset();
      level_iter_cap =
          resumed_iters + phase1_iters + phase2_opts.max_iterations;
      current_solver->clear_stop();

      // Bump the solver's iteration counter past phase-1's last
      // training iter so phase-2 doesn't restart at the phase-1 offset
      // and produce duplicate iter indices in the per-iter log.  The
      // SDDPMethod sets ``m_iteration_offset_`` once at construction
      // from ``iteration_offset_hint``; a plain re-entry into
      // ``solve()`` would otherwise reuse the same starting index.
      if (!result->empty()) {
        current_solver->bump_iteration_offset(
            next(result->back().iteration_index));
      }

      SPDLOG_INFO("Cascade [{}]: re-solving {} (max_iters={})",
                  level_name,
                  phase2_cut_set_text(purge_now, should_forget),
                  phase2_opts.max_iterations);

      result = current_solver->solve(opts);
      if (!result.has_value()) {
        return std::unexpected(result.error());
      }
      level_apertures.accumulate(
          current_solver->aperture_drop_tracker().summary());
    }

    const double level_elapsed = std::chrono::duration<double>(
                                     std::chrono::steady_clock::now() - t_level)
                                     .count();

    m_all_results_.insert(m_all_results_.end(), result->begin(), result->end());

    // The SDDP solver returns N training iterations + (optionally) 1
    // simulation pass entry — but ONLY the SYNCHRONOUS solve path
    // appends a sim-pass `SDDPIterationResult` (see
    // `sddp_iteration.cpp::iterate`'s `results.push_back(ir)` after
    // the sim pass).  The ASYNC path
    // (`SDDPMethod::solve_async`, dispatched when
    // `cut_sharing == none && max_async_spread > 0 && num_scenes > 1`)
    // runs the sim pass per-scene without pushing an aggregate
    // `SDDPIterationResult`.  Intermediate cascade levels skip the sim
    // pass entirely (`level_opts.skip_simulation_pass=true`), so
    // `result->size()` equals exactly N there.
    //
    // Decision matrix for whether to subtract 1 (= "sim entry
    // included in result vector"):
    //   skip_simulation_pass=true          → no sim entry → no -1
    //   skip_simulation_pass=false, sync   → sim entry    → -1
    //   skip_simulation_pass=false, async  → no sim entry → no -1
    //
    // Mirror the async-dispatch condition from
    // `sddp_iteration.cpp:290-292` exactly so the two stay in sync
    // (num_scenes>1 is dropped here: if num_scenes==1 the level
    // produced at most one training iter so the off-by-one matters
    // little either way, and querying scene_count from the
    // owned/released level LP would be brittle).  Without this
    // adjustment the async final level on the large hydrothermal case reports
    // `0 iters` even when training had been running for ~5 min
    // before convergence fired.
    //
    // `level_iterations` counts ONLY the iters that have not yet been
    // deducted from the global budget — phase-1's iters were already
    // subtracted inside the forget branch at line ~660, so we keep
    // this value at phase-2-only for the budget arithmetic below.
    // `iterations_reported` is the FULL level (phase-1 + phase-2) for
    // the per-level log + CascadeLevelStats so operators see the real
    // work done.
    const bool sim_entry_in_result = !level_opts.skip_simulation_pass
        && (level_opts.cut_sharing != CutSharingMode::none
            || level_opts.max_async_spread <= 0);
    const auto level_iterations = sim_entry_in_result
        ? static_cast<int>(result->size()) - 1  // exclude final fwd
        : static_cast<int>(result->size());
    const auto iterations_reported =
        phase1_iter_count_for_stats + level_iterations;

    // ── Collect per-level stats ──
    // When this level runs with max_iterations=0 *and*
    // skip_simulation_pass=true (i.e. every cascade level except the
    // last one, in a no-training cascade run) the SDDP solver returns
    // an empty results vector — no training iters, no sim pass slot.
    // Fall back to a default-constructed sentinel so the per-level
    // stats and log line stay well-defined and the global iteration
    // index does not advance (no iterations consumed any budget).
    const SDDPIterationResult empty_sentinel {};
    const auto& last = result->empty() ? empty_sentinel : result->back();
    const int phase2_cuts =
        std::ranges::fold_left(*result,
                               0,
                               [](int sum, const SDDPIterationResult& r)
                               { return sum + r.cuts_added; });
    const int total_cuts = phase1_cuts_added + phase2_cuts;

    // `gap0` = first training iteration's gap (initial level gap).
    // `Δgap` = last - first (signed; negative = gap closed).  When the
    // level produced no training iterations (size <= 1), gap0 and Δ are
    // suppressed to avoid log noise on degenerate cases.
    // `new_cuts` is the total Benders cuts *added this level* (summed
    // `bwd.total_cuts` across iterations), not the cumulative store.
    const bool have_gap0 = result->size() >= 2;
    const double gap0 = have_gap0 ? result->front().gap : last.gap;
    const double dgap = last.gap - gap0;

    // ── Inherited-cut accounting (bound check: after the first solve) ──
    InheritedCutStats inherited {};
    if (inherited_load) {
      const auto& lr = *inherited_load;
      inherited = InheritedCutStats {
          .loaded = true,
          .rows_read = lr.rows_read,
          .installed = lr.count,
          .lost = lr.cuts_lost(),
          .lost_fraction = lr.lost_fraction(),
          .coeffs_total = lr.coeffs_total,
          .coeffs_identity = lr.coeffs_identity,
          .coeffs_by_name = lr.coeffs_by_name,
          .coeffs_mapped = lr.coeffs_mapped,
          .coeffs_unmapped = lr.coeffs_unmapped,
          .alpha_remapped = lr.alpha_remapped,
          .key_mismatches = lr.key_mismatches,
          .duplicates_skipped = lr.duplicates_skipped,
          .first_lower_bound = lb_check.first_lb.value_or(0.0),
          .first_upper_bound = lb_check.first_ub.value_or(0.0),
          .lb_check_failed = lb_check.failed,
          .purged = purge_now,
      };
    }

    m_level_stats_.push_back(CascadeLevelStats {
        .name = level_name,
        .iterations = iterations_reported,
        .lower_bound = last.lower_bound,
        .upper_bound = last.upper_bound,
        .gap = last.gap,
        .gap_initial = gap0,
        .gap_delta = dgap,
        .have_gap_delta = have_gap0,
        .converged = last.converged,
        .elapsed_s = level_elapsed,
        .cuts_added = total_cuts,
        .lp_options = current_lp->flat_options(),
        .apertures = level_apertures,
        .inherited = inherited,
        .input_cuts = input_cut_count,
    });
    if (write_levels) {
      write_cascade_levels_csv(base_output_dir, m_level_stats_);
    }

    // solution.csv summary for this level's LP (its per-level write_out
    // and, for the last level, the caller's final write_out through the
    // output delegate).  SDDPPlanningMethod sets this for plain SDDP;
    // without it a cascade wrote max_kappa = -1 next to a valid per-cell
    // kappa, and gap / gap_change were the struct defaults.  max_kappa
    // is the run-wide max: earlier levels (carry_kappa) and this one.
    current_lp->set_sddp_summary({
        .gap = last.gap,
        .gap_change = last.gap_change,
        .lower_bound = last.lower_bound,
        .upper_bound = last.upper_bound,
        .max_kappa = std::max(carry_kappa, current_solver->global_max_kappa()),
        .iterations = iterations_reported,
        .converged = last.converged,
        .stationary_converged = last.stationary_converged,
        .statistical_converged = last.statistical_converged,
        .aperture_solves = level_apertures.solves,
        .aperture_infeasible = level_apertures.infeasible,
        .aperture_failed = level_apertures.failed,
        .aperture_dropped_last_iteration =
            level_apertures.dropped_in_last_iteration,
        .aperture_fcuts = level_apertures.fcuts,
        .aperture_fcut_fallbacks = level_apertures.fcut_fallbacks,
        .aperture_renormalised_cuts = level_apertures.renormalised_cuts,
    });

    // Why the level ended — scan for the iteration that converged (the
    // tail may be the simulation pass).
    const auto conv_it = std::ranges::find_if(
        *result, [](const SDDPIterationResult& r) { return r.converged; });
    // Iterations of this level over every run of it (a resumed level
    // adds the ones its checkpoint already held).
    const int level_iters_done = resumed_iters + iterations_reported;
    // A stop request (SIGTERM / SIGINT / SIGHUP, sentinel or API stop
    // file, programmatic stop) that cut the level short: not converged
    // and below its iteration cap.  The level is NOT done — it stays
    // `in_progress` so `--hot-start` resumes it from its checkpoint
    // instead of skipping to the next level.  A stop that lands after
    // the last iteration (cap reached) leaves the level done, unless it
    // cut that iteration's backward pass short.
    const bool last_iter_cut_short = std::ranges::any_of(
        *result,
        [](const SDDPIterationResult& r) { return r.backward_cancelled; });
    const bool stopped_by_request = conv_it == result->end()
        && std::ranges::none_of(*result, &SDDPIterationResult::stalled)
        && (level_iters_done < level_iter_cap || last_iter_cut_short)
        && (current_solver->should_stop()
            || ProcessControl::instance().stop_requested());

    // Mark this level in the checkpoint: `done` when it converged, stalled
    // on dropped apertures or reached its iteration cap, `in_progress` (with
    // its iteration count) when a stop request cut it short.  The actual flush
    // to disk happens further below — AFTER cuts are persisted — so a SIGKILL
    // between the two writes leaves the checkpoint behind the disk state
    // (recovery redoes a few iters), never ahead of it.
    if (progress_enabled) {
      auto& pslot = progress.levels[level_idx];
      pslot.iters = level_iters_done;
      pslot.converged = last.converged;
      pslot.status = stopped_by_request ? CascadeLevelStatus::in_progress
                                        : CascadeLevelStatus::done;
    }
    const std::string stop_why = [&] -> std::string
    {
      if (stopped_by_request) {
        return std::format(
            "stop requested ({}) after {} of {} iteration(s) (not "
            "converged); the level stays in_progress, --hot-start resumes it",
            ProcessControl::instance().stop_requested()
                ? ProcessControl::instance().stop_source()
                : std::string {"stop file / programmatic"},
            level_iters_done,
            level_iter_cap);
      }
      if (conv_it != result->end()) {
        if (conv_it->statistical_converged) {
          return "converged: statistical CI";
        }
        if (conv_it->stationary_converged) {
          return std::format(
              "converged: {}{}",
              stalled_bound_label(conv_it->stalled_bound),
              conv_it->stationary_with_fcuts
                  ? std::format(" (with {} aperture fcut(s) in the last "
                                "backward pass)",
                                conv_it->aperture_fcuts)
                  : std::string {});
        }
        return "converged: gap below convergence_tol";
      }
      // Issue #551: a criterion may have been met while the last
      // backward pass dropped apertures — say so, and what became of the
      // expected cuts of those cells.
      const bool level_stalled =
          std::ranges::any_of(*result, &SDDPIterationResult::stalled);
      const auto* const last_ir = level_iterations > 0
          ? &(*result)[static_cast<std::size_t>(level_iterations - 1)]
          : nullptr;
      const int last_dropped =
          last_ir != nullptr ? last_ir->apertures_dropped : 0;
      const int last_fcuts = last_ir != nullptr ? last_ir->aperture_fcuts : 0;
      const auto drop_note = last_dropped > 0 || last_fcuts > 0
          ? std::format(
                "; {} in the last backward pass",
                aperture_blocked_text(
                    last_dropped, last_fcuts, last_ir->aperture_drop_cuts))
          : std::string {};
      if (level_stalled) {
        return std::format(
            "stalled on dropped apertures after {} iteration(s) (stationary, "
            "NOT converged){}",
            level_iters_done,
            drop_note);
      }
      if (remaining_budget >= 0 && level_iterations >= remaining_budget) {
        return std::format(
            "global iteration budget exhausted (not converged){}", drop_note);
      }
      return std::format(
          "max_iterations={} reached after {} iteration(s) (not "
          "converged){}",
          level_iter_cap,
          level_iters_done,
          drop_note);
    }();
    SPDLOG_INFO("Cascade [{}]: stopped — {}", level_name, stop_why);
    log_inherited_lb_note(level_name, inherited);
    SPDLOG_INFO(
        "Cascade [{}]: {} iters, lb={}, ub={}, "
        "gap={:.4g}{}, new_cuts={}, {:.3f}s{}{}",
        level_name,
        iterations_reported,
        format_si(last.lower_bound),
        format_si(last.upper_bound),
        last.gap,
        have_gap0 ? std::format(" (gap0={:.4g}, Δ={:+.2e})", gap0, dgap)
                  : std::string {},
        total_cuts,
        level_elapsed,
        last.converged ? " (converged)" : "",
        inherited_lb_summary_suffix(inherited));

    // Update remaining global budget
    if (remaining_budget >= 0) {
      remaining_budget = std::max(0, remaining_budget - level_iterations);
      SPDLOG_INFO("Cascade: remaining global budget = {}", remaining_budget);
    }

    // Advance the global iteration index past every index this level
    // produced — `last.iteration_index` is the simulation-pass slot at
    // `next(last training iteration)`, so `next()` of that is strictly
    // past even the discarded sim index.  When the level produced no
    // results (max_iters=0 + skip_simulation_pass) keep the index where
    // it was — no iterations have been emitted on this level.
    if (!result->empty()) {
      global_iter_index = next(last.iteration_index);
    }
    if (progress_enabled) {
      progress.levels[level_idx].global_iter_after =
          static_cast<Index>(value_of(global_iter_index));
    }

    // ── 3b. Line losses for the next level's demand_loss_estimate ──
    // Before any exit below, so a run that stops here can be resumed at the
    // next level.
    prev_line_losses.reset();
    if (level_opts.capture_demand_losses) {
      auto losses = collect_demand_losses(*current_lp);
      // Flows without any served demand is a capture failure, not a loss
      // of 0 %.
      if (losses.has_flows() && !(losses.expected_demand() > 0.0)) {
        return std::unexpected(Error {
            .code = ErrorCode::InternalError,
            .message = std::format(
                "Cascade [{}]: demand_loss_estimate of the next level: no "
                "served demand was found in the solution of this level",
                level_name),
        });
      }
      if (progress_enabled && !losses.empty()) {
        write_demand_loss_estimate(
            losses, loss_checkpoint(*next_active), level_name);
      }
      // A resumed level with no iteration left solves nothing: the losses
      // its earlier run stored still hold.
      if (losses.empty() && recovery_enabled && progress_enabled) {
        if (auto stored = DemandLossEstimate::load_csv(
                loss_checkpoint(*next_active), 1.0))
        {
          losses = std::move(*stored);
        }
      }
      prev_line_losses = std::move(losses);
    }

    // ── 4. Check convergence ──
    if (last.converged && level_idx == m_cascade_opts_.level_array.size() - 1) {
      // Flush progress to disk before breaking — the post-loop flush at
      // line ~1451 is skipped on this path, so without this an
      // `--recover` after a happy-path converged cascade would see the
      // final level still marked `in_progress` and re-solve it (the
      // upstream save happened at level *entry* — `:852` — but the
      // post-convergence `status = done` assignment at `:1165` only
      // lives in memory).  Captured by the
      // `test_cascade_recover.cpp` "final-level converges" assertion
      // — synthesized sidecar there documents the historical
      // pre-fix shape too.
      if (progress_enabled) {
        if (auto save = save_cascade_progress(progress, progress_path);
            !save.has_value())
        {
          SPDLOG_WARN(
              "Cascade: could not flush progress file '{}' "
              "after final-level convergence: {}",
              progress_path.string(),
              save.error().message);
        }
      }
      break;  // converged at final level
    }
    // Converged at intermediate level — continue to next level

    // SIGTERM / SIGINT / SIGHUP (signal manager), or a stop file /
    // programmatic stop that cut this level short: the level just ended
    // at its safe point with its cuts saved; do not start the next level.
    if (stopped_by_request || ProcessControl::instance().stop_requested()) {
      SPDLOG_INFO(
          "Cascade: stop requested ({}) — not starting the next level after "
          "[{}] ({})",
          ProcessControl::instance().stop_requested()
              ? ProcessControl::instance().stop_source()
              : std::string {"stop file / programmatic"},
          level_name,
          stopped_by_request ? "level left in_progress" : "level done");
      if (progress_enabled) {
        if (auto save = save_cascade_progress(progress, progress_path);
            !save.has_value())
        {
          SPDLOG_WARN("Cascade: could not flush progress file '{}': {}",
                      progress_path.string(),
                      save.error().message);
        }
      }
      break;
    }

    // Check if global budget is exhausted
    if (remaining_budget == 0) {
      SPDLOG_INFO("Cascade: global iteration budget exhausted at level [{}]",
                  level_name);
      break;
    }

    // ── 5. Extract state for next level + explicit cleanup ──
    // Only prepare state/cut transfer and release LP cells when an
    // ACTIVE subsequent level exists.  If every remaining level is
    // inactive, skip this block entirely so the caller's PlanningLP
    // retains its systems for write_out() to emit solution parquets.
    // Without this guard, level 0 would release its cells in
    // anticipation of level 1, only to find levels 1..N all inactive —
    // leaving write_out with an empty system grid.
    const bool has_active_successor = std::ranges::any_of(
        std::span(m_cascade_opts_.level_array).subspan(level_idx + 1),
        [](const CascadeLevel& l) { return l.active.value_or(true); });
    if (level_idx + 1 < m_cascade_opts_.level_array.size()
        && has_active_successor)
    {
      // Pre-filter and serialize cuts to disk while the current LP is
      // still alive.  Doing this here (not at next-level start) lets us
      // drop the solver + owned LP before level N+1 allocates a new LP,
      // halving peak memory on the level boundary.
      m_prev_cuts_file_.clear();
      const auto& next_level = m_cascade_opts_.level_array[level_idx + 1];
      // [DIAG cut-transfer] Surface every decision point on the
      // intermediate→next cut serialization path.  Added 2026-05-13
      // after the plain-variant hydrothermal case showed `new_cuts=4000` at
      // level 0 but ZERO `serialized N cuts` log lines AND α=0 throughout level
      // 1 (forward primal-only objective) — i.e. cuts were stored and counted
      // but never made it into the parquet handed to transport.  Remove (or
      // fold to TRACE) after the root cause is fixed.
      SPDLOG_INFO(
          "[DIAG] Cascade [{}]: transition decision: "
          "next_level.transition.has_value={}",
          level_name,
          next_level.transition.has_value());
      if (next_level.transition) {
        // Cut activity at the cascade boundary: every Optimality cut is
        // inherited, with no dual-threshold filter.  The main cell's
        // `row_dual[cut.row]` is not a valid activity measure — cuts are
        // added after the aperture clones solve and the cell is not
        // re-solved, so that dual is stale or empty.  The correct measure
        // (probability-weighted aperture duals accumulated across
        // iterations) is not implemented.  Feasibility cuts are handed
        // over only under `inherit_feasibility_cuts != 0` (default 0: the
        // next level's forward pass regenerates them); the file carries
        // each cut's type, and the loader installs a feasibility cut as a
        // row on the state variables with no α term.
        const auto stored_cuts = current_solver->stored_cuts();
        const auto& trans = *next_level.transition;
        const int opt_cut_mode = inherit_opt_mode(trans);
        const int feas_cut_mode = inherit_feas_mode(trans);
        const bool want_opt_cuts = opt_cut_mode != 0;
        const bool want_feas_cuts = feas_cut_mode != 0;
        SPDLOG_INFO(
            "[DIAG] Cascade [{}]: opt_cut_mode={} feas_cut_mode={} "
            "stored_cuts.size()={} num_stored_cuts(direct)={}",
            level_name,
            opt_cut_mode,
            feas_cut_mode,
            stored_cuts.size(),
            current_solver->num_stored_cuts());

        if ((want_opt_cuts || want_feas_cuts) && !stored_cuts.empty()) {
          std::vector<StoredCut> filtered;
          filtered.reserve(stored_cuts.size());
          int n_opt = 0;
          int n_feas = 0;
          int n_other = 0;
          for (const auto& cut : stored_cuts) {
            if (cut.type == CutType::Optimality) {
              ++n_opt;
              if (want_opt_cuts) {
                filtered.push_back(cut);
              }
            } else if (cut.type == CutType::Feasibility) {
              ++n_feas;
              if (want_feas_cuts) {
                filtered.push_back(cut);
              }
            } else {
              ++n_other;
            }
          }
          SPDLOG_INFO(
              "[DIAG] Cascade [{}]: stored cuts breakdown: "
              "n_opt={} n_feas={} n_other={} -> filtered={}",
              level_name,
              n_opt,
              n_feas,
              n_other,
              filtered.size());
          if (!filtered.empty()) {
            // Private (mkdtemp, 0700) directory under the output
            // directory (or $TMPDIR), and an exclusively created file in
            // it: never a predictable, shared /tmp name.
            if (m_tmp_dir_.empty()) {
              m_tmp_dir_ = make_private_temp_dir(
                  base_output_dir.empty()
                      ? std::filesystem::temp_directory_path()
                      : base_output_dir);
            }
#if GTOPT_USE_ARROW
            constexpr auto k_cuts_ext = ".parquet";
#else
            // The no-Arrow build writes the flat CSV cut format
            // (issue #1053); name the temp file for what it will hold.
            constexpr auto k_cuts_ext = ".csv";
#endif
            const auto cuts_tmp = m_tmp_dir_.empty()
                ? std::filesystem::path {}
                : m_tmp_dir_
                    / std::format(
                        "cascade_cuts_{}{}", level_idx + 1, k_cuts_ext);
            std::expected<void, Error> save_result = std::unexpected(Error {
                .code = ErrorCode::FileIOError,
                .message = std::format(
                    "cannot create a private temp file for the cuts "
                    "of level {}",
                    level_idx + 1),
            });
#if !GTOPT_USE_ARROW
            if (!cuts_tmp.empty() && m_seal_key_
                && m_seal_key_->digest() == CutSealDigest::rows)
            {
              // The `rows` digest lives in the Parquet metadata (the
              // `file` one seals the CSV bytes).  Fail hard: a silent
              // fallback would run the next level WITHOUT its inherited
              // cuts (issue #1053).
              return std::unexpected(Error {
                  .code = ErrorCode::InvalidInput,
                  .message = std::format(
                      "Cascade [{}]: cascade_cut_seal_digest = rows needs "
                      "an Arrow/Parquet build (GTOPT_USE_ARROW=ON); use "
                      "the default 'file' digest in this build",
                      level_name),
              });
            }
#endif
            if (!cuts_tmp.empty() && m_seal_key_) {
              // sealed hand-off: 0600 temporary + fsync + rename (no
              // partial file is ever visible).  `file` seal: MAC of the
              // written bytes in a 0600 `<file>.seal` sidecar; `rows`
              // seal: run id + row digest + HMAC in the metadata.
              const bool rows_seal =
                  m_seal_key_->digest() == CutSealDigest::rows;
              // in place: sealed_private_write owns the atomic temporary
              const CutParquetWriteOptions extras {
                  .manifest_json = {},
                  .seal = rows_seal ? &*m_seal_key_ : nullptr,
                  .file_class = fio::FileClass::bulk,
                  .in_place = true,
              };
              auto written = sealed_private_write(
                  cuts_tmp,
                  *m_seal_key_,
                  [&](const std::filesystem::path& tmp)
                      -> std::expected<void, std::string>
                  {
                    auto r = save_cuts_parquet(filtered,
                                               *current_lp,
                                               tmp.string(),
                                               /*append_mode=*/false,
                                               extras);
                    if (!r) {
                      return std::unexpected(r.error().message);
                    }
                    return {};
                  });
              save_result = written ? std::expected<void, Error> {}
                                    : std::unexpected(Error {
                                          .code = ErrorCode::FileIOError,
                                          .message = written.error(),
                                      });
            } else if (!cuts_tmp.empty() && create_exclusive_file(cuts_tmp)) {
              save_result =
                  save_cuts_parquet(filtered, *current_lp, cuts_tmp.string());
            }
            if (save_result.has_value()) {
              m_prev_cuts_file_ = cuts_tmp.string();
              SPDLOG_INFO("Cascade [{}]: serialized {} cuts for next level",
                          level_name,
                          filtered.size());
            } else {
              SPDLOG_WARN("Cascade [{}]: cut save failed: {}",
                          level_name,
                          save_result.error().message);
            }
          }
        }
      }

      // ── Per-level output set (write_level_outputs) ──
      // After the cut serialization above (which still reads the level's
      // cells) and before the teardown below: flush the level's
      // solution (cells not already emitted by the sim pass,
      // solution.csv) into its own directory, then drop a copy of the
      // solver status and a level summary next to it.
      if (write_this_level) {
        const auto t_wo = std::chrono::steady_clock::now();
        try {
          current_lp->write_out();
        } catch (const std::exception& ex) {
          SPDLOG_WARN("Cascade [{}]: level write_out failed: {}",
                      level_name,
                      ex.what());
        }
        // The level copy goes through the atomic writer: unique
        // temporary + rename, so a symlink planted at the destination is
        // replaced, never followed (copy_file opened it with O_TRUNC), and
        // the copy gets the status-file mode (`api_status_mode`).
        if (!m_base_opts_.api_status_file.empty()) {
          // Our own file, read without following a symlink (64 MiB cap).
          constexpr std::size_t max_status_bytes = std::size_t {64} << 20U;
          if (auto text = read_file_nofollow(m_base_opts_.api_status_file,
                                             max_status_bytes))
          {
            const auto dest = level_output_dir / "solver_status.json";
            if (auto w = write_file_atomic(
                    dest,
                    text->content,
                    AtomicFileOptions {
                        .mode = current_api_status_file_mode(),
                    });
                !w)
            {
              SPDLOG_WARN("Cascade [{}]: could not copy the status file: {}",
                          level_name,
                          w.error());
            }
          }
        }
        if (!m_level_stats_.empty()) {
          write_level_summary_json(level_output_dir,
                                   m_level_stats_.back(),
                                   level_idx,
                                   level.system_file.value_or(""));
        }
        if (current_lp == &planning_lp) {
          planning_lp.set_output_directory(base_output_dir.string());
        }
        SPDLOG_INFO("Cascade [{}]: level output written to {} ({:.1f}s)",
                    level_name,
                    level_output_dir.string(),
                    std::chrono::duration<double>(
                        std::chrono::steady_clock::now() - t_wo)
                        .count());
      }

      // ── EXPLICIT CLEANUP before next level allocates its LP ──
      // Drop the solver (frees aperture subproblems + scene_phase_states_)
      // and the owned LP (frees the per-cell LP matrices).  When the
      // caller's PlanningLP was reused at this level, also release its
      // per-(scene, phase) cells so the shell stays alive but the heavy
      // solver backends are returned to the allocator — otherwise the
      // caller's LP sits resident while the next level doubles memory.
      //
      // Snapshot the solver's max kappa BEFORE the reset so the next
      // level can seed its own kappa baseline.  Without this snapshot
      // the kappa-carry would read -1 (current_solver already null)
      // and the iter log would silently drop the ``kappa=…`` clause.

      // Force-flush the async logger BEFORE the level teardown, so the
      // post-convergence diagnostics (per-scene cancellation warnings,
      // final iter UB/LB lines) are on disk before the next level's
      // parallel LP build starts a fresh burst of log lines (under
      // `--log-async-policy overrun_oldest` that burst could evict
      // them).  `flush_default_logger_best_effort()` waits (bounded)
      // until every line emitted up to this point in the L_N solve has
      // been written through the sinks (gtopt/log_async.hpp).
      // Time the whole teardown so the per-level boundary cost stays
      // visible in the iter log.  Historically the dominant component
      // was the serial destruction of the (scene × phase) LP grid
      // (~4-5s/level on plp/2_years); ``release_cells()`` now fans that
      // per-cell teardown across the solver work pool.
      const auto t_teardown_start = std::chrono::steady_clock::now();
      // Best-effort: a flush failure must not prevent the cascade
      // transition.  The next level will still run; we just lose the
      // disk-flush guarantee for the prior level's tail logs.
      flush_default_logger_best_effort(log_phase_flush_timeout);

      const auto owned_before = m_owned_lps_.size();
      const bool released_caller = (current_lp == &planning_lp);
      if (current_solver) {
        const double k = current_solver->global_max_kappa();
        if (k >= 0.0) {
          carry_kappa = std::max(carry_kappa, k);
        }
      }
      // Snapshot the level's last-N (UB, LB) BEFORE resetting the
      // solver so the next level can seed its Δgap lookback against
      // a real window of prior iters (a single point is not enough
      // for ``stationary_window > 1``).  ``m_all_results_``
      // accumulates every iter result across the cascade; its tail
      // at this point is this level's last iter.  We take up to
      // ``SDDPMethod::STATIONARY_SEED_DEPTH`` of the most recent
      // entries, preserving cascade order (oldest-first).  When the
      // level produced no results (cancelled early before iter 1
      // ever finalised), leave carry_bounds unchanged so the next
      // level keeps whatever was carried through from earlier (or
      // stays empty at L0).
      if (!m_all_results_.empty()) {
        const std::size_t depth = SDDPMethod::STATIONARY_SEED_DEPTH;
        const std::size_t take = std::min(depth, m_all_results_.size());
        carry_bounds.clear();
        carry_bounds.reserve(take);
        for (std::size_t i = m_all_results_.size() - take;
             i < m_all_results_.size();
             ++i)
        {
          carry_bounds.push_back(SDDPMethod::PriorIterBounds {
              .upper_bound = m_all_results_[i].upper_bound,
              .lower_bound = m_all_results_[i].lower_bound,
          });
        }
      }
      current_solver.reset();
      current_lp = nullptr;
      // Release each owned LP's (scene × phase) cells via the parallel
      // ``release_cells()`` path BEFORE destroying the owning
      // unique_ptrs.  The default ``~PlanningLP`` destroys the grid
      // serially, which costs ~4.6s/level on plp/2_years; calling
      // ``release_cells()`` first fans the per-cell teardown across the
      // solver work pool, leaving only empty shells for ``clear()`` to
      // drop.
      for (auto& owned_lp : m_owned_lps_) {
        if (owned_lp) {
          owned_lp->release_cells();
        }
      }
      m_owned_lps_.clear();
      m_owned_lps_.shrink_to_fit();
      if (released_caller) {
        planning_lp.release_cells();
      }
      const auto teardown_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - t_teardown_start)
              .count();
      SPDLOG_INFO(
          "Cascade [{}]: released solver, {} owned LP(s){} before level "
          "[{}] (teardown {}ms)",
          level_name,
          owned_before,
          released_caller ? " and caller LP cells" : "",
          m_cascade_opts_.level_array[level_idx + 1].name.value_or(
              as_label("level", level_idx + 1)),
          teardown_ms);

      // Second flush: ensure the "released solver" line + any other
      // post-teardown diagnostics make it to disk before the next
      // level's PlanningLP build starts emitting parallel-scene LP-
      // element log lines.  Cheap (queue is usually near-empty
      // immediately after the previous flush).
      flush_default_logger_best_effort(log_phase_flush_timeout);
    }

    // Flush progress AFTER cuts have been written.  Order matters: a
    // SIGKILL between the cuts write and this rename leaves the
    // checkpoint trailing the disk state — recovery redoes a few iters,
    // never resumes past missing data.
    if (progress_enabled) {
      if (auto save = save_cascade_progress(progress, progress_path);
          !save.has_value())
      {
        SPDLOG_WARN("Cascade: could not flush progress file '{}': {}",
                    progress_path.string(),
                    save.error().message);
      }
    }
  }

  // The caller's final write_out (and planning.json) always lands in the
  // base output directory, even when the cascade stopped early at a
  // level that had been redirected to its own subdirectory.
  if (write_levels) {
    planning_lp.set_output_directory(base_output_dir.string());
    if (current_lp != nullptr) {
      current_lp->set_output_directory(base_output_dir.string());
    }
  }

  // ── Transfer the final level's LP to the caller for write_out ──
  // If the final active level built its own PlanningLP (i.e. the
  // caller's cells were released at a prior level→level cleanup, so
  // `planning_lp.systems()` is now empty), that LP lives in
  // `m_owned_lps_` and would be destroyed together with this
  // CascadePlanningMethod instance.  Without this transfer,
  // `gtopt_lp_runner` would call `planning_lp.write_out()` on an
  // empty system grid and emit only `planning.json` — solution.csv
  // stays header-only and element parquets are never written.
  //
  // Hand the owned LP over to the caller via the new output-delegate
  // channel so `write_out()` forwards to it, producing the full
  // per-(scene, phase) output.
  if (current_lp != nullptr && current_lp != &planning_lp) {
    const auto it = std::ranges::find_if(m_owned_lps_,
                                         [current_lp](const auto& p)
                                         { return p.get() == current_lp; });
    if (it != m_owned_lps_.end()) {
      auto owned = std::move(*it);
      m_owned_lps_.erase(it);
      planning_lp.set_output_delegate(std::move(owned));
      SPDLOG_INFO(
          "Cascade: transferred final-level LP to caller as write_out "
          "delegate");
    }
  }

  const bool converged =
      !m_all_results_.empty() && m_all_results_.back().converged;

  // ── Print per-level summary ──
  SPDLOG_INFO("Cascade: ═══ Summary ═══");
  for (const auto& ls : m_level_stats_) {
    SPDLOG_INFO(
        "  [{}]: {} iters, lb={}, ub={}, gap={:.4g}{}, "
        "cuts={}, {:.3f}s{}{}",
        ls.name,
        ls.iterations,
        format_si(ls.lower_bound),
        format_si(ls.upper_bound),
        ls.gap,
        ls.have_gap_delta
            ? std::format(
                  " (gap0={:.4g}, Δ={:+.2e})", ls.gap_initial, ls.gap_delta)
            : std::string {},
        ls.cuts_added,
        ls.elapsed_s,
        ls.converged ? " (converged)" : "",
        inherited_lb_summary_suffix(ls.inherited));
  }
  SPDLOG_INFO("Cascade: {} levels, {} total results (converged={})",
              m_level_stats_.size(),
              m_all_results_.size(),
              converged);

  // ── Backward-pass aperture statistics: per level + cascade total ──
  ApertureSummary total_apertures;
  for (const auto& ls : m_level_stats_) {
    if (ls.apertures.solves > 0) {
      SPDLOG_INFO(
          "  [{}] apertures: {} LP(s), {} infeasible, {} failed ({:.2f}% "
          "dropped), {} still dropped and {} feasibility cut(s) in the last "
          "iteration",
          ls.name,
          ls.apertures.solves,
          ls.apertures.infeasible,
          ls.apertures.failed,
          100.0 * ls.apertures.dropped_fraction(),
          ls.apertures.dropped_in_last_iteration,
          ls.apertures.fcuts_in_last_iteration());
    }
    total_apertures.accumulate(ls.apertures);
  }
  log_aperture_summary(total_apertures, "Cascade [total]");

  return converged ? 1 : 0;
}

std::optional<std::string> cascade_inherited_loss_off(
    std::string_view level,
    const ModelOptions& level_options,
    const ModelOptions& effective,
    std::string_view source)
{
  // The mirror trap: the level turns losses ON without
  // naming a mode, but an inherited `line_losses_mode = "none"` (cascade
  // base or an earlier cumulative level — `source` may be empty) silently
  // defeats the declaration and the level would run lossless.  Fire
  // regardless of `source`: unlike the inherited-off case below, the
  // "none" here is not necessarily a level override.  The caller passes
  // the RAW effective options (before
  // `resolve_inherited_line_loss_mode` repairs them) so this check can
  // see the inherited "none"; the repair then makes the level run with
  // the default mode.  A mode the level declares itself always wins,
  // including an intentional "none".
  if (level_options.use_line_losses.value_or(false)
      && !level_options.line_losses_mode.has_value()
      && effective.line_losses_mode.has_value()
      && *effective.line_losses_mode == "none")
  {
    return std::format(
        "use_line_losses = true on level '{}' is silently defeated by the "
        "inherited line_losses_mode 'none' (the level would run WITHOUT "
        "line losses); the inherited mode is ignored and the default mode "
        "applies.  Declare line_losses_mode explicitly on the level to "
        "keep 'none' intentionally",
        level);
  }
  if (source.empty() || level_options.use_line_losses.has_value()
      || effective.use_line_losses.value_or(true)
      || !effective.line_losses_mode.has_value()
      || *effective.line_losses_mode == "none")
  {
    return std::nullopt;
  }
  // `line_losses_override = true` makes the inherited off reach the
  // lines with their own `use_line_losses` / `line_losses_mode` too
  const bool forced = effective.line_losses_override.value_or(
      PlanningOptionsLP::default_line_losses_override);
  return std::format(
      "use_line_losses = false inherited from '{}' overrides "
      "line_losses_mode '{}': this level runs WITHOUT line losses{}; set "
      "use_line_losses = true on level '{}' if it should have them",
      source,
      *effective.line_losses_mode,
      forced ? " on every line (line_losses_override = true)"
             : " (lines with their own use_line_losses / line_losses_mode "
               "keep theirs)",
      level);
}

std::optional<std::size_t> cascade_forward_scene_position(
    const Simulation& simulation,
    const std::optional<int>& num_apertures,
    ApertureSelectionMode mode,
    const std::optional<double>& aperture_quantile,
    const SimulationLP* simulation_lp)
{
  const auto& scenes = simulation.scene_array;
  std::vector<std::size_t> active;
  for (std::size_t i = 0; i < scenes.size(); ++i) {
    if (scenes[i].is_active()) {
      active.push_back(i);
    }
  }
  if (active.size() <= 1) {
    return std::nullopt;
  }

  // Scene holding the scenario at position `pos` of scenario_array.
  const auto scene_of_position =
      [&](std::size_t pos) -> std::optional<std::size_t>
  {
    for (const auto i : active) {
      const auto& sc = scenes[i];
      const auto first = static_cast<std::size_t>(sc.first_scenario);
      const auto count = static_cast<std::size_t>(sc.count_scenario);
      const auto end = count == std::dynamic_extent
          ? simulation.scenario_array.size()
          : first + count;
      if (pos >= first && pos < end) {
        return i;
      }
    }
    return std::nullopt;
  };

  for (const auto& phase : simulation.phase_array) {
    if (phase.apertures.empty()) {
      continue;
    }
    // The phase's wetness index (identity when not ranked): the same
    // selection the backward pass makes.
    std::span<const std::size_t> wet_order {};
    std::span<const double> wet_energy {};
    if (simulation_lp != nullptr) {
      for (const auto& plp : simulation_lp->phases()) {
        if (plp.uid() == make_uid<Phase>(phase.uid)) {
          wet_order = plp.aperture_wet_order();
          wet_energy = plp.aperture_wet_energy();
          break;
        }
      }
    }
    const auto picked =
        ordered_phase_aperture_list(phase.apertures,
                                    phase.aperture_probabilities,
                                    num_apertures,
                                    mode,
                                    ApertureSolveOrder::given,
                                    simulation.aperture_array,
                                    aperture_quantile,
                                    wet_order,
                                    wet_energy)
            .uids;
    if (picked.empty()) {
      break;
    }
    const auto ap = std::ranges::find_if(simulation.aperture_array,
                                         [uid = picked.front()](const auto& a)
                                         { return a.uid == uid; });
    if (ap == simulation.aperture_array.end()) {
      break;
    }
    for (std::size_t pos = 0; pos < simulation.scenario_array.size(); ++pos) {
      if (simulation.scenario_array[pos].uid == ap->source_scenario) {
        if (const auto scene = scene_of_position(pos)) {
          return scene;
        }
        break;
      }
    }
    break;
  }
  return active.front();
}

std::optional<std::string> cascade_deferred_base_reason(
    const PlanningOptions& options, std::size_t num_phases)
{
  if (options.method.value_or(DefaultRef<MethodType> {"planning", "method"})
      != MethodType::cascade)
  {
    return std::nullopt;
  }
  // A cascade with fewer than 2 phases runs as the monolithic solver
  // (`make_planning_method`), which solves the caller's cells: they must
  // be built.
  if (multi_phase_method_runs_monolithic(num_phases)) {
    return std::nullopt;
  }
  const auto& cascade = options.cascade_options;
  if (!cascade.lazy_base_build.value_or(
          PlanningOptionsLP::default_cascade_lazy_base_build)
      || cascade.level_array.empty())
  {
    return std::nullopt;
  }
  // Only level 0 may reuse the caller's LP (`solve()`, step 1): a later
  // first-running level always builds its own.
  const auto& first = cascade.level_array.front();
  const auto name = first.name.value_or(as_label("level", 0));
  if (!first.active.value_or(true)) {
    return std::format("level '{}' is inactive", name);
  }
  if (first.system_file.has_value() && !first.system_file->empty()) {
    return std::format("level '{}' swaps in its own system_file '{}'",
                       name,
                       *first.system_file);
  }
  if (!first.exclude_files.empty() || !first.only_files.empty()) {
    return std::format(
        "level '{}' leaves case files out ({})",
        name,
        first.exclude_files.empty() ? "only_files" : "exclude_files");
  }
  if (first.ampl.has_value() && !first.ampl->empty()) {
    return std::format("level '{}' sets its own AMPL options (ampl)", name);
  }
  if (first.sddp_options.has_value()
      && first.sddp_options->forward_scenes.has_value())
  {
    return std::format(
        "level '{}' keeps one representative scene (forward_scenes)", name);
  }
  return std::nullopt;
}

}  // namespace gtopt
