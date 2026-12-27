/**
 * @file      monolithic_method.cpp
 * @brief     Implementation of MonolithicMethod::solve()
 * @date      2026-03-24
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <format>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <tuple>
#include <vector>

#include <gtopt/as_label.hpp>
#include <gtopt/build_info.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/cut_audit_lp.hpp>
#include <gtopt/cut_coeff_filter.hpp>
#include <gtopt/future_cost_lp.hpp>
#include <gtopt/label_maker.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_debug_writer.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/run_control.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/solver_monitor.hpp>
#include <gtopt/solver_status.hpp>
#include <gtopt/utils.hpp>
#include <gtopt/work_pool.hpp>

namespace gtopt
{

auto install_monolithic_boundary_cuts(PlanningLP& planning_lp)
    -> std::expected<void, Error>
{
  if (planning_lp.boundary_cuts_installed()) {
    return {};
  }
  // Mark first: a failed install must not be retried with half of the
  // α columns already registered (the error ends the run anyway).
  planning_lp.mark_boundary_cuts_installed();
  const auto num_scenes = static_cast<Index>(planning_lp.systems().size());

  // The active FutureCost element is the ONLY source of the monolithic
  // boundary-cut configuration — `sddp_options` is never read here.  The
  // legacy `monolithic_options.boundary_*` keys were translated into the
  // element at planning load (`resolve_future_cost_aliases`).  The element's
  // fields are mapped onto a fresh `SDDPOptions` (the loader's carrier) by
  // `apply_future_cost_config`, the same mapping SDDPMethod uses.
  const auto* future_cost = active_future_cost(planning_lp);
  SDDPOptions bc_opts;
  // The monolithic LP installs every coefficient of a boundary cut: the
  // SDDP filter `sddp_options.cut_coeff_eps` does not apply here.
  bc_opts.cut_coeff_eps = 0.0;
  if (future_cost != nullptr) {
    apply_future_cost_config(*future_cost, bc_opts);
  }
  if (future_cost != nullptr
      && future_cost->use_user_alpha.value_or(
          DefaultRef<Bool> {"future-cost", "use-user-alpha"}))
  {
    // User-overridable FCF: the modeller's α DecisionVariable + UserConstraint
    // rows already carry the recourse; the boundary-cut FCF must be absent.
    if (!bc_opts.boundary_cuts_file.empty()) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "FutureCost '{}': use_user_alpha and cuts_file are mutually "
              "exclusive — the user-authored α + cuts replace the "
              "boundary-cut FCF, so supplying both is ambiguous",
              future_cost->name),
      });
    }
    SPDLOG_INFO(
        "MonolithicMethod: FutureCost '{}' use_user_alpha — no boundary cuts "
        "loaded (the user α + UserConstraint rows are the FCF)",
        future_cost->name);
  } else if (!bc_opts.boundary_cuts_file.empty()
             && bc_opts.boundary_cuts_mode != BoundaryCutsMode::noload)
  {
    // Relative paths resolve against `input_directory`, and `x.csv` to
    // `x.csv.zst` / `.gz` when only the compressed file exists — the one
    // resolution SDDP uses (`resolve_boundary_cuts_path`).
    auto boundary_cuts_file =
        resolve_boundary_cuts_path(planning_lp, bc_opts.boundary_cuts_file)
            .string();
    // Cut audit + splice, same entry point as SDDPMethod.
    if (std::filesystem::exists(boundary_cuts_file)) {
      auto prepared =
          cuts::prepare_boundary_cuts_file(planning_lp, boundary_cuts_file);
      if (!prepared) {
        return std::unexpected(std::move(prepared.error()));
      }
      boundary_cuts_file = std::move(*prepared);
    }
    const auto boundary_cuts_mode = bc_opts.boundary_cuts_mode;
    const auto boundary_cut_sharing = bc_opts.boundary_cut_sharing;
    SPDLOG_INFO(
        "MonolithicMethod: loading boundary cuts from FutureCost '{}' ({})",
        bc_opts.boundary_cuts_file,
        boundary_cuts_file);
    // Drop-tolerance on tiny cut coefficients: the method-neutral default
    // (not `sddp_options.cut_coeff_eps` — monolithic never reads SDDP keys).
    bc_opts.cut_coeff_eps = PlanningOptionsLP::default_sddp_cut_coeff_eps;
    // The process-wide physical cut filter settings were set by
    // SDDPMethod only, so a monolithic run kept {rel_eps 0, safe_drop
    // false}: the absolute drop above was the legacy PLAIN drop (no bound
    // relaxation: it can cut off feasible end states) and the relative
    // rule was off.  Use the same method-neutral defaults.
    set_cut_coeff_filter_settings({
        .rel_eps = PlanningOptionsLP::default_sddp_cut_coeff_rel_eps,
        .safe_drop = PlanningOptionsLP::default_sddp_cut_coeff_safe_drop,
    });

    // ── Register α (future-cost) state variables ──
    // The boundary-cut loader installs each cut as `α + Σ wvᵣ·efinᵣ ≥ FCF`
    // and *skips* the cut entirely when `find_alpha_state_var` returns
    // nullptr.  SDDP registers α via `SDDPMethod::initialize_alpha_variables`;
    // the monolithic path never did, so every boundary cut was silently
    // dropped (0 "Boundary" rows in the assembled LP).  Register α here —
    // on every (scene, phase), mirroring `register_alpha_variables` — before
    // loading so the loader binds the cuts.  α carries the same objective
    // coefficient (respecting `scale_alpha` / auto-scale) and is freed from
    // its bootstrap pin by the cut install (`bound_alpha_for_cut`).
    // Auto-scale α from the boundary-cut coefficients — the SAME shared
    // computation SDDPMethod uses (`boundary_cut_scale_alpha`): average each
    // state column over all cut rows and round the max magnitude up to the
    // next power of ten.  Keeping a single entry point means α is scaled
    // identically regardless of solver method.
    const double scale_alpha = boundary_cut_scale_alpha(
        planning_lp, boundary_cuts_file, bc_opts.scale_alpha);
    bc_opts.scale_alpha = scale_alpha;
    SPDLOG_INFO("MonolithicMethod: boundary-cut scale_alpha {}", scale_alpha);
    // `phi_expectation` pre-scan (mirrors `SDDPMethod::initialize_solver`):
    // NVarPhi terminal φ_j columns, one per plane hydrology in the CSV,
    // priced `p_s/NVarPhi`, carrying the RAW per-hydrology cuts.  The
    // monolithic objective includes the priced φ term natively (no
    // forward-pass strip exists here), so the reported objective carries
    // the terminal `E_j[FCF_j]` at the optimum's volumes automatically.
    std::size_t terminal_phi_count = 0;
    // Same terminal-layout check as SDDPMethod::initialize_solver.
    if (auto ok =
            check_boundary_cut_layout(boundary_cuts_mode, boundary_cut_sharing);
        !ok)
    {
      return std::unexpected(std::move(ok.error()));
    }
    if (boundary_cuts_mode == BoundaryCutsMode::phi_expectation) {
      terminal_phi_count = boundary_cut_scene_count(boundary_cuts_file);
      SPDLOG_INFO(
          "MonolithicMethod: phi_expectation — NVarPhi={} plane "
          "hydrologies in '{}'",
          terminal_phi_count,
          boundary_cuts_file);
    }
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      // cut_sharing stays `none` (monolithic does no intermediate-phase
      // sharing — it is one big LP); `boundary_cut_sharing` controls only
      // the TERMINAL α layout, so multicut lays down N terminal varphi_s
      // for the boundary-cut loader to route per source scenario.
      // Under `phi_expectation`, `terminal_phi_count` overrides the
      // terminal layout with the NVarPhi φ_j columns.
      register_alpha_variables(planning_lp,
                               scene_index,
                               scale_alpha,
                               CutSharingMode::none,
                               boundary_cut_sharing,
                               /*register_as_state_variable=*/true,
                               /*markov=*/nullptr,
                               terminal_phi_count,
                               /*release_after=*/true,
                               /*stop_requested=*/ {},
                               /*persistent_dependent_phases=*/false,
                               /*terminal_alpha_per_scenario=*/true);
    }

    // Build per-scene phase state info (alpha columns + outgoing links)
    const auto num_phases_bc = planning_lp.systems().empty()
        ? 0UZ
        : planning_lp.systems().front().size();

    // Freeze the base-row count on every (scene, phase) BEFORE installing the
    // boundary cuts below — mirroring SDDPMethod (sddp_method.cpp:509).  This
    // flips `is_cut_phase` (m_base_numrows_set_) true so each boundary-cut row
    // routes through `LinearInterface::compose_physical` (× col_scale,
    // ÷ scale_objective) instead of being emitted raw via `add_row_raw`.
    // Without it the monolithic boundary cuts installed UNSCALED at
    // scale_objective ≠ 1: α and the cut RHS stayed physical while the
    // objective had already been divided by scale_objective, leaving α
    // under-weighted by scale_objective — which inflated the reservoir
    // water-value duals (50–315×) and forced spurious water hoarding.
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      for (const auto phase_index :
           iota_range<PhaseIndex>(0, static_cast<Index>(num_phases_bc)))
      {
        planning_lp.system(scene_index, phase_index)
            .linear_interface()
            .save_base_numrows();
      }
    }
    StrongIndexVector<SceneIndex, StrongIndexVector<PhaseIndex, PhaseStateInfo>>
        scene_phase_states;
    scene_phase_states.resize(
        static_cast<std::size_t>(num_scenes),
        StrongIndexVector<PhaseIndex, PhaseStateInfo>(num_phases_bc));

    const LabelMaker label_maker {};

    auto bc_result = load_boundary_cuts_csv(planning_lp,
                                            boundary_cuts_file,
                                            bc_opts,
                                            label_maker,
                                            scene_phase_states);
    if (bc_result) {
      SPDLOG_INFO(
          "MonolithicMethod: loaded {} boundary cuts from FutureCost '{}' "
          "(max iteration {})",
          bc_result->count,
          bc_opts.boundary_cuts_file,
          bc_result->max_iteration);

      // ── α-rebase restitution (mean-shift) ──
      // When `boundary_cuts_mean_shift` is on (default), the loader
      // subtracts the per-scene offset `c` (the cut value at each
      // reservoir's efin target — see TASK 2) from every cut RHS and
      // returns it in `alpha_offsets_per_scene`.  The substitution α =
      // α' + c shifts the LP's reported objective by −c, so we add `c`
      // back via `add_obj_constant` on each scene's last-phase
      // LinearInterface — exactly the Python oracle's `obj_constant`
      // restitution (`build_fcf_alpha_terms`).  This is now unified with
      // SDDP: `add_obj_constant` reaches the solver's NATIVE objective
      // offset (see `SolverBackend::set_obj_offset`), and `SDDPMethod`
      // performs the mirror fold into each scene's FIRST-phase master LP.
      // In monolithic there is one LP per scene, so the last phase IS the
      // whole LP.  Offsets are zero when the shift is disabled, making this
      // a no-op then.
      //
      // The loader returns the constant to add: the offset times the prices
      // of the shifted α columns (`terminal_shift_weight`), the same value
      // `SDDPMethod::initialize_solver` folds back.
      const auto& restitution = bc_result->alpha_restitution_per_scene;
      const auto last_phase = planning_lp.simulation().last_phase_index();
      for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
        const double c = to_size(scene_index) < restitution.size()
            ? restitution[scene_index]
            : 0.0;
        if (c != 0.0) {
          planning_lp.system(scene_index, last_phase)
              .linear_interface()
              .add_obj_constant(c);
        }
      }

      // ── α finite box (GPU-clean) ──
      // The boundary-cut install released the last-phase α from its
      // bootstrap pin and floored it (`bound_alpha_for_cut`), but left the
      // UPPER bound at +∞ — α is the one remaining FREE column in the
      // assembled monolithic LP, which GPU first-order / heuristic backends
      // reject (cuOpt PDLP / feasibility-jump cannot project a free column;
      // it trips the "Free variable found" presolve warning).  α is SIGNED
      // (cost-to-go relative to the mean-shifted expected final state), so
      // it needs a finite BOX `[floor, ceil]`, not a one-sided floor.  Now
      // that the FULL boundary-cut set is installed, re-bound each scene's
      // last-phase α with `bound_above=true`: the floor and ceiling are both
      // derived from the cut's SIGNED subgradients × each referenced STATE
      // VARIABLE's signed [min,max] range — any state column (reservoir
      // efin, battery energy, …), not reservoirs only — via signed interval
      // arithmetic, in the rebased-physical frame (`cut.lowb` carries the
      // mean-shift `c`) and divided by `scale_alpha` by the physical bound
      // setters.  Only safe here — NOT in the SDDP per-cut path, where a
      // later cut can legitimately raise α above an early-cut-derived
      // ceiling.
      for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
        apply_alpha_floor(planning_lp,
                          scene_index,
                          last_phase,
                          SystemKind::forward,
                          /*bound_above=*/true);
      }
    } else {
      // A FutureCost the case names but that is missing or unreadable is
      // an error by default (`input_options.missing_cuts_file`): running
      // on silently drops the future-cost function.
      const auto msg =
          std::format("FutureCost cuts_file '{}' ({}) could not be loaded: {}",
                      bc_opts.boundary_cuts_file,
                      boundary_cuts_file,
                      bc_result.error().message);
      if (planning_lp.options().input_options().effective_missing_cuts_file()
          == MissingCutsFilePolicy::error)
      {
        return std::unexpected(Error {
            .code = ErrorCode::FileIOError,
            .message = std::format(
                "{} (fix the path, which is relative to input_directory; "
                "set boundary_cuts_mode = \"noload\" on the FutureCost, or "
                "options.input_options.missing_cuts_file = \"warn\")",
                msg),
        });
      }
      SPDLOG_WARN("MonolithicMethod: {}", msg);
    }
  }

  return {};
}

namespace
{

/// Whether a phase passes a state (reservoir volume, battery energy,
/// built capacity, ...) on to a later one.
[[nodiscard]] bool monolithic_phases_linked(const PlanningLP& planning_lp)
{
  const auto& sim = planning_lp.simulation();
  for (const auto& phase_systems : planning_lp.systems()) {
    for (const auto& sys : phase_systems) {
      for (const auto& [key, state] :
           sim.state_variables(sys.scene().index(), sys.phase().index()))
      {
        if (!state.dependent_variables().empty()) {
          return true;
        }
      }
    }
  }
  return false;
}

/// The lower bound and gap of every cell, for `solver_status.json`.  Call
/// it once no scene task is running.
[[nodiscard]] std::vector<StatusSolveBound> monolithic_solve_bounds(
    const PlanningLP& planning_lp)
{
  // JSON has no inf / nan: a value that is not finite is not written.
  const auto finite = [](std::optional<double> v)
  { return v.has_value() && std::isfinite(*v) ? v : std::nullopt; };
  std::vector<StatusSolveBound> out;
  for (const auto& phase_systems : planning_lp.systems()) {
    for (const auto& sys : phase_systems) {
      const auto sol = sys.linear_interface().solution_bound();
      StatusSolveBound cell {
          .scene = std::int64_t {value_of(sys.scene().uid())},
          .phase = std::int64_t {value_of(sys.phase().uid())},
          .objective = finite(sol.objective),
          .relaxed_tolerance = sol.relaxed_tolerance,
      };
      if (sol.best_bound.has_value()) {
        cell.best_bound = finite(sol.best_bound->value);
        cell.approximate = sol.best_bound->approximate;
        if (sol.best_bound->approximate) {
          cell.bound_error = finite(sol.best_bound->error);
        }
      }
      if (sol.gap.has_value()) {
        cell.gap_abs = finite(sol.gap->abs);
        cell.gap = sol.gap->rel;
      }
      if (const auto& start = sys.last_mip_start_report();
          start.has_value() && start->mip_proven)
      {
        cell.mip_skipped = start->mip_skipped;
      }
      out.push_back(cell);
    }
  }
  return out;
}

}  // namespace

auto MonolithicMethod::solve(PlanningLP& planning_lp, const SolverOptions& opts)
    -> std::expected<int, Error>
{
  // ── Monitoring setup ──
  const auto solve_start = std::chrono::steady_clock::now();
  const auto num_scenes = static_cast<Index>(planning_lp.systems().size());

  SPDLOG_INFO("MonolithicMethod: starting {} scene(s)", num_scenes);

  // `resolve_scene_phases` solves one LP per phase, in order.
  if (const auto num_phases = planning_lp.simulation().phases().size();
      num_phases > 1 && monolithic_phases_linked(planning_lp))
  {
    SPDLOG_WARN(
        "MonolithicMethod: the {} phases are solved in sequence, each one "
        "without seeing the cost it leaves to the next, but storage or "
        "capacity expansion links them: the result is not the optimum of "
        "the whole horizon.  Put all the stages in one phase, or use "
        "method = 'sddp'",
        num_phases);
  }

  // Signal manager: a stop request (SIGTERM / SIGINT / SIGHUP) during
  // this solve raises the solver interrupt word, so a running LP / MIP
  // returns at once with its incumbent (plugins that support it, see
  // `gtopt_solver_set_interrupt_flag`).  SIGUSR2 prints the elapsed time.
  const ProcessControl::InterruptScope interrupt_scope;
  const auto status_reporter = ProcessControl::instance().add_status_reporter(
      [solve_start, num_scenes]
      {
        return std::format("monolithic: solving {} scene(s) for {:.1f} s",
                           num_scenes,
                           std::chrono::duration<double>(
                               std::chrono::steady_clock::now() - solve_start)
                               .count());
      });

  // ── Run-control API: stop files ──
  // The API stop file (`<output>/sddp_stop_request.json`) and the
  // sentinel file raise the same graceful stop as the first SIGTERM: the
  // running LP / MIP returns its incumbent (InterruptScope above) and the
  // status file ends as "stopped".  Polled every `api_update_interval`;
  // a file the `api_stop_auth` policy does not trust is ignored (one
  // warning).
  std::jthread stop_file_poller;
  if (!api_stop_request_file.empty() || !sentinel_file.empty()) {
    const auto watches = std::make_shared<const std::array<StopFileWatch, 2>>(
        std::array<StopFileWatch, 2> {
            StopFileWatch {
                api_stop_request_file, api_stop_auth, "API stop file"},
            StopFileWatch {sentinel_file, api_stop_auth, "sentinel file"},
        });
    const auto poll = [watches]
    {
      if (!(*watches)[0].requested() && !(*watches)[1].requested()) {
        return false;
      }
      SPDLOG_INFO(
          "MonolithicMethod: stop file found, requesting a graceful stop");
      ProcessControl::instance().request_stop(StopLevel::graceful, "stop file");
      return true;
    };
    // First check on this thread: a file present before the solve stops
    // it deterministically (no race with the poller's start).
    if (!poll()) {
      const auto interval =
          std::max(api_update_interval, std::chrono::milliseconds {50});
      stop_file_poller = std::jthread(
          [poll, interval](const std::stop_token& stoken)
          {
            std::mutex mtx;
            std::condition_variable_any cv;
            while (!stoken.stop_requested()) {
              {
                std::unique_lock lock(mtx);
                std::ignore =
                    cv.wait_for(lock, stoken, interval, [] { return false; });
              }
              if (!stoken.stop_requested() && poll()) {
                return;
              }
            }
          });
    }
  }

  // ── Boundary cuts (FutureCost element) ──
  // Installed once per PlanningLP: the `--lp-file` dump installs them
  // BEFORE writing the model (gtopt_lp_runner), so the file is the LP
  // as solved; this call is then a no-op.
  if (auto bc = install_monolithic_boundary_cuts(planning_lp); !bc) {
    return std::unexpected(std::move(bc.error()));
  }

  auto effective_opts = opts;

  std::atomic<int> scenes_done {0};
  std::mutex times_mutex;
  std::vector<double> scene_times(num_scenes, 0.0);

  // The pool is created AFTER every local the scene tasks capture by
  // reference (effective_opts, scenes_done, times_mutex, scene_times):
  // on any exception / early-error unwinding path the pool destructor
  // then joins its still-running workers BEFORE those locals are
  // destroyed (reverse declaration order).  With the pool declared
  // first (the previous layout), a scene failing while its siblings
  // were mid-solve destroyed `scene_times` et al. under the running
  // tasks — a use-after-free.
  auto pool = make_solver_work_pool(
      /*cpu_factor=*/2.0,
      /*cpu_threshold_override=*/0.0,
      /*scheduler_interval=*/std::chrono::milliseconds(50),
      /*memory_limit_mb=*/planning_lp.options().sddp_pool_memory_limit_mb(),
      /*pool_label=*/"MonolithicMethod solve pool");

  SolverMonitor monitor(api_update_interval);
  if (enable_api && !api_status_file.empty()) {
    monitor.start(*pool, solve_start, "MonolithicMonitor");
  }

  // Terminal status document.  `final_status` is "done", "stopped" when
  // a stop request (SIGTERM / SIGINT / SIGHUP) cut the solve short, or
  // "error" — written on every error path too, so the file never stays
  // "running".  `proven_optimal` fills `converged` (false on a Partial
  // run that kept a MIP incumbent).
  const auto write_terminal_status =
      [&](std::string_view final_status,
          std::optional<bool> proven_optimal = std::nullopt)
  {
    if (!enable_api || api_status_file.empty()) {
      return;
    }
    const double elapsed = std::chrono::duration<double>(
                               std::chrono::steady_clock::now() - solve_start)
                               .count();

    SolverStatusDocument doc {
        .elapsed_s = status_rounded(elapsed, 3),
        .status = std::string {final_status},
        .total_scenes = num_scenes,
        .scenes_done = scenes_done.load(),
        .method = std::string {"monolithic"},
    };
    doc.converged = proven_optimal;
    // Version, run-manifest audit reference and loaded solver plugins.
    fill_status_header(doc);
    // Query the actual solver identity from the first available LP
    if (!planning_lp.systems().empty()
        && !planning_lp.systems().front().empty())
    {
      const auto& li = planning_lp.systems().front().front().linear_interface();
      doc.solver = std::string {li.solver_id()};
    }
    {
      const std::scoped_lock lk(times_mutex);
      std::vector<double> times;
      times.reserve(scene_times.size());
      for (const auto t : scene_times) {
        times.push_back(status_rounded(t, 4));
      }
      doc.scene_times = std::move(times);
    }
    doc.realtime = monitor.realtime_status();
    doc.solve_bounds = monolithic_solve_bounds(planning_lp);

    SolverMonitor::write_status(solver_status_to_json(doc), api_status_file);
  };

  try {
    using future_t = std::future<std::expected<void, Error>>;

    const LpDebugWriter lp_writer(
        lp_debug ? lp_debug_directory : std::string {}, lp_debug_compression);
    if (lp_writer.is_active()) {
      std::error_code dir_ec;  // a failure surfaces as a write warning
      sandbox_create_directories(lp_debug_directory, dir_ec);
      const auto lp_stem =
          (std::filesystem::path(lp_debug_directory) / "gtopt_lp").string();
      for (const auto& phase_systems : planning_lp.systems()) {
        for (const auto& system : phase_systems) {
          const auto su = system.scene().uid();
          const auto pu = system.phase().uid();
          if (!in_lp_debug_range(su,
                                 pu,
                                 lp_debug_scene_min,
                                 lp_debug_scene_max,
                                 lp_debug_phase_min,
                                 lp_debug_phase_max))
          {
            continue;
          }
          if (auto lp_result = system.write_lp(lp_stem,
                                               LpFileFormat::lp,
                                               LpFormatFallback::other_format,
                                               lp_writer.codec());
              !lp_result)
          {
            SPDLOG_WARN("{}", lp_result.error().message);
          }
        }
      }
      SPDLOG_INFO("MonolithicMethod: wrote LP debug file(s) to {}_*.lp{}",
                  lp_stem,
                  fio::codec_extension(lp_writer.codec()));
    }

    std::vector<future_t> futures;
    futures.reserve(planning_lp.systems().size());

    for (auto&& [scene_index, phase_systems] :
         enumerate<SceneIndex>(planning_lp.systems()))
    {
      auto result = pool->submit(
          [&, scene_index]
          {
            SPDLOG_TRACE("MonolithicMethod: scene {} starting", scene_index);
            const auto t_scene = std::chrono::steady_clock::now();
            auto r = planning_lp.resolve_scene_phases(
                scene_index, phase_systems, effective_opts);
            const double elapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now()
                                              - t_scene)
                    .count();
            {
              const std::scoped_lock lk(times_mutex);
              scene_times[scene_index] = elapsed;
            }
            ++scenes_done;
            SPDLOG_INFO("MonolithicMethod: scene {} done in {:.3f}s ({}/{})",
                        scene_index,
                        elapsed,
                        scenes_done.load(),
                        num_scenes);
            return r;
          });
      if (result.has_value()) {
        futures.push_back(std::move(*result));
      } else {
        return std::unexpected(Error {
            .code = ErrorCode::InternalError,
            .message = std::format("Failed to submit scene {} to work pool",
                                   scene_index),
        });
      }
    }

    // Join ALL scene futures BEFORE acting on any failure: an early
    // return while sibling scene tasks are still running would start
    // destroying this frame ahead of the pool's worker join.  The pool
    // now outlives the captured locals (see its declaration above), but
    // draining first also keeps the error deterministic — the FIRST
    // failed scene wins regardless of completion order.
    std::optional<Error> first_error;
    for (auto& future : futures) {
      try {
        if (auto result = future.get(); !result && !first_error.has_value()) {
          first_error = std::move(result.error());
        }
      } catch (const std::exception& e) {
        if (!first_error.has_value()) {
          first_error = Error {
              .code = ErrorCode::InternalError,
              .message = std::format("scene solve task threw: {}", e.what()),
          };
        }
      }
    }
    if (first_error.has_value()) {
      monitor.stop();
      // Always a terminal status (#1214): a cell kept with a
      // feasible MIP incumbent (#1131) ends the run Partial — outputs are
      // written — and a hard failure ends it too; the file used to stay
      // "running" unless a stop had been requested.  "done" with
      // `converged = false` = finished, not proven optimal.
      if (ProcessControl::instance().stop_requested()) {
        write_terminal_status("stopped");
      } else if (first_error->code == ErrorCode::SolverError) {
        write_terminal_status("done", /*proven_optimal=*/false);
      } else {
        write_terminal_status("error", /*proven_optimal=*/false);
      }
      return std::unexpected(std::move(*first_error));
    }

    // ── Kappa threshold checking ──
    {
      const auto& sim = planning_lp.planning().simulation;
      const auto kappa_mode = sim.kappa_warning.value_or(
          DefaultRef<KappaWarningMode> {"simulation", "kappa-warning"});
      // kappa_mode = off everywhere: no kappa read, no kappa log.
      if (kappa_mode != KappaWarningMode::none
          && planning_lp.options().kappa_enabled())
      {
        const double threshold = sim.kappa_threshold.value_or(
            DefaultRef<double> {"simulation", "kappa-threshold"});
        double max_kappa = -1.0;
        for (auto&& [si, phase_systems_ref] :
             enumerate<SceneIndex>(planning_lp.systems()))
        {
          for (auto&& [pi, system] : enumerate<PhaseIndex>(phase_systems_ref)) {
            const auto& li = system.linear_interface();
            const auto kappa_opt = li.get_kappa();
            if (!kappa_opt.has_value()) {
              continue;  // backend reported unavailable — skip entirely
            }
            const double kappa = *kappa_opt;
            max_kappa = std::max(max_kappa, kappa);
            if (kappa > threshold) {
              SPDLOG_WARN(
                  "High kappa {:.2e} (threshold {:.2e}) at scene {} phase {}",
                  kappa,
                  threshold,
                  system.scene().uid(),
                  system.phase().uid());
              // `diagnose` saves the LP as `save_lp` does; its extra
              // Benders-cut analysis is SDDP-only (no cuts here).
              if ((kappa_mode == KappaWarningMode::save_lp
                   || kappa_mode == KappaWarningMode::diagnose)
                  && !lp_debug_directory.empty())
              {
                std::error_code dir_ec;  // failure → write warning below
                sandbox_create_directories(lp_debug_directory, dir_ec);
                const auto stem =
                    (std::filesystem::path(lp_debug_directory)
                     / as_label(
                         "kappa", system.scene().uid(), system.phase().uid()))
                        .string();
                if (auto r = li.write_lp(stem)) {
                  SPDLOG_WARN("Saved high-kappa LP to {}", *r);
                } else {
                  SPDLOG_WARN("{}", r.error().message);
                }
              }
            }
          }
        }
        planning_lp.set_sddp_summary({
            .max_kappa = max_kappa,
        });
      }
    }

    // ── Write monitoring status file ──
    monitor.stop();
    {
      const double total_elapsed =
          std::chrono::duration<double>(std::chrono::steady_clock::now()
                                        - solve_start)
              .count();
      SPDLOG_INFO("MonolithicMethod: all {} scene(s) done in {:.3f}s",
                  num_scenes,
                  total_elapsed);
    }
    write_terminal_status(
        ProcessControl::instance().stop_requested() ? "stopped" : "done");
    // SIGUSR1 has no safe point here (one LP / MIP per scene, no cuts):
    // consume a request made during the solve so it does not fire in a
    // later method of the process, and say so.
    if (ProcessControl::instance().take_checkpoint()) {
      SPDLOG_INFO(
          "MonolithicMethod: SIGUSR1 checkpoint request ignored — the "
          "monolithic method has no intermediate cuts to save; its outputs "
          "are written at the end of the solve");
    }

    return static_cast<int>(futures.size());

  } catch (const std::exception& e) {
    monitor.stop();
    try {
      write_terminal_status("error", /*proven_optimal=*/false);
    } catch (const std::exception& se) {
      SPDLOG_WARN("MonolithicMethod: cannot write the status file: {}",
                  se.what());
    }
    return std::unexpected(Error {
        .code = ErrorCode::InternalError,
        .message = std::format("Unexpected error in resolve: {}", e.what()),
    });
  }
}

}  // namespace gtopt
