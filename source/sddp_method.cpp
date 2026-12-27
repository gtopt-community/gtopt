/**
 * @file      sddp_method.cpp
 * @brief     SDDP (Stochastic Dual Dynamic Programming) method implementation
 * @date      2026-03-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements the forward/backward iterative decomposition with multi-scene
 * support, iterative feasibility backpropagation, and optimality cut sharing.
 * See sddp_method.hpp for the algorithm description and the free-function
 * building blocks declared there.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtopt/as_label.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/cut_audit_lp.hpp>
#include <gtopt/decision_variable_lp.hpp>
#include <gtopt/future_cost_lp.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/lp_debug_writer.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/run_control.hpp>
#include <gtopt/scene_exchangeability_input.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_cut_oracle.hpp>
#include <gtopt/sddp_cut_sharing.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_pool.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_status.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

// ─── Kappa threshold checking ───────────────────────────────────────────────

namespace
{

/// Format a range of formattable values as a comma-separated string.
template<typename Range>
[[nodiscard]] std::string join_values(const Range& values)
{
  std::string result;
  bool first = true;
  for (const auto& v : values) {
    if (!first) {
      result += ", ";
    }
    result += std::format("{}", v);
    first = false;
  }
  return result;
}

}  // namespace

// ─── SDDPMethod ─────────────────────────────────────────────────────────────

PlanningLP::LpMemoryExtras SDDPMethod::memory_extras() const noexcept
{
  PlanningLP::LpMemoryExtras extras;
  for (const auto& phase_states : m_scene_phase_states_) {
    for (const auto& state : phase_states) {
      for (const BasisSlot* slot : {&state.forward_basis,
                                    &state.backward_basis,
                                    &state.aperture_warm_basis})
      {
        extras.bases += slot->resident_bytes();
        // A payload shared with the forward basis is one copy as plain
        // `Basis` too.
        if (slot == &state.forward_basis
            || !slot->shares_payload_with(state.forward_basis))
        {
          extras.bases_raw += slot->raw_bytes();
        }
      }
    }
  }
  extras.aperture_data = aperture_data_cache().resident_bytes();
  return extras;
}

void SDDPMethod::log_memory_breakdown(std::string_view label) const
{
  if (!PlanningLP::lp_memory_logging_enabled()) {
    return;
  }
  planning_lp().log_lp_memory_breakdown(label, memory_extras());
}

SDDPMethod::SDDPMethod(PlanningLP& planning_lp, SDDPOptions opts) noexcept
    : m_planning_lp_(planning_lp)
    , m_options_(std::move(opts))
    , m_aperture_cache_ptr_(
          [&] -> std::shared_ptr<const ApertureDataCache>
          {
            // Skip aperture cache in simulation mode (no backward pass)
            if (m_options_.max_iterations <= 0) {
              return nullptr;
            }
            const auto dir = planning_lp.options().sddp_aperture_directory();
            if (dir.empty()) {
              return nullptr;
            }
            // Resolve relative aperture directory against input_directory
            std::filesystem::path dir_path {dir};
            if (dir_path.is_relative()) {
              dir_path =
                  std::filesystem::path {
                      planning_lp.options().input_directory()}
                  / dir_path;
            }
            // The instance the validation / aperture ordering loaded
            // (or the previous cascade level), when the files match.
            return ApertureDataCache::shared(
                dir_path,
                planning_lp.options().resource_limits().input_file_cap());
          }())
    , m_label_maker_ {}
{
  // Cut coefficient filter (`cut_coeff_filter.hpp`): process-wide, read
  // by `LinearInterface::add_cut_row` / `filter_cut_row` at every cut
  // install.
  set_cut_coeff_filter_settings({
      .rel_eps = m_options_.cut_coeff_rel_eps,
      .safe_drop = m_options_.cut_coeff_safe_drop,
  });
}

double SDDPMethod::effective_pool_cpu_factor() const noexcept
{
  // Explicit user setting always wins.
  if (m_options_.pool_cpu_factor_user_set) {
    return m_options_.pool_cpu_factor;
  }

  // Scene-aware auto default (see header doc): the async backward pass
  // spawns num_scenes × aperture-chunks concurrent tasks, so a run with
  // enough scenes already saturates every core.  Above the machine-scaled
  // threshold the historical 4× over-commit only buys scheduler/futex
  // contention (A/B: ~4% slower at 18/30 scenes), so cap to 1.0.  Below
  // it, keep the resolved over-commit to hide clone-mutex / solver
  // blocking on few-task runs.
  const auto num_scenes =
      static_cast<unsigned>(planning_lp().simulation().scene_count());
  const auto scene_threshold = std::max(2U, physical_concurrency() / 4U);
  return num_scenes >= scene_threshold ? 1.0 : m_options_.pool_cpu_factor;
}

bool SDDPMethod::check_sentinel_stop() const
{
  if (m_options_.sentinel_file.empty()) {
    return false;
  }
  return stop_file_requested(m_options_.sentinel_file,
                             m_options_.api_stop_auth,
                             m_sentinel_warned_,
                             "sentinel file");
}

bool SDDPMethod::check_api_stop_request() const
{
  if (m_options_.api_stop_request_file.empty()) {
    return false;
  }
  return stop_file_requested(m_options_.api_stop_request_file,
                             m_options_.api_stop_auth,
                             m_api_stop_warned_,
                             "API stop file");
}

bool SDDPMethod::should_stop() const
{
  if (m_in_simulation_) {
    // The simulation pass is the output a graceful stop saves, so it
    // ignores one; a fast stop (second SIGTERM / SIGHUP) skips the
    // optional outputs and must also end a simulation pass already
    // running — e.g. one stuck in a long forward backtrack (2026-12-06:
    // the second SIGTERM was ignored, SIGKILL was needed).
    return ProcessControl::instance().fast_stop_requested();
  }
  // ProcessControl: SIGTERM / SIGINT / SIGHUP via the signal manager,
  // the same cooperative stop as the sentinel file (PLP userstop).
  return m_stop_requested_.load() || check_sentinel_stop()
      || check_api_stop_request()
      || ProcessControl::instance().stop_requested();
}

bool SDDPMethod::external_stop_requested() const
{
  return check_sentinel_stop() || check_api_stop_request()
      || ProcessControl::instance().stop_requested();
}

bool SDDPMethod::backtrack_stop_requested() const
{
  if (!m_in_simulation_) {
    return should_stop();
  }
  if (ProcessControl::instance().fast_stop_requested()) {
    return true;
  }
  if (m_options_.stop_simulation_mode == StopSimulationMode::full) {
    return false;
  }
  return m_sim_after_stop_.load() || external_stop_requested();
}

// ── Nonanticipative scene merge vs SDDP options ────────────────────────────

namespace
{

[[nodiscard]] auto nonanticipative_error(const SceneMerge& merge,
                                         std::string_view option,
                                         std::string_view why) -> Error
{
  return Error {
      .code = ErrorCode::InvalidInput,
      .message = std::format(
          "decision_variable '{}': `nonanticipative: true` merges {} scenes "
          "into one LP scene, which is incompatible with {} — {} (not "
          "supported; drop the option or the flag)",
          merge.variables.front(),
          merge.original_scenes.size(),
          option,
          why),
  };
}

}  // namespace

auto nonanticipative_cut_load_error(const SimulationLP& sim,
                                    std::string_view what)
    -> std::optional<Error>
{
  const auto& merge = sim.scene_merge();
  if (!merge.has_value()) {
    return std::nullopt;
  }
  return nonanticipative_error(
      *merge,
      what,
      "a cut file identifies each state coefficient by (class, variable, "
      "uid) without its scenario, so it cannot address the per-scenario "
      "state columns of the merged scene");
}

auto multi_scenario_cut_load_error(const SimulationLP& sim,
                                   std::string_view what)
    -> std::optional<Error>
{
  const auto scene = find_per_scenario_state_scene(sim);
  if (!scene.has_value()) {
    return std::nullopt;
  }
  return Error {
      .code = ErrorCode::InvalidInput,
      .message = std::format(
          "{}: scene {} holds {} scenarios, each with its own state columns, "
          "but a cut file identifies each state coefficient by (class, "
          "variable, uid) without its scenario; the cuts would bound the "
          "first scenario only (not supported; use one scene per scenario)",
          what,
          sim.uid_of(*scene),
          sim.scenes()[*scene].scenarios().size()),
  };
}

auto multi_scenario_hot_start_error(const SimulationLP& sim,
                                    const SDDPOptions& opts)
    -> std::optional<Error>
{
  if (opts.recovery_mode < RecoveryMode::cuts || opts.cuts_input_file.empty()) {
    return std::nullopt;
  }
  return multi_scenario_cut_load_error(
      sim,
      std::format("SDDP hot start from cuts_input_file '{}'",
                  opts.cuts_input_file));
}

auto validate_multi_scenario_sddp(const SimulationLP& sim,
                                  const SDDPOptions& opts)
    -> std::optional<Error>
{
  const bool several = std::ranges::any_of(
      sim.scenes(),
      [](const SceneLP& scene) { return scene.scenarios().size() > 1; });
  if (!several || sim.scene_merge().has_value() || sim.phase_count() <= 1
      || !opts.apertures_requested())
  {
    return std::nullopt;
  }
  Array<Aperture> owned;
  const auto effective = resolve_effective_apertures(
      sim.apertures(), sim.scenarios(), opts.apertures, owned, "SDDP");
  if (!effective.has_value() || effective->empty()) {
    return std::nullopt;
  }
  constexpr std::string_view why =
      "a scene of this run holds several scenarios, but the backward "
      "aperture pass redraws the first scenario of a scene only, so its cuts "
      "and the lower bound are not those of the expected cost.  Use one scene "
      "per scenario, or switch the apertures off "
      "(sddp_options.num_apertures = 0)";
  if (!opts.boundary_cuts_file.empty()
      && opts.boundary_cuts_mode != BoundaryCutsMode::noload)
  {
    return Error {
        .code = ErrorCode::InvalidInput,
        .message = std::format("SDDP apertures with boundary cuts ('{}'): {}",
                               opts.boundary_cuts_file,
                               why),
    };
  }
  SPDLOG_WARN("SDDP apertures: {}", why);
  return std::nullopt;
}

auto validate_nonanticipative_sddp(const SimulationLP& sim,
                                   const SDDPOptions& opts)
    -> std::optional<Error>
{
  const auto& merge = sim.scene_merge();
  if (!merge.has_value()) {
    return std::nullopt;
  }

  // Backward apertures.  The deterministic backward pass re-solves the
  // merged LP, so its cuts are exact over the joint state of every
  // scenario; the aperture pass perturbs only the scene's FIRST scenario
  // (`scenarios().front()` base convention) and would build cuts for a
  // different process.  Apertures are active exactly when they are not
  // switched off (`apertures = []` / `num_apertures = 0`) and
  // `resolve_effective_apertures` yields a non-empty pool;
  // `aperture_selection_mode` and `aperture_chunk_mode` only subselect /
  // group that pool.
  Array<Aperture> owned;
  const auto effective = opts.apertures_requested()
      ? resolve_effective_apertures(
            sim.apertures(), sim.scenarios(), opts.apertures, owned, "SDDP")
      : std::nullopt;
  if (effective.has_value() && !effective->empty()) {
    const auto source = opts.apertures.has_value()
        ? std::format("sddp_options.apertures ({} apertures)",
                      effective->size())
        : std::format(
              "SDDP backward apertures (aperture_array: {} "
              "apertures, selected per phase by Phase.apertures / "
              "num_apertures)",
              effective->size());
    return nonanticipative_error(
        *merge,
        source,
        "the aperture pass perturbs only the first scenario of a scene, so "
        "its cuts would not represent the merged scenes; set "
        "sddp_options.apertures = [] or num_apertures = 0 (pure Benders "
        "backward pass)");
  }

  if (opts.cut_sharing == CutSharingMode::markov) {
    return nonanticipative_error(
        *merge,
        "cut_sharing_mode = markov",
        "markov_states assigns one Markov state per original scene, but "
        "the merged run has a single scene");
  }

  if (!opts.boundary_cuts_file.empty()
      && opts.boundary_cuts_mode != BoundaryCutsMode::noload)
  {
    return nonanticipative_error(
        *merge,
        std::format("boundary cuts ('{}')", opts.boundary_cuts_file),
        "boundary cuts are assigned by scene, and the merged run has a "
        "single scene");
  }

  if (opts.recovery_mode >= RecoveryMode::cuts) {
    if (!opts.cuts_input_file.empty()) {
      return nonanticipative_cut_load_error(
          sim, std::format("cuts_input_file '{}'", opts.cuts_input_file));
    }
    if (opts.cut_recovery_mode != HotStartMode::none
        && (!opts.cuts_output_file.empty()
            || !opts.hot_start_cut_directory.empty()))
    {
      return nonanticipative_cut_load_error(
          sim,
          std::format("cut_recovery_mode = {} (hot start from '{}')",
                      enum_name(opts.cut_recovery_mode),
                      opts.hot_start_cut_directory.empty()
                          ? opts.cuts_output_file
                          : opts.hot_start_cut_directory));
    }
  }
  return std::nullopt;
}

// ── Coefficient updates ─────────────────────────────────────────────────────

auto SDDPMethod::validate_inputs() const -> std::optional<Error>
{
  const auto& sim = planning_lp().simulation();
  if (sim.scenes().empty()) {
    return Error {
        .code = ErrorCode::InvalidInput,
        .message = "No scenes in simulation",
    };
  }
  if (sim.phases().size() < 2) {
    return Error {
        .code = ErrorCode::InvalidInput,
        .message = "SDDP requires at least 2 phases",
    };
  }
  return validate_nonanticipative_sddp(sim, m_options_);
}

void SDDPMethod::populate_future_cost_output()
{
  // Publish the per-scene α-rebase constants c̄ onto the persistent
  // SimulationLP so `FutureCostLP::add_to_output` can SELF-FIND them at write
  // time (the α columns themselves are read straight from the persistent
  // state-variable registry via `alpha_cols_on_cell`).  Called at the END of
  // solve(), sync + async.  Read-only w.r.t. the LP (no bound/row/col change →
  // SDDP bounds unaffected).  Works under ALL low_memory modes: the simulation
  // outlives the per-cell LP rebuild that `write_out` performs under compress,
  // unlike the former per-cell FutureCostLP stash.
  auto& sim = planning_lp().simulation();
  StrongIndexVector<SceneIndex, double> offsets(
      static_cast<std::size_t>(sim.scene_count()), 0.0);
  for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
    offsets[si] = scene_alpha_offset(si);
  }
  sim.set_alpha_offsets(std::move(offsets));
}

auto SDDPMethod::initialize_solver() -> std::expected<void, Error>
{
  if (m_initialized_) {
    SPDLOG_DEBUG("SDDP: already initialized, skipping re-initialization");
    return {};
  }

  // An LP built for `method = monolithic` has its inflows and profiles
  // folded into constants: the apertures could not change them and every
  // cut would be invalid.
  if (planning_lp().options().lp_reduction_of_scenario_data()) {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message = "SDDP cannot solve an LP built with options.method = "
                   "monolithic and lp_reduction (its inflows are constants): "
                   "set method = sddp, or lp_reduction = false",
    });
  }

  // `ensure_initialized()` (cascade cut inheritance) reaches here without
  // `solve()`'s validate_inputs(): re-check the nonanticipative merge.
  if (auto err =
          validate_nonanticipative_sddp(planning_lp().simulation(), m_options_))
  {
    return std::unexpected(std::move(*err));
  }

  // The noexcept constructor loaded the aperture data; a malformed table
  // is an input error, reported here with its file name.
  if (const auto& why = aperture_data_cache().load_error(); why.has_value()) {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message = *why,
    });
  }

  SPDLOG_INFO("SDDP: initializing solver (no initial solve pass)");

  // Clamp ``min_iterations`` to ``max_iterations`` so any user-set
  // ``min_iterations`` cannot stretch a deliberately tiny run
  // (e.g. ``max_iterations = 0`` for simulation-only mode, or
  // ``max_iterations = 1`` for fast integration tests).  The current
  // default (``min_iterations = 1``) only matters for users who
  // explicitly bump it (cascade L0 sets ``min_iterations = 3``).
  // Silent in INFO; promoted to DEBUG so the `--trace` log records
  // the clamp.
  if (m_options_.min_iterations > m_options_.max_iterations) {
    SPDLOG_DEBUG("SDDP: clamping min_iterations {} → {} (max_iterations cap)",
                 m_options_.min_iterations,
                 m_options_.max_iterations);
    m_options_.min_iterations = m_options_.max_iterations;
  }

  const auto init_start = std::chrono::steady_clock::now();

  const auto& sim = planning_lp().simulation();
  const auto num_scenes = sim.scene_count();
  const auto num_phases = sim.phase_count();

  SPDLOG_INFO("SDDP: {} scene(s), {} phase(s)", num_scenes, num_phases);

  // Nested mean-CVaR (`model_options.risk_measure = cvar`, experimental):
  // one clear WARN on what the bounds mean and how the run stops.
  if (m_options_.risk_averse()) {
    SPDLOG_WARN(
        "SDDP: risk_measure = cvar (EXPERIMENTAL nested mean-CVaR, "
        "alpha={}, weight={}): every backward cell weights its aperture "
        "cuts by rho = (1 - weight)·E + weight·CVaR_alpha.  The lower bound "
        "is the risk-adjusted value; the forward 'upper bound' is the "
        "simulated EXPECTED cost of the policy, not a bound of it, so the "
        "gap never stops the run: it stops when the bounds named by "
        "stationary_bound stall (stationary_tol over stationary_window; "
        "default: the best simulated cost AND the risk-adjusted LB, no "
        "gap ceiling) or at max_iterations ({}).  Cells with failed "
        "apertures keep the risk-neutral cut.",
        m_options_.cvar_alpha,
        m_options_.cvar_weight,
        m_options_.max_iterations);
    if (!aperture_cuts_effective()) {
      SPDLOG_WARN(
          "SDDP: risk_measure = cvar but no backward apertures are in "
          "effect: each cell's cut comes from one realization, so the "
          "nested risk measure has NO effect (the policy is risk-neutral).  "
          "Give the phases apertures (Phase.apertures / aperture_array or "
          "sddp_options.apertures).");
    }
  }

  // Informational note for multicut with non-uniform scene probabilities:
  // since the M4 pricing fix (2026-07-08, Prop. M4 in
  // `docs/formulation/sddp-cut-validity.md` §8) every `varphi_r` in
  // scene-s's LP is priced at `w_r = p_s` (`alpha_unit_cost`), which makes
  // the recursion the Bellman recursion of the process resampled with
  // measure q_r = p_r — a certified LB for that process for ANY
  // probability vector, so the former theorem-M3 WARN is obsolete.  The
  // INFO reminds operators that the forward UB still simulates PERSISTENT
  // per-scene paths, so LB and UB refer to different processes on
  // heterogeneous scenes (Corollary M2 — a transient LB > UB there is a
  // process mismatch, not a cut bug).
  if (m_options_.cut_sharing == CutSharingMode::multicut && num_scenes > 1) {
    double min_prob = std::numeric_limits<double>::infinity();
    double max_prob = 0.0;
    for (const auto& scene : sim.scenes()) {
      double prob = 0.0;
      for (const auto& sc : scene.scenarios()) {
        prob += sc.probability_factor();
      }
      min_prob = std::min(min_prob, prob);
      max_prob = std::max(max_prob, prob);
    }
    constexpr double kUniformRelTol = 1.0e-9;
    if (max_prob - min_prob > kUniformRelTol * std::max(1.0, max_prob)) {
      SPDLOG_INFO(
          "SDDP: cut_sharing=multicut with non-uniform scene probabilities "
          "(min={}, max={} over {} scenes) — varphi columns are priced per "
          "Prop. M4 (w_r = p_s, the owning scene's normalized probability), "
          "so the LB is certified for the process resampled with measure "
          "q_r = p_r (docs/formulation/sddp-cut-validity.md §8).  The "
          "forward UB still simulates persistent per-scene paths; on "
          "heterogeneous scenes LB and UB refer to different processes "
          "(Corollary M2).",
          min_prob,
          max_prob,
          num_scenes);
    }
  }

  // Forward re-draw sanity (#1113).
  //
  // `resampled` without `backward_resolve_target`: a cell whose forward
  // pass drew another scene r holds r's solution only, and a cut from it
  // is a cut of r's value function — invalid on the scene's own α, so the
  // pure-Benders backward pass drops it.  On N equiprobable scenes that is
  // about (N-1)/N of the cells every iteration: say so up front (each
  // iteration logs its count at INFO).
  if (m_options_.forward_sampling == ForwardSamplingMode::resampled
      && !m_options_.backward_resolve_target && num_scenes > 1)
  {
    SPDLOG_WARN(
        "SDDP: forward_sampling_mode=resampled with "
        "backward_resolve_target=false — a cell whose forward pass drew "
        "another scene has no cut data at its own realization, so its {} cut "
        "is NOT installed (about {} of {} cells per iteration on equiprobable "
        "scenes; each iteration logs the count).  Keep "
        "backward_resolve_target=true (the default) with resampled forward "
        "sampling.",
        aperture_cuts_effective() ? "aperture-fallback" : "Benders",
        num_scenes - 1,
        num_scenes);
  }
  // The re-draw rewrites only the `HasUpdateAperture` elements (inflows,
  // profiles): any other scenario-indexed datum keeps the solving scene's
  // value, so the drawn realization is a hybrid.  A cut built there and
  // routed to another realization's column (multicut `varphi_r`, or an
  // aperture-drawn forward) carries the solving scene's data for those
  // fields.
  if ((m_options_.forward_sampling == ForwardSamplingMode::resampled
       && m_options_.cut_sharing == CutSharingMode::multicut)
      || m_options_.forward_sampling == ForwardSamplingMode::apertures)
  {
    if (const auto fields = forward_draw_unrewritten_data(planning_lp());
        !fields.empty())
    {
      constexpr std::size_t kListed = 5;
      std::string listed;
      for (const auto& [i, f] : enumerate(fields)) {
        if (i == kListed) {
          listed += std::format(", … ({} more)", fields.size() - kListed);
          break;
        }
        listed += (i == 0 ? "" : ", ") + f;
      }
      SPDLOG_WARN(
          "SDDP: forward_sampling_mode={} re-draws only inflows and profiles, "
          "but the scenes also differ in scenario-indexed data the re-draw "
          "keeps at the solving scene's value: {}.  A drawn realization is "
          "then a hybrid (r's hydrology, s's other data), and its cut is "
          "routed to another realization's column.  Make those fields "
          "scenario-invariant, or use forward_sampling_mode=persistent.",
          enum_name(m_options_.forward_sampling),
          listed);
    }
  }

  // Markov-chain SDDP (cut_sharing = markov): hard-validate the
  // configuration, then WARN on multi-scene states — theorem MK1
  // (`docs/formulation/sddp-markov.md` §3) certifies those as
  // valid-but-loose ONLY under A2 (non-negative stage costs): all
  // within-state cuts land on the shared `varphi_{m'}`, whose family
  // converges to the max of the per-scene folded tails, strictly below
  // the state sum the pricing targets.  Singleton states are the exact
  // certified configuration.
  if (m_options_.cut_sharing == CutSharingMode::markov) {
    if (auto err = validate_markov_config(m_options_.markov,
                                          static_cast<std::size_t>(num_scenes)))
    {
      SPDLOG_ERROR("SDDP: {}", *err);
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::move(*err),
      });
    }
    std::vector<std::size_t> scenes_per_state(m_options_.markov.num_states, 0);
    for (const auto state : m_options_.markov.state_of_scene) {
      ++scenes_per_state[static_cast<std::size_t>(state)];
    }
    for (const auto& [state, count] : enumerate(scenes_per_state)) {
      if (count > 1) {
        SPDLOG_WARN(
            "SDDP: cut_sharing=markov state {} has {} scenes sharing "
            "one varphi column — the cut family converges to the MAX "
            "of the within-state folded tails, not the within-state "
            "expectation, so the LB is valid-but-loose and only under "
            "non-negative stage costs (theorem MK1 §3, "
            "docs/formulation/sddp-markov.md).  Use one scene per "
            "state for the exact certified configuration.",
            state,
            count);
      }
    }
  }

  // AR(1) inflow models × dual-shared apertures (Lemma AP2's bound-only
  // premise, docs/formulation/sddp-cut-validity.md §6): the dual-shared
  // synthesis prices COLUMN-BOUND deltas only, but an AR-mode flow's
  // aperture hydrology enters through the AR equality-row RHS
  // (`FlowLP::update_aperture`), so a synthesized intercept would
  // silently drop the `yᵀΔb` row term — an invalid, possibly over-tight
  // cut (ledger F12).  The in-chunk row-touch gate
  // (`solve_apertures_for_phase`) would fall back to exact solves
  // anyway; downgrade to `warm` up front so the run pays the
  // exact-solve cost deliberately and the log says why.  The gate stays
  // as belt-and-braces for AR flows the planning scan cannot see (e.g.
  // aperture-system elements).
  if (m_options_.aperture_solve_mode == ApertureSolveMode::dual_shared
      || m_options_.aperture_solve_mode == ApertureSolveMode::screened)
  {
    const bool has_ar_inflow = std::ranges::any_of(
        planning_lp().planning().system.flow_array,
        [](const auto& f) { return f.inflow_model.has_value(); });
    if (has_ar_inflow) {
      SPDLOG_WARN(
          "SDDP: aperture_solve_mode={} with an active Flow.inflow_model — "
          "dual-shared synthesis prices column-bound deltas only and cannot "
          "price the AR row-RHS hydrology (the y·Δb term of Lemma AP2); "
          "downgrading to aperture_solve_mode=warm (exact per-aperture "
          "solves).  See docs/formulation/sddp-cut-validity.md §6.",
          enum_name(m_options_.aperture_solve_mode));
      m_options_.aperture_solve_mode = ApertureSolveMode::warm;
    }
  }

  // Dependent-hydrology stages (`Stage.dependent_hydrology`): a skipped
  // Flow keeps the inflow its aperture clone inherited, which must be the
  // inflow of the scene being solved.  `forward_sampling = resampled`
  // keeps that premise: it does not re-draw a phase that keeps the
  // scene's own hydrology (`phase_keeps_scene_hydrology`, applied in the
  // forward pass).  An `aperture_system_file` breaks it: it clones a
  // different LP, built from that system's own schedule data.
  // Fall back to `off` (every flow follows the aperture) and say so.
  if (m_options_.dependent_hydrology_mode != DependentHydrologyMode::off) {
    const auto& sim = planning_lp().simulation();
    const bool flagged = std::ranges::any_of(
        sim.phases(),
        [](const auto& phase)
        {
          return std::ranges::any_of(
              phase.stages(),
              [](const auto& stage) { return stage.is_dependent_hydrology(); });
        });
    if (flagged) {
      const bool aperture_system = std::ranges::any_of(
          iota_range<SceneIndex>(0, sim.scene_count()),
          [&](const auto si)
          {
            return std::ranges::any_of(
                iota_range<PhaseIndex>(0, sim.phase_count()),
                [&](const auto pi)
                { return planning_lp().aperture_system(si, pi) != nullptr; });
          });
      // A cut of a dependent stage is conditional on the solving scene's
      // own inflows.  `none` keeps it in that scene and `multicut` puts it
      // on that scene's own column; a pooled mode (markov: one column per
      // Markov state) would bind the state's other scenes with it.
      const bool pooled_cuts = m_options_.cut_sharing != CutSharingMode::none
          && m_options_.cut_sharing != CutSharingMode::multicut;
      // An AR(1) Flow takes its row RHS from the aperture's own previous
      // stage value, while a skipped stage keeps the scene's inflow in
      // the lag column: the two do not combine.
      const bool ar_flows = std::ranges::any_of(
          planning_lp().planning().system.flow_array,
          [](const auto& f) { return f.inflow_model.has_value(); });
      if (aperture_system || pooled_cuts || ar_flows) {
        std::string reason;
        if (aperture_system) {
          reason = "an aperture_system_file does not give";
        } else if (pooled_cuts) {
          reason = std::format(
              "cut_sharing={} breaks (its cuts are pooled across scenes)",
              enum_name(m_options_.cut_sharing));
        } else {
          reason = "a Flow.inflow_model (AR lag) does not give";
        }
        SPDLOG_WARN(
            "SDDP: dependent_hydrology_mode={} needs the aperture LP and "
            "its cut to stay with the solving scene's own inflows, which "
            "{}; using dependent_hydrology_mode=off (every flow follows "
            "the aperture in every stage).",
            enum_name(m_options_.dependent_hydrology_mode),
            reason);
        m_options_.dependent_hydrology_mode = DependentHydrologyMode::off;
      }
    }
    if (flagged
        && m_options_.dependent_hydrology_mode != DependentHydrologyMode::off)
    {
      // An aperture feasibility cut of a dependent stage is conditional on
      // the solving scene's own (non re-drawn) inflows: not valid for the
      // other scenes.
      if (m_options_.aperture_fcut_sharing) {
        SPDLOG_WARN(
            "SDDP: aperture_fcut_sharing is switched off: with "
            "dependent-hydrology stages an aperture feasibility cut depends "
            "on the solving scene's own inflows.");
        m_options_.aperture_fcut_sharing = false;
      }
      const auto n_indep = std::ranges::count_if(
          planning_lp().planning().system.flow_array,
          [](const auto& f)
          { return f.independent_hydrology.value_or(false); });
      if (n_indep == 0) {
        SPDLOG_WARN(
            "SDDP: stages are flagged dependent_hydrology but no Flow is "
            "marked independent_hydrology: every aperture of those stages "
            "solves the scene's own LP (plain Benders cut).");
      } else {
        SPDLOG_INFO(
            "SDDP: dependent_hydrology_mode={} — apertures of flagged stages "
            "re-draw {} independent Flow(s) only",
            enum_name(m_options_.dependent_hydrology_mode),
            n_indep);
      }
    }
  }

  // integer_cuts=strengthened is wired into the pure-Benders backward
  // pass ONLY (sddip doc §6.4); with apertures configured the aperture
  // path wins and emits LP-relaxation cuts (`relax_integers()` per
  // clone — valid but convexified, ledger F5), so the option is inert
  // except on aperture-resolution fallbacks.  Tell the user (soundness
  // review §3b).
  if (m_options_.integer_cuts == IntegerCutsMode::strengthened
      && m_options_.apertures.has_value() && m_options_.apertures_requested())
  {
    SPDLOG_INFO(
        "SDDP: integer_cuts=strengthened applies only to the pure-Benders "
        "backward path; with apertures configured the backward pass emits "
        "LP-relaxation aperture cuts instead (sddip doc §6.4) — the "
        "strengthened intercept fires only on scenes/phases that fall "
        "back to the pure-Benders path");
  }

  // markov × resampled forward sampling: `sample_forward_realization`
  // draws i.i.d. with measure q_r = p_r, NOT Markov transitions — the
  // forward UB estimates the stagewise-independent process while the
  // markov LB certifies the Markov-modulated one.  Cut validity is
  // unaffected; the reported gap compares two different processes
  // (soundness review §5a; `docs/formulation/sddp-markov.md` §5).
  if (m_options_.cut_sharing == CutSharingMode::markov
      && m_options_.forward_sampling == ForwardSamplingMode::resampled)
  {
    SPDLOG_WARN(
        "SDDP: cut_sharing=markov with forward_sampling=resampled — the "
        "forward re-draw is i.i.d. (q_r = p_r), not Markov-modulated, so "
        "the UB estimates a different process than the markov LB "
        "certifies; treat the reported gap as indicative only "
        "(docs/formulation/sddp-markov.md §5)");
  }

  // `forward_sampling = apertures` draws from the apertures the backward
  // pass averages over; without an aperture backward pass there is
  // nothing to draw and the forward pass stays persistent (#1112).
  if (m_options_.forward_sampling == ForwardSamplingMode::apertures
      && !aperture_cuts_effective())
  {
    SPDLOG_WARN(
        "SDDP: forward_sampling_mode=apertures without an aperture backward "
        "pass (no apertures, or apertures disabled) — the forward pass "
        "keeps each scene's own path (persistent)");
  }

  // aperture feasibility-cut option sanity.
  if (m_options_.aperture_fcut_sharing
      && !builds_aperture_fcuts(m_options_.aperture_infeasibility))
  {
    SPDLOG_WARN(
        "SDDP: aperture_fcut_sharing is ignored unless "
        "aperture_infeasibility = feasibility_cut or "
        "feasibility_cut_reforward");
  } else if (m_options_.aperture_fcut_sharing
             && m_options_.cut_sharing == CutSharingMode::none
             && m_options_.max_async_spread > 0 && num_scenes > 1)
  {
    SPDLOG_WARN(
        "SDDP: aperture_fcut_sharing is ignored on the async path "
        "(max_async_spread > 0): each scene's aperture feasibility cuts "
        "are installed on that scene only");
  }

  if (m_options_.aperture_infeasibility
      == ApertureInfeasibilityMode::feasibility_cut_reforward)
  {
    if (m_options_.aperture_fcut_reduced_iterations < 0) {
      SPDLOG_WARN(
          "SDDP: aperture_fcut_reduced_iterations = {} < 0 treated as 0 "
          "(full re-forward window from the first iteration)",
          m_options_.aperture_fcut_reduced_iterations);
    }
    SPDLOG_INFO(
        "SDDP: aperture_infeasibility = feasibility_cut_reforward (PLP "
        "fasedual): fact_max_cycles = {}, reduced re-forward window for the "
        "first {} iteration(s)",
        m_options_.fact_max_cycles,
        std::max(0, m_options_.aperture_fcut_reduced_iterations));
  }

  if (m_options_.algorithm_switch_iteration < 0) {
    SPDLOG_WARN(
        "SDDP: algorithm_switch_iteration = {} < 0 treated as 0 (no "
        "algorithm switch)",
        m_options_.algorithm_switch_iteration);
  }

  if (m_options_.aperture_fcut_after_drops < 0) {
    SPDLOG_WARN(
        "SDDP: aperture_fcut_after_drops = {} < 0 treated as 0 "
        "(feasibility cut from an aperture's first infeasibility)",
        m_options_.aperture_fcut_after_drops);
  }

  if (m_options_.aperture_fcut_eps > 0.0) {
    SPDLOG_INFO(
        "SDDP: aperture_fcut_eps = {:.3g}: a feasibility cut that repeats "
        "the previous one of its (scene, phase, aperture) (normalised "
        "distance <= aperture_fcut_repeat_tol = {:.3g}) moves outward by "
        "k*eps*max(1,|rhs|) + |repair distance| on its k-th consecutive "
        "repeat; at most {} cut(s) per aperture, then dropped; LP + trial "
        "state dumped from repeat {}{}",
        m_options_.aperture_fcut_eps,
        m_options_.aperture_fcut_repeat_tol,
        m_options_.aperture_fcut_max_repeats < 0
            ? std::string {"(2 x state variables)"}
            : std::format("{}", m_options_.aperture_fcut_max_repeats),
        m_options_.aperture_fcut_dump_after < 0
            ? std::string {"(state variables / 2 + 1)"}
            : (m_options_.aperture_fcut_dump_after == 0
                   ? std::string {"(never: aperture_fcut_dump_after = 0)"}
                   : std::format("{}", m_options_.aperture_fcut_dump_after)),
        builds_aperture_fcuts(m_options_.aperture_infeasibility)
            ? ""
            : " (inactive: aperture_infeasibility = drop builds no cut)");
  }
  if (m_options_.aperture_drop_tolerance > 0.0) {
    SPDLOG_INFO(
        "SDDP: aperture_drop_tolerance = {:.4f}%: a convergence stop is "
        "accepted while at most this share of the iteration's aperture "
        "solves is infeasible (dropped or cut)",
        100.0 * m_options_.aperture_drop_tolerance);
  }

  // `aperture_drop_weighting`: say up front how cells with dropped
  // apertures will be cut (once per solve).
  const auto& popts = planning_lp().options();
  if (popts.sddp_aperture_drop_floor_alpha_min()) {
    SPDLOG_WARN(
        "SDDP: aperture_drop_floor_alpha_min = true: alpha_min = {} is "
        "charged to EVERY dropped / failed aperture as its cost-to-go "
        "floor, unfolded by the scene probability.  alpha_min bounds the "
        "expected cost-to-go only; the cuts are valid only if alpha_min "
        "<= Q_k(x) for each aperture k and state x",
        popts.sddp_alpha_min().has_value()
            ? std::format("{}", popts.sddp_alpha_min().value_or(0.0))
            : std::string {"unset"});
  }
  if (m_options_.aperture_drop_weighting == ApertureDropWeighting::lower_bound
      && popts.sddp_alpha_floor_mode() != AlphaFloorMode::auto_nonneg
      && !popts.sddp_aperture_drop_floor_alpha_min())
  {
    SPDLOG_INFO(
        "SDDP: aperture_drop_weighting = lower_bound without "
        "alpha_floor_mode = auto: a cell with dropped apertures has no "
        "known per-aperture floor of the cost-to-go and installs no "
        "optimality cut in that iteration");
  } else if (m_options_.aperture_drop_weighting
             == ApertureDropWeighting::renormalise)
  {
    SPDLOG_WARN(
        "SDDP: aperture_drop_weighting = renormalise: expected cuts of "
        "cells with dropped apertures are renormalised over the feasible "
        "apertures and may overestimate the cost-to-go (inflated lower "
        "bound); they are tagged 'rcut' and counted");
  }

  m_scene_phase_states_.resize(num_scenes);
  m_pending_afcuts_.clear();
  m_pending_afcuts_.resize(num_scenes);
  m_afcut_cycles_.clear();
  m_afcut_cycles_.resize(num_scenes);
  m_cell_integer_cols_.clear();
  m_cell_integer_cols_.resize(num_scenes);
  m_afcut_reforward_seq_.clear();
  m_afcut_reforward_seq_.resize(num_scenes, 0);
  m_cut_store_.resize_scenes(num_scenes);
  m_infeasibility_counter_.resize(num_scenes);
  m_max_kappa_.resize(num_scenes);
  m_max_kappa_iter_.resize(num_scenes);
  m_iter_max_kappa_.resize(num_scenes);
  m_kappa_enabled_ = planning_lp().options().kappa_enabled();
  // Reset on every solve() — `forward_infeas_rollback` semantics start
  // fresh per call (`SceneRetryState{}` clears the
  // global_cuts_at_last_failure optional).
  m_scene_retry_state_.assign(num_scenes, SceneRetryState {});
  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    m_infeasibility_counter_[scene_index].resize(num_phases, 0);
    m_max_kappa_[scene_index].resize(num_phases, -1.0);
    m_max_kappa_iter_[scene_index].resize(num_phases, IterationIndex {});
    m_iter_max_kappa_[scene_index].resize(num_phases, -1.0);
  }

  // ── Resolve the backward-pass aperture grouping ───────────────────────
  //
  // `aperture_chunk_mode` (per_scene default / per_aperture / chunked) +
  // `aperture_chunk_size` (K for chunked; legacy integer mode selector
  // when the mode is unset) → concrete apertures-per-task K.  See
  // `resolve_aperture_chunk()` for the full table.  The input fields in
  // `m_options_` are left untouched so a cascade re-solve re-resolves
  // from the user values.  A_max uses the per-phase aperture override
  // when present (`PhaseLP::apertures()`), otherwise falls back to the
  // global `simulation.aperture_array` size — matches the runtime
  // resolution in `solve_apertures_for_phase`.
  {
    const auto& global_aps = sim.apertures();
    int max_aps_per_phase = 0;
    for (const auto& plp : sim.phases()) {
      // PhaseLP::apertures() returns a vector<Uid> by reference;
      // empty means "use the global aperture_array", non-empty
      // overrides per phase (and may include duplicates which carry
      // weight semantics).  Either way, the chunk-size budget tracks
      // the count the runtime will actually iterate.
      const auto& per_phase = plp.apertures();
      const int n = !per_phase.empty() ? static_cast<int>(per_phase.size())
                                       : static_cast<int>(global_aps.size());
      max_aps_per_phase = std::max(n, max_aps_per_phase);
    }
    const auto req_mode = m_options_.aperture_chunk_mode;
    const int req_size = m_options_.aperture_chunk_size;
    m_aperture_chunk_ =
        resolve_aperture_chunk(req_mode,
                               req_size,
                               max_aps_per_phase,
                               static_cast<int>(num_scenes),
                               static_cast<int>(physical_concurrency()));
    const auto& rc = m_aperture_chunk_;
    const auto mode_name = enum_name(rc.mode);

    if (rc.legacy_size) {
      SPDLOG_WARN(
          "SDDP Aperture: aperture_chunk_size={} used as a mode selector is "
          "deprecated; set sddp_options.aperture_chunk_mode=\"{}\"{} "
          "(CLI: --aperture-chunk-mode {})",
          req_size,
          mode_name,
          rc.mode == ApertureChunkMode::chunked
              ? std::format(" with aperture_chunk_size={}", req_size)
              : std::string {},
          mode_name);
    }
    if (rc.invalid_size) {
      SPDLOG_WARN(
          "SDDP Aperture: invalid aperture_chunk_size={} (expected K >= 1, "
          "or the legacy -1/0); using {}",
          req_size,
          rc.auto_size ? std::string {"the auto K"}
                       : std::format("aperture_chunk_mode={}", mode_name));
    }
    if (rc.size_ignored) {
      SPDLOG_WARN(
          "SDDP Aperture: aperture_chunk_size={} contradicts "
          "aperture_chunk_mode={} and is ignored ({})",
          req_size,
          mode_name,
          rc.mode == ApertureChunkMode::chunked
              ? "-1 means per_scene; using K = A_max"
              : "K applies only to aperture_chunk_mode=chunked");
    }
    SPDLOG_INFO(
        "SDDP Aperture: chunk_mode={} chunk_size={}{} (A_max={} S={} "
        "cores={})",
        mode_name,
        rc.chunk_size,
        rc.auto_size ? " (auto)" : "",
        max_aps_per_phase,
        num_scenes,
        physical_concurrency());
  }

  // ── Low-memory mode: configure all SystemLPs ──────────────────────────────
  if (m_options_.low_memory_mode != LowMemoryMode::off) {
    const auto codec = select_codec(m_options_.memory_codec);
    // Under a configured process memory limit, also drop the disposable XLP
    // collection wrappers on every `release_backend()` so the resident
    // floor is bounded to the active working set instead of all cells'
    // ~30 MB wrappers (the dominant compress-mode floor on large models).
    // Off when no limit — keeps the P3 keep-resident speed default.
    const bool drop_collections = m_options_.pool_memory_limit_mb > 0.0;
    SPDLOG_INFO("SDDP: low_memory mode {} (codec: {}, checksum: {}){}",
                enum_name(m_options_.low_memory_mode),
                codec_name(codec),
                m_options_.memory_checksum ? "xxh3" : "off",
                drop_collections
                    ? " + drop-collections-on-release (memory limit set)"
                    : "");
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
        auto& sys = planning_lp().system(scene_index, phase_index);
        sys.set_low_memory(m_options_.low_memory_mode, codec);
        sys.set_memory_checksum(m_options_.memory_checksum);
        sys.set_drop_collections_on_release(drop_collections);
      }
    }
  }

  // Resolve relative SDDP file paths against `input_directory` (mirrors the
  // aperture-directory resolution at sddp_method.cpp:179-186).  Defined here
  // (ahead of the α-scale block) because the boundary-cut path is needed to
  // derive scale_alpha below; the cut loaders further down reuse the same
  // lambda.  Without this, gtopt invoked from a cwd other than the case dir
  // silently skips boundary / named / hot-start cut files even when the JSON
  // wires them up correctly.  Absolute paths pass through unchanged.  Same
  // rule MonolithicMethod applies to `FutureCost.cuts_file`.
  const auto resolve_input = [&](const std::string& path) -> std::string
  { return resolve_future_cost_path(planning_lp(), path); };

  // ── FutureCost element: the single source of the boundary-cut config ──
  // `apply_future_cost_config` is the same mapping MonolithicMethod uses.
  // The planning layer never copies `sddp_options.boundary_*` into
  // `m_options_` (those legacy keys are translated into the element by
  // `resolve_future_cost_aliases` at planning load), so for a JSON-driven run
  // the element is the only source.  A programmatic `SDDPOptions` with no
  // element (test fixtures) is left untouched.  Applied under
  // `use_user_alpha` too, so the mutual-exclusion check below sees a
  // `cuts_file` authored on the element.
  if (const auto* fc = active_future_cost(planning_lp()); fc != nullptr) {
    apply_future_cost_config(*fc, m_options_);
  }

  // The boundary-cut file every gate below opens, resolved ONCE
  // (`resolve_boundary_cuts_path`: input directory, then `x.csv` →
  // `x.csv.zst` / `.gz` when only the compressed file exists) — one
  // shadowed-variant warning per run, and every existence gate agrees with
  // the reader.  Re-pointed at the prepared file by the audit below.
  auto bc_path =
      resolve_boundary_cuts_path(planning_lp(), m_options_.boundary_cuts_file);

  // ── Cut audit + splice: verify the boundary-cut file
  // (`integrity_options.cut_verify`) and re-reference it onto this run
  // (`FutureCost.cut_splice`).  Every later reader (phi pre-scan, α scale,
  // loader) sees the prepared file, so they all agree by construction.
  if (!m_options_.boundary_cuts_file.empty()
      && m_options_.boundary_cuts_mode != BoundaryCutsMode::noload
      && !has_active_use_user_alpha(planning_lp())
      && std::filesystem::exists(bc_path))
  {
    auto prepared =
        cuts::prepare_boundary_cuts_file(planning_lp(), bc_path.string());
    if (!prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    bc_path = std::filesystem::absolute(*prepared).lexically_normal();
    m_options_.boundary_cuts_file = bc_path.string();
  }

  // Scenes with several scenarios: after the FutureCost element was merged
  // into the options, so the check sees the boundary cuts.
  if (auto err =
          validate_multi_scenario_sddp(planning_lp().simulation(), m_options_))
  {
    return std::unexpected(std::move(*err));
  }

  // A cut file the user named is never dropped silently.
  if (auto err = multi_scenario_hot_start_error(planning_lp().simulation(),
                                                m_options_))
  {
    return std::unexpected(std::move(*err));
  }

  // ── phi_expectation pre-scan (PLP-literal terminal FCF) ────────────────
  // Resolve NVarPhi BEFORE the α-registration pass below: under
  // `BoundaryCutsMode::phi_expectation` the terminal phase carries
  // NVarPhi φ_j columns (one per plane hydrology in the boundary CSV,
  // priced `p_s/NVarPhi`), and `register_alpha_variables` needs the
  // count up front.  The loader later derives the plane→column-rank
  // mapping from the SAME file's sorted distinct `scene` values, so the
  // two sides agree by construction.  Runs AFTER the FutureCost-element
  // consolidation above (the element may author `mode` / `cuts_file`).
  m_boundary_phi_count_ = 0;
  // Terminal layout check, shared with MonolithicMethod: the φ layout
  // (phi_expectation) and the single averaged α (average) are both
  // structurally incompatible with terminal multicut (N scene-keyed varphi
  // columns) — reject rather than silently pick one.
  if (!m_options_.boundary_cuts_file.empty()) {
    if (auto ok = check_boundary_cut_layout(m_options_.boundary_cuts_mode,
                                            m_options_.boundary_cut_sharing);
        !ok)
    {
      return std::unexpected(std::move(ok.error()));
    }
  }
  if (m_options_.boundary_cuts_mode == BoundaryCutsMode::phi_expectation
      && !m_options_.boundary_cuts_file.empty())
  {
    if (std::filesystem::exists(bc_path)) {
      m_boundary_phi_count_ = boundary_cut_scene_count(bc_path.string());
    }
    if (m_boundary_phi_count_ > 0) {
      SPDLOG_INFO(
          "SDDP: boundary_cuts_mode=phi_expectation — NVarPhi={} plane "
          "hydrologies in {}; terminal LPs carry {} varphi_j columns "
          "each priced p_s/NVarPhi (raw per-hydrology cuts)",
          m_boundary_phi_count_,
          bc_path.string(),
          m_boundary_phi_count_);
    } else {
      SPDLOG_WARN(
          "SDDP: boundary_cuts_mode=phi_expectation but no plane "
          "hydrologies could be read from '{}' (missing file or no "
          "`scene` column) — terminal α falls back to the single-column "
          "layout with no boundary cuts",
          bc_path.string());
    }
  }

  // Auto-scale alpha: tie scale_alpha to the expected α magnitude at
  // master optimum so that the LP-space α coefficient lands O(1)
  // after the cut row's α-pivot equilibration (see
  // ``LinearInterface::add_row`` step 3 + ``SparseRow::pivot_col``).
  //
  // Estimator:
  //   α_phys at convergence ≈ Σ_t z_t = sum of per-phase block
  //   costs at the master's optimal trajectory.  We don't have z_t
  //   pre-solve, but a robust upper-bound proxy is
  //
  //     α_estimate = max_lp_coef × scale_objective × num_phases²
  //
  //   where:
  //     - max_lp_coef = max ``lp_stats_max_abs`` across all cells
  //       (pre-equilibration semantic max; post-equilibration would
  //       be 1.0 — both work as a conservative size proxy)
  //     - scale_objective folds back to physical
  //     - num_phases² is the triangular weight (each later phase's
  //       cost contributes to all earlier α's, so Σ α_t scales as
  //       N(N+1)/2 of the per-phase magnitude)
  //
  // Rounded UP to the next power of 10 (mirrors
  // ``auto_scale_reservoirs``'s ``scale_for()`` helper) so the LP
  // coefficient log shows clean numbers (e.g. ``scale_alpha = 1e9``
  // not ``2.6e9``) — easier to debug and compare across runs.
  //
  // The previous heuristic (`max state var_scale`, e.g. large-case
  // reservoir 1453) tied scale_alpha to the wrong axis: state
  // variables drop out of cut-row LP coefficients (s_v cancels), so
  // their magnitude doesn't drive cut-row κ.  α's magnitude does.
  if (m_options_.scale_alpha <= 0.0) {
    // Boundary-cut workflow: derive scale_alpha from the cut coefficients
    // through the SAME shared computation MonolithicMethod uses
    // (`boundary_cut_scale_alpha`).  The rule no longer depends on any
    // per-method state, so α is scaled identically regardless of solver
    // method.  Only when no boundary-cut file is supplied (cuts are produced
    // dynamically by the backward pass) do we fall back to the α-magnitude
    // proxy below — there are no input coefficients to read in that case.
    double cut_scale = 0.0;
    if (!m_options_.boundary_cuts_file.empty()
        && std::filesystem::exists(bc_path))
    {
      cut_scale = boundary_cut_scale_alpha(
          planning_lp(), bc_path.string(), /*option_scale_alpha=*/0.0);
    }

    if (cut_scale > 0.0) {
      m_options_.scale_alpha = cut_scale;
      SPDLOG_INFO("SDDP: auto scale_alpha = {:.2e} (from boundary-cut coeffs)",
                  m_options_.scale_alpha);
    } else {
      // No input cuts — proxy α's magnitude from the LP coefficient scale.
      //   scale_alpha ≈ scale_obj × num_phases × max_lp_coef
      // Rationale: α_phys at master optimum ≈ Σ_t block_cost_t = O(N)
      // per-phase magnitudes, rounded UP to the next power of ten.
      double max_lp_coef = 1.0;
      for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
        for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
          const auto& li =
              planning_lp().system(scene_index, phase_index).linear_interface();
          max_lp_coef = std::max(max_lp_coef, li.lp_stats_max_abs());
        }
      }
      const auto scale_obj = planning_lp().options().scale_objective();
      const auto num_phases_d = static_cast<double>(num_phases);
      const auto raw_estimate = max_lp_coef * scale_obj * num_phases_d;
      const auto raw_clamped = std::max(raw_estimate, 1.0);
      m_options_.scale_alpha =
          std::pow(10.0, std::ceil(std::log10(raw_clamped)));
      SPDLOG_INFO(
          "SDDP: auto scale_alpha = {:.2e} (raw_estimate={:.3e} = "
          "max_lp_coef={:.3e} × scale_obj={:.0f} × num_phases={})",
          m_options_.scale_alpha,
          raw_estimate,
          max_lp_coef,
          scale_obj,
          num_phases);
    }
  }

  // The setup steps below (add_col for alpha, get_col bounds for
  // state links, save_base_numrows, cut loading) trigger the
  // reconstruct-from-snapshot transparently per-cell when the backend
  // is released — so no eager build pass is needed here regardless of
  // low_memory mode.

  // `share_cell_scales` (default true): under compress every cell's
  // scale metadata is shared with the other scenes of its phase.  Without
  // it each cell's first reconstruct (just below, for α) materialises a
  // private copy of its column / row scale vectors that outlives the
  // release — `ncols + nrows` doubles per (scene, phase) cell, the bulk
  // of the RSS growth of this step on large cases.
  if (m_options_.share_cell_scales
      && m_options_.low_memory_mode == LowMemoryMode::compress)
  {
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
        planning_lp()
            .system(scene_index, phase_index)
            .linear_interface()
            .set_share_cell_scales(/*share=*/true);
        if (auto* ap_sys =
                planning_lp().aperture_system(scene_index, phase_index);
            ap_sys != nullptr)
        {
          ap_sys->linear_interface().set_share_cell_scales(/*share=*/true);
        }
      }
    }
  }

  SPDLOG_INFO("SDDP: adding alpha variables and collecting state links");
  // Per-scene objective-sign scans, folded into the per-phase proof
  // after the setup.  The proof runs in every `alpha_floor_mode`: `auto`
  // uses it for the alpha floor (#947), `lower_bound_mode = best` uses it
  // in every mode to decide whether a master value solved with alpha at
  // the bootstrap pin is a lower bound.
  std::vector<std::vector<uint8_t>> scene_phase_signs(
      static_cast<std::size_t>(num_scenes));
  std::vector<std::string> scene_first_negative(
      static_cast<std::size_t>(num_scenes));
  // Per-scene setup is independent across scenes: each writes to its
  // own slot of m_scene_phase_states_.  Under compress mode every
  // add_col(alpha) / bound-read triggers a snapshot reconstruct per
  // cell via ensure_backend, so a serial loop over 16 scenes × 51
  // phases = ~100s wall on large problems.  Dispatch per-scene to the
  // solver work pool for ~16× speedup on that critical path.
  {
    auto pool = make_solver_work_pool(
        effective_pool_cpu_factor(),
        /*cpu_threshold_override=*/0.0,
        /*scheduler_interval=*/std::chrono::milliseconds(50),
        /*memory_limit_mb=*/m_options_.pool_memory_limit_mb,
        /*pool_label=*/"SDDP alpha-setup pool");
    std::vector<std::future<void>> futures;
    futures.reserve(num_scenes);
    const auto setup_scene =
        [this, num_phases, &scene_phase_signs, &scene_first_negative](
            SceneIndex scene_index)
    {
      // `setup_honours_stop`: a stop request cancels the setup.  Each
      // step below also polls it per cell, so the tasks in flight stop
      // restoring cells from their snapshots at once.
      if (setup_stop_requested()) {
        return;
      }
      initialize_alpha_variables(scene_index);
      if (setup_stop_requested()) {
        return;
      }
      collect_state_variable_links(scene_index);
      if (setup_stop_requested()) {
        return;
      }
      // Objective-sign scan (every `alpha_floor_mode`), one slot per
      // scene (no race).
      scene_phase_signs[to_size(scene_index)] = scan_phase_objective_signs(
          scene_index, scene_first_negative[to_size(scene_index)]);
      // Save per-(scene, phase) base row counts in the same
      // scope so we amortize the ensure_backend rebuilds across
      // all per-cell setup work.
      for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
        auto& li =
            planning_lp().system(scene_index, phase_index).linear_interface();
        li.save_base_numrows();
        m_scene_phase_states_[scene_index][phase_index].base_nrows =
            li.base_numrows();
      }
      SPDLOG_DEBUG("SDDP: scene {} initialized ({} state links)",
                   uid_of(scene_index),
                   m_scene_phase_states_[scene_index].empty()
                       ? 0
                       : m_scene_phase_states_[scene_index][first_phase_index()]
                             .outgoing_links.size());
    };
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      // Inline fallback on refusal: silently skipping a scene's
      // α/state-link setup would corrupt the whole solve.
      futures.push_back(submit_or_run_inline(
          *pool, [setup_scene, scene_index] { setup_scene(scene_index); }));
    }
    // Join ALL setup tasks before the first failure propagates.
    get_all_futures(futures);
  }

  // A stop request during the setup: the cells left are not set up, so
  // end here — nothing was solved and there are no cuts to save.  The
  // caller exits as stopped before the solve (no simulation pass, no
  // solution output).  `setup_honours_stop = false` keeps the previous
  // behaviour (the whole setup, then iteration 0 sees the stop and the
  // simulation pass and the output run).
  if (setup_stop_requested()) {
    SPDLOG_WARN(
        "SDDP: stop requested during the alpha / state-link setup: "
        "ending the run before the first iteration (nothing solved, no "
        "cuts to save)");
    return std::unexpected(Error {
        .code = ErrorCode::Cancelled,
        .message = "SDDP: stop requested during the alpha / state-link setup",
    });
  }

  // Before any cut is installed (hot start, boundary): the α floor reads it.
  prove_future_cost_nonnegative(scene_phase_signs, scene_first_negative);

  // ── Exchangeability of the scenes (one_phi / exchangeable) ────────────────
  //
  // `exchangeability_check = input` (default): the groups come from the
  // input data, `Scene.exchange_group`, written (or verified) by
  // `check_scene_exchangeability_input` before the LP build.  `full` /
  // `sample`: the start-up LP check below.  `both`: the two, a scene pair
  // shares cuts only when both put it in one group.  Without groups on
  // the scenes (the SDDP method run without `gtopt_main`), `input` falls
  // back to the LP check `full`.
  const auto exchange_mode = m_options_.exchangeability_check;
  const auto input_groups = [this] -> std::optional<std::vector<int>>
  {
    const auto& scenes = planning_lp().simulation().scenes();
    std::vector<int> labels;
    labels.reserve(scenes.size());
    for (const auto& scene : scenes) {
      if (!scene.scene().exchange_group.has_value()) {
        return std::nullopt;
      }
      labels.push_back(*scene.scene().exchange_group);
    }
    return normalize_exchange_groups(labels);
  }();
  const bool use_input_groups = runs_input_exchangeability_check(exchange_mode)
      && input_groups.has_value();
  // Never under one_phi: the LP comparison is costly and one_phi is the
  // user's choice (at most the cheap input check, as warnings).
  const bool one_phi_sharing =
      m_options_.cut_sharing == CutSharingMode::one_phi;
  const bool run_lp_check = !one_phi_sharing
      && (exchange_mode == ExchangeabilityCheck::full
          || exchange_mode == ExchangeabilityCheck::sample
          || exchange_mode == ExchangeabilityCheck::both
          || (exchange_mode == ExchangeabilityCheck::input
              && !use_input_groups));
  const auto lp_check_mode = exchange_mode == ExchangeabilityCheck::sample
      ? ExchangeabilityCheck::sample
      : ExchangeabilityCheck::full;
  const auto format_groups = [](const std::vector<int>& group)
  {
    std::string out;
    for (const int g : group) {
      out += std::format("{}{}", out.empty() ? "" : " ", g);
    }
    return out;
  };
  const auto count_groups = [](const std::vector<int>& group)
  { return group.empty() ? 0 : 1 + *std::ranges::max_element(group); };
  const bool sharing_mode =
      (m_options_.cut_sharing == CutSharingMode::one_phi
       || m_options_.cut_sharing == CutSharingMode::exchangeable)
      && planning_lp().simulation().scene_count() > 1;
  if (sharing_mode && !one_phi_sharing
      && exchange_mode == ExchangeabilityCheck::input && !use_input_groups)
  {
    SPDLOG_INFO(
        "SDDP: exchangeability_check = input: the scenes carry no "
        "exchange_group (the input check did not run), so the start-up LP "
        "check (full) is used instead");
  }

  // Start-up LP exchangeability check: parallel per phase, polls the
  // stop request, logs its progress and cost.
  const auto run_exchangeability_check = [this, lp_check_mode]
  {
    ExchangeabilityCheckOptions check;
    check.max_probe_entries = 5'000'000;
    check.aperture_cache = &aperture_data_cache();
    check.mode = lp_check_mode;
    check.pool_cpu_factor = effective_pool_cpu_factor();
    check.pool_memory_limit_mb = m_options_.pool_memory_limit_mb;
    // Polled per (phase, scene).  `setup_honours_stop = false` keeps
    // the setup running to the end, as for the α setup.
    check.stop_requested = [this] { return setup_stop_requested(); };
    SPDLOG_INFO(
        "SDDP: exchangeability LP check ({}) of {} scene(s) x {} phase(s) ...",
        enum_name(lp_check_mode),
        planning_lp().simulation().scene_count(),
        planning_lp().simulation().phase_count());
    auto result = SddpCutOracle::check_scene_exchangeability(
        planning_lp(), m_options_, check);
    SPDLOG_INFO(
        "SDDP: exchangeability LP check ({}) {} in {:.2f} s ({} scene x phase "
        "x aperture comparisons)",
        enum_name(lp_check_mode),
        result.stopped ? "stopped on request" : "done",
        result.seconds,
        result.comparisons);
    return result;
  };
  // One LP check per start-up: `one_phi` / `exchangeable` and
  // `aperture_fcut_sharing` read the same groups.
  std::optional<SceneExchangeability> lp_check_result;
  const auto lp_exchangeability = [&] -> const SceneExchangeability&
  {
    if (!lp_check_result.has_value()) {
      lp_check_result = run_exchangeability_check();
    }
    return *lp_check_result;
  };
  // A stop during the check: with `setup_honours_stop` (default) the run
  // ends here, as a stop during the α setup does.
  const auto exchangeability_stopped = []
  {
    SPDLOG_WARN(
        "SDDP: stop requested during the exchangeability check: ending the "
        "run before the first iteration (nothing solved, no cuts to save)");
    return std::unexpected(Error {
        .code = ErrorCode::Cancelled,
        .message = "SDDP: stop requested during the exchangeability check",
    });
  };
  // ── cut_sharing = one_phi: do the scenes share the same future? ─────────
  //
  // A scene's cut is installed on every other scene's α (PLP "one phi").
  // That is exact only when the cost-to-go functions coincide up to the
  // scene probability: the same LPs from the next phase on once a common
  // backward aperture is applied.  one_phi is the user's choice: only the
  // cheap checks run (the input groups, the volume-dependent elements),
  // as WARNINGS; the costly LP comparison never runs under one_phi, and
  // the cuts are always shared across all scenes (an approximation when
  // the futures differ, as in PLP).
  if (m_options_.cut_sharing == CutSharingMode::one_phi
      && planning_lp().simulation().scene_count() > 1)
  {
    const bool allow = m_options_.one_phi_allow_unexchangeable;
    if (!aperture_cuts_effective()) {
      constexpr std::string_view msg =
          "SDDP: cut_sharing_mode = one_phi needs backward apertures: "
          "without them each scene's cuts describe its own sample path and "
          "are not valid for the other scenes.  Use cut_sharing_mode = "
          "none, or define apertures";
      if (!allow) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::string {msg},
        });
      }
      SPDLOG_WARN("{} (continuing: one_phi_allow_unexchangeable)", msg);
    }
    if (exchange_mode == ExchangeabilityCheck::full
        || exchange_mode == ExchangeabilityCheck::sample
        || exchange_mode == ExchangeabilityCheck::both)
    {
      SPDLOG_WARN(
          "SDDP: cut_sharing_mode = one_phi: exchangeability_check = {} is "
          "ignored: the LP comparison of the scenes is not run under "
          "one_phi (too costly; sharing is the user's choice){}",
          enum_name(exchange_mode),
          exchange_mode == ExchangeabilityCheck::both
              ? "; the input check still runs"
              : "");
    }
    if (exchange_mode == ExchangeabilityCheck::off) {
      SPDLOG_WARN(
          "SDDP: cut_sharing_mode = one_phi with exchangeability_check = off: "
          "the scenes are assumed to share the same future (not checked); "
          "if they do not, the shared cuts are an approximation (PLP-like)");
    }
    if (use_input_groups) {
      if (count_groups(*input_groups) > 1) {
        SPDLOG_WARN(
            "SDDP: cut_sharing_mode = one_phi: the input exchangeability "
            "check puts the scenes in {} exchange groups (group of each "
            "scene: {}; see the validation warnings for the field, scene "
            "and phase that differ).  Continuing with one_phi as requested: "
            "the cuts are shared across ALL scenes, an approximation "
            "(PLP-like) that is exact only inside a group.  "
            "cut_sharing_mode = exchangeable or multicut keep them exact",
            count_groups(*input_groups),
            format_groups(*input_groups));
      } else {
        SPDLOG_INFO(
            "SDDP: cut_sharing=one_phi: the input check found the scenes "
            "exchangeable (one group: same scenario data from phase 1 on "
            "wherever no aperture overwrites it, same boundary cuts)");
      }
    } else if (runs_input_exchangeability_check(exchange_mode)) {
      SPDLOG_INFO(
          "SDDP: cut_sharing=one_phi: the scenes carry no exchange_group "
          "(the input check did not run): the scenes are assumed to share "
          "the same future (not checked; no LP comparison under one_phi)");
    }
    if (!use_input_groups && !m_options_.boundary_cuts_file.empty()
        && m_options_.boundary_cuts_mode != BoundaryCutsMode::noload)
    {
      SPDLOG_WARN(
          "SDDP: cut_sharing=one_phi: the terminal boundary cuts are loaded "
          "after this check and are not compared; the shared cuts are valid "
          "only if every scene gets the same terminal future cost (up to "
          "its probability)");
    }
    // Volume-dependent coefficients (#1006): re-linearised by update_lp
    // at each scene's own trial state, so the scenes' phase LPs drift
    // apart during the run whatever their input.
    if (const auto state_dep =
            exch_state_dependent_elements(planning_lp().planning());
        !state_dep.empty())
    {
      std::string listed;
      constexpr std::size_t max_listed = 5;
      for (const auto& [i, label] : enumerate(state_dep)) {
        if (i == max_listed) {
          listed += std::format(", ... ({} more)", state_dep.size() - i);
          break;
        }
        listed += std::format("{}{}", i == 0 ? "" : ", ", label);
      }
      SPDLOG_WARN(
          "SDDP: cut_sharing_mode = one_phi: the LP coefficients of {} "
          "depend on the reservoir volume and are re-linearised at each "
          "scene's own trial state (#1006).  Continuing with one_phi as "
          "requested: the cuts are shared across ALL scenes, an "
          "approximation (PLP-like) that is exact only for the scene that "
          "built them",
          listed);
    }
  }

  // ── cut_sharing = exchangeable: share inside proven groups only ──────────
  m_options_.scene_share_groups.clear();
  if (m_options_.cut_sharing == CutSharingMode::exchangeable
      && planning_lp().simulation().scene_count() > 1)
  {
    if (exchange_mode == ExchangeabilityCheck::off) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = "SDDP: cut_sharing_mode = exchangeable needs the "
                     "exchangeability check to form its groups: use "
                     "exchangeability_check = input, full, sample or both",
      });
    }
    std::vector<int> group;
    std::string source;
    if (use_input_groups) {
      group = *input_groups;
      source = "input check";
    }
    bool matrix_checked = true;
    if (run_lp_check) {
      const auto& exchange = lp_exchangeability();
      if (exchange.stopped) {
        return exchangeability_stopped();
      }
      matrix_checked = exchange.matrix_checked;
      group = group.empty() ? exchange.group
                            : intersect_exchange_groups(group, exchange.group);
      source = source.empty() ? "LP check" : "input and LP checks";
    }
    m_options_.scene_share_groups = group;
    SPDLOG_INFO(
        "SDDP: cut_sharing=exchangeable: {} scene(s) in {} group(s) sharing "
        "cuts ({}; group of each scene: {}){}",
        group.size(),
        count_groups(group),
        source,
        format_groups(group),
        matrix_checked
            ? ""
            : "; LPs too large to compare coefficients entry by entry: "
              "bounds, right-hand sides and costs only");
  }

  // ── aperture_fcut_sharing: copy feasibility cuts inside proven groups ────
  //
  // A feasibility cut built on scene s's aperture LP of phase t removes
  // the phase t-1 states for which THAT LP is infeasible.  It is valid on
  // scene d only when d's aperture LP has the same feasible set — the
  // aperture overwrites the inflows, but not d's other scenario data
  // (`Line.scenario_in_service`, scenario-domain user constraints,
  // profiles, ...), nor the coefficients `update_lp` re-linearises at d's
  // own trial state.  The cut is copied only inside a group of the
  // exchangeability check (the `one_phi` one: same LPs from phase 1 on
  // with each aperture applied); no group, no copy.  Under one_phi the
  // copy follows the optimality cuts to every scene (warned when unproven).
  m_options_.aperture_fcut_share_groups.clear();
  if (m_options_.aperture_fcut_sharing
      && builds_aperture_fcuts(m_options_.aperture_infeasibility)
      && planning_lp().simulation().scene_count() > 1)
  {
    const auto state_dep =
        exch_state_dependent_elements(planning_lp().planning());
    std::vector<int> group;
    std::string source;
    if (!state_dep.empty()) {
      source =
          std::format("{} re-linearised at each scene's own trial state ({}{})",
                      state_dep.size() == 1 ? "an element is" : "elements are",
                      state_dep.front(),
                      state_dep.size() > 1 ? ", ..." : "");
    } else if (exchange_mode == ExchangeabilityCheck::off) {
      source = "exchangeability_check = off";
    } else if (m_options_.cut_sharing == CutSharingMode::exchangeable
               && !m_options_.scene_share_groups.empty())
    {
      group = m_options_.scene_share_groups;
      source = "the exchangeable groups";
    } else if (use_input_groups
               && (m_options_.cut_sharing == CutSharingMode::one_phi
                   || m_options_.cut_sharing == CutSharingMode::exchangeable))
    {
      // Verified by the input check (it runs for these two modes only).
      group = *input_groups;
      source = "input check";
    } else if (one_phi_sharing) {
      // No LP comparison under one_phi: the copy below follows one_phi.
      source = "not checked: no LP comparison under one_phi";
    } else {
      const auto& exchange = lp_exchangeability();
      if (exchange.stopped) {
        return exchangeability_stopped();
      }
      group = exchange.group;
      source = "LP check";
    }
    const auto n_scenes =
        static_cast<std::size_t>(planning_lp().simulation().scene_count());
    // cut_sharing = one_phi shares the optimality cuts across ALL scenes
    // whatever the check found (the user's choice): the feasibility cuts
    // follow it, with a warning when the scenes are not proven to share
    // the aperture LPs.
    if (m_options_.cut_sharing == CutSharingMode::one_phi
        && (group.size() != n_scenes || count_groups(group) != 1))
    {
      SPDLOG_WARN(
          "SDDP: aperture_fcut_sharing with cut_sharing_mode = one_phi: the "
          "scenes are not proven to share the aperture LPs ({}); following "
          "one_phi, feasibility cuts are copied to every scene, an "
          "approximation (PLP-like): a feasibility cut of one scene may "
          "remove feasible states of another",
          source.empty() ? "no exchangeability groups" : source);
      group.assign(n_scenes, 0);
      source = "cut_sharing_mode = one_phi";
    }
    const auto n_groups = count_groups(group);
    if (group.size() != n_scenes || std::cmp_equal(n_groups, group.size())) {
      SPDLOG_WARN(
          "SDDP: aperture_fcut_sharing is switched off: no two scenes are "
          "proven to share the aperture LPs ({}), so a feasibility cut of "
          "one scene could remove feasible states of another; each cut "
          "stays on its own scene",
          source.empty() ? "no exchangeability groups" : source);
      m_options_.aperture_fcut_sharing = false;
    } else {
      if (n_groups > 1) {
        SPDLOG_WARN(
            "SDDP: aperture_fcut_sharing: feasibility cuts are copied only "
            "inside the {} exchange groups of the {} (group of each scene: "
            "{})",
            n_groups,
            source,
            format_groups(group));
      } else {
        SPDLOG_INFO(
            "SDDP: aperture_fcut_sharing: the scenes share the aperture LPs "
            "({}): feasibility cuts are copied to every scene",
            source);
      }
      m_options_.aperture_fcut_share_groups = std::move(group);
    }
  }

  // ── Load hot-start cuts and track max iteration for offset ────────────────
  // Recovery cuts (explicit input, scene recovery) require
  // recovery_mode >= cuts.  Without --recover, the solver starts cold.
  // All individual load events are logged at DEBUG; one summary INFO line
  // is emitted at the end so a user can tell cold-vs-warm at a glance.
  m_iteration_offset_ = IterationIndex {};

  std::size_t cuts_count = 0;
  std::string cuts_source;  // "" → cold; otherwise file or dir path
  // Why a REQUESTED hot start ended cold (empty when no hot start was
  // requested, or when it loaded ≥ 1 cut).  Surfaced at WARN in the
  // summary line below — a silent "cuts=cold" after the user pointed
  // `cuts_input_file` at a cut file cost a full study run to diagnose.
  std::string cold_reason;
  std::size_t boundary_count = 0;
  // Boundary-cut gap diagnostics state (re-derived on every initialize).
  m_boundary_cuts_loaded_ = false;
  m_scene_alpha_restitution_.assign(
      static_cast<std::size_t>(planning_lp().simulation().scene_count()), 0.0);

  // `resolve_input` is defined above the α-scale block (it is also used to
  // locate the boundary-cut file for scale_alpha).

  if (m_options_.recovery_mode >= RecoveryMode::cuts) {
    if (!m_options_.cuts_input_file.empty()) {
      auto cuts_path = resolve_input(m_options_.cuts_input_file);
      // Certified / manifest-carrying hot-start files:
      // verify, splice per phase and convert to the internal layout.  An
      // internal file without a manifest comes back unchanged.
      if (std::filesystem::exists(cuts_path)) {
        auto prepared =
            cuts::prepare_hot_start_cuts_file(planning_lp(), cuts_path);
        if (!prepared) {
          return std::unexpected(std::move(prepared.error()));
        }
        cuts_path = std::move(*prepared);
      }
      auto result = load_cuts(cuts_path);
      if (result.has_value()) {
        // load_cuts() already updated m_iteration_offset_ via next() so
        // the first new iteration is strictly past result->max_iteration.
        cuts_count = result->count;
        cuts_source = cuts_path;
        SPDLOG_DEBUG("SDDP hot-start: loaded {} cuts (max_iter={})",
                     result->count,
                     result->max_iteration);
        if (result->count == 0) {
          cold_reason = std::format(
              "cuts_input_file '{}' contains no loadable cut (empty file, "
              "or no row matched a (scene, phase) of this case)",
              cuts_path);
        }
      } else {
        cold_reason = std::format("could not load cuts_input_file '{}': {}",
                                  cuts_path,
                                  result.error().message);
      }
    } else if (m_options_.cut_recovery_mode != HotStartMode::none
               && (!m_options_.cuts_output_file.empty()
                   || !m_options_.hot_start_cut_directory.empty()))
    {
      const auto cut_dir = m_options_.hot_start_cut_directory.empty()
          ? std::filesystem::path(m_options_.cuts_output_file).parent_path()
          : std::filesystem::path(m_options_.hot_start_cut_directory);
      if (!cut_dir.empty() && std::filesystem::exists(cut_dir)) {
        auto result = load_scene_cuts_from_directory(cut_dir.string());
        if (!result.has_value()) {
          // Refused as a whole: the user asked for this hot start
          // (cut_recovery_mode is `none` by default), so do not run cold.
          return std::unexpected(Error {
              .code = result.error().code,
              .message =
                  std::format("SDDP hot start (cut_recovery_mode = {}): {}",
                              enum_name(m_options_.cut_recovery_mode),
                              result.error().message),
          });
        }
        if (result->count > 0) {
          // Start strictly past the highest loaded iteration; otherwise
          // the first new save_cuts_for_iteration would collide with a
          // loaded cut at the same index in m_cut_store_.
          m_iteration_offset_ =
              std::max(m_iteration_offset_, next(result->max_iteration));
          cuts_count = result->count;
          cuts_source = cut_dir.string();
          SPDLOG_DEBUG("SDDP hot-start: loaded {} cuts from {} (max_iter={})",
                       result->count,
                       cut_dir.string(),
                       result->max_iteration);
        } else {
          cold_reason =
              std::format("no cut found in directory '{}'", cut_dir.string());
        }
      } else {
        cold_reason = std::format(
            "cut directory '{}' (from cuts_output_file) does not exist",
            cut_dir.string());
      }
    }
  } else if (!m_options_.cuts_input_file.empty()) {
    // The CLI forces recovery_mode=none unless `--recover` is passed, so
    // a cuts_input_file set via JSON / `--set` alone is ignored.
    cold_reason = std::format(
        "cuts_input_file '{}' ignored because recovery_mode={} (pass "
        "--recover to load it)",
        m_options_.cuts_input_file,
        enum_name(m_options_.recovery_mode));
  }

  // The cut files are written by default, so a scene with several scenarios
  // does not fail the run: say it once and write none (after the hot start,
  // which reads from the same directory).
  if (!m_options_.cuts_output_file.empty()) {
    if (const auto err = multi_scenario_cut_save_error(
            planning_lp().simulation(), m_options_.cuts_output_file))
    {
      SPDLOG_WARN(
          "{}.  Any cut file already in that directory is from another run",
          err->message);
      m_options_.cuts_output_file.clear();
    }
  }

  // ── Apply caller-supplied offset hint (e.g. cascade level base) ───────
  // Composed with the hot-start offset via std::max, so hot-start cuts
  // always win when they demand a higher offset.  This is what gives
  // each cascade level a disjoint iteration-index range in m_cut_store_
  // without relying on inherited cuts to carry the offset forward.
  if (const auto hint = m_options_.iteration_offset_hint; hint.has_value()) {
    m_iteration_offset_ = std::max(m_iteration_offset_, *hint);
  }

  // ── User-overridable FCF (piece 5 step 2a) ────────────────────────────
  // When an active FutureCost element carries `use_user_alpha`, the modeller's
  // global `state`/`link` α DecisionVariable + global UserConstraint cut row(s)
  // replace the built-in boundary-cut FCF.  The built-in α was already
  // registered INERT (cost 0, not a state var) in `initialize_alpha_variables`.
  // Here we (1) reject the both-active combination, (2) check the user α exists
  // and is priced, (3) skip the boundary-cut load entirely (the user's
  // UserConstraint cuts already built the recourse during the LP-build pass).
  if (const auto* fc = active_future_cost(planning_lp()); fc != nullptr
      && fc->use_user_alpha.value_or(
          DefaultRef<Bool> {"future-cost", "use-user-alpha"}))
  {
    // (1) Mutual exclusion vs the built-in boundary-cut FCF.
    if (!m_options_.boundary_cuts_file.empty()) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "FutureCost '{}': use_user_alpha and cuts_file are "
              "mutually exclusive — the user-authored α + cuts replace the "
              "boundary-cut FCF, so supplying both is ambiguous",
              fc->name),
      });
    }

    // (2) The user α DecisionVariable must exist AND be priced (cost != 0):
    //     a zero-cost α is never minimised, so the FCF has no objective weight
    //     and the master is effectively unbounded below in the future-cost
    //     dimension.  `user_alpha_uid` is REQUIRED.
    const auto ua_uid = fc->user_alpha_uid;
    if (!ua_uid.has_value()) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "FutureCost '{}': use_user_alpha requires user_alpha_uid (the "
              "uid of the global state/link α DecisionVariable)",
              fc->name),
      });
    }
    // Read the user α DecisionVariable's cost from the System INPUT data (not
    // the LP collection, which compress mode drops for planning-only elements).
    double user_alpha_cost = 0.0;
    bool found_user_alpha = false;
    {
      const auto& sys0 =
          planning_lp().system(SceneIndex {0}, PhaseIndex {0}).system();
      for (const auto& dv : sys0.decision_variable_array) {
        if (dv.uid == *ua_uid) {
          found_user_alpha = true;
          user_alpha_cost = dv.cost.value_or(0.0);
          break;
        }
      }
    }
    if (!found_user_alpha) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "FutureCost '{}': user_alpha_uid={} does not match any "
              "DecisionVariable",
              fc->name,
              static_cast<std::uint64_t>(*ua_uid)),
      });
    }
    if (user_alpha_cost == 0.0) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "FutureCost '{}': the user α DecisionVariable (uid={}) has "
              "cost == 0 — an unpriced cost-to-go leaves the master unbounded "
              "below in the future-cost dimension; set a positive cost (1.0 "
              "for the canonical 1:1 FCF weight)",
              fc->name,
              static_cast<std::uint64_t>(*ua_uid)),
      });
    }

    // (3) `use_user_alpha && multicut` is rejected (piece 5 step 2c, increment
    //     A scope).  The user α is a SINGLE column priced `cost`, whereas
    //     `CutSharingMode::multicut` expects N dedicated `varphi_s` α columns
    //     (one per source scene) to route per-scenario cuts onto.  The
    //     user-α backward dispatch puts every scene's cut on the same single
    //     user-α column, so multicut routing has no `varphi_s` to target.
    //     Multicut support over a user α is DEFERRED (increment D).
    //     `markov` has the same single-vs-many-column incompatibility (its
    //     M state columns `varphi_m` carry the theorem-MK1 pricing) and is
    //     rejected for the same reason.  `one_phi` / `exchangeable` copy a
    //     cut onto the destination's BUILT-IN α, which `use_user_alpha`
    //     makes inert: the broadcast found no α column and shared nothing,
    //     so the run silently became `none`.  Rejected too.
    if (m_options_.cut_sharing == CutSharingMode::multicut
        || m_options_.cut_sharing == CutSharingMode::markov
        || m_options_.cut_sharing == CutSharingMode::one_phi
        || m_options_.cut_sharing == CutSharingMode::exchangeable)
    {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "FutureCost '{}': use_user_alpha is incompatible with "
              "cut_sharing={} — the user α is a single column, not the "
              "mode's per-scene/per-state varphi columns or the built-in α "
              "the one_phi / exchangeable copies go to.  Use "
              "cut_sharing=none (cut sharing over a user α is deferred)",
              fc->name,
              enum_name(m_options_.cut_sharing)),
      });
    }

    // (4) `use_user_alpha && mean_shift` → mean_shift is meaningless (no
    //     boundary cuts to rebase); warn it is ignored.
    if (fc->mean_shift.value_or(false) || m_options_.boundary_cuts_mean_shift) {
      SPDLOG_WARN(
          "FutureCost '{}': mean_shift is ignored under use_user_alpha (there "
          "are no boundary cuts to rebase)",
          fc->name);
    }

    SPDLOG_INFO(
        "SDDP: use_user_alpha active (FutureCost '{}', user α uid={}, cost={}) "
        "— skipping boundary-cut load; built-in α is inert",
        fc->name,
        static_cast<std::uint64_t>(*ua_uid),
        user_alpha_cost);
    // m_scene_alpha_offsets_ stays zero (no rebase under user α).
  } else if (!m_options_.boundary_cuts_file.empty()) {
    // ── Load boundary cuts (future-cost function for last phase) ──────────
    // Boundary cuts are part of the problem specification (analogous to
    // PLP's "planos de embalse"), NOT recovery state.  They do NOT
    // affect the iteration offset — the solver always starts from
    // iteration 0 (or from the recovery offset if recovery cuts exist).
    // Missing file with a non-empty config path = WARN (silent skip used
    // to mask common "cwd ≠ case dir" mistakes).
    if (std::filesystem::exists(bc_path)) {
      auto result = load_boundary_cuts(bc_path.string());
      if (result.has_value()) {
        boundary_count = result->count;
        // Capture the per-scene α-rebase offsets c̄ (zero unless the
        // mean-shift opt-in fired and the scene received cuts).  The
        // accessor `scene_alpha_offset()` keeps exposing the raw c̄ for
        // tests and for `populate_future_cost_output`.
        m_scene_alpha_offsets_ = std::move(result->alpha_offsets_per_scene);

        // ── α-rebase restitution: fold c̄ into the LP objective ──────────
        // The mean-shift substitution α' = α − c̄ (applied to the last-phase
        // boundary cuts in `load_boundary_cuts_csv`) lowers the reported
        // objective by c̄.  Fold c̄ back via `add_obj_constant` so it reaches
        // the solver's NATIVE objective offset — the unified treatment shared
        // with the monolithic path (`source/monolithic_method.cpp`), replacing
        // the former per-display add-backs (removed in sddp_method_iteration /
        // sddp_iteration).
        //
        // Why the FIRST phase (not the last, where the cuts live): SDDP is
        // decomposed per (scene, phase).  The reported LB is the first-phase
        // master's `get_obj_value()`, and the reported UB is the α-stripped
        // forward-pass sum `Σ_p (obj_p − α_p)` — which picks up an additive
        // constant only through phase 0's `get_obj_value()` (the sum strips α,
        // not the constant).  Folding c̄ into phase 0 restores BOTH bounds by
        // exactly c̄; a last-phase fold would leave the master LB short by c̄
        // and break `on_lb ≈ on_ub`.  The argmin is unchanged, so cuts / trial
        // values / convergence stay byte-identical — only the reported
        // objective now carries c̄.
        const auto master_phase = first_phase_index();
        // The amount is what the shift really took off the objective: c̄
        // times the prices of the shifted α columns, returned by the
        // loader (`terminal_shift_weight`): c̄ for a single α, `p_s·c̄` for
        // phi_expectation, `p_s·M·c̄` for multicut with cuts of M source
        // scenes.  Folding the raw c̄ would desync the reported bounds from
        // the true cost.
        const auto& restitutions = result->alpha_restitution_per_scene;
        for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
          const double restitution = to_size(scene_index) < restitutions.size()
              ? restitutions[scene_index]
              : 0.0;
          if (restitution == 0.0) {
            continue;
          }
          planning_lp()
              .system(scene_index, master_phase)
              .linear_interface()
              .add_obj_constant(restitution);
          m_scene_alpha_restitution_[scene_index] = restitution;
        }
        m_boundary_cuts_loaded_ = result->count > 0;

        SPDLOG_INFO("SDDP: loaded {} boundary cuts from FutureCost '{}' ({})",
                    result->count,
                    m_options_.boundary_cuts_file,
                    bc_path.string());
      } else {
        // A FutureCost the case names but that cannot be read is an
        // error by default: running on with α pinned at 0 silently drops
        // the future-cost function (`input_options.missing_cuts_file`).
        const auto msg = std::format(
            "FutureCost cuts_file '{}' ({}) could not be loaded: {}",
            m_options_.boundary_cuts_file,
            bc_path.string(),
            result.error().message);
        if (planning_lp()
                .options()
                .input_options()
                .effective_missing_cuts_file()
            == MissingCutsFilePolicy::error)
        {
          return std::unexpected(Error {
              .code = ErrorCode::FileIOError,
              .message = std::format(
                  "{} (set options.input_options.missing_cuts_file = "
                  "\"warn\" to run without a future-cost function)",
                  msg),
          });
        }
        SPDLOG_WARN("SDDP: {} — α at the last phase stays pinned at 0", msg);
      }
    } else {
      const auto msg =
          std::format("FutureCost cuts_file '{}' not found (resolved to '{}')",
                      m_options_.boundary_cuts_file,
                      bc_path.string());
      if (planning_lp().options().input_options().effective_missing_cuts_file()
          == MissingCutsFilePolicy::error)
      {
        return std::unexpected(Error {
            .code = ErrorCode::FileIOError,
            .message = std::format(
                "{}: a missing future-cost function changes every result "
                "(fix the path, which is relative to input_directory; set "
                "boundary_cuts_mode = \"noload\" on the FutureCost, or "
                "options.input_options.missing_cuts_file = \"warn\")",
                msg),
        });
      }
      SPDLOG_WARN("SDDP: {} — α at the last phase will stay pinned at 0", msg);
    }
  }

  // FutureCost α-output is enabled at the END of solve() by
  // populate_future_cost_output(), which publishes the per-scene rebase
  // offsets onto the persistent SimulationLP.  FutureCostLP::add_to_output
  // then SELF-FINDS its α columns + rebase at write time, so the output works
  // under ALL low_memory modes.

  // ── One-line hot-start summary so cold-vs-warm is visible at a glance ──
  // The "named" hot-start path was retired in 2026-05; internal cuts
  // travel via the Parquet ``cuts_input_file`` route only.  Boundary
  // cuts (CSV) are still loaded above when ``boundary_cuts_file`` is
  // set.
  {
    const auto fmt_count = [](std::size_t n) -> std::string
    { return n == 0 ? std::string {"none"} : std::to_string(n); };
    const auto cuts_str = (cuts_source.empty() || cuts_count == 0)
        ? std::string {"cold"}
        : fmt_count(cuts_count);
    if (cold_reason.empty()) {
      SPDLOG_INFO("SDDP HotStart: cuts={} boundary={} iter_offset={}",
                  cuts_str,
                  fmt_count(boundary_count),
                  m_iteration_offset_);
    } else {
      SPDLOG_WARN(
          "SDDP HotStart: cuts={} boundary={} iter_offset={} — requested "
          "hot start NOT applied: {}",
          cuts_str,
          fmt_count(boundary_count),
          m_iteration_offset_,
          cold_reason);
    }
  }

  // ── shared_root_phase = auto: is phase 0 the same LP in every scene? ────
  // After the hot-start / boundary cuts are installed (they are part of
  // the phase-0 LP) and before the backends are released.
  init_shared_root_phase();

  // ── Low-memory: release every per-cell backend after initialization ─────
  //
  // `release_backend` is a no-op under `LowMemoryMode::off`, so the loop
  // runs unconditionally.  Cut loaders already populated `m_active_cuts_`
  // via `record_cut_row`, so the persistent state needed to reconstruct
  // each cell is intact.  Eager release here keeps the memory profile
  // uniform under compress: the forward pass's per-phase
  // `ensure_lp_built` will reload each cell on first touch.
  //
  // Under `compress` each release does real work (zstd/lz4 compression
  // of a multi-MB flat LP).  For 800+ cells that's seconds of CPU.
  // Dispatch across the solver work pool when more than one cell is
  // in the grid; otherwise fall through to a direct call.
  if (m_options_.low_memory_mode != LowMemoryMode::off
      && num_scenes * num_phases > 1)
  {
    auto pool = make_solver_work_pool(
        effective_pool_cpu_factor(),
        /*cpu_threshold_override=*/0.0,
        /*scheduler_interval=*/std::chrono::milliseconds(50),
        /*memory_limit_mb=*/m_options_.pool_memory_limit_mb,
        /*pool_label=*/"SDDP backend-release pool");
    std::vector<std::future<void>> futures;
    futures.reserve(static_cast<std::size_t>(num_scenes)
                    * static_cast<std::size_t>(num_phases));
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
        futures.push_back(submit_or_run_inline(
            *pool,
            [this, scene_index, phase_index]
            {
              auto& sys = planning_lp().system(scene_index, phase_index);
              sys.release_backend();
              // `share_cell_scales`: share the scale vectors with the
              // sibling scenes again (no-op when off).
              sys.linear_interface().park_released_cell();
            }));
      }
    }
    // Join ALL release tasks before the first failure propagates.
    get_all_futures(futures);
  } else {
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
        auto& sys = planning_lp().system(scene_index, phase_index);
        sys.release_backend();
        sys.linear_interface().park_released_cell();
      }
    }
  }

  // ── Build preallocated iteration vector ───────────────────────────────────
  {
    // `next(offset, n)` returns the exclusive upper bound of a training
    // run starting at `m_iteration_offset_` and taking `max_iterations`
    // steps — the strong-index analogue of `offset + n` kept strongly
    // typed so the iota_range and array subscripts below don't need
    // any cast back from `Index`.
    const auto total_iterations =
        next(m_iteration_offset_, m_options_.max_iterations);
    m_iterations_.resize(total_iterations);
    for (const auto iidx :
         iota_range<IterationIndex>(IterationIndex {0}, total_iterations))
    {
      m_iterations_[iidx] = IterationLP {
          Iteration {
              .index = value_of(iidx),
          },
          iidx,
      };
    }
    // Overlay user-specified entries from simulation.iteration_array
    for (const auto& iter : sim.simulation().iteration_array) {
      const auto idx = IterationIndex {iter.index};
      if (iter.index >= 0 && iter.index < total_iterations) {
        m_iterations_[idx] = IterationLP {
            iter,
            idx,
        };
      }
    }
    SPDLOG_DEBUG("SDDP: preallocated {} iteration entries ({} user-specified)",
                 total_iterations,
                 sim.simulation().iteration_array.size());
  }

  m_initialized_ = true;

  const auto init_s = std::chrono::duration<double>(
                          std::chrono::steady_clock::now() - init_start)
                          .count();
  SPDLOG_INFO("SDDP: initialization complete ({:.2f}s)", init_s);
  return {};
}

void SDDPMethod::reset_live_state() noexcept
{
  // Publish a fresh default-initialised snapshot.  Callers of the
  // live-query API see `(iteration=0, gap=1.0, lb=0.0, ub=0.0,
  // converged=false)` as a single coherent reset.
  publish_live_metrics_(LiveMetrics {});
  m_current_pass_.store(SDDPPass::idle);
  m_scenes_done_.store(0);
}

auto SDDPPlanningMethod::solve(PlanningLP& planning_lp,
                               const SolverOptions& opts)
    -> std::expected<int, Error>
{
  const auto num_scenes = static_cast<int>(planning_lp.systems().size());
  const auto num_phases = num_scenes > 0
      ? static_cast<int>(planning_lp.systems().front().size())
      : 0;
  SPDLOG_INFO(
      "SDDPMethod: starting {} scene(s) × {} phase(s)", num_scenes, num_phases);

  SDDPMethod sddp(planning_lp, m_sddp_opts_);
  auto results = sddp.solve(opts);

  if (!results.has_value()) {
    return std::unexpected(std::move(results.error()));
  }

  m_last_results_ = std::move(*results);

  // Populate the SDDP summary on planning_lp for write_out() consumption.
  if (!m_last_results_.empty()) {
    const auto& last = m_last_results_.back();
    // Count only training iterations (all but the final simulation pass).
    const auto n = static_cast<int>(m_last_results_.size());
    const int training_iters = n > 1 ? n - 1 : n;
    const auto apertures = sddp.aperture_drop_tracker().summary();
    planning_lp.set_sddp_summary({
        .gap = last.gap,
        .gap_change = last.gap_change,
        .lower_bound = last.lower_bound,
        .upper_bound = last.upper_bound,
        .max_kappa = sddp.global_max_kappa(),
        .iterations = training_iters,
        .converged = last.converged,
        .stationary_converged = last.stationary_converged,
        .statistical_converged = last.statistical_converged,
        .aperture_solves = apertures.solves,
        .aperture_infeasible = apertures.infeasible,
        .aperture_failed = apertures.failed,
        .aperture_dropped_last_iteration = apertures.dropped_in_last_iteration,
        .aperture_fcuts = apertures.fcuts,
        .aperture_fcut_fallbacks = apertures.fcut_fallbacks,
        .aperture_renormalised_cuts = apertures.renormalised_cuts,
    });
  }

  // Return 0 on success.
  // Reaching max_iterations without convergence is still a valid result:
  // the simulation pass already produced a final forward-pass solution,
  // so we return success to allow write_out() and exit(0).
  if (!m_last_results_.empty()) {
    const auto& last = m_last_results_.back();
    if (last.converged) {
      if (last.boundary.active) {
        // With boundary cuts the stopping tests read the gap corrected
        // for the terminal future cost; the raw gap is biased by
        // -E[Phi'(v_T)] and can be large or negative (sddp.md §4.14.1).
        SPDLOG_INFO(
            "SDDP: converged (gap={:.2f}% corrected for the boundary "
            "future cost; raw gap {:.2f}%)",
            100.0 * last.effective_gap(),
            100.0 * last.gap);
      } else {
        SPDLOG_INFO("SDDP: converged (gap={:.2f}%)", 100.0 * last.gap);
      }
    } else if (sddp.external_stop_requested()) {
      // A cooperative stop (signal, sentinel file, API) ended training
      // before max_iterations: say so instead of blaming the cap.
      SPDLOG_WARN(
          "SDDP: stopped on request after {} iteration(s) without "
          "convergence (gap={:.3e}), returning the last iteration's solution",
          m_last_results_.size(),
          last.gap);
    } else {
      // Name the criterion that was live and its value so the operator
      // sees WHY the run did not stop.  Only one criterion is active:
      // bound stationarity when enabled, else the primary gap test.
      if (m_sddp_opts_.stationarity_enabled()) {
        SPDLOG_WARN(
            "SDDP: max_iterations reached without convergence "
            "(stationary_bound={}: ΔUB={:.3e}, ΔLB={:.3e}, "
            "Δbest_UB={:.3e} vs "
            "stationary_tol={:.3e} over stationary_window={}; gap={:.3e} "
            "is not a stop criterion while stationarity is enabled — set "
            "stationary_tol=0 to stop on convergence_tol), returning the last "
            "iteration's "
            "solution",
            enum_name(m_sddp_opts_.stationary_bound),
            last.gap_change,
            last.lb_change,
            last.ub_best_change,
            m_sddp_opts_.stationary_tol,
            m_sddp_opts_.stationary_window,
            last.gap);
      } else {
        SPDLOG_WARN(
            "SDDP: max_iterations reached without convergence "
            "(gap={:.3e} not in (-{:.0e}, convergence_tol={:.3e}); "
            "bound stationarity disabled), returning the last iteration's "
            "solution",
            last.gap,
            kSddpGapFpEpsilon,
            m_sddp_opts_.convergence_tol);
      }
    }
    return 0;
  }

  return std::unexpected(Error {
      .code = ErrorCode::SolverError,
      .message = "SDDP produced no iteration results",
  });
}

}  // namespace gtopt
