/**
 * @file      sddp_forward_pass.cpp
 * @brief     SDDP forward pass implementation
 * @date      2026-03-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Extracted from sddp_solver.cpp — implements the forward pass that
 * solves each phase LP in sequence, propagating state variables and
 * handling elastic fallback for infeasible phases.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/as_label.hpp>
#include <gtopt/basis.hpp>
#include <gtopt/benders_cut.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/fcut_log.hpp>
#include <gtopt/future_cost_lp.hpp>
#include <gtopt/iteration.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_backward_seed.hpp>
#include <gtopt/sddp_common.hpp>
#include <gtopt/sddp_elastic_accept.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

namespace
{
/// The feasibility cuts already installed on phase @p prev_uid of one
/// scene, as the `>=` rows `fcut_box_clip` checks new rows against.
[[nodiscard]] std::vector<SparseRow> installed_fcut_rows(const auto& scene_cuts,
                                                         PhaseUid prev_uid)
{
  std::vector<SparseRow> installed;
  for (const auto& sc : scene_cuts) {
    if (sc.type == CutType::Feasibility && sc.phase_uid == prev_uid) {
      auto& row = installed.emplace_back(SparseRow {
          .lowb = sc.rhs,
          .uppb = LinearProblem::DblMax,
      });
      for (const auto& [col, coef] : sc.coefficients) {
        row[col] = coef;
      }
    }
  }
  return installed;
}

/// True when an fcut already installed on phase @p prev_uid implies
/// @p row (`fcut_skip_implied`).
[[nodiscard]] bool fcut_implied_by_installed(const auto& scene_cuts,
                                             PhaseUid prev_uid,
                                             const SparseRow& row)
{
  return std::ranges::any_of(
      scene_cuts,
      [&](const auto& sc)
      {
        return sc.type == CutType::Feasibility && sc.phase_uid == prev_uid
            && fcut_row_implied(row, sc.coefficients, sc.rhs);
      });
}

/// Where one forward fcut event happened: the iteration, scene and
/// phase that went infeasible, and the destination phase of its fcut.
struct FcutEventIds
{
  IterationUid iteration;
  SceneUid scene;
  PhaseUid phase;
  PhaseUid dest;
};

/// Report an fcut limited to the box of its destination phase
/// (`fcut_box_check = clip`): an info line, and the `BOX_CLIPPED`
/// record of the fcut debug log when it is enabled.
void log_fcut_box_clip(const FcutBoxClip& clip,
                       const FcutEventIds& ids,
                       std::string_view kind,
                       std::size_t n_rows,
                       FcutLogWriter& fcut_log)
{
  SPDLOG_INFO(
      "SDDP Forward [i{} s{} p{}]: {} fcut on p{} limited to its "
      "box: {} row(s) clipped to the box maximum (residual "
      "{:.6g}, {:.6g} physical, {:.6g} MWh), {} row(s) shifted "
      "jointly by {:.6g}{}",
      ids.iteration,
      ids.scene,
      ids.phase,
      kind,
      ids.dest,
      clip.n_clipped,
      clip.residual,
      clip.residual_phys,
      clip.residual_energy,
      clip.n_shifted,
      clip.joint_shift,
      clip.joint_failed ? " (installed fcuts alone infeasible over the box)"
                        : "");
  if (fcut_log.enabled()) {
    fcut_log.write(
        std::format("BOX_CLIPPED iter={} scene={} phase={} dest={} mode={} "
                    "rows={} clipped={} residual={:.17g} residual_phys="
                    "{:.17g} residual_mwh={:.17g} shifted={} joint_shift="
                    "{:.17g} joint_failed={}",
                    ids.iteration,
                    ids.scene,
                    ids.phase,
                    ids.dest,
                    kind,
                    n_rows,
                    clip.n_clipped,
                    clip.residual,
                    clip.residual_phys,
                    clip.residual_energy,
                    clip.n_shifted,
                    clip.joint_shift,
                    clip.joint_failed));
  }
}

/// Warm forward guard, before the seed is installed: true when the cell
/// must solve cold this time (`forward_warm_fallback_ratio`).  A live
/// backend keeps the basis of its last solve (HiGHS reuses it for a
/// simplex run), so it is dropped to make the solve really cold.
[[nodiscard]] bool forward_warm_guard_blocks_seed(const PhaseStateInfo& state,
                                                  LinearInterface& li,
                                                  std::string_view log_tag)
{
  if (forward_warm_guard_allows_seed(state.forward_warm_guard)) {
    return false;
  }
  li.clear_basis();
  SPDLOG_DEBUG("{}: warm forward guard — solving cold this iteration", log_tag);
  return true;
}

/// Warm forward guard, after an optimal training forward solve of
/// @p solve_s seconds: updates the cell's guard and counts a trip.
void forward_warm_guard_after_solve(PhaseStateInfo& state,
                                    bool warm,
                                    double solve_s,
                                    double ratio,
                                    std::atomic<int>& trips,
                                    std::string_view log_tag)
{
  if (!forward_warm_guard_note(state.forward_warm_guard, warm, solve_s, ratio))
  {
    return;
  }
  trips.fetch_add(1, std::memory_order_relaxed);
  SPDLOG_DEBUG(
      "{}: warm forward solve {:.3f}s > {} x cold {:.3f}s twice in a row; "
      "next forward solve of this cell is cold",
      log_tag,
      solve_s,
      ratio,
      state.forward_warm_guard.cold_solve_s);
}

/// @p links with their box narrowed to what the solved elastic filter
/// @p repair moved each state from its trial, plus @p margin LP units on
/// both sides.  The real-cost clone of a NUMERICAL_ACCEPT is solved in
/// that box: its slack price alone does not hold a state whose value in
/// the objective (future cost included) is higher, which was moved by
/// tens of hm3 for a repair of 1e-4 hm3 (internal #1252).  The repaired
/// point of the filter is inside, so the clone stays feasible.
[[nodiscard]] std::vector<StateVarLink> links_within_repair(
    std::span<const StateVarLink> links,
    const ElasticSolveResult& repair,
    double margin)
{
  const auto x = repair.clone.get_col_sol_raw();
  const auto slack = [&](ColIndex col)
  { return col != ColIndex {unknown_index} ? std::max(x[col], 0.0) : 0.0; };
  std::vector<StateVarLink> out(links.begin(), links.end());
  for (auto&& [link, info] : std::views::zip(out, repair.link_infos)) {
    if (!info.relaxed) {
      continue;
    }
    const double scale = repair.clone.get_col_scale(link.dependent_col);
    const double move =
        info.trial_nudge + slack(info.sdn_col) - slack(info.sup_col);
    const double low =
        std::max(link.source_low,
                 (link.trial_value + std::min(move, 0.0) - margin) * scale);
    const double upp =
        std::min(link.source_upp,
                 (link.trial_value + std::max(move, 0.0) + margin) * scale);
    if (low < upp) {
      link.source_low = low;
      link.source_upp = upp;
    }
  }
  return out;
}

}  // namespace

auto SDDPMethod::forward_error_lp_stem(SceneIndex scene_index,
                                       PhaseIndex phase_index,
                                       IterationIndex iteration_index) const
    -> std::optional<std::string>
{
  if ((!m_options_.lp_error && !m_options_.lp_debug)
      || m_options_.log_directory.empty())
  {
    return std::nullopt;
  }
  std::error_code mkdir_ec;
  sandbox_create_directories(m_options_.log_directory, mkdir_ec);
  return (std::filesystem::path(m_options_.log_directory)
          / std::format(sddp_file::error_lp_fmt,
                        uid_of(scene_index),
                        uid_of(phase_index),
                        iteration_index))
      .string();
}

auto SDDPMethod::forward_pass(SceneIndex scene_index,
                              const SolverOptions& opts,
                              IterationIndex iteration_index,
                              std::optional<ForwardPhaseWindow> window)
    -> std::expected<double, Error>
{
  const auto& phases = planning_lp().simulation().phases();
  auto& phase_states = m_scene_phase_states_[scene_index];
  double total_opex = 0.0;
  const auto fwd_scene_start = std::chrono::steady_clock::now();

  // Apply solve_timeout to the solver options if configured
  auto effective_opts = opts;
  if (m_options_.solve_timeout > 0.0) {
    effective_opts.time_limit = m_options_.solve_timeout;
  }

  // This scene's simulation pass, not "some scene is simulating": under
  // `solve_async` a scene still trains while another one simulates, and
  // its training solves must keep capturing the forward basis and the
  // training states (`scene_in_simulation`).
  const bool in_simulation = scene_in_simulation(scene_index);

  // Per-scene "starting" trace dropped to DEBUG: the aggregate
  // "SDDP Forward [iN]: dispatching M scene(s) ..." line in
  // sddp_method.cpp already covers the user-facing fan-out, and
  // emitting one INFO line per scene per iteration was just noise
  // (16 lines at the same millisecond on this run).
  [[maybe_unused]] const auto fwd_tid = std::this_thread::get_id();
  SPDLOG_DEBUG("SDDP Forward [i{} s{}]: starting ({} phases) [thread {}]",
               gtopt::uid_of(iteration_index),
               uid_of(scene_index),
               phases.size(),
               std::hash<std::thread::id> {}(fwd_tid) % 10000);

  // Check once whether update_lp should run for this iteration
  // (respects explicit skip/force flags and global skip count).
  const bool do_update = should_dispatch_update_lp(iteration_index);

  // PLP-style backtracking Benders forward pass.
  // `phase_idx` is an Index (signed), not a PhaseIndex, so we can
  // decrement on elastic (backtrack to p-1) without signed-underflow
  // concerns at phase 0.  Each loop iteration is one solve attempt;
  // the total is capped by `forward_max_attempts` so a pathological
  // backtrack cycle cannot run forever.  Matches the control flow of
  // `plp-faseprim.f::faseprim` (CALL AgrFact → IEta = IEta - 1 → CYCLE).
  const auto num_phases = static_cast<Index>(phases.size());
  // Partial pass (aperture re-forward, `ForwardPhaseWindow`): start at
  // `window->first` from the trial state phase first-1 left, stop after
  // `window->last`.  Elastic backtracking may still step below `first`.
  const Index first_phase = window.has_value()
      ? std::clamp(static_cast<Index>(window->first), Index {0}, num_phases)
      : Index {0};
  const Index end_phase = window.has_value()
      ? std::clamp(
            static_cast<Index>(window->last) + 1, first_phase, num_phases)
      : num_phases;
  const auto max_attempts =
      (m_options_.forward_max_attempts > 0 ? m_options_.forward_max_attempts
                                           : 100);
  // PLP FactMXC parity (`elastic_filter_mode = state_repair` /
  // `elastic_recursive` only): per-(scene, phase) solve-cycle counter,
  // reset every forward pass — matching PLP's per-iteration cycle
  // counter in `plp-faseprim.f`.  A phase re-entered more than
  // `fact_max_cycles` times within this pass (cut-install → backtrack
  // → re-solve loops) declares the scene infeasible for the iteration
  // instead of spinning until `forward_max_attempts` exhausts the
  // scene-wide budget.
  const auto elastic_mode = m_options_.elastic_filter_mode;
  const bool plp_family_mode = elastic_mode == ElasticFilterMode::state_repair
      || elastic_mode == ElasticFilterMode::elastic_recursive;
  std::vector<int> plp_solve_cycles(
      plp_family_mode ? static_cast<std::size_t>(num_phases) : 0, 0);
  // `forward_no_progress_stop`: the trial states each phase returned
  // when the next phase cut on it in this pass (`same_trial_state`).
  std::vector<std::vector<std::vector<double>>> fcut_trials(
      m_options_.forward_no_progress_stop ? static_cast<std::size_t>(num_phases)
                                          : 0);
  // `forward_snap_tol`: the repaired incoming state (physical values,
  // one per incoming link) a phase is re-solved at once, cold, when its
  // elastic repair needs only a tolerance-sized state move; and whether
  // that snap was already spent since the phase last solved optimally.
  std::vector<std::vector<double>> snap_states(
      static_cast<std::size_t>(num_phases));
  std::vector<char> snap_spent(static_cast<std::size_t>(num_phases), 0);
  // `forward_accept_elastic`: the penalty of an accepted elastic repair
  // (physical $) for the solve at the repaired state, and whether the
  // acceptance was already spent since the phase last solved optimally.
  std::vector<double> accept_penalty(static_cast<std::size_t>(num_phases), 0.0);
  std::vector<char> accept_spent(static_cast<std::size_t>(num_phases), 0);
  // Requirement rows an accepted repair left short (relaxed for the
  // re-solve only), the shortfall penalty paid with them, and the
  // shortfall a solved phase passes to the next one (whose repair of
  // that same water is then not charged again).
  std::vector<std::vector<AcceptRowShort>> accept_rows(
      static_cast<std::size_t>(num_phases));
  std::vector<double> accept_short_pen(static_cast<std::size_t>(num_phases),
                                       0.0);
  std::vector<double> accept_carry(static_cast<std::size_t>(num_phases), 0.0);
  Index phase_idx = first_phase;
  int attempts = 0;
  // Every backtrack attempt (re-solve after a snap, step back to p-1)
  // checks for a stop first: a stop never waits for a long backtrack.
  // In the simulation pass a graceful stop counts too (unless
  // `stop_simulation_mode = full`), see `backtrack_stop_requested`.
  const auto backtrack_cancelled = [&](PhaseIndex at)
  {
    return std::unexpected(Error {
        .code = ErrorCode::Cancelled,
        .message = std::format(
            "{}: stop requested before a forward backtrack (attempt {})",
            sddp_log("Forward",
                     gtopt::uid_of(iteration_index),
                     uid_of(scene_index),
                     uid_of(at)),
            attempts),
    });
  };
  while (phase_idx < end_phase) {
    ++attempts;
    if (plp_family_mode
        && ++plp_solve_cycles[static_cast<std::size_t>(phase_idx)]
            > m_options_.fact_max_cycles)
    {
      const auto cur_phase = PhaseIndex {phase_idx};
      SPDLOG_WARN(
          "SDDP Forward [i{} s{}]: exceeded fact_max_cycles={} at phase "
          "p{} (PLP FactMXC); declaring scene infeasible for this "
          "iteration",
          gtopt::uid_of(iteration_index),
          uid_of(scene_index),
          m_options_.fact_max_cycles,
          uid_of(cur_phase));
      return std::unexpected(Error {
          .code = ErrorCode::SolverError,
          .message = std::format(
              "{}: forward pass exceeded fact_max_cycles={} (phase p{})",
              sddp_log("Forward",
                       gtopt::uid_of(iteration_index),
                       uid_of(scene_index)),
              m_options_.fact_max_cycles,
              uid_of(cur_phase)),
      });
    }
    if (attempts > max_attempts) {
      const auto cur_phase = PhaseIndex {phase_idx};
      SPDLOG_WARN(
          "SDDP Forward [i{} s{}]: exceeded forward_max_attempts={} "
          "(last phase p{}); declaring scene infeasible for this iteration",
          gtopt::uid_of(iteration_index),
          uid_of(scene_index),
          max_attempts,
          uid_of(cur_phase));
      return std::unexpected(Error {
          .code = ErrorCode::SolverError,
          .message =
              std::format("{}: forward pass exceeded forward_max_attempts={} "
                          "(last phase p{})",
                          sddp_log("Forward",
                                   gtopt::uid_of(iteration_index),
                                   uid_of(scene_index)),
                          max_attempts,
                          uid_of(cur_phase)),
      });
    }

    const auto phase_index = PhaseIndex {phase_idx};
    if (m_forward_phase_observer_) {
      m_forward_phase_observer_(scene_index, phase_index);
    }
    if (should_stop()) {
      return std::unexpected(Error {
          .code = ErrorCode::Cancelled,
          .message = std::format("{}: cancelled",
                                 sddp_log("Forward",
                                          gtopt::uid_of(iteration_index),
                                          uid_of(scene_index),
                                          uid_of(phase_index))),
      });
    }

    auto& system = planning_lp().system(scene_index, phase_index);
    auto& state = phase_states[phase_index];

    // Ensure the LP backend is live.  No-op when mode=off or when a
    // prior task already reloaded this cell; otherwise reconstructs
    // from snapshot (snapshot/compress) or re-flattens from collections
    // (rebuild).  dispatch_update_lp() runs after this point, so
    // coefficient updates are replayed naturally.
    SPDLOG_TRACE("SDDP Forward [i{} s{} p{}]: ensure_lp_built begin",
                 gtopt::uid_of(iteration_index),
                 uid_of(scene_index),
                 uid_of(phase_index));
    system.ensure_lp_built();
    SPDLOG_TRACE("SDDP Forward [i{} s{} p{}]: ensure_lp_built end",
                 gtopt::uid_of(iteration_index),
                 uid_of(scene_index),
                 uid_of(phase_index));

    auto& li = system.linear_interface();

    // True when this solve re-runs the phase at a tolerance-snapped
    // incoming state (`forward_snap_tol`): cold solve, no basis seed.
    bool snapped = false;

    // Propagate state variables from previous phase.
    // Trial values are read from each link's source StateVariable
    // (col_sol() mirror, populated by the previous phase's solve via
    // `capture_state_variable_values`).  Mode-agnostic: works identically
    // across LowMemoryMode off / snapshot / compress / rebuild.
    if (phase_index) {
      const auto prev_phase_index = previous(phase_index);
      auto& prev_st = phase_states[prev_phase_index];

      propagate_trial_values(prev_st.outgoing_links, li);
      snapped =
          apply_snap_state(prev_st.outgoing_links,
                           snap_states[static_cast<std::size_t>(phase_idx)],
                           li);

      SPDLOG_TRACE(
          "SDDP Forward [i{} s{} p{}]: propagated {} state vars from phase {}",
          gtopt::uid_of(iteration_index),
          uid_of(scene_index),
          uid_of(phase_index),
          prev_st.outgoing_links.size(),
          uid_of(prev_phase_index));
    }
    // The penalty of an accepted repair belongs to the solve at the
    // repaired state only (`forward_accept_elastic`).
    const auto cur_pidx = static_cast<std::size_t>(phase_idx);
    const double accepted_penalty =
        std::exchange(accept_penalty[cur_pidx], 0.0) * (snapped ? 1.0 : 0.0);
    // Requirement rows the accepted repair left short: relaxed for this
    // solve only, restored before the backend is released.
    auto accepted_rows = std::exchange(accept_rows[cur_pidx], {});
    double accepted_short = std::exchange(accept_short_pen[cur_pidx], 0.0);
    if (!snapped) {
      accepted_rows.clear();
      accepted_short = 0.0;
    }
    std::vector<std::pair<RowIndex, double>> relaxed_row_lows;
    if (!accepted_rows.empty()) {
      // Read every bound first: a setter may refresh the bound view.
      {
        const auto row_low = li.get_row_low_raw();
        for (const auto& sh : accepted_rows) {
          relaxed_row_lows.emplace_back(sh.row, row_low[sh.row]);
        }
      }
      for (const auto& [sh, rl] :
           std::views::zip(accepted_rows, relaxed_row_lows))
      {
        li.set_row_low_raw(sh.row, rl.second - sh.z_raw);
      }
    }
    const auto restore_accepted_rows = [&]
    {
      for (const auto& [row, low] : relaxed_row_lows) {
        li.set_row_low_raw(row, low);
      }
      relaxed_row_lows.clear();
    };

    // `forward_accept_elastic`: accept the priced elastic repair of this
    // phase.  Incoming states stay in their box; the shortfall no in-box
    // state covers lands on the phase's requirement rows (its installed
    // fcuts).  On success the phase is re-solved at the repaired state.
    const auto try_accept = [&](std::string_view reason) -> bool
    {
      const auto pidx = static_cast<std::size_t>(phase_idx);
      if (!phase_index || accept_spent[pidx] != 0) {
        return false;
      }
      const auto& in_links = phase_states[previous(phase_index)].outgoing_links;
      const auto& out_links = phase_states[phase_index].outgoing_links;
      std::vector<AcceptRowRelax> rows;
      const auto phase_uid = uid_of(phase_index);
      for (const auto& sc : m_cut_store_.at(scene_index)) {
        if (sc.type != CutType::Feasibility || sc.phase_uid != phase_uid) {
          continue;
        }
        double best = std::numeric_limits<double>::infinity();
        double mwh = 0.0;
        std::string support;
        for (const auto& [col, coef] : sc.coefficients) {
          const auto it =
              std::ranges::find(out_links, col, &StateVarLink::source_col);
          if (it == out_links.end() || coef == 0.0) {
            continue;
          }
          support += std::format(
              "{}{}",
              support.empty() ? "" : "+",
              it->name.empty()
                  ? std::format("{}:{}", it->class_name.full_name(), it->uid)
                  : std::string(it->name));
          const double ratio = it->accept_cost / std::abs(coef);
          if (ratio > 0.0 && ratio < best) {
            best = ratio;
            mwh = (it->state_var != nullptr)
                ? std::abs(it->state_var->energy_equivalent_factor())
                    / std::abs(coef)
                : 0.0;
          }
        }
        if (!std::isfinite(best)) {
          continue;
        }
        rows.push_back(AcceptRowRelax {
            .row = sc.row,
            .price = best,
            .mwh_per_unit = mwh,
            .name = std::format("fcut[p{} i{} #{}]({})",
                                phase_uid,
                                gtopt::uid_of(sc.iteration_index),
                                sc.extra,
                                support),
        });
      }
      system.ensure_lp_built();
      auto repair = elastic_accept_repair(
          system.linear_interface(),
          in_links,
          m_options_.elastic_penalty,
          opts,
          elastic_second_pass_algorithm(m_options_.elastic_second_pass),
          rows);
      if (!repair.has_value()) {
        return false;
      }
      // The previous phase already paid for the requirement it left
      // short: moving this phase's incoming state to cover it is the
      // same water, not charged twice.
      const double carried = std::exchange(accept_carry[pidx - 1], 0.0);
      const double net = std::max(0.0, repair->state_penalty - carried)
          + repair->short_penalty;
      std::string shorts;
      for (const auto& sh : repair->shorts) {
        shorts += std::format("{}{} short {:.6g} ({:.6g} MWh, {:.6g} $)",
                              shorts.empty() ? "" : "; ",
                              sh.name,
                              sh.z_phys,
                              sh.mwh,
                              sh.penalty);
      }
      SPDLOG_INFO(
          "SDDP Forward [i{} s{} p{}]: elastic repair ACCEPTED ({}): {} "
          "in-box state(s) moved by {:.6g} ({:.6g} MWh), requirement "
          "short {:.6g} MWh{}; penalty {:.6g} $ (carried {:.6g} $, "
          "demand_fail_cost x energy factor); re-solving p{}",
          gtopt::uid_of(iteration_index),
          uid_of(scene_index),
          uid_of(phase_index),
          reason,
          repair->n_moved,
          repair->moved_phys,
          repair->moved_energy,
          repair->short_energy,
          shorts.empty() ? std::string {} : std::format(" [{}]", shorts),
          net,
          carried,
          uid_of(phase_index));
      if (m_fcut_log_.enabled()) {
        m_fcut_log_.write(std::format(
            "ELASTIC_ACCEPT iter={} scene={} phase={} reason={} moved={} "
            "moved_phys={:.17g} moved_mwh={:.17g} short_mwh={:.17g} "
            "state_penalty={:.17g} short_penalty={:.17g} carried={:.17g} "
            "penalty={:.17g} clone_value={:.17g} short_rows={}",
            gtopt::uid_of(iteration_index),
            uid_of(scene_index),
            uid_of(phase_index),
            reason,
            repair->n_moved,
            repair->moved_phys,
            repair->moved_energy,
            repair->short_energy,
            repair->state_penalty,
            repair->short_penalty,
            carried,
            net,
            repair->clone_value,
            shorts.empty() ? std::string {"none"} : shorts));
      }
      snap_states[pidx] = std::move(repair->values);
      accept_penalty[pidx] = net;
      accept_rows[pidx] = std::move(repair->shorts);
      accept_short_pen[pidx] = repair->short_penalty;
      accept_spent[pidx] = 1;
      m_forward_accepts_.fetch_add(1, std::memory_order_relaxed);
      return true;
    };

    // Update volume-dependent LP coefficients (discharge limits, turbine
    // efficiency, seepage, production factor) AFTER state propagation so
    // that physical_eini reflects the actual forward-pass reservoir volume
    // rather than default_volume.
    if (do_update) {
      const auto updated = update_lp_for_phase(scene_index, phase_index);
      if (updated > 0) {
        SPDLOG_TRACE("SDDP Forward [i{} s{} p{}]: updated {} LP elements",
                     gtopt::uid_of(iteration_index),
                     uid_of(scene_index),
                     uid_of(phase_index),
                     updated);
      }
    }

    // ── Forward sampling (`forward_sampling_mode`): re-draw this
    // phase's stochastic data (`apply_forward_sampling`).  `persistent`
    // (default) never enters it.
    if (m_options_.forward_sampling != ForwardSamplingMode::persistent) {
      apply_forward_sampling(
          scene_index, phase_index, iteration_index, in_simulation, state);
    }

    // If lp_debug is enabled, write LP file (pre-solve state) then optionally
    // submit gzip compression as a fire-and-forget async task.
    // Selective filters (scene/phase range, pass selector) skip non-matching
    // LPs.  Forward writes are gated by the `forward` token in
    // `lp_debug_passes` (default `forward,aperture`).  Optional
    // ``lp_debug_simulation_only`` further restricts dumps to the
    // simulation pass — useful for diagnosing residual infeasibilities
    // surfacing only after training cuts have matured, without
    // flooding the log directory with iter-N transients.
    if (m_options_.lp_debug
        && lp_debug_passes_includes(m_options_.lp_debug_passes,
                                    LpDebugPass::forward)
        && (!m_options_.lp_debug_simulation_only || in_simulation))
    {
      const bool in_range = in_lp_debug_range(uid_of(scene_index),
                                              uid_of(phase_index),
                                              m_options_.lp_debug_scene_min,
                                              m_options_.lp_debug_scene_max,
                                              m_options_.lp_debug_phase_min,
                                              m_options_.lp_debug_phase_max);
      if (in_range) {
        // Include `attempts` in the filename so backtrack re-entries
        // of the same (scene, phase, iter) cell produce distinct
        // snapshots.  Lets the post-mortem reconstruct the fcut
        // accumulation chronology across the cascade.
        const auto dbg_stem = (std::filesystem::path(m_options_.log_directory)
                               / std::format(sddp_file::debug_lp_fmt,
                                             uid_of(scene_index),
                                             uid_of(phase_index),
                                             iteration_index,
                                             attempts))
                                  .string();
        std::ignore = m_lp_debug_writer_.write(li, dbg_stem);
      }
    }

    // Configure solver log file based on log_mode.
    // Configure per-solve log file when log_mode is detailed.
    if (effective_opts.log_mode.value_or(
            DefaultRef<SolverLogMode> {"solver", "log-mode"})
            == SolverLogMode::detailed
        && !m_options_.log_directory.empty())
    {
      std::error_code dir_ec;  // a solver log is best effort
      sandbox_create_directories(m_options_.log_directory, dir_ec);
      li.set_log_file(
          (std::filesystem::path(m_options_.log_directory)
           / as_label(
               li.solver_name(), uid_of(scene_index), uid_of(phase_index)))
              .string());
    }

    // Tag the LP with the SDDP Forward key so fallback warnings emitted
    // by LinearInterface::resolve() carry the same context as the
    // surrounding SDDP info logs.
    li.set_log_tag(sddp_log("Forward",
                            gtopt::uid_of(iteration_index),
                            uid_of(scene_index),
                            uid_of(phase_index)));

    // Basis warm start: seed this forward solve from a previously-captured
    // simplex basis for the same (scene, phase) cell.  A seed basis is only a
    // warm start — `set_basis` rejects a dimension mismatch (returns false)
    // and the simplex repairs any residual infeasibility — so it can never
    // change the optimum or corrupt a cut, only save pivots.  A local opts
    // copy keeps `advanced_basis` from leaking to phases that were not seeded.
    //
    // Source selection by mode:
    //   * warm                   → this cell's OWN forward basis from the
    //     previous iteration (forward→forward same-direction reuse).
    //   * backward_to_forward    → the backward basis (cross reuse).
    //   * full_cross             → prefer the backward basis, fall back to
    //     forward→forward.  The backward basis (last aperture of the cell's
    //     chain, or the post-cut target re-solve) was optimal for this very
    //     LP with this iteration's cuts on α already priced, whereas the
    //     previous forward basis predates them: on a large hydrothermal case
    //     the forward→forward seed took several times more dual pivots per
    //     solve (worse than a cold presolved solve) than the backward basis.
    auto fwd_opts = effective_opts;
    // This solve starts from an installed seed with a simplex method.
    bool fwd_warm = false;
    {
      const auto bcm = m_options_.basis_cross_mode;
      // The chosen slot's basis (unpacked under `basis_storage =
      // compressed`; the resident one otherwise), alive for this solve.
      std::shared_ptr<const Basis> seed_hold;
      if ((bcm == BasisCrossMode::backward_to_forward
           || bcm == BasisCrossMode::full_cross)
          && !state.backward_basis.empty())
      {
        seed_hold = state.backward_basis.view();  // backward → forward
      }
      if (seed_hold == nullptr
          && (bcm == BasisCrossMode::warm || bcm == BasisCrossMode::full_cross)
          && !state.forward_basis.empty())
      {
        seed_hold = state.forward_basis.view();  // forward → forward
      }
      const Basis* seed = seed_hold.get();
      // Warm forward guard (`forward_warm_fallback_ratio`): a cell whose
      // warm solves were repeatedly slower than its cold one solves cold
      // once (no seed), re-capturing a fresh basis and cold reference.
      // Training only: the simulation pass neither reads nor updates it.
      if (seed != nullptr && !in_simulation
          && forward_warm_guard_blocks_seed(state, li, li.get_log_tag()))
      {
        seed = nullptr;
      }
      // Tolerance snap: a cold solve with presolve, no seeded basis — the
      // warm basis is the one that just reported infeasibility.
      const bool seeded = !snapped && seed != nullptr && li.set_basis(*seed);
      if (snapped) {
        fwd_opts.advanced_basis = false;
        fwd_opts.presolve = true;
      } else if (seeded) {
        // Parameter profile of the seeded solve (`forward_param_profile`).
        // `main` (default): the forward keeps its own method / parameters (main
        // param file + typed forward options); the installed basis is used when
        // that method is a simplex (CPLEX ADVIND stays at its default 1), and
        // the warm-start sibling stays reserved for the aperture warm
        // re-solves.  `warm`: dual simplex + presolve off + advanced_basis (→
        // the warm sibling), the former behaviour.
        fwd_opts =
            seeded_forward_options(fwd_opts, m_options_.forward_param_profile);
      }
      // A seed counts as seeded only when the forward method reads it: a
      // barrier forward (the `main` profile keeps the pass default) never
      // does (internal #1108; the solve warns once at its start).
      if (!in_simulation) {
        note_forward_seed(
            !snapped && seed != nullptr, seeded, forward_seed_usable(fwd_opts));
      }
      fwd_warm = seeded && forward_seed_usable(fwd_opts);
    }

    // A proof of infeasibility goes straight to the elastic filter, whose
    // NUMERICAL_ACCEPT below treats a repair within the tolerance floor
    // as feasible: a better check of a numerical verdict than a second
    // algorithm.  Only where that accept can run (a phase with an
    // incoming state, a tolerance factor on); elsewhere the solver still
    // confirms the proof with another algorithm.
    if (phase_index
        && (m_options_.forward_tolerance_factor > 0.0
            || m_options_.forward_roundoff_factor > 0.0))
    {
      fwd_opts.confirm_infeasibility = false;
    }

    // Solve directly — already running in a pool thread.
    SPDLOG_TRACE("SDDP Forward [i{} s{} p{}]: resolve begin",
                 gtopt::uid_of(iteration_index),
                 uid_of(scene_index),
                 uid_of(phase_index));
    const double fwd_solve_t0 = li.solver_stats().total_solve_time_s;
    auto result = li.resolve(fwd_opts);
    // The state capture and the cuts read the reduced costs, the output of
    // the simulation pass the row duals too: a solution with unusable ones
    // is a failed solve.
    if (result.has_value()
        && !(in_simulation ? li.has_finite_duals()
                           : li.has_finite_reduced_costs()))
    {
      result = std::unexpected(li.refused_solution_error());
    }
    if (!in_simulation && result.has_value() && li.get_status() == 0) {
      forward_warm_guard_after_solve(
          state,
          fwd_warm,
          li.solver_stats().total_solve_time_s - fwd_solve_t0,
          m_options_.forward_warm_fallback_ratio,
          m_forward_warm_guard_trips_,
          li.get_log_tag());
    }
    SPDLOG_TRACE("SDDP Forward [i{} s{} p{}]: resolve end status={}",
                 gtopt::uid_of(iteration_index),
                 uid_of(scene_index),
                 uid_of(phase_index),
                 li.get_status());

    // Capture status before any release — release loses specific codes.
    // Test hook (`set_forward_infeasibility_injector`): the solve is
    // reported infeasible (status 2) whatever the solver said, as a
    // solver that flags a feasible LP infeasible numerically would.
    const bool injected_infeasible =
        m_forward_infeasibility_injector_
        && m_forward_infeasibility_injector_(
            scene_index, phase_index, iteration_index);
    const auto solve_status = injected_infeasible ? 2 : li.get_status();

    // ── Fix-integers dual-recovery pass (simulation pass only) ──────────
    //
    // During the simulation pass we want clean LP duals / reduced costs
    // for the per-cell output (bus LMPs, marginal costs).  When the cell
    // carries integer commitment columns, the just-completed solve was a
    // MIP and has no duals.  Recover them with the standard technique:
    // pin every integer to its (rounded) MIP-optimal value, relax
    // integrality, and re-solve the resulting pure LP.  The integer
    // decisions made during this simulation-pass solve ARE the committed
    // values, so the LP duals are the correct marginal prices.
    //
    // Gated on `in_simulation` so training-pass solves (whose
    // primal/reduced-cost values feed cut generation) are untouched, and
    // on the dual/rc write-out request + actual integer presence so
    // pure-LP runs and runs that don't need duals pay nothing.  Skipped on
    // a non-optimal solve (handled by the elastic branch below).  The
    // follow-up solve uses `effective_opts` (crossover already true in the
    // sim pass) so a barrier backend yields clean vertex duals.
    if (in_simulation && result.has_value() && solve_status == 0) {
      const auto sel = planning_lp().options().write_out();
      const bool wants_duals = has_flag(sel.atoms, OutputFlags::dual)
          || has_flag(sel.atoms, OutputFlags::reduced_cost);
      // SOS2 sets count as discrete structure too: their member columns
      // are continuous, so the MIP solve carries no duals and the
      // recovery pass must run (and pin the SOS support) exactly as for
      // integer columns — see SolverBackend::fix_mip_and_resolve_duals.
      if (wants_duals && (li.sos2_set_count() > 0 || li.has_integer_cols())) {
        // Post-MIP pricing pass (`model_options.pricing_mode`): the
        // relaxed / fast-start pricing LP is solved on a clone BEFORE the
        // fix pass relaxes integrality, and its duals are published after
        // it — the primal stays the MIP dispatch.  See
        // `SystemLP::resolve` for the monolithic twin.
        const auto pricing_mode = planning_lp().options().pricing_mode();
        std::optional<LinearInterface::PricingDuals> pricing;
        if (pricing_mode != PricingMode::fixed) {
          pricing = li.solve_pricing_lp(pricing_mode, effective_opts);
          if (pricing->outcome.fallback) {
            SPDLOG_WARN(
                "SDDP Forward [i{} s{} p{}]: pricing_mode={} pricing LP "
                "failed ({}) — falling back to fixed prices",
                gtopt::uid_of(iteration_index),
                uid_of(scene_index),
                uid_of(phase_index),
                enum_name(pricing_mode),
                pricing->outcome.reason);
          }
        }
        auto fix = li.fix_integers_and_resolve(effective_opts);
        if (pricing.has_value()) {
          if (!fix) {
            pricing->outcome.applied = PricingMode::fixed;
            pricing->outcome.fallback = true;
            pricing->outcome.reason = "fixed-integer dual recovery failed";
          }
          li.install_pricing_duals(std::move(*pricing));
        } else if (fix) {
          li.set_last_pricing(PricingOutcome {
              .requested = pricing_mode,
              .applied = PricingMode::fixed,
              .attempted = fix->fixed_columns > 0 && !fix->bailed,
              .fallback = fix->bailed,
              .pinned_columns = fix->fixed_columns,
              .status = fix->bailed ? -1 : 0,
          });
        }
        if (!fix) {
          SPDLOG_WARN(
              "SDDP Forward [i{} s{} p{}]: fix-integers dual recovery "
              "re-solve failed: {} (keeping MIP primal, duals unavailable)",
              gtopt::uid_of(iteration_index),
              uid_of(scene_index),
              uid_of(phase_index),
              fix.error().message);
        } else if (fix->bailed) {
          // Distinct from the benign no-integer case: the backend
          // attempted the fixed-LP pass and bailed.  MIP primal
          // preserved; `duals_unavailable()` is latched so this
          // cell's dual-dependent outputs skip gracefully.
          SPDLOG_WARN(
              "SDDP Forward [i{} s{} p{}]: fix-integers dual recovery "
              "bailed — MIP primal preserved; duals / reduced costs "
              "unavailable for this cell (dual-dependent outputs "
              "skipped)",
              gtopt::uid_of(iteration_index),
              uid_of(scene_index),
              uid_of(phase_index));
        } else if (fix->fixed_columns > 0) {
          SPDLOG_DEBUG(
              "SDDP Forward [i{} s{} p{}]: fixed {} integer column(s) and "
              "re-solved LP for duals (status {})",
              gtopt::uid_of(iteration_index),
              uid_of(scene_index),
              uid_of(phase_index),
              fix->fixed_columns,
              fix->status.value_or(0));
        }
      }
    }

    // The solved phase: cache its solution for the backward pass and
    // the next phase, then advance.  Runs on an optimal solve of the
    // phase LP, and on a NUMERICAL_ACCEPT (@p numerical_accept: the
    // solver declared the LP infeasible, its elastic repair V is within
    // the tolerance floor and the real-cost elastic clone's solution was
    // installed on the LP, `install_elastic_accept_solution`).  An error
    // ends the scene.
    const auto finish_solved_phase =
        [&](bool numerical_accept,
            std::optional<Basis> accept_basis = {}) -> std::optional<Error>
    {
      // Phase solved normally — counter is intentionally NOT reset.
      // Persistent counter (PLP convention): a (scene, phase) that flaps
      // between feasible and infeasible across iterations should still
      // accumulate towards the multi_cut auto-switch threshold; the
      // intermittent successes don't mean the elastic cut history is
      // adequate.  See docs/methods/sddp.md §S5.4.
      // A numerical accept was recorded as an elastic cell and its kappa
      // taken from the real-cost clone (the LP's own solve failed).
      // A scene that adopted the shared root phase 0 and then stepped
      // back to solve it itself (elastic backtrack) reports its own LP.
      if (!phase_index
          && std::cmp_less(static_cast<Index>(scene_index),
                           m_shared_root_lb_.size()))
      {
        m_shared_root_lb_[static_cast<std::size_t>(scene_index)].reset();
      }
      if (!numerical_accept) {
        m_phase_grid_.record(gtopt::uid_of(iteration_index),
                             uid_of(scene_index),
                             uid_of(phase_index),
                             GridCell::Forward);
        // Track max kappa from forward solve
        update_max_kappa(scene_index, phase_index, li, iteration_index);
      }

      // Cache solution data for the backward pass — must happen before
      // release_backend() which may discard cached solution vectors.
      // Store the objective in physical ($) space so the backward pass
      // can call `build_benders_cut_physical` without re-applying
      // `scale_objective`.  We also use the physical view for the
      // ``forward_objective`` accumulation below: the alpha column's
      // physical contribution is ``alpha_col_LP * scale_alpha``
      // (= ``alpha_val``), so subtracting it from a physical ``obj``
      // produces a unit-consistent ``opex`` regardless of
      // ``scale_objective``.  The earlier code subtracted a LP-raw
      // ``obj`` (= physical / scale_objective) from a physical
      // ``alpha_val``, which silently broke ``upper_bound`` whenever
      // ``scale_objective != 1`` after the second SDDP iteration once
      // alpha started carrying inherited-cut weight.
      const auto obj_physical = li.get_obj_value();
      state.forward_full_obj_physical = obj_physical;
      // The real-cost clone of a numerical accept is solved with
      // crossover: vertex duals.
      state.forward_interior = !numerical_accept && is_interior_solve(fwd_opts);
      // The master value is a lower bound only when its future cost is
      // not pinned at 0 without a non-negativity proof: read the pin as
      // the solve saw it (cuts added by the coming backward pass do not
      // change that value).
      if (phase_index == first_phase_index()) {
        state.forward_alpha_pinned = target_future_cost_pinned(
            scene_index,
            phase_index,
            planning_lp().system(scene_index, phase_index),
            SystemKind::forward);
      }
      if (state.forward_interior) {
        // Cut validity rests on dual feasibility: log how far the interior
        // duals are from it (the intercept guard only covers the gap).
        const auto di = dual_infeasibility(li.get_col_low_raw(),
                                           li.get_col_upp_raw(),
                                           li.get_col_cost_raw(),
                                           li.get_col_sol_raw(),
                                           li.get_row_low_raw(),
                                           li.get_row_upp_raw(),
                                           li.get_row_dual_raw(),
                                           0.5 * li.infinity());
        SPDLOG_INFO(
            "SDDP Forward [i{} s{} p{}]: interior duals — max dual "
            "infeasibility col {:.3e} row {:.3e}, Σ viol·max(1,|x|) {:.3e} "
            "(raw LP units; cut guard {:.3e})",
            gtopt::uid_of(iteration_index),
            uid_of(scene_index),
            uid_of(phase_index),
            di.max_col,
            di.max_row,
            di.weighted,
            interior_cut_rel_gap * std::max(1.0, std::abs(obj_physical)));
      }

      // Physical-space, optimal-only bound-clamped view (see
      // `LinearInterface::get_col_sol`) — scrubs at-bound solver noise
      // so the next phase's `propagate_trial_values` pin stays inside
      // the target column's physical bound box.
      const auto sol_phys = li.get_col_sol();
      const auto rc = li.get_col_cost_raw();

      // Mirror per-state-variable runtime values onto the persistent
      // StateVariable objects.  These replace the former per-PhaseState
      // full-vector caches for both next-phase trial-value propagation
      // and backward-pass cut construction.  Cuts always use reduced
      // costs, so row duals are never needed here.
      capture_state_variable_values(scene_index, phase_index, sol_phys, rc);
      system.capture_operation_solution(sol_phys);
      if (m_forward_solved_observer_) {
        m_forward_solved_observer_(scene_index, phase_index);
      }
      cut_oracle_capture(scene_index, phase_index);

      // Last training trajectory (diagnostics / tests): the outgoing state
      // values of this optimal training solve (physical, bound-clamped —
      // the same values `propagate_trial_values` hands to the next phase).
      // Never written by the simulation pass.
      if (!in_simulation) {
        state.training_state_values.resize(state.outgoing_links.size());
        for (auto&& [i, link] : enumerate(state.outgoing_links)) {
          state.training_state_values[i] = sol_phys[link.source_col];
        }
        state.training_state_iteration = iteration_index;
      }

      // Strip the future-cost α from the realised opex so the UB sums only
      // stage costs.  Default path: the objective's future term is
      // `Σ_r w_r · varphi_r_phys` with the SAME per-column weights
      // (`alpha_col_weights` — M4 `w_r = p_s` under multicut, MK1
      // `w_{s,m'}` under markov) used to price the columns at
      // registration (`register_alpha_variables`) — walk the cell's α
      // registry (contiguous uids from `sddp_alpha_uid`, the
      // `alpha_cols_on_cell` convention) and remove exactly that.
      // Single-α layouts have one column and `w = 1.0`: byte-identical
      // to the legacy `varphi_0 × scale_alpha` strip.  Under multicut
      // the pre-fix varphi_0-only full-weight strip biased the UB by
      // `(varphi_0 − w·Σ_r varphi_r)·scale_alpha` per cell (theorem doc
      // §8 "UB strip", ledger §1.1 — FIXED 2026-07-08; regression gate:
      // the UB-parity test in `test_sddp_bounds_sanity.cpp`).  Each
      // `col_sol()` is the raw LP value (var_scale = scale_alpha), so
      // `× scale_alpha` recovers physical $.  Under `use_user_alpha`
      // (piece 5 step 2c) the built-in α is suppressed (never a state
      // variable → the registry walk would find nothing, inflating the
      // UB by the cost-to-go); instead read the USER α's col_sol()
      // directly — its `var_scale = 1` so the raw LP value is already
      // physical, with NO `× scale_alpha`.  Compress-safe element read.
      double alpha_val = 0.0;
      // Weighted future-cost term of this cell (physical $).  Equal to
      // `alpha_val` except under `phi_expectation` on the last phase,
      // where it is recorded for the boundary-cut gap diagnostics but
      // NOT stripped from the UB.
      double future_val = 0.0;
      const bool phi_terminal =
          m_options_.boundary_cuts_mode == BoundaryCutsMode::phi_expectation
          && phase_index == planning_lp().simulation().last_phase_index();
      if (const auto ua_uid = gtopt::active_user_alpha_uid(planning_lp())) {
        const auto* ua_svar = find_user_alpha_state_var(
            planning_lp().simulation(), scene_index, phase_index, *ua_uid);
        alpha_val = (ua_svar != nullptr) ? ua_svar->col_sol() : 0.0;
        future_val = alpha_val;
      } else {
        const auto sa = m_options_.scale_alpha;
        const auto& sim = planning_lp().simulation();
        // Registry walk: collect each varphi's raw LP value in uid
        // order; the layout length then selects the pricing rule via
        // the shared accessor (uniform M4 for none/multicut and for
        // the terminal phase, MK1 per-state weights for non-terminal
        // markov phases, `p_s/NVarPhi` for the φ-expectation terminal
        // layout) — the strip and the registration pricing read the
        // identical weights by construction.  The walk stops at the
        // first uid gap and is NOT capped at `scene_count()` (the
        // φ-expectation terminal layout has NVarPhi > scene_count
        // columns; keep the walk shape identical to `alpha_cols_on_cell`).
        std::vector<double> alpha_sols;
        for (SceneIndex src {0};; ++src) {
          const auto* alpha_svar =
              find_alpha_state_var(sim, scene_index, phase_index, src);
          if (alpha_svar == nullptr) {
            break;  // α uids are contiguous — first gap ends the layout
          }
          alpha_sols.push_back(alpha_svar->col_sol());
        }
        const auto weights = alpha_col_weights(
            sim,
            m_options_.cut_sharing,
            &m_options_.markov,
            scene_index,
            alpha_sols.size(),
            phase_index == sim.last_phase_index(),
            phi_terminal ? m_boundary_phi_count_ : 0,
            m_options_.dependent_hydrology_mode
                    == DependentHydrologyMode::persistent
                && phase_has_dependent_hydrology(sim.phases()[phase_index]));
        for (const auto& [r, w] : enumerate(weights)) {
          future_val += w * alpha_sols[r] * sa;
        }
        // `BoundaryCutsMode::phi_expectation`: do NOT strip the terminal
        // future term.  PLP's per-sim UB (`ZSPF`, `getprim.f`) keeps the
        // full Z at the LAST stage (`ZSPFAdd`), i.e. the terminal
        // Φ = (1/NVarPhi) Σ_j φ_j evaluated at the REALIZED terminal
        // volumes rides in the UB.  Leaving `alpha_val = 0` here makes
        // `forward_objective` = full terminal objective
        // = p_s·(stage cost) + (p_s/NVarPhi)·Σ_j φ_j(V_end), so the
        // scene UB — and the reported gap — carry the same terminal FCF
        // the LB carries through α (theorem doc §9 "phi_expectation").
        // Intermediate phases strip normally.
        if (!phi_terminal) {
          alpha_val = future_val;
        }
      }
      state.forward_future_cost = future_val;
      // An accepted elastic repair (`forward_accept_elastic`): the
      // invented state energy is priced into the realised cost, so the
      // UB carries it; the LB is untouched.
      state.forward_accept_penalty = accepted_penalty;
      state.forward_objective = obj_physical - alpha_val + accepted_penalty;

      // Convergence indicators: read the (sparse) slack column values
      // straight out of the just-solved LP and accumulate them into
      // `linear_interface().solver_stats()`.  Single-writer on this
      // task's thread — same regime as `update_max_kappa` two lines
      // above — so no synchronisation is required.  Must run before
      // `release_backend()` below because the accumulator reads
      // `li.get_col_sol()` for ~O(reservoirs + flow-rights + demands)
      // sparse lookups and the live backend serves them cheapest.
      system.accumulate_convergence_indicators(scene_index, phase_index);
      if (m_options_.capture_demand_losses) {
        system.capture_demand_losses();
      }
      // Agreement reward terms of this solve (UB_net reporting); same
      // live-backend precondition as the indicators above.
      state.forward_agreement_rewards = system.agreement_rewards_objective();

      // Capture this forward solve's simplex basis for reuse.  It seeds the
      // NEXT iteration's forward solve of this cell (forward→forward, modes
      // warm / full_cross) and/or the backward dual re-solve later THIS
      // iteration (forward→backward, modes forward_to_backward / full_cross).
      // Must run before `release_backend()` (get_basis reads the live
      // backend).  Training pass only: the simulation pass has no backward
      // pass, and its fix-integers re-solve would overwrite the basis anyway.
      // get_basis() returns nullopt on backends without basis save/restore
      // (only CPLEX/HiGHS support it) → capture is skipped.
      // After a numerical accept the backend holds the basis of the solve
      // that was declared infeasible: the basis captured is then
      // @p accept_basis, the real-cost clone's vertex basis projected onto
      // the LP (`elastic_accept_basis`), the basis of the installed
      // solution; none when it does not project.  Also captured when the
      // backward pass seeds from it whatever the mode
      // (`backward_seed_source` forward, or auto when this solve is a
      // vertex: sddp_backward_seed.hpp).  Under auto an interior solve
      // drops a basis captured earlier: the chain start then stays cold
      // rather than seeding from another iteration's vertex.
      if (!in_simulation && (!numerical_accept || accept_basis.has_value())) {
        if (forward_basis_captured(m_options_.basis_cross_mode,
                                   m_options_.backward_seed_source,
                                   m_options_.aperture_seed_basis,
                                   /*forward_vertex=*/!state.forward_interior))
        {
          if (auto basis =
                  numerical_accept ? std::move(accept_basis) : li.get_basis();
              basis.has_value())
          {
            state.forward_basis.store(std::move(*basis),
                                      m_options_.basis_pack_options());
          }
        } else if (forward_basis_captured(m_options_.basis_cross_mode,
                                          m_options_.backward_seed_source,
                                          m_options_.aperture_seed_basis))
        {
          state.forward_basis.clear();
        }
      }

      // Release solver backend — no-op when low_memory is off.
      //
      // The flat-LP snapshot IS retained here even during simulation
      // Pass 1, because a later phase's solve may hit the elastic
      // branch and need to `ensure_lp_built()` an earlier phase to
      // install an fcut on it (see the elastic → fcut path above).
      // That reconstruct needs the earlier phase's snapshot intact.
      //
      // Aggressive snapshot drop runs AFTER Pass 1's retry loop has
      // converged — at that point no further in-pass reconstruct is
      // possible and only `PlanningLP::write_out` remains, which reads
      // from the Phase-2a cache and re-flattens `System` element
      // arrays (no snapshot needed).  See `drop_sim_snapshots()` on
      // PlanningLP called by `SDDPMethod::simulation_pass`.
      // Requirement rows relaxed by an accepted repair are hard again;
      // this phase now carries its shortfall to the next one.
      restore_accepted_rows();
      accept_carry[cur_pidx] = accepted_short;
      if (phase_idx > 0) {
        accept_carry[cur_pidx - 1] = 0.0;
      }
      system.release_backend();
      // `share_cell_scales`: a visit that left this cell with private
      // copies of scale vectors equal to its siblings' (a reconstruct
      // whose replay re-adds rows, a privatising write) shares them again
      // NOW, so the resident scale metadata does not grow with the number
      // of cells visited before the end-of-iteration sweep (and in the
      // async and simulation passes, which have no such sweep).  Safe:
      // during a forward pass a (scene, phase) cell is touched only by
      // the task running its scene (cross-scene cut writes happen after
      // the passes join), no view of its scales outlives the release (a
      // pre-release view points into the backend just freed), and a clone
      // holding the old vector keeps it alive through its own reference.
      // No-op unless `share_cell_scales` and `compress`.
      li.park_released_cell();
      // `off` keeps the backend; drop only the plugin's getter scratch
      // (CPLEX/Gurobi/MindOpt copy-out buffers, ~0.8 MiB per CEN cell).
      // Every value above is already captured into `state`, and later
      // readers refill on demand.  No-op once the backend is released.
      if (m_options_.free_solver_scratch) {
        li.release_backend_scratch();
      }

      // Guard against solver returning "optimal" with NaN values
      // (can happen when inherited cuts cause ill-conditioning).
      if (std::isnan(state.forward_objective)) {
        SPDLOG_WARN(
            "SDDP Forward [i{} s{} p{}]: solve returned optimal but"
            " forward_objective is NaN (obj={}, alpha={})",
            gtopt::uid_of(iteration_index),
            uid_of(scene_index),
            uid_of(phase_index),
            obj_physical,
            alpha_val);
        return Error {
            .code = ErrorCode::SolverError,
            .message = std::format("{}: optimal status but NaN in solution",
                                   sddp_log("Forward",
                                            gtopt::uid_of(iteration_index),
                                            uid_of(scene_index),
                                            uid_of(phase_index))),
        };
      }

      // Per-(scene, phase) progress at INFO so operators can `tail -f`
      // the log and watch each scene advance through its phase grid.
      // Compact format (`opex=12.3M`) keeps the line short enough for
      // a wide terminal even with N=16 scenes posting concurrently.
      // The aggregate scene-end "opex=…" line still emits below.
      // Routes through `sddp_log()` so the key matches the backward /
      // aperture / forward-elastic call sites — `[iN sM pK]`, no `/T`.
      SPDLOG_INFO("{}: opex={} (obj={}, α={}{}{}){}",
                  sddp_log("Forward",
                           gtopt::uid_of(iteration_index),
                           uid_of(scene_index),
                           uid_of(phase_index)),
                  format_si(state.forward_objective),
                  format_si(obj_physical),
                  format_si(alpha_val),
                  accepted_penalty != 0.0 ? ", elastic-accepted penalty=" : "",
                  accepted_penalty != 0.0 ? format_si(accepted_penalty)
                                          : std::string {},
                  numerical_accept ? " [NUMERICAL_ACCEPT]" : "");

      // An optimal solve re-arms the tolerance snap of this phase.
      snap_spent[static_cast<std::size_t>(phase_idx)] = 0;
      accept_spent[static_cast<std::size_t>(phase_idx)] = 0;

      // Advance: phase_idx moves forward to p+1.  Backtracking paths
      // decrement phase_idx instead (see elastic branch above).
      ++phase_idx;
      return std::nullopt;
    };

    if (!result.has_value() || solve_status != 0) {
      // The elastic clones see the requirement rows hard again.
      restore_accepted_rows();
      // The previous phase was solved with a requirement left short
      // (`forward_accept_elastic`): this phase cannot meet it, accept
      // its repair right away (cutting on p-1 would undo the accepted
      // shortfall and loop).
      if (phase_index
          && accept_carry[static_cast<std::size_t>(phase_idx - 1)] > 0.0
          && try_accept("carried_shortfall"))
      {
        if (backtrack_stop_requested()) {
          return backtrack_cancelled(phase_index);
        }
        continue;
      }
      if (m_options_.solve_timeout > 0.0
          && (solve_status == 1 || solve_status == 3))
      {
        SPDLOG_CRITICAL(
            "SDDP Forward [i{} s{} p{}]: solve timeout ({:.1f}s) (status {})",
            gtopt::uid_of(iteration_index),
            uid_of(scene_index),
            uid_of(phase_index),
            m_options_.solve_timeout,
            solve_status);
        return std::unexpected(Error {
            .code = ErrorCode::SolverError,
            .message = std::format("{}: solve timeout ({:.1f}s) (status {})",
                                   sddp_log("Forward",
                                            gtopt::uid_of(iteration_index),
                                            uid_of(scene_index),
                                            uid_of(phase_index)),
                                   m_options_.solve_timeout,
                                   solve_status),
            .status = solve_status,
        });
      }

      // Stateless single pass (`stateless_mode = auto`): no state link,
      // so there is no incoming state to repair and no previous phase to
      // cut; the phases run concurrently, so a backtrack must not touch
      // another cell either.  The phase is reported non-optimal and the
      // scene infeasible (its cells are not written out).
      if (m_stateless_pass_) {
        std::string saved_error_lp;
        if (const auto stem = forward_error_lp_stem(
                scene_index, phase_index, iteration_index))
        {
          system.ensure_lp_built();
          if (auto wr = system.linear_interface().write_lp(*stem); wr) {
            saved_error_lp = std::format(" [LP saved to {}]", *wr);
          }
        }
        system.release_backend();
        li.park_released_cell();
        SPDLOG_WARN(
            "{}: non-optimal (status {}); the problem has no state "
            "variables, so no elastic repair or backtrack applies — the "
            "scene is infeasible{}",
            sddp_log("Forward",
                     gtopt::uid_of(iteration_index),
                     uid_of(scene_index),
                     uid_of(phase_index)),
            solve_status,
            saved_error_lp);
        return std::unexpected(Error {
            .code = ErrorCode::SolverError,
            .message = std::format("{}: non-optimal (status {}) in the "
                                   "stateless pass",
                                   sddp_log("Forward",
                                            gtopt::uid_of(iteration_index),
                                            uid_of(scene_index),
                                            uid_of(phase_index)),
                                   solve_status),
            .status = solve_status,
        });
      }

      // Pre-elastic notice demoted to DEBUG: the final outcome line
      // ("elastic ok" + "installed fcut") at INFO level is the one-line
      // summary callers expect per infeasible LP.  Keep the status code
      // accessible under `-v` / trace log for deep post-mortems.
      SPDLOG_DEBUG(
          "SDDP Forward [i{} s{} p{}]: non-optimal (status {}), trying elastic"
          " solve",
          gtopt::uid_of(iteration_index),
          uid_of(scene_index),
          uid_of(phase_index),
          solve_status);

      // fcut debug log — PLP plpfact.log parity ("Problema Infactible
      // Ciclo=…, Etapa=…, Simul=…"): the detection record, with the
      // scene-wide solve-attempt counter as the cycle.
      if (m_fcut_log_.enabled()) {
        m_fcut_log_.write(std::format(
            "INFEASIBLE iter={} scene={} phase={} cycle={} status={}",
            gtopt::uid_of(iteration_index),
            uid_of(scene_index),
            uid_of(phase_index),
            attempts,
            solve_status));
      }

      // Infeasibility-loop detection: the (scene, phase) keeps coming
      // back infeasible although every event installs a feasibility cut
      // on phase p-1.  At every multiple of the threshold the LP with the
      // trial state fixed, the trial state and the installed cuts are
      // dumped (infeasibility_dump_after; sddp_failure_dump.hpp).
      std::optional<std::filesystem::path> loop_dump_dir;
      std::vector<SparseRow> loop_cut_rows;
      if (phase_index) {
        loop_dump_dir = count_infeasibility(
            "forward",
            scene_index,
            phase_index,
            iteration_index,
            /*aperture_uid=*/-1,
            li,
            phase_states[previous(phase_index)].outgoing_links);
      }

      // Optional pre-elastic LP dump — gated on `lp_debug` + the user's
      // `lp_debug_{scene,phase}_{min,max}` window (same convention as
      // aperture_pass.cpp:412-421) so it does NOT fire on every
      // cascade backtrack by default.  Captures the phase LP with the
      // trial state from the previous phase FIXED onto state-variable
      // columns — the first infeasible LP of a cascade, complementing
      // the existing `error_*.lp` path (which only dumps when elastic
      // recovery gives up at the deepest backtrack).  Filename:
      //   <log_directory>/preelastic_s<scene>_p<phase>_i<iter>.lp
      if (m_options_.lp_debug && !m_options_.log_directory.empty()
          && (!m_options_.lp_debug_simulation_only || in_simulation)
          && in_lp_debug_range(uid_of(scene_index),
                               uid_of(phase_index),
                               m_options_.lp_debug_scene_min,
                               m_options_.lp_debug_scene_max,
                               m_options_.lp_debug_phase_min,
                               m_options_.lp_debug_phase_max))
      {
        std::error_code mkdir_ec;
        sandbox_create_directories(m_options_.log_directory, mkdir_ec);
        const auto pre_stem = (std::filesystem::path(m_options_.log_directory)
                               / std::format("preelastic_s{}_p{}_i{}",
                                             uid_of(scene_index),
                                             uid_of(phase_index),
                                             iteration_index))
                                  .string();
        if (auto wr = li.write_lp(pre_stem); !wr) {
          SPDLOG_WARN(
              "SDDP Forward [i{} s{} p{}]: failed to save pre-elastic LP "
              "to {}: {}",
              gtopt::uid_of(iteration_index),
              uid_of(scene_index),
              uid_of(phase_index),
              pre_stem,
              wr.error().message);
        }
      }

      // Clone the LP, apply elastic filter, and solve the clone.
      // The original LP remains unmodified (PLP clone pattern).
      auto elastic_result = elastic_solve(scene_index, phase_index, opts);

      // Release solver backend — no-op when low_memory is off.
      system.release_backend();
      // `share_cell_scales`: share this cell's scale vectors with its
      // sibling scenes again right away (see the optimal branch below).
      li.park_released_cell();

      if (elastic_result.has_value() && elastic_result->solved) {
        m_phase_grid_.record(gtopt::uid_of(iteration_index),
                             uid_of(scene_index),
                             uid_of(phase_index),
                             GridCell::Elastic);
        // Track max kappa from elastic solve (single use of clone).
        update_max_kappa(
            scene_index, phase_index, elastic_result->clone, iteration_index);
        // NUMERICAL_ACCEPT (internal #1029, owner design 2026-12-18): a
        // repair V_unit, in the units of the cut it would emit, at most
        // the tolerance floor max(c·eps·|rhs|, k·feasible_eps)
        // (`elastic_tolerance_gap`; c = forward_roundoff_factor, k =
        // forward_tolerance_factor) is roundoff of that cut or the
        // solver's own feasibility tolerance (Colombia s3 p34, CPLEX:
        // V = 2.6e-13 at |rhs| = 2569, the phase infeasible, the clone
        // not).  The LP is feasible: no fcut, no backtrack, no re-solve.
        // The real-cost elastic clone (`elastic_accept_solve`: the
        // original objective plus the state slacks priced at the elastic
        // energy value, the same solve that values an aperture) IS the
        // phase's solution; it is installed on the LP and the phase
        // finishes like an optimal solve.
        if (phase_index
            && (m_options_.forward_tolerance_factor > 0.0
                || m_options_.forward_roundoff_factor > 0.0))
        {
          const auto& in_links =
              phase_states[previous(phase_index)].outgoing_links;
          const double feas_eps =
              opts.feasible_eps.value_or(kDefaultFcutFeasEps);
          const auto gap =
              elastic_tolerance_gap(*elastic_result,
                                    in_links,
                                    m_options_.forward_roundoff_factor,
                                    m_options_.forward_tolerance_factor,
                                    feas_eps);
          if (gap.within) {
            system.ensure_lp_built();
            const auto accept_links = links_within_repair(
                in_links,
                *elastic_result,
                tolerance_accept_floor(gap.rhs_abs,
                                       m_options_.forward_roundoff_factor,
                                       1.0,
                                       feas_eps));
            auto accepted = elastic_accept_solve(
                li,
                accept_links,
                m_options_.elastic_penalty,
                opts,
                ElasticCostPolicy {
                    .energy_alpha = m_options_.elastic_energy_alpha,
                    .base_cost = m_options_.elastic_base_cost.value_or(
                        mean_value_energy_weight(in_links)),
                    .second_pass = elastic_second_pass_algorithm(
                        m_options_.elastic_second_pass),
                });
            if (accepted.has_value()
                && install_elastic_accept_solution(li, in_links, *accepted))
            {
              SPDLOG_INFO(
                  "SDDP Forward [i{} s{} p{}]: declared infeasible "
                  "(status {}), elastic repair V={:.3e} within the "
                  "tolerance floor {:.3e} (|rhs|={:.6g}, roundoff c={:.3g}, "
                  "tolerance k={:.3g}, feasible_eps={:.3g}) — "
                  "NUMERICAL_ACCEPT, no fcut, no re-solve: the real-cost "
                  "elastic solution is the phase's (state moved by "
                  "{:.3g}, repair cost {:.6g})",
                  gtopt::uid_of(iteration_index),
                  uid_of(scene_index),
                  uid_of(phase_index),
                  solve_status,
                  gap.v_unit,
                  gap.floor,
                  gap.rhs_abs,
                  m_options_.forward_roundoff_factor,
                  m_options_.forward_tolerance_factor,
                  feas_eps,
                  accepted->max_move,
                  accepted->repair_cost);
              if (m_fcut_log_.enabled()) {
                m_fcut_log_.write(std::format(
                    "NUMERICAL_ACCEPT iter={} scene={} phase={} "
                    "V={:.17g} V_clone={:.17g} rhs_abs={:.17g} "
                    "floor={:.17g} max_move={:.17g} repair_cost={:.17g} "
                    "value={:.17g}",
                    gtopt::uid_of(iteration_index),
                    uid_of(scene_index),
                    uid_of(phase_index),
                    gap.v_unit,
                    gap.v_clone,
                    gap.rhs_abs,
                    gap.floor,
                    accepted->max_move,
                    accepted->repair_cost,
                    accepted->value));
              }
              update_max_kappa(scene_index,
                               phase_index,
                               accepted->elastic.clone,
                               iteration_index);
              m_forward_numerical_accepts_.fetch_add(1,
                                                     std::memory_order_relaxed);
              if (auto err = finish_solved_phase(
                      /*numerical_accept=*/true,
                      elastic_accept_basis(li, in_links, *accepted));
                  err)
              {
                return std::unexpected(std::move(*err));
              }
              continue;
            }
            SPDLOG_WARN(
                "SDDP Forward [i{} s{} p{}]: elastic repair V={:.3e} within "
                "the tolerance floor {:.3e} but the real-cost elastic "
                "solve failed; handling the phase as infeasible",
                gtopt::uid_of(iteration_index),
                uid_of(scene_index),
                uid_of(phase_index),
                gap.v_unit,
                gap.floor);
            system.release_backend();
            li.park_released_cell();
          }
        }

        // Increment infeasibility counter for this (scene, phase)
        ++m_infeasibility_counter_[scene_index][phase_index];

        // INVARIANT: state_var sol/rcost AND `state.forward_*` fields
        // are updated ONLY from an optimal solve of the ORIGINAL forward
        // LP (see `finish_solved_phase`) or from a NUMERICAL_ACCEPT,
        // whose installed solution is one of the ORIGINAL LP too: the
        // real-cost clone is the LP plus state slacks whose repair is
        // within the tolerance floor, so its primal satisfies the LP to
        // the solver's tolerance, its row duals are the LP's, its
        // reduced costs are recomputed as c − Aᵀy of the LP (the fixing
        // row's dual moves onto the fixed state column) and its
        // objective is the LP's (the priced repair taken out).  The
        // Phase-1 clone below carries a Chinneck objective (all original
        // coefficients zeroed + unit slack costs), so its primal/dual
        // values represent the minimum feasibility gap, not the economic
        // dispatch.  Writing them onto StateVariable or
        // `state.forward_full_obj_physical` would contaminate downstream
        // consumers — next phase's trial propagation and the
        // backward-pass bcut fallback that reads
        // `state_var.reduced_cost_physical()` and
        // `target_state.forward_full_obj_physical`.  The Phase-1 clone is
        // used only to build the fcut below, then destroyed when
        // `elastic_result` goes out of scope at the end of the branch.

        // PLP-style: install a Benders feasibility cut on phase p-1
        // right from the forward pass, so the next forward iteration
        // avoids regenerating the same infeasible trial point.  Uses
        // reduced costs on the dependent state-var columns from the
        // elastic clone (cost_raw at optimum of the relaxed LP).  When
        // the per-(scene, phase) infeasibility counter exceeds
        // multi_cut_threshold, additionally install one bound cut per
        // activated slack (`build_multi_cuts`).
        int mc_added = 0;
        // Largest relative violation, at the trial state of p-1, of the
        // rows installed for this event (`fcut_trial_violation`).  Stays
        // 0 when no installed row cuts the trial off: the backtrack
        // cannot make progress (`forward_no_progress_stop`).
        double max_cut_violation = 0.0;
        // Count of state-variable elements that actually appeared in the
        // installed fcut (survivors of cut_coeff_eps filtering).  Used as
        // the compact `state(N)` suffix on the per-fcut log line — the
        // full `Class:name:col` list is identical iteration after
        // iteration once the cell topology is fixed (a large hydrothermal case
        // shows the same 8 reservoirs for 100s of fcut events) so
        // emitting the names on every line produced a wall of repeated
        // text without diagnostic value.  Operators who want the names
        // can read the iteration-init log line that prints them once.
        int state_elem_count = 0;
        if (phase_index) {
          const auto prev_phase_index = previous(phase_index);
          auto& prev_sys = planning_lp().system(scene_index, prev_phase_index);
          const auto& prev_state = phase_states[prev_phase_index];
          prev_sys.ensure_lp_built();
          // Inward safety margin (`fcut_inward_margin`): the solver keeps
          // a cut on p-1 only to its feasibility tolerance, so a cut on
          // the boundary lets the next trial land a tolerance short and
          // p cycles.  Applied before the trial violation is measured.
          const auto apply_inward = [&](std::span<SparseRow> rows)
          {
            std::ignore = apply_fcut_inward_margin(
                rows,
                prev_state.outgoing_links,
                prev_sys.linear_interface(),
                m_options_.fcut_inward_margin,
                opts.feasible_eps.value_or(kDefaultFcutFeasEps));
          };
          // Deepest aggregated cut (`fcut_deepen`): raise the elastic
          // right-hand side to the support of p's feasible region in the
          // cut's direction, so a phase with many substitutable states
          // is not repaired one vertex per backtrack.
          // Returns true when the row was raised: a deepened row
          // supports p's region and gets no inward margin on top.
          const auto deepen = [&](SparseRow& cut) -> bool
          {
            if (!m_options_.fcut_deepen) {
              return false;
            }
            [[maybe_unused]] const double before = cut.lowb;
            const auto status =
                deepen_feasibility_cut(*elastic_result,
                                       prev_state.outgoing_links,
                                       cut,
                                       opts,
                                       &prev_sys.linear_interface());
            if (status == DeepenStatus::deepened) {
              SPDLOG_DEBUG(
                  "SDDP Forward [i{} s{} p{}]: aggregated fcut deepened "
                  "{:.6g} -> {:.6g}",
                  gtopt::uid_of(iteration_index),
                  uid_of(scene_index),
                  uid_of(phase_index),
                  before,
                  cut.lowb);
              return true;
            }
            return false;
          };
          // prev_sys.linear_interface() no longer accessed directly here —
          // `add_cut_row` routes through the prev-phase system internally.

          const auto infeas_count =
              m_infeasibility_counter_[scene_index][phase_index];

          // `fcut_skip_implied`: a row an installed fcut on p-1 already
          // implies changes nothing there.  p-1 solved to its feasibility
          // tolerance (barrier, crossover none) keeps the installed row
          // only to that tolerance, so the elastic repair re-emits it with
          // a noise-sized trial violation; counted as progress it hid the
          // aggregated fallback and the no-progress escalation (CL-PE
          // Atarjea 2026-12-08: the same two rows installed 514 times).
          int n_implied = 0;
          const auto implied_by_installed = [&](const SparseRow& row) -> bool
          {
            if (!m_options_.fcut_skip_implied) {
              return false;
            }
            if (fcut_implied_by_installed(m_cut_store_.at(scene_index),
                                          uid_of(prev_phase_index),
                                          row))
            {
              ++n_implied;
              return true;
            }
            return false;
          };

          // fcut debug log — one atomic record per cut-emission event
          // (PLP "Comienzan Cortes" + `cf:`/`rhsi:` + "Se agrego corte"
          // block): the mode header, one `cut:` line per coefficient,
          // the `rhs:` line per row (physical units — the emitted rows
          // are physical-space), and the INSTALLED confirmation naming
          // the destination phase.  Written as one string so the
          // scene-parallel forward passes cannot interleave records.
          const auto fcut_log_record =
              [&](std::string_view mode,
                  std::span<const SparseRow> cuts,
                  std::optional<double> v_gap = std::nullopt,
                  double v_first_pass =
                      std::numeric_limits<double>::quiet_NaN(),
                  double second_pass_seconds = 0.0)
          {
            // A due infeasibility-loop dump keeps the rows this event
            // installs, next to the source elastic LP (below).
            if (loop_dump_dir) {
              loop_cut_rows.insert(
                  loop_cut_rows.end(), cuts.begin(), cuts.end());
            }
            if (!m_fcut_log_.enabled()) {
              return;
            }
            const auto key = std::format("iter={} scene={} phase={} dest={}",
                                         gtopt::uid_of(iteration_index),
                                         uid_of(scene_index),
                                         uid_of(phase_index),
                                         uid_of(prev_phase_index));
            // The clone's LP algorithm (`elastic_algorithm`).
            const auto algo = enum_name(resolve_elastic_algorithm(
                m_options_.elastic_algorithm, opts.algorithm));
            // Pass 1 V and the pass-2 wall time (`elastic_second_pass`).
            // V1_clone is the raw (κ-priced) pass-1 clone objective.
            const auto pass2 = std::isnan(v_first_pass)
                ? std::string {}
                : std::format(" pass2={} V1_clone={:.17g} t2={:.6f}",
                              enum_name(m_options_.elastic_second_pass),
                              v_first_pass,
                              second_pass_seconds);
            // Pass-1 clone solve time.
            const double t1 = elastic_result.has_value()
                ? elastic_result->first_pass_seconds
                : 0.0;
            std::string rec = std::format(
                "mode: {} {} algo={} t1={:.6f}{}{}\n",
                mode,
                key,
                algo,
                t1,
                v_gap ? std::format(" V={:.17g} V_clone={:.17g}",
                                    elastic_unit_gap(*elastic_result),
                                    *v_gap)
                      : std::string {},
                pass2);
            rec += format_fcut_cut_lines(prev_state.outgoing_links, cuts);
            rec += std::format("INSTALLED {} rows={}", key, cuts.size());
            m_fcut_log_.write(rec);
          };

          // D11 — PLP convention: aggregated π-weighted feasibility cut
          // AND per-reservoir elastic-dual multi-cuts are **mutually
          // exclusive**.  The PLP `FOneFeasRay` boolean in
          // `plp-agrespd.f::AgrElastici` switches between the two
          // modes at the call site; we replicate that here.
          //
          // Stacking both (gtopt's pre-2026-04 behaviour) over-
          // constrains p_{t-1}: the aggregated cut already excludes
          // the infeasible trial point via a single hyperplane, and
          // adding per-reservoir bound cuts on top introduces
          // potentially inconsistent elastic-dual slices that can
          // make p_{t-1} itself infeasible — the observed collapse
          // on plp_2_years phase 27.
          //
          // Threshold ≤ 0: immediately use multi-cut; > 0: wait for
          // `infeas_count ≥ threshold` cumulative events at this
          // (scene, phase) before switching.  The counter is
          // persistent (does not reset on successful solves).
          //
          // The `state_repair` / `elastic_recursive` family is fully
          // self-contained (D4 in the plp-mode design log): it never
          // enters the aggregated OR multi-cut branches, and the
          // multi_cut_threshold auto-switch does not apply.
          const bool use_multi_cut = !plp_family_mode
              && ((m_options_.elastic_filter_mode
                   == ElasticFilterMode::multi_cut)
                  || (m_options_.multi_cut_threshold == 0)
                  || (m_options_.multi_cut_threshold > 0
                      && infeas_count >= m_options_.multi_cut_threshold));
          const bool use_aggregated_cut = !plp_family_mode && !use_multi_cut;

          // `fcut_box_check = clip` (internal #1029): limit new rows to
          // p-1's physical state box before installing them.  A row no
          // box state satisfies becomes its box maximum (the strongest
          // version satisfiable there); a set infeasible over the box
          // (with the fcuts already on p-1) gets each new bound shifted
          // by its minimal violation.  The part beyond the box is the
          // physical shortfall the box cannot cover: logged, not
          // dropped.
          // This event's fcut was limited to the box of p-1
          // (`forward_accept_elastic = box_clipped`).
          bool event_box_clipped = false;
          const auto box_clip =
              [&](std::span<SparseRow> rows, std::string_view kind)
          {
            if (m_options_.fcut_box_check == FcutBoxMode::off || rows.empty()) {
              return;
            }
            const auto installed = installed_fcut_rows(
                m_cut_store_.at(scene_index), uid_of(prev_phase_index));
            const auto clip =
                fcut_box_clip(rows, installed, prev_state.outgoing_links, opts);
            if (clip.n_clipped == 0 && clip.n_shifted == 0
                && !clip.joint_failed)
            {
              return;
            }
            event_box_clipped = true;
            log_fcut_box_clip(clip,
                              FcutEventIds {
                                  .iteration = gtopt::uid_of(iteration_index),
                                  .scene = uid_of(scene_index),
                                  .phase = uid_of(phase_index),
                                  .dest = uid_of(prev_phase_index),
                              },
                              kind,
                              rows.size(),
                              m_fcut_log_);
          };

          // Aggregated feasibility cut — emitted ONLY when we are
          // NOT in multi-cut mode (D11 exclusivity).  Uses the α-free
          // Birge-Louveaux π-weighted builder from commit ae4ba13d,
          // which reads row duals of the fixing equations (not
          // reduced costs) from the elastic clone.
          auto feas_cut = use_aggregated_cut
              ? build_feasibility_cut_physical(prev_state.outgoing_links,
                                               elastic_result->link_infos,
                                               elastic_result->clone,
                                               m_options_.cut_coeff_eps,
                                               infeas_count,
                                               m_options_.feasibility_cut_links)
              : SparseRow {};

          if (use_aggregated_cut) {
            sddp_fcut_tag.apply_to(feas_cut);
            // variable_uid = prev phase UID from master (#426) — without
            // this the row carries unknown_uid=-1 which serialises as
            // `sddp_fcut_-1_…`, rejected by CoinLpIO's row-name validator.
            feas_cut.variable_uid = uid_of(prev_phase_index);
            feas_cut.context =
                make_iteration_context(uid_of(scene_index),
                                       uid_of(phase_index),
                                       gtopt::uid_of(iteration_index),
                                       infeas_count);
            if (!deepen(feas_cut)) {
              apply_inward(std::span(&feas_cut, 1));
            }
          }
          if (use_aggregated_cut && !implied_by_installed(feas_cut)) {
            box_clip(std::span(&feas_cut, 1), "aggregated");
            max_cut_violation = std::max(
                max_cut_violation,
                fcut_trial_violation(feas_cut, prev_state.outgoing_links));
            // α stays pinned at `[0, 0]` (bootstrap) on a feasibility
            // cut.  Feasibility cuts only assert "these master states
            // cause downstream infeasibility" — they convey no lower
            // bound on the true future cost.  α is only freed by
            // aperture/Benders backward-pass optimality cuts.
            const auto cut_row = add_cut_row(planning_lp(),
                                             scene_index,
                                             prev_phase_index,
                                             CutType::Feasibility,
                                             feas_cut,
                                             m_options_.cut_coeff_eps);
            store_cut(scene_index,
                      prev_phase_index,
                      feas_cut,
                      CutType::Feasibility,
                      cut_row);
            fcut_log_record("aggregated", std::span(&feas_cut, 1));
          }

          // state_repair (alias plp): per-link single-variable cuts
          // from the unit-cost elastic clone
          // (`build_plp_feasibility_cuts` — AgrElastici parity,
          // FOneFeasRay=FALSE).  elastic_recursive: ONE aggregated
          // Füllner–Rebennack §17.3 cut whose intercept folds the
          // installed cut rows' contribution through the clone
          // optimum (`build_elastic_recursive_cut`).  Install plumbing
          // mirrors multi_cut (add_rows + record_cut_row + store_cut);
          // eps = 0.0 keeps every emitted coefficient verbatim (the
          // builders' own tolerances already filtered them).  There is
          // deliberately NO fallback to the aggregated fcut builder
          // and NO degenerate-family drop.
          if (plp_family_mode) {
            const auto family_ctx =
                make_iteration_context(uid_of(scene_index),
                                       uid_of(phase_index),
                                       gtopt::uid_of(iteration_index),
                                       infeas_count);
            auto plp_cuts = (elastic_mode == ElasticFilterMode::state_repair)
                ? build_plp_feasibility_cuts(*elastic_result,
                                             prev_state.outgoing_links,
                                             family_ctx,
                                             m_options_.fact_eps)
                : build_elastic_recursive_cut(*elastic_result,
                                              prev_state.outgoing_links,
                                              family_ctx,
                                              m_options_.fact_eps);
            // Aggregated frcut rows carry the prev-phase uid — same
            // invariant as the aggregated fcut (master #426): an
            // unknown_uid serialises as `sddp_frcut_-1_…`, rejected by
            // CoinLpIO's row-name validator.  `state_repair` also returns
            // an aggregated row when the clone optimum depends on a state
            // it keeps fixed; its per-link rows carry their element uid.
            for (auto& pc : plp_cuts.cuts) {
              if (pc.variable_uid == unknown_uid) {
                pc.variable_uid = uid_of(prev_phase_index);
              }
            }

            if (plp_cuts.status == PlpCutStatus::cuts_added) {
              apply_inward(plp_cuts.cuts);
              box_clip(plp_cuts.cuts, enum_name(elastic_mode));
              for (const auto& pc : plp_cuts.cuts) {
                max_cut_violation = std::max(
                    max_cut_violation,
                    fcut_trial_violation(pc, prev_state.outgoing_links));
              }
              auto& prev_li = planning_lp()
                                  .system(scene_index, prev_phase_index)
                                  .linear_interface();
              auto cut_row = prev_li.numrows_as_index();
              for (auto& pc : plp_cuts.cuts) {
                std::ignore = prev_li.filter_cut_row(pc, 0.0);
              }
              prev_li.add_rows(plp_cuts.cuts, 0.0);
              for (const auto& pc : plp_cuts.cuts) {
                prev_li.record_cut_row(pc);
                store_cut(scene_index,
                          prev_phase_index,
                          pc,
                          CutType::Feasibility,
                          cut_row);
                ++cut_row;
                ++mc_added;
              }
              fcut_log_record(enum_name(elastic_mode),
                              plp_cuts.cuts,
                              elastic_result->clone.get_obj_value()
                                  - elastic_result->clone.get_obj_constant(),
                              elastic_result->v_first_pass,
                              elastic_result->second_pass_seconds);
            } else {
              // HOLGURAS (PLP IStat = −1): the elastic clone solved
              // to optimality but every ray/σ fell below the FactEPS
              // tolerances — the elastic repaired feasibility without
              // implicating any state, so no valid state cut exists.
              // PLP tolerates this only in the dual (backward) phase;
              // the forward (primal) pass declares the scene
              // infeasible for the iteration.  (`fail` cannot reach
              // here — a non-optimal clone has `solved == false` and
              // takes the "relaxed clone infeasible" branch below.)
              SPDLOG_WARN(
                  "SDDP Forward [i{} s{} p{}]: {} elastic returned "
                  "HOLGURAS (all rays/duals below fact_eps={:.1e}) — "
                  "declaring scene s{} infeasible for iter i{}",
                  gtopt::uid_of(iteration_index),
                  uid_of(scene_index),
                  uid_of(phase_index),
                  enum_name(elastic_mode),
                  m_options_.fact_eps,
                  uid_of(scene_index),
                  iteration_index);
              if (m_fcut_log_.enabled()) {
                m_fcut_log_.write(
                    std::format("HOLGURAS iter={} scene={} phase={} mode={} "
                                "fact_eps={:.1e}",
                                gtopt::uid_of(iteration_index),
                                uid_of(scene_index),
                                uid_of(phase_index),
                                enum_name(elastic_mode),
                                m_options_.fact_eps));
              }
              return std::unexpected(Error {
                  .code = ErrorCode::SolverError,
                  .message =
                      std::format("{}: {} elastic returned HOLGURAS (no state "
                                  "movement; status {})",
                                  sddp_log("Forward",
                                           gtopt::uid_of(iteration_index),
                                           uid_of(scene_index),
                                           uid_of(phase_index)),
                                  enum_name(elastic_mode),
                                  solve_status),
              });
            }
          }

          if (use_multi_cut) {
            auto mc_cuts = build_multi_cuts(
                *elastic_result,
                prev_state.outgoing_links,
                make_iteration_context(uid_of(scene_index),
                                       uid_of(phase_index),
                                       gtopt::uid_of(iteration_index),
                                       infeas_count),
                m_options_.cut_coeff_eps,
                infeas_count);
            // `multi_cut_projection`: a per-state bound is valid only
            // when that state alone must close the gap; project each
            // bound on p's feasible region, drop substitutable states.
            if (m_options_.multi_cut_projection && !mc_cuts.empty()) {
              MultiCutProjectionStats proj_stats;
              [[maybe_unused]] const auto n_built = mc_cuts.size();
              mc_cuts = project_multi_cuts(*elastic_result,
                                           prev_state.outgoing_links,
                                           std::move(mc_cuts),
                                           opts,
                                           &proj_stats,
                                           &prev_sys.linear_interface());
              if (proj_stats.dropped + proj_stats.failed > 0) {
                SPDLOG_DEBUG(
                    "SDDP Forward [i{} s{} p{}]: multi_cut projection kept "
                    "{} of {} per-state bound(s) ({} substitutable, {} "
                    "failed)",
                    gtopt::uid_of(iteration_index),
                    uid_of(scene_index),
                    uid_of(phase_index),
                    proj_stats.kept,
                    n_built,
                    proj_stats.dropped,
                    proj_stats.failed);
              }
            }
            // Bulk install — Feasibility cuts have no α-release coupling
            // (only Optimality cuts trigger `bound_alpha_for_cut` in the
            // unified `add_cut_row`), so the per-cut path reduces to
            // `add_row + record_cut_row`.  Replace the N-call loop with one
            // `add_rows` dispatch + a tight bookkeeping loop, saving N-1
            // backend round-trips.  Critical on the elastic-recovery path
            // where multi-cut can install dozens of cuts per attempt.
            apply_inward(mc_cuts);
            std::erase_if(mc_cuts, implied_by_installed);
            box_clip(mc_cuts, "multi_cut");
            for (const auto& mc : mc_cuts) {
              max_cut_violation =
                  std::max(max_cut_violation,
                           fcut_trial_violation(mc, prev_state.outgoing_links));
            }
            if (!mc_cuts.empty()) {
              auto& li = planning_lp()
                             .system(scene_index, prev_phase_index)
                             .linear_interface();
              auto cut_row = li.numrows_as_index();
              for (auto& mc : mc_cuts) {
                std::ignore = li.filter_cut_row(mc, m_options_.cut_coeff_eps);
              }
              li.add_rows(mc_cuts, m_options_.cut_coeff_eps);
              for (const auto& mc : mc_cuts) {
                // Mirror `LinearInterface::add_cut_row`'s per-cut bookkeeping
                // (no-op when low_memory_mode == off).
                li.record_cut_row(mc);
                store_cut(scene_index,
                          prev_phase_index,
                          mc,
                          CutType::Feasibility,
                          cut_row);
                ++cut_row;
                ++mc_added;
              }
              fcut_log_record("multi_cut", mc_cuts);
            }

            // P0-B fallback (2026-04-23): if `build_multi_cuts`
            // filtered every link (all |π| < slack_tol — happens
            // on near-degenerate elastic solves where the dual is
            // numerically zero at the vertex), fall back to the
            // aggregated π-weighted `build_feasibility_cut_physical`.
            // Without this fallback the forward pass would silently
            // install zero cuts, then loop until
            // `forward_max_attempts` exhausts — a silent convergence
            // failure indistinguishable from a successful cut install
            // in the logs.  Mirrors PLP's `AgrElastici` which always
            // emits a single aggregated elastic-filter cut.
            if (mc_added == 0) {
              SPDLOG_WARN(
                  "SDDP Forward [i{} s{} p{}]: multi_cut produced 0 cuts "
                  "(all |π| < slack_tol, no state alone closes the gap, the "
                  "gap depends on a state the elastic clone keeps fixed, or "
                  "every row is implied by an installed fcut) — "
                  "falling back to aggregated "
                  "Benders fcut on p{} to avoid silent convergence loop",
                  gtopt::uid_of(iteration_index),
                  uid_of(scene_index),
                  uid_of(phase_index),
                  uid_of(prev_phase_index));

              feas_cut = build_feasibility_cut_physical(
                  prev_state.outgoing_links,
                  elastic_result->link_infos,
                  elastic_result->clone,
                  m_options_.cut_coeff_eps,
                  infeas_count,
                  m_options_.feasibility_cut_links);
              sddp_fcut_tag.apply_to(feas_cut);
              // Same uid invariant as the non-multi-cut path (master #426)
              // — avoids `sddp_fcut_-1_…` rows that CoinLpIO rejects.
              feas_cut.variable_uid = uid_of(prev_phase_index);
              feas_cut.context =
                  make_iteration_context(uid_of(scene_index),
                                         uid_of(phase_index),
                                         gtopt::uid_of(iteration_index),
                                         infeas_count);
              if (!deepen(feas_cut)) {
                apply_inward(std::span(&feas_cut, 1));
              }
            }
            if (mc_added == 0 && !implied_by_installed(feas_cut)) {
              box_clip(std::span(&feas_cut, 1), "aggregated");
              max_cut_violation = std::max(
                  max_cut_violation,
                  fcut_trial_violation(feas_cut, prev_state.outgoing_links));

              const auto cut_row = add_cut_row(planning_lp(),
                                               scene_index,
                                               prev_phase_index,
                                               CutType::Feasibility,
                                               feas_cut,
                                               m_options_.cut_coeff_eps);
              store_cut(scene_index,
                        prev_phase_index,
                        feas_cut,
                        CutType::Feasibility,
                        cut_row);
              ++mc_added;
              fcut_log_record("aggregated", std::span(&feas_cut, 1));
            }
          }

          if (n_implied > 0) {
            SPDLOG_DEBUG(
                "SDDP Forward [i{} s{} p{}]: skipped {} fcut row(s) already "
                "implied by an installed fcut on p{} (fcut_skip_implied)",
                gtopt::uid_of(iteration_index),
                uid_of(scene_index),
                uid_of(phase_index),
                n_implied,
                uid_of(prev_phase_index));
            if (m_fcut_log_.enabled()) {
              m_fcut_log_.write(
                  std::format("IMPLIED iter={} scene={} phase={} dest={} "
                              "rows={}",
                              gtopt::uid_of(iteration_index),
                              uid_of(scene_index),
                              uid_of(phase_index),
                              uid_of(prev_phase_index),
                              n_implied));
            }
          }

          // Escalation (`forward_no_progress_stop`): when the
          // multi_cut / single_cut row(s) do not cut off p-1's trial
          // state — the clone keeps this phase's installed fcut rows
          // hard, so a phase infeasible only through them yields ~0
          // state duals ("multi_cut produced 0 cuts") and an empty or
          // box-clamped fallback — solve a second clone that relaxes
          // those rows (`elastic_recursive`, Füllner–Rebennack §17.3)
          // and install its recursive certificate, whose intercept
          // folds the relaxed rows' duals.  The no-progress check below
          // then judges the escalated cut.
          if (!plp_family_mode && m_options_.forward_no_progress_stop
              && max_cut_violation <= fcut_no_progress_tol)
          {
            system.ensure_lp_built();
            auto escalated_elastic =
                elastic_solve(scene_index,
                              phase_index,
                              opts,
                              ElasticFilterMode::elastic_recursive);
            system.release_backend();
            li.intern_cell_scales();
            if (escalated_elastic.has_value() && escalated_elastic->solved) {
              // Distinct CutKey `extra`: the aggregated cut of this
              // event already carries `infeas_count`, the multi_cut
              // siblings `infeas_count · 4096 + link`.
              constexpr int kEscalatedExtraStride = 4096;
              auto escalated = build_elastic_recursive_cut(
                  *escalated_elastic,
                  prev_state.outgoing_links,
                  make_iteration_context(uid_of(scene_index),
                                         uid_of(phase_index),
                                         gtopt::uid_of(iteration_index),
                                         (infeas_count * kEscalatedExtraStride)
                                             + (kEscalatedExtraStride - 1)),
                  m_options_.fact_eps);
              if (escalated.status == PlpCutStatus::cuts_added) {
                apply_inward(escalated.cuts);
                box_clip(escalated.cuts, "elastic_recursive (escalated)");
                double escalated_violation = 0.0;
                for (auto& pc : escalated.cuts) {
                  pc.variable_uid = uid_of(prev_phase_index);
                  escalated_violation = std::max(
                      escalated_violation,
                      fcut_trial_violation(pc, prev_state.outgoing_links));
                }
                auto& prev_li = planning_lp()
                                    .system(scene_index, prev_phase_index)
                                    .linear_interface();
                auto cut_row = prev_li.numrows_as_index();
                for (auto& pc : escalated.cuts) {
                  std::ignore = prev_li.filter_cut_row(pc, 0.0);
                }
                prev_li.add_rows(escalated.cuts, 0.0);
                for (const auto& pc : escalated.cuts) {
                  prev_li.record_cut_row(pc);
                  store_cut(scene_index,
                            prev_phase_index,
                            pc,
                            CutType::Feasibility,
                            cut_row);
                  ++cut_row;
                  ++mc_added;
                }
                fcut_log_record("elastic_recursive (escalated)",
                                escalated.cuts);
                SPDLOG_INFO(
                    "SDDP Forward [i{} s{} p{}]: {} fcut does not cut off "
                    "the trial state of p{}; escalated to a "
                    "elastic_recursive certificate (relative violation "
                    "{:.3g})",
                    gtopt::uid_of(iteration_index),
                    uid_of(scene_index),
                    uid_of(phase_index),
                    enum_name(m_options_.elastic_filter_mode),
                    uid_of(prev_phase_index),
                    escalated_violation);
                max_cut_violation =
                    std::max(max_cut_violation, escalated_violation);
              }
            }
          }

          // Count the state-variable elements that actually appeared in
          // the installed cut (survivors of cut_coeff_eps filtering).
          // The list of names is deterministic for a given (scene, phase)
          // cell (it's just `prev_state.outgoing_links` filtered by the
          // cut), so we no longer print them on every fcut line — the
          // count alone is enough for at-a-glance health monitoring.
          // Under state_repair every installed row is a
          // single-variable cut, so the element count IS the row
          // count; under elastic_recursive the single aggregated row
          // stands for the event.
          // Infeasibility-loop dump due at this event: add the source
          // elastic clone that generated the cut(s) and the cut rows,
          // so an invalid (m)cut can be traced back to its origin.
          if (loop_dump_dir) {
            add_source_elastic_to_loop_dump(*loop_dump_dir,
                                            iteration_index,
                                            scene_index,
                                            elastic_result->clone,
                                            loop_cut_rows,
                                            prev_state.outgoing_links);
          }
          if (plp_family_mode) {
            state_elem_count = mc_added;
          } else {
            for (const auto& link : prev_state.outgoing_links) {
              if (use_aggregated_cut
                  && !feas_cut.cmap.contains(link.source_col))
              {
                continue;
              }
              ++state_elem_count;
            }
          }

          // One-line per infeasible LP, emitted *after* the fcut (and any
          // multi-cuts) have been installed on prev_li.  Timing is
          // deliberate — the log signals a completed cut install, not
          // merely the detection of infeasibility.  obj / opex values are
          // deliberately absent: the clone's objective is a feasibility
          // gap, not a cost, and mixing it into the forward-pass log
          // would invite misinterpretation.  Trailing tag distinguishes
          // the two control-flow modes:
          //   `fail-stop` (default): scene's forward pass exits this
          //     iteration after the fcut is installed; the next
          //     iteration restarts from p1 with the new cut available
          //     in the global cut store.
          //   `backtrack→p{}` (legacy): phase_idx is decremented and
          //     p-1 is re-solved under the new fcut.  Matches PLP's
          //     "retrocedemos a la etapa anterior" log in faseprim.
          if (m_options_.forward_fail_stop) {
            SPDLOG_INFO(
                "SDDP Forward [i{} s{} p{}]: elastic → fcut on p{} "
                "(infeas_count={}{}, state({})) fail-stop scene",
                gtopt::uid_of(iteration_index),
                uid_of(scene_index),
                uid_of(phase_index),
                uid_of(prev_phase_index),
                infeas_count,
                mc_added > 0 ? std::format(" +{}mc", mc_added) : "",
                state_elem_count);

            // Scene-level fail-stop: the fcut on p-1 has been installed
            // and persists in the global cut store across iterations.
            // Returning Error here causes `run_forward_pass_all_scenes`
            // to set `scene_feasible[scene_index] = 0` for this iter
            // (other scenes continue uninterrupted); the next iteration
            // restarts every scene's forward pass from p1 with the
            // freshly accumulated cuts.
            return std::unexpected(Error {
                .code = ErrorCode::SolverError,
                .message =
                    std::format("{}: fail-stop after elastic fcut on p{} "
                                "(infeas_count={})",
                                sddp_log("Forward",
                                         gtopt::uid_of(iteration_index),
                                         uid_of(scene_index),
                                         uid_of(phase_index)),
                                uid_of(prev_phase_index),
                                infeas_count),
            });
          }

          // No-progress guard (`forward_no_progress_stop`): re-solving
          // p-1 is pointless when no installed row cuts off its trial
          // state, or when p-1 already returned this very trial state
          // in this pass (the cut set did not shrink its region).  The
          // re-solve would reproduce the same infeasible p forever
          // (the 2026-12-06 CL-PE s14/p7 loop: 16 500 identical
          // backtracks; the elastic repair needed reservoir states
          // outside their boxes, the cut was clamped to the box edge
          // the trial already sat on).
          if (m_options_.forward_no_progress_stop) {
            std::vector<double> trial;
            trial.reserve(prev_state.outgoing_links.size());
            for (const auto& link : prev_state.outgoing_links) {
              trial.push_back(link_trial_value(link));
            }
            auto& seen = fcut_trials[static_cast<std::size_t>(phase_idx - 1)];
            const bool repeated =
                std::ranges::any_of(seen,
                                    [&trial](const auto& old)
                                    { return same_trial_state(old, trial); });
            const bool ineffective = max_cut_violation <= fcut_no_progress_tol;
            // Tolerance snap (`forward_snap_tol`): an ineffective cut
            // whose elastic repair moves the state only by a
            // tolerance-sized amount means p is infeasible by a solver-
            // tolerance margin, not for want of a reachable state.
            // Re-solve p once, cold, at the repaired state.
            const auto pidx = static_cast<std::size_t>(phase_idx);
            if ((repeated || ineffective) && m_options_.forward_snap_tol > 0.0
                && snap_spent[pidx] == 0)
            {
              auto repaired = snap_repaired_state(*elastic_result,
                                                  prev_state.outgoing_links,
                                                  m_options_.forward_snap_tol);
              if (repaired.has_value()) {
                SPDLOG_INFO(
                    "SDDP Forward [i{} s{} p{}]: elastic repair moves the "
                    "state of p{} by at most {:.3g} (within forward_snap_tol"
                    "={:.3g}); re-solving p{} cold at the repaired state",
                    gtopt::uid_of(iteration_index),
                    uid_of(scene_index),
                    uid_of(phase_index),
                    uid_of(prev_phase_index),
                    repaired->max_move,
                    m_options_.forward_snap_tol,
                    uid_of(phase_index));
                snap_states[pidx] = std::move(repaired->values);
                snap_spent[pidx] = 1;
                if (backtrack_stop_requested()) {
                  return backtrack_cancelled(phase_index);
                }
                continue;  // phase_idx unchanged: re-solve p
              }
            }
            // `forward_accept_elastic`: no state of p-1 can be steered
            // to repair p (box_clipped: its fcut was limited to the box)
            // — accept the priced elastic repair instead of failing the
            // scene, and re-solve p at the repaired state.
            const auto accept_mode = m_options_.forward_accept_elastic;
            const bool accept_allowed =
                accept_mode == ForwardAcceptElastic::always
                || (accept_mode == ForwardAcceptElastic::box_clipped
                    && event_box_clipped);
            if ((repeated || ineffective) && accept_allowed
                && try_accept(event_box_clipped ? "box_clipped"
                                                : "no_progress"))
            {
              if (backtrack_stop_requested()) {
                return backtrack_cancelled(phase_index);
              }
              continue;  // phase_idx unchanged: re-solve p
            }
            if (repeated || ineffective) {
              return std::unexpected(
                  forward_no_progress_error(scene_index,
                                            phase_index,
                                            iteration_index,
                                            system,
                                            *elastic_result,
                                            prev_state.outgoing_links,
                                            repeated,
                                            max_cut_violation));
            }
            seen.push_back(std::move(trial));
          }

          SPDLOG_INFO(
              "SDDP Forward [i{} s{} p{}]: elastic → fcut on p{} "
              "(infeas_count={}{}, state({})) backtrack→p{}",
              gtopt::uid_of(iteration_index),
              uid_of(scene_index),
              uid_of(phase_index),
              uid_of(prev_phase_index),
              infeas_count,
              mc_added > 0 ? std::format(" +{}mc", mc_added) : "",
              state_elem_count,
              uid_of(prev_phase_index));

          // PLP-style backtrack: step phase_idx back to p-1 and re-solve
          // it with the new fcut.  If p-1 is now infeasible too, the
          // next iteration of the while loop will install another fcut
          // on p-2 and recurse — bounded by `forward_max_attempts`.
          if (backtrack_stop_requested()) {
            return backtrack_cancelled(phase_index);
          }
          --phase_idx;
          continue;
        }
        // `elastic_result` (and its clone) is destroyed here.  No value
        // from the Chinneck Phase-1 LP survives this block.
      } else {
        // Elastic filter could not produce a feasibility cut.  Two
        // mutually exclusive reasons:
        //   A. phase_index == 0 (no predecessor phase to cut on)
        //   B. the state-variable-relaxed clone was itself infeasible
        //      (infeasibility rooted outside state-variable bounds —
        //       e.g. demand balance, flow limits, or a pre-installed
        //       cut row — which the elastic filter cannot relax)
        // Per SDDP theory, no recovery is possible from either — the
        // scene is declared infeasible for this iteration.  The caller
        // (run_forward_pass_all_scenes) sets scene_feasible[s] = 0 when
        // it sees the returned Error; compute_iteration_bounds then
        // excludes this scene from UB/LB.  Retries on the same state
        // cannot change this outcome.
        //
        // Dump the original (pre-elastic) LP to <log_directory>/
        // error_s<scene_uid>_p<phase_uid>_i<iteration_index>.lp so the
        // user can diagnose offline.  `elastic_solve` never touches the
        // original LP (PLP clone pattern), so `system.linear_interface()`
        // still holds the state that failed.  `release_backend()` above
        // may have dropped the solver object under low_memory; rebuild
        // it before writing.  Failure to write is non-fatal — we log a
        // warning and continue returning the original error.
        //
        // Gated on `lp_debug`: each LP is ~8 MB on a CEN-sized case and
        // a stalled SDDP run can emit dozens of them per iteration.  The
        // window filter (`lp_debug_*_min/max`) is intentionally NOT
        // applied here — a fatal scene-infeasibility is by definition
        // outside expected behavior and the user shouldn't have to know
        // the right window in advance to capture it.
        std::string saved_error_lp;
        std::string saved_elastic_lp;
        if (const auto error_stem = forward_error_lp_stem(
                scene_index, phase_index, iteration_index))
        {
          system.ensure_lp_built();
          const auto& stem = *error_stem;
          // `linear_interface().write_lp` appends ".lp" but keeps the
          // stem verbatim.  `SystemLP::write_lp` would additionally
          // tack on `_scene_X_phase_Y`, duplicating the UIDs already
          // baked into our stem — so we bypass it.
          if (auto wr = system.linear_interface().write_lp(stem); wr) {
            saved_error_lp = *wr;
          } else {
            SPDLOG_WARN(
                "SDDP Forward [i{} s{} p{}]: failed to save error LP "
                "to {}: {}",
                gtopt::uid_of(iteration_index),
                uid_of(scene_index),
                uid_of(phase_index),
                stem,
                wr.error().message);
          }

          // Also persist the elastic clone (if elastic_solve returned
          // one) so post-mortem can diagnose WHY the state-variable
          // relaxation alone couldn't restore feasibility — the
          // original LP + the unsolved clone together pinpoint rows
          // the filter cannot relax.  Suffix `_elastic` so the two
          // files are colocated and trivially distinguishable.
          if (elastic_result.has_value()) {
            const auto elastic_stem = stem + "_elastic";
            if (auto wr = elastic_result->clone.write_lp(elastic_stem); wr) {
              saved_elastic_lp = *wr;
            } else {
              SPDLOG_WARN(
                  "SDDP Forward [i{} s{} p{}]: failed to save elastic "
                  "clone LP to {}: {}",
                  gtopt::uid_of(iteration_index),
                  uid_of(scene_index),
                  uid_of(phase_index),
                  elastic_stem,
                  wr.error().message);
            }
          }
        }

        // fcut debug log — the no-cut outcome (PLP's failure branch:
        // no state cut exists, the scene is declared infeasible).
        if (m_fcut_log_.enabled()) {
          m_fcut_log_.write(std::format(
              "FAIL iter={} scene={} phase={} status={} reason={}",
              gtopt::uid_of(iteration_index),
              uid_of(scene_index),
              uid_of(phase_index),
              solve_status,
              !phase_index ? "no-predecessor" : "relaxed-clone-infeasible"));
        }

        SPDLOG_WARN(
            "SDDP Forward [i{} s{} p{}]: elastic filter produced no "
            "feasibility cut — declaring phase p{} and scene s{} "
            "infeasible for iter i{} (solver status {}, reason: {}){}",
            gtopt::uid_of(iteration_index),
            uid_of(scene_index),
            uid_of(phase_index),
            uid_of(phase_index),
            uid_of(scene_index),
            iteration_index,
            solve_status,
            !phase_index ? "no predecessor phase to cut on"
                         : "relaxed clone infeasible",
            saved_error_lp.empty() && saved_elastic_lp.empty()
                ? std::string {}
                : std::format(
                      " [LP{} saved to {}{}{}]",
                      saved_elastic_lp.empty() ? "" : "s",
                      saved_error_lp,
                      (saved_error_lp.empty() || saved_elastic_lp.empty())
                          ? ""
                          : " + ",
                      saved_elastic_lp));
        if (!phase_index
            && !report_first_phase_fcut_cutoff(
                scene_index, phase_index, iteration_index, system, opts))
        {
          // Nothing upstream can be cut on: the first phase's own data
          // are infeasible.  Name the tools that find the cause fast.
          SPDLOG_WARN(
              "SDDP Forward [i{} s{} p{}]: the first phase is infeasible on "
              "its own data.  Likely causes and remedies: (1) a bound "
              "inversion (pmin > pmax, a must-run floor above capacity, "
              "lmin > lmax, emin > emax, ...) — keep "
              "sanity_options.bound_check = strict (the default) to reject "
              "it at load time; (2) otherwise rerun with --set "
              "lp_error=true (or --lp-error) and run the solver's conflict "
              "refiner / IIS on the saved error LP (CPLEX: 'read <lp>', "
              "'optimize', "
              "'tools conflict', 'display conflict all'; HiGHS: IIS).",
              gtopt::uid_of(iteration_index),
              uid_of(scene_index),
              uid_of(phase_index));
        }
        return std::unexpected(Error {
            .code = ErrorCode::SolverError,
            .message = std::format("{}: elastic filter produced no "
                                   "feasibility cut (status {})",
                                   sddp_log("Forward",
                                            gtopt::uid_of(iteration_index),
                                            uid_of(scene_index),
                                            uid_of(phase_index)),
                                   solve_status),
        });
      }
    } else {
      // Phase solved normally — counter is intentionally NOT reset.
      // Persistent counter (PLP convention): see `finish_solved_phase`.
      if (auto err = finish_solved_phase(/*numerical_accept=*/false); err) {
        return std::unexpected(std::move(*err));
      }
    }
  }

  // Sum per-phase opex AFTER the backtracking loop exits successfully
  // (phase_idx == num_phases).  Under PLP-style backtracking a phase
  // may be solved multiple times before moving forward, so
  // accumulating total_opex inside the loop would double-count.  Each
  // `state.forward_objective` holds the value from that phase's FINAL
  // (forward-moving) optimal solve — the sum here is the scene's UB
  // contribution.
  //
  // Audit accumulators: keep separate sums of `forward_objective`
  // (= obj − α, the per-phase opex) and `forward_full_obj_physical`
  // (= obj including α), plus the count of phase_states actually
  // included.  When the per-phase INFO log's opex sum doesn't match
  // ``total_opex`` reported below, this audit makes the breakdown
  // explicit so a unit-mismatch or aggregation bug surfaces fast.
  double total_full_obj = 0.0;
  int num_phases_summed = 0;
  // The stateless single pass runs the phases of a scene concurrently,
  // one window each: only this window's phases are read (the others are
  // being written by their own drivers).
  const auto sum_begin = m_stateless_pass_ ? first_phase : Index {0};
  const auto sum_end = m_stateless_pass_ ? end_phase : num_phases;
  for (const auto pi : iota_range<PhaseIndex>(sum_begin, sum_end)) {
    const auto& st = phase_states[pi];
    total_opex += st.forward_objective;
    total_full_obj += st.forward_full_obj_physical;
    ++num_phases_summed;
  }

  // Guard against NaN in total forward-pass cost.  Can happen when
  // inherited cuts cause solver ill-conditioning (barrier failure with
  // subsequent dual fallback producing NaN values).
  if (std::isnan(total_opex)) {
    SPDLOG_WARN(
        "SDDP Forward [i{} s{}]: total_opex is NaN —"
        " solver ill-conditioning",
        gtopt::uid_of(iteration_index),
        uid_of(scene_index));
    return std::unexpected(Error {
        .code = ErrorCode::SolverError,
        .message = std::format("{}: forward pass total cost is NaN",
                               sddp_log("Forward",
                                        gtopt::uid_of(iteration_index),
                                        uid_of(scene_index))),
    });
  }

  const auto fwd_scene_s =
      std::chrono::duration<double>(std::chrono::steady_clock::now()
                                    - fwd_scene_start)
          .count();
  // The stateless pass reports per phase (the `opex=` line above) and
  // per scene (`run_stateless_pass`); this per-window line is debug.
  const auto done_level =
      m_stateless_pass_ ? spdlog::level::debug : spdlog::level::info;
  GTOPT_LOG(done_level,
            "SDDP Forward [i{} s{}]: {}done, opex={} ({:.1f}s) [thread {}]",
            gtopt::uid_of(iteration_index),
            uid_of(scene_index),
            window.has_value()
                ? std::format(
                      "{} p{}..p{} ",
                      m_shared_root_pass_.load() ? "shared-root" : "re-forward",
                      uid_of(PhaseIndex {first_phase}),
                      uid_of(PhaseIndex {end_phase - 1}))
                : std::string {},
            format_si(total_opex),
            fwd_scene_s,
            std::hash<std::thread::id> {}(fwd_tid) % 10000);

  // Cost-accounting audit: report the breakdown so a divergence
  // between the per-phase ``opex=…`` INFO log sum and ``total_opex``
  // is visible at a glance.  ``Σobj`` is the sum of
  // forward_full_obj_physical (= per-phase obj including α);
  // ``Σopex`` is the sum of forward_objective (= per-phase obj − α);
  // their difference is the cumulative α contribution this scene
  // saw across all phases.  On iter 0 (α=0 throughout) ``Σopex ==
  // Σobj`` must hold; on later iters ``Σobj − Σopex`` is the α-
  // weighted future-cost claim that downstream cuts must justify.
  SPDLOG_DEBUG(
      "SDDP Forward [i{} s{}]: cost audit — phases={} Σopex={} Σobj={} "
      "α-claim={} (Σobj−Σopex)",
      gtopt::uid_of(iteration_index),
      uid_of(scene_index),
      num_phases_summed,
      format_si(total_opex),
      format_si(total_full_obj),
      format_si(total_full_obj - total_opex));
  return total_opex;
}

bool SDDPMethod::report_first_phase_fcut_cutoff(SceneIndex scene_index,
                                                PhaseIndex phase_index,
                                                IterationIndex iteration_index,
                                                SystemLP& system,
                                                const SolverOptions& opts)
{
  const auto phase_uid = uid_of(phase_index);
  std::vector<const StoredCut*> fcuts;
  for (const auto& sc : m_cut_store_.at(scene_index)) {
    if (sc.type == CutType::Feasibility && sc.phase_uid == phase_uid) {
      fcuts.push_back(&sc);
    }
  }
  if (fcuts.empty()) {
    return false;
  }

  system.ensure_lp_built();
  auto probe =
      system.linear_interface().clone(LinearInterface::CloneKind::shallow);
  for (const auto* sc : fcuts) {
    probe.set_row_bounds(
        sc->row, -LinearProblem::DblMax, LinearProblem::DblMax);
  }
  const auto r = probe.resolve(opts);
  const bool cut_off = r.has_value() && probe.is_optimal();
  system.release_backend();
  if (!cut_off) {
    return false;
  }

  constexpr std::size_t kMaxListed = 8;
  std::string listed;
  for (const auto* sc : fcuts | std::views::take(kMaxListed)) {
    listed += std::format("{}row {} (i{}, {} state(s), rhs {:.6g})",
                          listed.empty() ? "" : "; ",
                          static_cast<int>(sc->row),
                          gtopt::uid_of(sc->iteration_index),
                          sc->coefficients.size(),
                          sc->rhs);
  }
  if (fcuts.size() > kMaxListed) {
    listed += std::format("; ... (+{} more)", fcuts.size() - kMaxListed);
  }
  SPDLOG_ERROR(
      "SDDP Forward [i{} s{} p{}]: the fixed initial state of scene s{} is "
      "cut off only by the {} feasibility cut(s) installed on p{} — "
      "without them p{} is feasible on its own data.  With valid cuts "
      "the scene is infeasible from its initial state; otherwise a cut "
      "is invalid (e.g. multi_cut per-state bounds under "
      "multi_cut_projection = false).  Cuts: {}",
      gtopt::uid_of(iteration_index),
      uid_of(scene_index),
      uid_of(phase_index),
      uid_of(scene_index),
      fcuts.size(),
      uid_of(phase_index),
      uid_of(phase_index),
      listed);
  if (m_fcut_log_.enabled()) {
    m_fcut_log_.write(std::format("P1CUTOFF iter={} scene={} phase={} cuts={}",
                                  gtopt::uid_of(iteration_index),
                                  uid_of(scene_index),
                                  uid_of(phase_index),
                                  fcuts.size()));
  }
  return true;
}

Error SDDPMethod::forward_no_progress_error(SceneIndex scene_index,
                                            PhaseIndex phase_index,
                                            IterationIndex iteration_index,
                                            SystemLP& system,
                                            ElasticResult& elastic,
                                            std::span<const StateVarLink> links,
                                            bool repeated,
                                            double max_cut_violation)
{
  const auto prev_phase_index = previous(phase_index);
  const auto reason = repeated
      ? std::format(
            "p{} returned a trial state it already returned in "
            "this pass (cycle)",
            uid_of(prev_phase_index))
      : std::format(
            "no feasibility-cut row cuts off the trial state of p{} "
            "(max relative violation {:.3g})",
            uid_of(prev_phase_index),
            max_cut_violation);

  // The state links the elastic repair moved: trial value, the value
  // the repair needed (v̂ + dx · col_scale, the cut builders' point)
  // and the source box.  A required value outside the box means the
  // phase is infeasible for every reachable state of p-1.
  std::string moved;
  int n_moved = 0;
  constexpr int kMaxListed = 8;
  if (elastic.solved) {
    const auto sol_raw = elastic.clone.get_col_sol_raw();
    for (const auto& [link, info] : std::views::zip(links, elastic.link_infos))
    {
      if (!info.relaxed) {
        continue;
      }
      const double sup = info.sup_col != ColIndex {unknown_index}
          ? sol_raw[info.sup_col]
          : 0.0;
      const double sdn = info.sdn_col != ColIndex {unknown_index}
          ? sol_raw[info.sdn_col]
          : 0.0;
      const double dx = sdn - sup;
      if (dx == 0.0) {
        continue;
      }
      if (++n_moved > kMaxListed) {
        continue;
      }
      const double trial = link_trial_value(link);
      const double required =
          trial + (dx * elastic.clone.get_col_scale(link.dependent_col));
      moved += std::format(
          "{}{}:{}.{} trial={:.6g} required={:.6g} "
          "box=[{:.6g}, {:.6g}]",
          moved.empty() ? "" : "; ",
          link.class_name.full_name(),
          link.name.empty() ? std::format("{}", link.uid)
                            : std::string {link.name},
          link.col_name,
          trial,
          required,
          link.source_low,
          link.source_upp);
    }
  }
  if (n_moved > kMaxListed) {
    moved += std::format("; ... (+{} more)", n_moved - kMaxListed);
  }

  std::string saved;
  if (const auto error_stem =
          forward_error_lp_stem(scene_index, phase_index, iteration_index))
  {
    system.ensure_lp_built();
    const auto& stem = *error_stem;
    if (auto wr = system.linear_interface().write_lp(stem); wr) {
      saved = *wr;
    }
    if (auto wr = elastic.clone.write_lp(stem + "_elastic"); wr) {
      saved += (saved.empty() ? "" : " + ") + *wr;
    }
  }

  if (m_fcut_log_.enabled()) {
    m_fcut_log_.write(
        std::format("NOPROGRESS iter={} scene={} phase={} "
                    "dest={} reason={}",
                    gtopt::uid_of(iteration_index),
                    uid_of(scene_index),
                    uid_of(phase_index),
                    uid_of(prev_phase_index),
                    repeated ? "cycle" : "ineffective-cut"));
  }

  SPDLOG_WARN(
      "SDDP Forward [i{} s{} p{}]: backtrack made no progress — {}; phase "
      "p{} is infeasible for every trial state the backtrack can reach, "
      "declaring scene s{} infeasible for iter i{} "
      "(forward_no_progress_stop).  State links moved by the elastic "
      "repair: [{}]{}",
      gtopt::uid_of(iteration_index),
      uid_of(scene_index),
      uid_of(phase_index),
      reason,
      uid_of(phase_index),
      uid_of(scene_index),
      gtopt::uid_of(iteration_index),
      moved.empty() ? std::string {"none"} : moved,
      saved.empty() ? std::string {" (rerun with --lp-error to save the LPs)"}
                    : std::format(" [LPs saved to {}]", saved));

  return Error {
      .code = ErrorCode::SolverError,
      .message = std::format("{}: backtrack made no progress — {}",
                             sddp_log("Forward",
                                      gtopt::uid_of(iteration_index),
                                      uid_of(scene_index),
                                      uid_of(phase_index)),
                             reason),
  };
}

}  // namespace gtopt
