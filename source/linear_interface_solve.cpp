/**
 * @file      linear_interface_solve.cpp
 * @brief     LinearInterface solve dispatch — initial_solve / resolve.
 * @date      2026-04-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Extracted from `linear_interface.cpp`.  Holds the algorithm-fallback
 * helper (`next_fallback_algo`), the `initial_solve` and `resolve`
 * entry points, and the lazy-crossover / status helpers
 * (`ensure_duals`, `get_status`, `get_kappa`, `diagnose_row`).  All of
 * these share the timed-solve / fallback-cycle / log-guard scaffolding,
 * so they live together in their own translation unit.
 */

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <expected>
#include <format>
#include <fstream>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/error.hpp>
#include <gtopt/infeasibility_verdict.hpp>
#include <gtopt/kappa_mode.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_scaling_policy.hpp>
#include <gtopt/whole_number.hpp>

namespace gtopt
{

namespace
{
/// Accumulate one solve's effort into the process-global SolveEffortTotals
/// and return this solve's deterministic tick count so the caller can also
/// fold it into the per-LP `SolverStats::total_solve_ticks`.  Generic across
/// all backends: prefer the backend's native solver time + ticks
/// (`last_solve_effort`); fall back to the measured @p wall seconds when the
/// backend reports none, and to seconds when it reports no ticks.
[[nodiscard]] double accumulate_solve_effort(const SolverBackend& backend,
                                             double wall)
{
  const auto eff = backend.last_solve_effort();
  const double seconds = eff.seconds > 0.0 ? eff.seconds : wall;
  const double ticks = eff.ticks > 0.0 ? eff.ticks : seconds;
  SolveEffortTotals::instance().add(seconds, ticks, eff.iterations);
  return ticks;
}

/// Optimality-tolerance value a solver parameter file sets, if any.
///
/// Recognises the CPLEX names (`CPXPARAM_Simplex_Tolerances_Optimality`,
/// `CPX_PARAM_EPOPT`, `EpOpt`) and the generic `optimality_tolerance` /
/// `dual_feasibility_tolerance`.  Cached per path (the solve path calls
/// this for every LP solve).  An unreadable file counts as "not set".
[[nodiscard]] std::optional<double> param_file_optimality_tol(
    const std::string& path)
{
  static std::mutex mutex;
  static std::unordered_map<std::string, std::optional<double>> cache;
  const std::scoped_lock lock {mutex};
  if (const auto it = cache.find(path); it != cache.end()) {
    return it->second;
  }
  std::optional<double> found;
  auto in = sandbox_ifstream(path);
  std::string line;
  while (in && std::getline(in, line)) {
    std::istringstream ls {line};
    std::string key;
    std::string value;
    if (!(ls >> key >> value)) {
      continue;
    }
    std::string lower;
    lower.reserve(key.size());
    for (const char c : key) {
      lower.push_back(
          static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (lower == "cpxparam_simplex_tolerances_optimality"
        || lower == "cpx_param_epopt" || lower == "epopt"
        || lower == "optimality_tolerance"
        || lower == "dual_feasibility_tolerance")
    {
      // The whole value: `std::stod` read "1e-6x" as 1e-6.
      if (const auto v = parse_whole_number<double>(value)) {
        found = v;
      }
    }
  }
  cache.emplace(path, found);
  return found;
}

/// Resolve the reduced-cost optimality tolerance (CPLEX ``EPOPT`` / HiGHS
/// dual-feasibility tolerance) the backend gets, in this order:
///
/// 1. ``solver_options.optimal_eps`` set by the user (JSON, ``--set``,
///    ``.gtopt.conf [solver.<name>]``): used as given;
/// 2. the solver parameter file (``param_file``, e.g. the case's
///    ``solvers/cplex.prm``) sets it: ``optimal_eps`` is left unset so the
///    file's value stays in force (a typed ``optimal_eps`` would override
///    it, see ``apply_options_to_env``);
/// 3. otherwise, when ``scale_objective != 1``, the scale-derived value
///    ``1e-6 / scale_objective`` clamped to ``[1e-9, 1e-1]``.
///
/// Why 3: the backend applies the tolerance in **raw** LP-objective space,
/// but ``flatten()`` divides the objective by ``scale_objective``
/// (linear_problem.cpp), so a raw reduced cost is
/// ``rc_raw = rc_phys / scale_objective`` and a fixed raw tolerance gets
/// coarser in physical terms as ``scale_objective`` grows.  ``1e-6`` is the
/// CPLEX default, i.e. the value that is correct at ``scale_objective == 1``.
/// A user / parameter-file value is never silently replaced by it.
///
/// Logs one info line per distinct outcome (value and why) per process.
void scale_optimality_tol_for_objective(SolverOptions& opts,
                                        const SolverOptions& user,
                                        double scale_objective)
{
  // One info line per distinct decision (value + reason) per process: the
  // solve path runs this for every LP solve.
  const auto log_once = [](std::string msg)
  {
    static std::mutex mutex;
    static std::unordered_set<std::string> seen;
    const std::scoped_lock lock {mutex};
    if (seen.insert(msg).second) {
      SPDLOG_INFO("{}", msg);
    }
  };

  if (user.optimal_eps.has_value()) {
    opts.optimal_eps = user.optimal_eps;
    log_once(std::format("optimality tolerance {:g}: from solver_options",
                         *user.optimal_eps));
    return;
  }
  if (opts.param_file.has_value() && !opts.param_file->empty()) {
    if (const auto prm = param_file_optimality_tol(*opts.param_file)) {
      opts.optimal_eps.reset();
      log_once(std::format("optimality tolerance {:g}: from parameter file {}",
                           *prm,
                           *opts.param_file));
      return;
    }
  }
  if (scale_objective == 1.0) {
    log_once("optimality tolerance: solver default (scale_objective = 1)");
    return;
  }
  constexpr double base_phys_eps = 1e-6;  // physical floor at scale_obj == 1
  constexpr double epopt_min = 1e-9;  // CPLEX EPOPT lower clamp
  constexpr double epopt_max = 1e-1;  // CPLEX EPOPT upper clamp
  opts.optimal_eps =
      std::clamp(base_phys_eps / scale_objective, epopt_min, epopt_max);
  log_once(std::format(
      "optimality tolerance {:g}: derived from scale_objective {:g} "
      "(1e-6 / scale_objective; no solver_options.optimal_eps or parameter "
      "file value)",
      *opts.optimal_eps,
      scale_objective));
}

/// Convert ``solver_options.mip_gap_abs`` from PHYSICAL objective units
/// (what the user sets, see `SolverOptions::mip_gap_abs`) to the solver's
/// RAW units.  ``flatten()`` divides the objective by ``scale_objective``,
/// so the incumbent-bound gap the backend measures is
/// ``gap_raw = gap_phys / scale_objective``; passing the physical value
/// unchanged made the stop ``scale_objective`` times looser.
/// Every backend (CPLEX ``EPAGAP``, HiGHS ``mip_abs_gap``, Gurobi
/// ``MIPGapAbs``, MindOpt ``MIP/GapAbs``, SCIP ``limits/absgap``, CBC
/// ``allowableGap``, cuOpt) receives the raw value from here.
void scale_mip_gap_abs_for_objective(SolverOptions& opts,
                                     double scale_objective) noexcept
{
  if (opts.mip_gap_abs.has_value() && scale_objective > 0.0
      && scale_objective != 1.0)
  {
    *opts.mip_gap_abs /= scale_objective;
  }
}

/// True (and logged once per cycle) when the solve was interrupted on
/// request (signal manager: the solver interrupt word is raised).  An
/// algorithm fallback would be interrupted at once too: each attempt of
/// the cycle only burned a solver start-up and logged another
/// "Interrupted by user", so the cycle ends here, keeping the status and
/// incumbent of the interrupted attempt.
[[nodiscard]] bool stop_fallbacks_on_interrupt(std::string_view tag)
{
  if (!solver_interrupt_requested()) {
    return false;
  }
  SPDLOG_INFO(
      "{}: solve interrupted on request — skipping the algorithm fallbacks",
      tag);
  return true;
}

/// Clamp the next fallback attempt to what is left of the solve's
/// wall-clock `time_limit` budget (started at @p solve_t0).
///
/// `time_limit` is a budget for the WHOLE solve of the LP / MIP, not per
/// attempt: without this, a MIP that hit its limit on the first attempt
/// was re-run up to `max_fallbacks` more times with the full limit each
/// (3 × 3600 s for a time_limit=3600 PCP case).  Returns false — skip the
/// attempt, keeping the last status / incumbent — once less than
/// `min_retry_time_slice_s` is left.  No-op (true) when no limit is set.
[[nodiscard]] bool clamp_retry_to_budget(
    SolverOptions& retry_opts,
    const std::optional<double>& time_limit,
    ActiveClock::time_point solve_t0,
    std::string_view tag)
{
  // `solve_t0` is an ActiveClock time point (a distinct type): the budget
  // does not count the time the process spent suspended (Ctrl-Z) unless
  // `time_limits_count_suspended` is set.
  const double elapsed = ActiveClock::seconds_since(solve_t0);
  const auto remaining = remaining_time_limit(time_limit, elapsed);
  if (!remaining.has_value()) {
    return true;
  }
  if (*remaining < min_retry_time_slice_s) {
    SPDLOG_INFO(
        "{}: time_limit budget of {:.1f}s exhausted after {:.1f}s — "
        "skipping the remaining algorithm fallbacks (keeping the last "
        "solver status / incumbent)",
        tag,
        time_limit.value_or(0.0),
        elapsed);
    return false;
  }
  retry_opts.time_limit = remaining;
  return true;
}

/// "barrier: status 5 'optimal with unscaled infeasibilities'" — one
/// solve attempt of the fallback cycle, with the backend's native status.
[[nodiscard]] std::string describe_attempt(const SolverBackend& backend,
                                           LPAlgo algo)
{
  const auto [code, name] = backend.raw_status();
  return std::format("{}: status {} '{}'", algo, code, name);
}

/// One line for the whole fallback cycle: every attempt's algorithm and
/// native status, then the outcome.
[[nodiscard]] std::string join_attempts(const std::vector<std::string>& v)
{
  std::string out;
  for (const auto& a : v) {
    if (!out.empty()) {
      out += " -> ";
    }
    out += a;
  }
  return out;
}

/// Give the solver options that neither the caller nor the backend set
/// their value of the defaults file (`[solver]`).  The plugins cannot read
/// that file; their own fallbacks serve only callers that skip this layer.
void li_solve_fill_solver_defaults(SolverOptions& opts)
{
  const auto fill = [](auto& field, const auto& def)
  {
    if (!field.has_value()) {
      field = def.value();
    }
  };
  fill(opts.barrier_solver,
       DefaultRef<BarrierSolver> {"solver", "barrier-solver"});
  fill(opts.hipo_engine, DefaultRef<HipoEngine> {"solver", "hipo-engine"});
  fill(opts.mip_root_diving,
       DefaultRef<MipRootDiving> {"solver", "mip-root-diving"});
  fill(opts.basis_lu, DefaultRef<BasisLu> {"solver", "basis-lu"});
  fill(opts.cold_solve_without_basis,
       DefaultRef<bool> {"solver", "cold-solve-without-basis"});
  fill(opts.deterministic_parallel,
       DefaultRef<bool> {"solver", "deterministic-parallel"});
  fill(opts.accept_optimal_infeas,
       DefaultRef<bool> {"solver", "accept-optimal-infeas"});
  fill(opts.reset_native_params,
       DefaultRef<bool> {"solver", "reset-native-params"});
  fill(opts.mip_speed_profile,
       DefaultRef<bool> {"solver", "mip-speed-profile"});
}

/// The caller's `scaling`, else the default of the defaults file.
[[nodiscard]] SolverScaling li_solve_user_scaling(const SolverOptions& opts)
{
  return opts.scaling.value_or(DefaultRef<SolverScaling> {"solver", "scaling"});
}

}  // namespace

bool LinearInterface::has_post_build_rows() const
{
  return active_cuts_size() > 0
      || (m_base_numrows_set_ && get_numrows() > m_base_numrows_);
}

bool LinearInterface::resolve_solve_scaling(
    SolverOptions& effective,
    std::optional<SolverScaling> user,
    std::optional<SolverScaling> backend_default) const
{
  if (!is_auto_solver_scaling(user)) {
    effective.scaling = user;  // explicit value (or an explicit default)
    return false;
  }
  const SolverScalingContext ctx {
      .equilibrated =
          m_scaling_.equilibration_method != LpEquilibrationMethod::none,
      .has_cut_rows = has_post_build_rows(),
      .method_allows_skip = m_solver_scaling_skip_allowed_,
      .backend_skips = m_backend_->skip_scaling_when_equilibrated(effective),
  };
  const auto resolved = resolve_solver_scaling(user, backend_default, ctx);
  effective.scaling = resolved.scaling;
  if (resolved.none_from_auto) {
    static std::once_flag logged;
    std::call_once(
        logged,
        [&]
        {
          SPDLOG_INFO(
              "solver scaling {} -> none: the LP is "
              "{}-equilibrated by gtopt, monolithic and {} "
              "({} {}); solver_options.scaling=automatic keeps "
              "the solver's scaling",
              enum_name(user.value_or(SolverScaling::auto_equilibrated)),
              enum_name(m_scaling_.equilibration_method),
              ctx.has_cut_rows ? "carries cut rows" : "without cut rows",
              m_backend_->solver_name(),
              effective.algorithm);
        });
  }
  return resolved.none_from_auto;
}

std::expected<int, Error> LinearInterface::initial_solve(
    const SolverOptions& solver_options)
{
  using Clock = std::chrono::steady_clock;

  // Reconstruct the model from the compressed snapshot before solving.  Under
  // LowMemoryMode::compress the LP is built straight into the snapshot and the
  // backend is released WITHOUT ever loading the matrix, so the live backend is
  // empty (0 rows / 0 cols).  resolve() and fix_integers_and_resolve() already
  // do this; initial_solve() must too — otherwise the empty model reaches the
  // backend (CLP/CBC null-deref in ClpPresolve → SIGSEGV; HiGHS/MindOpt error;
  // CPLEX silently "solves" nothing).  No-op when not released (compress off).
  ensure_backend();

  // Refuse an LP holding NaN / Inf entries: throws
  // LpNonFiniteError unless `validation.non_finite_fatal` is false.
  m_validation_stats_.throw_if_blocks_solve(m_validation_options_,
                                            get_prob_name());

  // A new solve supersedes any bailed dual-recovery state (the latch
  // and the incumbent republished through the LI cache).
  clear_dual_recovery_bail_state();
  m_last_mip_polish_ = {};
  m_last_pricing_ = {};
  m_solve_kappa_read_ = false;
  m_best_bound_.reset();
  m_relaxed_tolerance_.reset();

  ++m_solver_stats_.initial_solve_calls;
  m_solver_stats_.total_ncols += get_numcols();
  m_solver_stats_.total_nrows += get_numrows();

  try {
    // Start from backend-optimal defaults, overlay user settings on top.
    auto effective = m_backend_->optimal_options();
    const auto backend_scaling = effective.scaling;
    effective.overlay(solver_options);
    li_solve_fill_solver_defaults(effective);
    // Default scaling `auto_equilibrated` (or unset): `none` on a
    // gtopt-equilibrated monolithic LP where the backend gains from it.
    const bool scaling_none_from_auto = resolve_solve_scaling(
        effective, li_solve_user_scaling(solver_options), backend_scaling);
    // Resolve the optimality tolerance: user / parameter-file value, else
    // the scale_objective-derived one (EPOPT scale-leak, see helper).
    scale_optimality_tol_for_objective(
        effective, solver_options, m_scale_objective_);
    scale_mip_gap_abs_for_objective(effective, m_scale_objective_);
    effective.kappa_mode = resolve_kappa_mode(effective.kappa_mode);
    // Confidential market mode: no solver log file and no solver echo
    // (coefficient ranges could reveal an offer price).
    if (confidential_mode_active()) {
      effective.log_mode = SolverLogMode::nolog;
      effective.log_level = 0;
    }
    m_last_solver_options_ = effective;
    m_last_fallback_attempt_ = effective.fallback_attempt;

    m_backend_->apply_options(effective);

    const auto log_mode = effective.log_mode.value_or(
        DefaultRef<SolverLogMode> {"solver", "log-mode"});
    const auto log_level = log_mode != SolverLogMode::nolog
        ? std::max(effective.log_level, 1)
        : effective.log_level;

    const auto timed_solve = [&]
    {
      const auto t0 = Clock::now();
      if (log_mode != SolverLogMode::nolog && !m_log_file_.empty()) {
        const LogFileGuard log_guard(*this, m_log_file_, log_level);
        m_backend_->initial_solve();
      } else {
        const HandlerGuard guard(*this, log_level);
        m_backend_->initial_solve();
      }
      accept_backend_solution();
      const double wall =
          std::chrono::duration<double>(Clock::now() - t0).count();
      m_solver_stats_.total_solve_time_s += wall;
      m_solver_stats_.total_solve_ticks +=
          accumulate_solve_effort(*m_backend_, wall);
    };

    // Wall-clock origin of the time_limit budget shared by the first
    // attempt and every fallback below.
    // ActiveClock: excludes Ctrl-Z suspensions (time_limits_count_suspended).
    const auto solve_t0 = ActiveClock::now();
    timed_solve();
    // Native status of every attempt, for the cycle's warn line.
    std::vector<std::string> attempts;
    if (!is_optimal() && effective.max_fallbacks > 0) {
      attempts.push_back(describe_attempt(*m_backend_, effective.algorithm));
    }

    // Options of the last attempt that PROVED infeasibility (status 2).
    // A later fallback attempt that merely gives up must not overwrite
    // that verdict: e.g. HiGHS 1.15's IPX without presolve fails
    // ("IPM failed", kError → abandoned) on an LP the dual simplex has
    // already proven infeasible, which would turn a definitive
    // "infeasible" into a solver failure.
    std::optional<SolverOptions> proven_infeasible_opts;
    if (get_status() == 2) {
      proven_infeasible_opts = effective;
    }

    // A proof of infeasibility confirmed by a second, different algorithm
    // (the fallback runs without presolve and with the solver's scaling)
    // is final: the first fallback rules out a numerical verdict, more
    // attempts only repeat it (the cycle ran barrier -> dual -> primal on
    // every infeasible SDDP clone, three solves for one verdict).
    // Only a conclusive proof counts (`infeasibility_is_proven`): an
    // ambiguous verdict (INF_OR_UNBD, cuOpt's tolerance-based detection)
    // keeps the whole cycle, also when the caller skips the confirmation.
    int infeasibility_proofs = infeasibility_is_proven() ? 1 : 0;
    if (!is_optimal() && effective.max_fallbacks > 0 && !mip_verdict_is_final()
        && (infeasibility_proofs == 0 || solver_options.confirm_infeasibility))
    {
      // Algorithm fallback cycle: try alternative algorithms
      auto fallback_opts = effective;
      // The fallback cycle is a cold algorithm sweep (barrier -> dual ->
      // primal): never the warm profile, which would pin a simplex method
      // and the warm-start sibling on every attempt.  (Before
      // `overlay` dropped `advanced_basis`, so `effective`
      // never carried it.)
      fallback_opts.advanced_basis = false;
      auto current_algo = effective.algorithm;

      for (int attempt = 0; attempt < effective.max_fallbacks && !is_optimal();
           ++attempt)
      {
        if (stop_fallbacks_on_interrupt(m_log_tag_.empty() ? get_prob_name()
                                                           : m_log_tag_))
        {
          break;
        }
        if (!clamp_retry_to_budget(
                fallback_opts,
                effective.time_limit,
                solve_t0,
                m_log_tag_.empty() ? get_prob_name() : m_log_tag_))
        {
          break;
        }
        // skip a step the backend runs as the method that just failed
        // (cuOpt: default / dual / primal are all dual simplex)
        const auto next_algo = next_distinct_fallback_algo(
            current_algo,
            [this](LPAlgo a) { return m_backend_->native_lp_algo(a); });
        SPDLOG_WARN(
            "{}: initial_solve non-optimal with {} (backend {}), fallback to "
            "{}",
            m_log_tag_.empty() ? get_prob_name() : m_log_tag_,
            current_algo,
            attempts.empty() ? std::string {"n/a"} : attempts.back(),
            next_algo);

        fallback_opts.algorithm = next_algo;
        fallback_opts.presolve = false;
        // Tells the backend this is a retry (cuOpt: the GTOPT_CUOPT_METHOD
        // override applies to the first attempt only; one log per attempt).
        fallback_opts.fallback_attempt = attempt + 1;
        // Reset aggressive scaling on fallback — aggressive scaling can
        // cause numerical difficulties (high kappa) that prevent the
        // primary algorithm from converging; the fallback algorithm may
        // succeed with the solver's default scaling strategy.  A `none`
        // chosen by the auto mode goes back to the solver's scaling too
        // (stable first); an explicit `none` stays.
        fallback_opts.scaling = fallback_solver_scaling(fallback_opts.scaling,
                                                        scaling_none_from_auto);
        m_backend_->apply_options(fallback_opts);
        m_last_fallback_attempt_ = fallback_opts.fallback_attempt;

        ++m_solver_stats_.fallback_solves;
        timed_solve();
        attempts.push_back(describe_attempt(*m_backend_, next_algo));
        if (get_status() == 2) {
          proven_infeasible_opts = fallback_opts;
        }

        current_algo = next_algo;
        // Two algorithms agree (infeasible, not numerical); or the caller
        // judges a proof itself, also one reached by a fallback after an
        // inconclusive first attempt.
        if (infeasibility_is_proven()
            && (!solver_options.confirm_infeasibility
                || ++infeasibility_proofs >= 2))
        {
          break;
        }
      }

      // The cycle ended on a weaker verdict (abandoned / unknown) than an
      // earlier attempt's proof of infeasibility: re-run that attempt so
      // the backend state, `get_status()` and the stats report the proof.
      if (!is_optimal() && get_status() != 2
          && proven_infeasible_opts.has_value())
      {
        m_backend_->apply_options(*proven_infeasible_opts);
        m_last_fallback_attempt_ = proven_infeasible_opts->fallback_attempt;
        ++m_solver_stats_.fallback_solves;
        timed_solve();
      }
    }

    // Every attempt's native status at WARN, one line per cycle (the
    // per-attempt resolve lines stay DEBUG: SDDP's infeasible clones
    // would print 2-3 lines each).
    if (attempts.size() > 1) {
      SPDLOG_WARN("{}: initial_solve fallback cycle: {}; final: {}",
                  m_log_tag_.empty() ? get_prob_name() : m_log_tag_,
                  join_attempts(attempts),
                  is_optimal() ? "optimal" : "non-optimal");
    }

    capture_best_bound();

    if (!is_optimal()) {
      // Classify infeasibility for the end-of-run stats report.  Query
      // the backend directly (not get_status()) so primal/dual are
      // distinguishable — get_status() collapses them into status 2.
      ++m_solver_stats_.infeasible_count;
      if (m_backend_->is_proven_primal_infeasible()) {
        ++m_solver_stats_.primal_infeasible;
      } else if (m_backend_->is_proven_dual_infeasible()) {
        ++m_solver_stats_.dual_infeasible;
      }
      return std::unexpected(Error {
          .code = ErrorCode::SolverError,
          .message = std::format(
              "Solver returned non-optimal for problem: {} status: {}{}",
              get_prob_name(),
              get_status(),
              effective.max_fallbacks > 0 ? " (after algorithm fallback cycle)"
                                          : ""),
          .status = get_status(),
      });
    }

    ++m_own_optimal_solves_;
    query_solve_kappa();

    const auto status = get_status();
    cache_and_release();
    return status;

  } catch (const std::exception& e) {
    return std::unexpected(Error {
        .code = ErrorCode::InternalError,
        .message =
            std::format("Unexpected error in initial_solve: {}", e.what()),
    });
  }
}

std::expected<int, Error> LinearInterface::resolve_robust(
    const SolverOptions& solver_options)
{
  ensure_backend();
  const RobustSolveGuard robust {*m_backend_};
  return resolve(solver_options);
}

std::expected<int, Error> LinearInterface::resolve(
    const SolverOptions& solver_options)
{
  using Clock = std::chrono::steady_clock;

  ensure_backend();
  m_validation_stats_.throw_if_blocks_solve(m_validation_options_,
                                            get_prob_name());

  // A new solve supersedes any bailed dual-recovery state (the latch
  // and the incumbent republished through the LI cache).
  clear_dual_recovery_bail_state();
  m_last_mip_polish_ = {};
  m_last_pricing_ = {};
  m_solve_kappa_read_ = false;
  m_best_bound_.reset();
  m_relaxed_tolerance_.reset();

  ++m_solver_stats_.resolve_calls;
  m_solver_stats_.total_ncols += get_numcols();
  m_solver_stats_.total_nrows += get_numrows();

  try {
    // Start from backend-optimal defaults, overlay user settings on top.
    auto effective = m_backend_->optimal_options();
    const auto backend_scaling = effective.scaling;
    effective.overlay(solver_options);
    li_solve_fill_solver_defaults(effective);
    // Default scaling `auto_equilibrated` (or unset): `none` on a
    // gtopt-equilibrated monolithic LP where the backend gains from it.
    const bool scaling_none_from_auto = resolve_solve_scaling(
        effective, li_solve_user_scaling(solver_options), backend_scaling);
    // Resolve the optimality tolerance: user / parameter-file value, else
    // the scale_objective-derived one (EPOPT scale-leak, see helper).
    scale_optimality_tol_for_objective(
        effective, solver_options, m_scale_objective_);
    scale_mip_gap_abs_for_objective(effective, m_scale_objective_);
    effective.kappa_mode = resolve_kappa_mode(effective.kappa_mode);
    // Confidential market mode: no solver log file and no solver echo
    // (coefficient ranges could reveal an offer price).
    if (confidential_mode_active()) {
      effective.log_mode = SolverLogMode::nolog;
      effective.log_level = 0;
    }
    m_last_solver_options_ = effective;
    m_last_fallback_attempt_ = effective.fallback_attempt;

    m_backend_->apply_options(effective);

    const auto log_mode = effective.log_mode.value_or(
        DefaultRef<SolverLogMode> {"solver", "log-mode"});
    const auto log_level = log_mode != SolverLogMode::nolog
        ? std::max(effective.log_level, 1)
        : effective.log_level;

    const auto timed_solve = [&]
    {
      const auto t0 = Clock::now();
      if (log_mode != SolverLogMode::nolog && !m_log_file_.empty()) {
        const LogFileGuard log_guard(*this, m_log_file_, log_level);
        m_backend_->resolve();
      } else {
        const HandlerGuard guard(*this, log_level);
        m_backend_->resolve();
      }
      accept_backend_solution();
      const double wall =
          std::chrono::duration<double>(Clock::now() - t0).count();
      m_solver_stats_.total_solve_time_s += wall;
      m_solver_stats_.total_solve_ticks +=
          accumulate_solve_effort(*m_backend_, wall);
    };

    // Wall-clock origin of the time_limit budget shared by the first
    // attempt and every fallback below.
    // ActiveClock: excludes Ctrl-Z suspensions (time_limits_count_suspended).
    const auto solve_t0 = ActiveClock::now();
    timed_solve();
    // Native status of every attempt, for the cycle's warn line.
    std::vector<std::string> attempts;
    if (!is_optimal() && effective.max_fallbacks > 0) {
      attempts.push_back(describe_attempt(*m_backend_, effective.algorithm));
    }

    // Options of the last attempt that PROVED infeasibility (status 2).
    // A later fallback attempt that merely gives up must not overwrite
    // that verdict: e.g. HiGHS 1.15's IPX without presolve fails
    // ("IPM failed", kError → abandoned) on an LP the dual simplex has
    // already proven infeasible, which would turn a definitive
    // "infeasible" into a solver failure.
    std::optional<SolverOptions> proven_infeasible_opts;
    if (get_status() == 2) {
      proven_infeasible_opts = effective;
    }

    // A proof of infeasibility confirmed by a second, different algorithm
    // (the fallback runs without presolve and with the solver's scaling)
    // is final: the first fallback rules out a numerical verdict, more
    // attempts only repeat it (the cycle ran barrier -> dual -> primal on
    // every infeasible SDDP clone, three solves for one verdict).
    // Only a conclusive proof counts (`infeasibility_is_proven`): an
    // ambiguous verdict (INF_OR_UNBD, cuOpt's tolerance-based detection)
    // keeps the whole cycle, also when the caller skips the confirmation.
    int infeasibility_proofs = infeasibility_is_proven() ? 1 : 0;
    if (!is_optimal() && effective.max_fallbacks > 0 && !mip_verdict_is_final()
        && (infeasibility_proofs == 0 || solver_options.confirm_infeasibility))
    {
      // Algorithm fallback cycle: try alternative algorithms
      auto fallback_opts = effective;
      // The fallback cycle is a cold algorithm sweep (barrier -> dual ->
      // primal): never the warm profile, which would pin a simplex method
      // and the warm-start sibling on every attempt.  (Before
      // `overlay` dropped `advanced_basis`, so `effective`
      // never carried it.)
      fallback_opts.advanced_basis = false;
      auto current_algo = effective.algorithm;

      for (int attempt = 0; attempt < effective.max_fallbacks && !is_optimal();
           ++attempt)
      {
        if (stop_fallbacks_on_interrupt(m_log_tag_.empty() ? get_prob_name()
                                                           : m_log_tag_))
        {
          break;
        }
        if (!clamp_retry_to_budget(
                fallback_opts,
                effective.time_limit,
                solve_t0,
                m_log_tag_.empty() ? get_prob_name() : m_log_tag_))
        {
          break;
        }
        // skip a step the backend runs as the method that just failed
        // (cuOpt: default / dual / primal are all dual simplex)
        const auto next_algo = next_distinct_fallback_algo(
            current_algo,
            [this](LPAlgo a) { return m_backend_->native_lp_algo(a); });
        // Demoted to DEBUG: these fallback-cycle lines were printing 2–3
        // consecutive warn lines per infeasible LP (barrier→dual→primal).
        // Final outcome is covered by the single "elastic ok" / "installed
        // fcut" INFO line in sddp_forward_pass.cpp, so the fallback-step
        // chatter is noise in the main log.  Still available at debug
        // level for a deep post-mortem.
        SPDLOG_DEBUG(
            "{}: resolve non-optimal with {} (backend {}), fallback "
            "to {}",
            m_log_tag_.empty() ? get_prob_name() : m_log_tag_,
            current_algo,
            attempts.empty() ? std::string {"n/a"} : attempts.back(),
            next_algo);

        fallback_opts.algorithm = next_algo;
        fallback_opts.presolve = false;
        // Tells the backend this is a retry (cuOpt: the GTOPT_CUOPT_METHOD
        // override applies to the first attempt only; one log per attempt).
        fallback_opts.fallback_attempt = attempt + 1;
        // Reset aggressive scaling on fallback — aggressive scaling can
        // cause numerical difficulties (high kappa) that prevent the
        // primary algorithm from converging; the fallback algorithm may
        // succeed with the solver's default scaling strategy.  A `none`
        // chosen by the auto mode goes back to the solver's scaling too
        // (stable first); an explicit `none` stays.
        fallback_opts.scaling = fallback_solver_scaling(fallback_opts.scaling,
                                                        scaling_none_from_auto);
        m_backend_->apply_options(fallback_opts);
        m_last_fallback_attempt_ = fallback_opts.fallback_attempt;

        ++m_solver_stats_.fallback_solves;
        timed_solve();
        attempts.push_back(describe_attempt(*m_backend_, next_algo));
        if (get_status() == 2) {
          proven_infeasible_opts = fallback_opts;
        }

        current_algo = next_algo;
        // Two algorithms agree (infeasible, not numerical); or the caller
        // judges a proof itself, also one reached by a fallback after an
        // inconclusive first attempt.
        if (infeasibility_is_proven()
            && (!solver_options.confirm_infeasibility
                || ++infeasibility_proofs >= 2))
        {
          break;
        }
      }

      // The cycle ended on a weaker verdict (abandoned / unknown) than an
      // earlier attempt's proof of infeasibility: re-run that attempt so
      // the backend state, `get_status()` and the stats report the proof.
      if (!is_optimal() && get_status() != 2
          && proven_infeasible_opts.has_value())
      {
        m_backend_->apply_options(*proven_infeasible_opts);
        m_last_fallback_attempt_ = proven_infeasible_opts->fallback_attempt;
        ++m_solver_stats_.fallback_solves;
        timed_solve();
      }
    }

    // Every attempt's native status at WARN, one line per cycle (the
    // per-attempt resolve lines stay DEBUG: SDDP's infeasible clones
    // would print 2-3 lines each).
    if (attempts.size() > 1) {
      SPDLOG_WARN("{}: resolve fallback cycle: {}; final: {}",
                  m_log_tag_.empty() ? get_prob_name() : m_log_tag_,
                  join_attempts(attempts),
                  is_optimal() ? "optimal" : "non-optimal");
    }

    capture_best_bound();

    if (!is_optimal()) {
      // Classify infeasibility for the end-of-run stats report.
      ++m_solver_stats_.infeasible_count;
      if (m_backend_->is_proven_primal_infeasible()) {
        ++m_solver_stats_.primal_infeasible;
      } else if (m_backend_->is_proven_dual_infeasible()) {
        ++m_solver_stats_.dual_infeasible;
      }
      return std::unexpected(Error {
          .code = ErrorCode::SolverError,
          .message = std::format(
              "Solver returned non-optimal for problem: {} status: {}{}",
              get_prob_name(),
              get_status(),
              effective.max_fallbacks > 0 ? " (after algorithm fallback cycle)"
                                          : ""),
          .status = get_status(),
      });
    }

    ++m_own_optimal_solves_;
    query_solve_kappa();

    const auto status = get_status();
    cache_and_release();
    return status;

  } catch (const std::exception& e) {
    return std::unexpected(Error {
        .code = ErrorCode::InternalError,
        .message = std::format("Unexpected error in resolve: {}", e.what()),
    });
  }
}

std::expected<LinearInterface::FixIntegersOutcome, Error>
LinearInterface::fix_integers_and_resolve(const SolverOptions& opts)
{
  return fix_integers_impl(opts, {}, nullptr);
}

std::expected<LinearInterface::FixIntegersOutcome, Error>
LinearInterface::fix_integers_at_and_resolve(std::span<const double> values,
                                             const SolverOptions& opts,
                                             const Basis* warm_basis)
{
  if (values.empty()) {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message = "fix_integers_at_and_resolve: empty value vector",
    });
  }
  return fix_integers_impl(opts, values, warm_basis);
}

namespace
{

/// TEST-ONLY: `GTOPT_TEST_FORCE_POLISH_RETRY=1` makes the fixed LP without
/// crossover count as failed, so tests can exercise the crossover retry
/// (a real failure needs numerical trouble).  Read fresh on every call.
[[nodiscard]] bool test_force_polish_retry() noexcept
{
#ifdef GTOPT_TEST_HOOKS
  const char* const v = std::getenv("GTOPT_TEST_FORCE_POLISH_RETRY");
  return v != nullptr && v[0] == '1';
#else
  return false;  // test hooks compiled out (GTOPT_TEST_HOOKS, Release)
#endif
}

}  // namespace

std::expected<LinearInterface::FixIntegersOutcome, Error>
LinearInterface::fix_integers_impl(const SolverOptions& opts,
                                   std::span<const double> values,
                                   const Basis* warm_basis)
{
  using Clock = std::chrono::steady_clock;

  ensure_backend();

  // A repeated fix pass supersedes any prior bailed state.
  clear_dual_recovery_bail_state();

  // Build the effective options the backend's internal re-solve runs
  // under: backend-optimal defaults, user settings overlaid on top, then
  // the scale-objective optimality-tolerance correction — exactly what
  // `resolve()` applies before a solve (this TU owns the helper).  The
  // common backend method re-applies these via `apply_options(opts)`
  // internally; the CPLEX override then sets the LP method of the
  // throwaway fixed-LP pass (`mip_polish_algorithm`: cold barrier by
  // default, or warm simplex off the incumbent basis).
  auto effective = m_backend_->optimal_options();
  const auto backend_scaling = effective.scaling;
  effective.overlay(opts);
  li_solve_fill_solver_defaults(effective);
  // The fixed-LP pass has no fallback cycle to recover a failed solve,
  // so the auto scaling keeps the solver's own scaling here (stable
  // first): the backend default, as before the auto mode.
  effective.scaling =
      resolve_solver_scaling(li_solve_user_scaling(opts), backend_scaling, {})
          .scaling;
  scale_optimality_tol_for_objective(effective, opts, m_scale_objective_);
  scale_mip_gap_abs_for_objective(effective, m_scale_objective_);
  effective.kappa_mode = resolve_kappa_mode(effective.kappa_mode);
  // Confidential market mode: no solver log file and no solver echo.
  if (confidential_mode_active()) {
    effective.log_mode = SolverLogMode::nolog;
    effective.log_level = 0;
  }
  m_last_solver_options_ = effective;

  // Snapshot the MIP incumbent primal BEFORE the backend mutates
  // anything.  If the pass BAILS the incumbent is republished through
  // the LI cache below — the uniform, backend-independent guarantee
  // that cache-first readers (`get_col_sol{,_raw}`, the OutputContext
  // solution span) publish the MIP primal after a bail, whatever state
  // the backend's own restore achieved.  One vector copy, paid only on
  // LPs with discrete structure.
  // With explicit `values` (`fix_integers_at_and_resolve`) those are the
  // solution to republish instead.
  const auto pre_fix_sol = values.empty() ? get_col_sol_raw() : values;
  const std::vector<double> incumbent(pre_fix_sol.begin(), pre_fix_sol.end());
  const double incumbent_obj_raw = get_obj_value_raw();
  const bool incumbent_cached_optimal = m_cache_.is_optimal();
  // The bound of the MIP, which a refused fixed LP must not drop.
  const auto mip_bound = m_best_bound_;

  // Delegate the fix + re-solve to the one common backend virtual.  Each
  // plugin implements it with its native mechanism (CPLEX: single-call
  // `CPXPROB_FIXEDMILP` pass; everyone else: the portable
  // pin-bounds -> relax -> resolve default).  The fix happens on the LIVE
  // backend right after the MIP solve — no compress/reconstruct between
  // fix and read — so this is intentionally NOT routed through the LI
  // replay log; the fixed LP is a throwaway whose sole product is the
  // committed-solution duals.
  //
  // `sos2_member_cols()` hands the backend the SOS2 member columns
  // recorded at `load_flat`: they are CONTINUOUS, so the integer pin
  // alone leaves them free, and an SOS set is inert in the pure LP
  // re-solve — the members must be pinned to the incumbent too or the
  // fixed LP re-optimizes them to SOS-infeasible vertices (λ-form loss
  // ladders re-inflate to the envelope under negative dual pair-sums).
  //
  // Solver log: the fixed-LP pass writes into the cell's solver log file
  // like `resolve()` does, so its algorithm trace (barrier / warm simplex,
  // iterations, time) sits after the MIP's in `<solver>_sc*_ph*.log`.
  const auto log_mode = effective.log_mode.value_or(
      DefaultRef<SolverLogMode> {"solver", "log-mode"});
  const auto log_level = log_mode != SolverLogMode::nolog
      ? std::max(effective.log_level, 1)
      : effective.log_level;

  const auto t0 = Clock::now();
  const auto run_fix = [&]
  {
    // After a refused pass the backend's own point is the refused one:
    // give it the incumbent.
    if (values.empty() && !m_solution_refused_) {
      return m_backend_->fix_mip_and_resolve_duals(effective,
                                                   sos2_member_cols());
    }
    return m_backend_->fix_mip_at_and_resolve_duals(
        values.empty() ? std::span<const double> {incumbent} : values,
        effective,
        sos2_member_cols(),
        warm_basis);
  };
  const auto run_fix_logged = [&]
  {
    if (log_mode != SolverLogMode::nolog && !m_log_file_.empty()) {
      const LogFileGuard log_guard(*this, m_log_file_, log_level);
      return run_fix();
    }
    return run_fix();
  };
  // Release the fixed LP and put the incumbent back, as a backend that
  // bails does itself.
  const auto undo_fix = [&]
  {
    m_backend_->unfix_mip();
    m_backend_->set_col_solution(incumbent.data());
    return -1;
  };
  // The pass exists for its duals, so they are checked at once.  A refused
  // fixed LP is a failed one.
  const auto run_fix_checked = [&]
  {
    const int n_fixed = run_fix_logged();
    if (n_fixed <= 0) {
      return n_fixed;
    }
    accept_backend_solution(/*duals_wanted=*/true);
    m_best_bound_ = mip_bound;
    return m_solution_refused_ ? undo_fix() : n_fixed;
  };
  int fixed = run_fix_checked();

  // A barrier without crossover can stop short of optimality on a badly
  // conditioned LP that a crossover finishes (CEN weekly UC: the caller
  // then solved a MIP whose start was already proven).  Solve the same
  // fixed LP again with crossover before giving up.  The bail restored the
  // bounds, integrality and incumbent, so the second pass starts clean.
  const bool skipped_crossover = warm_basis == nullptr
      && effective.mip_polish_crossover == CrossoverMode::none;
  if (skipped_crossover && test_force_polish_retry() && fixed > 0) {
    fixed = undo_fix();
  }
  if (skipped_crossover && fixed < 0) {
    SPDLOG_WARN(
        "fixed-integer LP: the barrier without crossover did not reach "
        "optimality ({:.1f}s) — solving it again with crossover",
        std::chrono::duration<double>(Clock::now() - t0).count());
    effective.mip_polish_crossover = CrossoverMode::automatic;
    m_last_solver_options_.mip_polish_crossover = CrossoverMode::automatic;
    fixed = run_fix_checked();
  }
  const double fix_wall =
      std::chrono::duration<double>(Clock::now() - t0).count();
  m_solver_stats_.total_solve_time_s += fix_wall;
  m_solver_stats_.total_solve_ticks +=
      accumulate_solve_effort(*m_backend_, fix_wall);

  if (fixed < 0) {
    // The backend BAILED (no incumbent, fixed-LP solve failure, or the
    // CPLEX SOS-support verification fired) and — per the
    // `fix_mip_and_resolve_duals` bail contract — restored its live
    // problem to the MIP incumbent.  Belt-and-braces: republish the
    // pre-fix incumbent through the LI cache so cache-first readers
    // publish the MIP primal even if a backend's restore is imperfect,
    // and latch `duals_unavailable` so the dual / reduced-cost getters
    // return empty views instead of MIP dual scratch.  The distinct
    // `bailed` outcome lets callers warn ("MIP primal preserved; duals
    // unavailable") instead of confusing this with the benign pure-LP
    // no-op below.
    if (!incumbent.empty()) {
      const auto buf = m_cache_.col_sol_buffer(incumbent.size());
      std::ranges::copy(incumbent, buf.begin());
    }
    if (m_solution_refused_) {
      // The backend still holds the refused solution: keep the scalars of
      // the incumbent here too, and never refresh the cache from it
      // (`release_backend`).
      m_cache_.set_obj_value(incumbent_obj_raw);
      if (m_low_memory_mode_ != LowMemoryMode::off) {
        m_cache_.set_is_optimal(incumbent_cached_optimal);
      }
      m_cache_.mark_solution_fresh(/*v=*/false);
    }
    m_duals_unavailable_ = true;
    return FixIntegersOutcome {
        .fixed_columns = 0,
        .status = std::nullopt,
        .bailed = true,
    };
  }
  if (fixed == 0) {
    // Pure LP — nothing was pinned and no re-solve ran; the caller's
    // existing duals are already valid.
    return FixIntegersOutcome {.fixed_columns = 0, .status = std::nullopt};
  }

  // The fixed LP was solved on the live backend; `run_fix_checked` refreshed
  // the LI cache the same way `resolve()` does post-solve, so downstream
  // dual / reduced-cost readers see the committed-solution values, not stale
  // MIP data.
  ++m_solver_stats_.resolve_calls;
  ++m_own_optimal_solves_;
  // The bound stays the MIP's (this LP is a restriction), but the published
  // solution is this LP's: remember a relaxed tolerance.
  if (m_backend_->accepted_relaxed_tolerance().value_or(false)) {
    m_relaxed_tolerance_ = true;
  }

  return FixIntegersOutcome {
      .fixed_columns = Index {fixed},
      .status = 0,
  };
}

bool LinearInterface::backend_solved_lp() const
{
  if (m_declared_integer_cols_.empty() && sos2_set_count() == 0) {
    return true;
  }
  if (m_backend_->mip_fixed()) {
    return true;
  }
  return sos2_set_count() == 0
      && std::ranges::none_of(m_declared_integer_cols_,
                              [this](Index c)
                              { return m_backend_->is_integer(c); });
}

void LinearInterface::refuse_solution(SolutionPart part,
                                      std::size_t index,
                                      double value) const noexcept
{
  m_solution_refused_ = true;
  m_col_cost_unchecked_ = false;
  m_row_dual_unchecked_ = false;
  m_best_bound_.reset();
  try {
    std::string where;
    if (part != SolutionPart::objective) {
      where = std::format(" {}", index);
      // Neither the element nor the value in confidential market mode.
      if (!confidential_mode_active()) {
        const auto named = [&](const auto* label, std::string_view name)
        {
          if (label != nullptr && !label->class_name.empty()) {
            where += std::format(" ({}.{} uid {})",
                                 label->class_name,
                                 name,
                                 label->variable_uid);
          }
        };
        const auto i = static_cast<Index>(index);
        if (part == SolutionPart::row_dual) {
          const auto* label = row_label_at(RowIndex {i});
          named(label,
                label != nullptr ? std::string_view {label->constraint_name}
                                 : std::string_view {});
        } else {
          const auto* label = col_label_at(ColIndex {i});
          named(label,
                label != nullptr ? std::string_view {label->variable_name}
                                 : std::string_view {});
        }
      }
    }
    const auto [code, name] = m_backend_->raw_status();
    SPDLOG_ERROR(
        "{}: {} returned an unusable solution (status {} '{}'): {}{} is {}; "
        "refused",
        m_log_tag_.empty() ? get_prob_name() : m_log_tag_,
        m_backend_->solver_name(),
        code,
        name,
        solution_part_name(part),
        where,
        confidential_mode_active() ? std::string {kRedacted}
                                   : std::format("{:g}", value));
  } catch (...) {  // the refusal itself stands without its log line
  }
}

bool LinearInterface::accept_live_duals(
    SolutionPart part, std::span<const double> values) const noexcept
{
  bool& unchecked = part == SolutionPart::row_dual ? m_row_dual_unchecked_
                                                   : m_col_cost_unchecked_;
  if (!unchecked) {
    return !m_solution_refused_;
  }
  unchecked = false;
  if (values.data() == nullptr) {
    return true;  // the backend has none: as before, for the caller to see
  }
  const auto bad = first_bad_solution_value(
      values, solution_value_limit(m_backend_->infinity()));
  if (bad.has_value()) {
    refuse_solution(part, *bad, values[*bad]);
    return false;
  }
  return true;
}

void LinearInterface::accept_backend_solution(bool duals_wanted)
{
  m_solution_refused_ = false;
  m_col_cost_unchecked_ = false;
  m_row_dual_unchecked_ = false;

  // The live backend's `is_proven_optimal()` / `col_solution()` reflect the
  // just-completed solve; set before `is_optimal()` drives the fallback
  // cycle.
  m_cache_.mark_solution_fresh(/*v=*/true);
  // Snapshot the primal / dual / reduced-cost vectors into the LI cache, so
  // all downstream readers go through it (single source of truth; the
  // plugins keep no parallel copy).
  populate_solution_cache_post_solve();

  const bool optimal = m_backend_->is_proven_optimal();
  if (!optimal && !m_backend_->has_mip_incumbent()) {
    return;  // nothing claimed, nothing to refuse
  }
  const double limit = solution_value_limit(m_backend_->infinity());
  const auto refuse = [this](SolutionPart part, std::size_t index, double value)
  {
    refuse_solution(part, index, value);
    m_cache_.clear_all_solution_vectors();
    m_cache_.set_is_optimal(/*v=*/false);
  };
  const auto vector_ok = [&](SolutionPart part, std::span<const double> values)
  {
    if (values.data() == nullptr) {
      return true;
    }
    const auto bad = first_bad_solution_value(values, limit);
    if (bad.has_value()) {
      refuse(part, *bad, values[*bad]);
    }
    return !bad.has_value();
  };

  if (const double obj = m_backend_->obj_value();
      !solution_value_ok(obj, limit))
  {
    refuse(SolutionPart::objective, 0, obj);
    return;
  }
  // The snapshot when there is one, else the live vector (which the caller
  // reads next anyway).
  const bool cached = m_low_memory_mode_ != LowMemoryMode::off && optimal
      && m_cache_.is_optimal();
  const auto ncols = static_cast<std::size_t>(get_numcols());
  if (!vector_ok(
          SolutionPart::primal,
          cached ? m_cache_.col_sol()
                 : std::span<const double> {m_backend_->col_solution(), ncols}))
  {
    return;
  }
  if (!optimal || !backend_solved_lp()) {
    return;  // a MIP has no duals
  }
  if (cached) {
    if (vector_ok(SolutionPart::reduced_cost, m_cache_.col_cost())) {
      std::ignore = vector_ok(SolutionPart::row_dual, m_cache_.row_dual());
    }
    return;
  }
  m_col_cost_unchecked_ = true;
  m_row_dual_unchecked_ = true;
  if (duals_wanted && !has_finite_duals()) {
    m_cache_.clear_all_solution_vectors();
    m_cache_.set_is_optimal(/*v=*/false);
  }
}

bool LinearInterface::has_finite_reduced_costs() const
{
  if (m_col_cost_unchecked_ && !m_backend_released_) {
    std::ignore = accept_live_duals(
        SolutionPart::reduced_cost,
        {m_backend_->reduced_cost(), static_cast<std::size_t>(get_numcols())});
  }
  return !m_solution_refused_ || m_duals_unavailable_;
}

bool LinearInterface::has_finite_row_duals() const
{
  if (m_row_dual_unchecked_ && !m_backend_released_) {
    std::ignore = accept_live_duals(
        SolutionPart::row_dual,
        {m_backend_->row_price(), static_cast<std::size_t>(get_numrows())});
  }
  return !m_solution_refused_ || m_duals_unavailable_;
}

Error LinearInterface::refused_solution_error() const
{
  return Error {
      .code = ErrorCode::SolverError,
      .message = std::format(
          "Solver returned an unusable solution for problem: {} status: {}",
          get_prob_name(),
          get_status()),
      .status = get_status(),
  };
}

void LinearInterface::capture_best_bound()
{
  m_best_bound_.reset();
  if (m_solution_refused_) {
    m_relaxed_tolerance_.reset();
    return;
  }
  m_relaxed_tolerance_ = m_backend_->accepted_relaxed_tolerance();
  // Fixed integers: the bound of a restriction, not of the MIP.  Proven
  // infeasible / unbounded: there is no optimum to bound.
  if (m_backend_->mip_fixed() || m_backend_->is_proven_primal_infeasible()
      || m_backend_->is_proven_dual_infeasible())
  {
    return;
  }
  const auto raw = m_backend_->best_bound();
  if (!raw.has_value()) {
    return;
  }
  const bool has_point =
      m_backend_->is_proven_optimal() || m_backend_->has_mip_incumbent();
  const auto check = check_solver_bound(
      raw, has_point ? std::optional {m_backend_->obj_value()} : std::nullopt);
  if (check.above_objective) {
    SPDLOG_WARN(
        "{}: the bound reported by {} is above its own objective "
        "({:.3g} relative); ignored, the result is published without a bound",
        m_log_tag_.empty() ? get_prob_name() : m_log_tag_,
        m_backend_->solver_name(),
        (raw->value - m_backend_->obj_value())
            / std::max(1.0, std::abs(m_backend_->obj_value())));
    return;
  }
  m_best_bound_ = check.bound;
  if (m_best_bound_.has_value()) {
    m_best_bound_->value *= m_scale_objective_;
    m_best_bound_->error *= m_scale_objective_;
  }
}

LinearInterface::SolutionBound LinearInterface::solution_bound() const
{
  SolutionBound out {
      .best_bound = m_best_bound_,
      .relaxed_tolerance = m_relaxed_tolerance_,
  };
  if (m_last_mip_polish_.bailed) {
    // The incumbent itself is published; the polish recorded its objective
    // (the backend may report that of the failed fixed LP).
    out.objective = m_last_mip_polish_.incumbent_obj;
  } else if (is_optimal()) {
    out.objective = get_obj_value();
  }
  if (out.best_bound.has_value()) {
    out.gap = bound_gap(out.objective, out.best_bound->value);
  }
  return out;
}

bool LinearInterface::has_mip_incumbent() const
{
  if (m_backend_released_ || m_backend_ == nullptr || m_solution_refused_) {
    return false;
  }
  try {
    return m_backend_->has_mip_incumbent();
  } catch (...) {
    return false;
  }
}

bool LinearInterface::infeasibility_is_proven() const
{
  if (m_backend_released_ || m_backend_ == nullptr || m_solution_installed_) {
    return false;
  }
  try {
    return infeasibility_verdict_conclusive(
        m_backend_->solver_name(),
        m_backend_->is_proven_primal_infeasible(),
        m_backend_->is_proven_dual_infeasible());
  } catch (...) {
    return false;
  }
}

bool LinearInterface::mip_verdict_is_final() const
{
  if (get_status() != 2 && !has_mip_incumbent()) {
    return false;
  }
  return sos2_set_count() > 0 || has_integer_cols();
}

bool LinearInterface::has_usable_solution() const
{
  // `bailed`: the polish found an incumbent but its fixed LP failed; the
  // incumbent primal was republished through the LI cache, while the
  // backend (CPLEX restores the MILP after a failed FIXEDMILP pass) may
  // no longer report it (#1131).
  const auto& polish = last_mip_polish();
  return is_optimal() || polish.polished || polish.bailed
      || has_mip_incumbent();
}

bool LinearInterface::polish_skipped_crossover(const SolverOptions& opts) const
{
  // Asked for, and no basis left: the fixed LP stopped at the barrier's
  // interior optimum.  A warm simplex (or a crossover) leaves a basis.
  return opts.mip_polish_crossover == CrossoverMode::none
      && !get_basis().has_value();
}

std::expected<LinearInterface::MipPolishOutcome, Error>
LinearInterface::polish_mip(const SolverOptions& opts)
{
  ensure_backend();

  MipPolishOutcome out {};
  if (sos2_set_count() == 0 && !has_integer_cols()) {
    return out;  // pure LP — nothing to polish
  }

  out.mip_optimal = is_optimal();
  if (!out.mip_optimal && !has_mip_incumbent()) {
    // Stopped (limit / failure) without an integer-feasible point: there
    // are no integer values to fix.
    out.no_incumbent = true;
    m_last_mip_polish_ = out;
    return out;
  }

  out.incumbent_obj = get_obj_value();
  auto fix = fix_integers_and_resolve(opts);
  if (!fix) {
    return std::unexpected(std::move(fix.error()));
  }
  out.attempted = true;
  out.fixed_columns = fix->fixed_columns;
  if (fix->bailed) {
    out.bailed = true;
  } else if (fix->fixed_columns > 0) {
    out.polished = true;
    out.polished_obj = get_obj_value();
    out.no_crossover = polish_skipped_crossover(opts);
  }
  m_last_mip_polish_ = out;
  return out;
}

std::expected<LinearInterface::MipPolishOutcome, Error>
LinearInterface::polish_mip_at(std::span<const double> values,
                               double incumbent_obj,
                               bool mip_optimal,
                               const SolverOptions& opts,
                               const Basis* warm_basis)
{
  ensure_backend();

  MipPolishOutcome out {};
  if (sos2_set_count() == 0 && !has_integer_cols()) {
    return out;  // pure LP — nothing to polish
  }
  out.mip_optimal = mip_optimal;
  out.incumbent_obj = incumbent_obj;

  auto fix = fix_integers_at_and_resolve(values, opts, warm_basis);
  if (fix && fix->bailed && warm_basis != nullptr) {
    // The warm pass bailed (its bail restored the bounds, integrality and
    // `values`): solve the same fixed LP cold, as without a basis.
    SPDLOG_WARN(
        "polish_mip_at: warm fixed-integer LP failed — re-solving it cold");
    fix = fix_integers_at_and_resolve(values, opts, nullptr);
  }
  if (!fix) {
    return std::unexpected(std::move(fix.error()));
  }
  out.attempted = true;
  out.fixed_columns = fix->fixed_columns;
  if (fix->bailed) {
    out.bailed = true;
    if (m_solution_refused_) {
      // `values` is what the bail put back, not the last solve's point.
      m_cache_.set_obj_value(incumbent_obj / m_scale_objective_);
    }
  } else if (fix->fixed_columns > 0) {
    out.polished = true;
    out.polished_obj = get_obj_value();
    out.no_crossover = polish_skipped_crossover(opts);
  }
  m_last_mip_polish_ = out;
  return out;
}

namespace
{

/// TEST-ONLY: `GTOPT_TEST_FORCE_PRICING_FAIL=1` makes the pricing LP
/// report failure so tests can exercise the fallback-to-fixed path end to
/// end (relaxing integrality never makes a feasible MIP infeasible, so a
/// real failure needs numerical trouble or a limit).  Read fresh on every
/// call (cold path: once per MIP cell).
[[nodiscard]] bool test_force_pricing_fail() noexcept
{
#ifdef GTOPT_TEST_HOOKS
  const char* const v = std::getenv("GTOPT_TEST_FORCE_PRICING_FAIL");
  return v != nullptr && v[0] == '1';
#else
  return false;  // test hooks compiled out (GTOPT_TEST_HOOKS, Release)
#endif
}

}  // namespace

LinearInterface::PricingDuals LinearInterface::solve_pricing_lp(
    PricingMode mode, const SolverOptions& opts)
{
  PricingDuals out;
  out.outcome.requested = mode;
  out.outcome.applied = PricingMode::fixed;
  if (mode == PricingMode::fixed) {
    return out;  // the fixed-integer polish IS the fixed pricing LP
  }

  const auto fallback = [&](std::string reason, int status = -1)
  {
    out.outcome.applied = PricingMode::fixed;
    out.outcome.fallback = true;
    out.outcome.status = status;
    out.outcome.reason = std::move(reason);
    out.row_dual_raw.clear();
    out.col_cost_raw.clear();
    return std::move(out);
  };

  try {
    ensure_backend();
    const auto ncols = static_cast<int>(get_numcols());

    // Integer set of the MIP — read BEFORE the polish relaxes it.
    std::vector<int> int_cols;
    for (int c = 0; c < ncols; ++c) {
      if (is_integer(ColIndex {c})) {
        int_cols.push_back(c);
      }
    }
    if (int_cols.empty()) {
      // Pure LP (or SOS-only): no commitment to relax — the fixed pass
      // already yields the only meaningful prices.
      out.outcome.reason = "no integer columns";
      return out;
    }

    const auto is_relaxed = [&](int c)
    {
      return mode == PricingMode::relaxed
          || std::ranges::binary_search(m_fast_start_cols_, c);
    };
    const auto n_relaxed = std::ranges::count_if(int_cols, is_relaxed);
    if (n_relaxed == 0) {
      // fast_start without fast-start units: identical to fixed pricing.
      out.outcome.reason = "no fast-start commitment columns";
      return out;
    }

    if (!is_optimal() && !has_mip_incumbent()) {
      return fallback("no MIP incumbent");
    }

    // Snapshot the incumbent before cloning (cache-first read).
    const auto sol_span = get_col_sol_raw();
    const std::vector<double> sol(sol_span.begin(), sol_span.end());
    if (std::cmp_less(sol.size(), ncols)) {
      return fallback("MIP incumbent unavailable");
    }

    auto pricing_lp = clone();

    std::vector<ColIndex> idx;
    std::vector<char> lu;
    std::vector<double> val;
    const auto pin = [&](int c, double v)
    {
      idx.emplace_back(c);
      lu.push_back('B');
      val.push_back(v);
    };
    for (const int c : int_cols) {
      if (!is_relaxed(c)) {
        // Integers may report a hair off the lattice under tolerance.
        pin(c, std::round(sol[static_cast<std::size_t>(c)]));
      }
    }
    const auto n_int_pinned = idx.size();
    for (const int c : m_sos2_member_cols_) {
      if (c >= 0 && c < ncols && !is_integer(ColIndex {c})) {
        pin(c, sol[static_cast<std::size_t>(c)]);
      }
    }
    pricing_lp.set_col_bounds_raw(idx, lu, val);
    (void)pricing_lp.relax_integers();

    out.outcome.relaxed_columns = static_cast<Index>(n_relaxed);
    out.outcome.pinned_columns = static_cast<Index>(idx.size());
    SPDLOG_DEBUG(
        "pricing LP [{}]: mode={} relaxed={} pinned_int={} pinned_sos={}",
        get_prob_name(),
        enum_name(mode),
        n_relaxed,
        n_int_pinned,
        idx.size() - n_int_pinned);

    auto solved = pricing_lp.resolve(opts);
    if (!solved) {
      return fallback(
          std::format("pricing LP solve failed: {}", solved.error().message),
          solved.error().status);
    }
    if (test_force_pricing_fail() || !pricing_lp.is_optimal()) {
      return fallback(
          std::format("pricing LP not optimal (status {}{})",
                      pricing_lp.get_status(),
                      test_force_pricing_fail() ? ", forced by test hook" : ""),
          pricing_lp.get_status());
    }

    const auto duals = pricing_lp.get_row_dual_raw();
    const auto rcs = pricing_lp.get_col_cost_raw();
    if (duals.size() != static_cast<std::size_t>(get_numrows())
        || std::cmp_not_equal(rcs.size(), ncols))
    {
      return fallback("pricing LP duals unavailable");
    }
    out.row_dual_raw.assign(duals.begin(), duals.end());
    out.col_cost_raw.assign(rcs.begin(), rcs.end());
    out.outcome.applied = mode;
    out.outcome.attempted = true;
    out.outcome.status = 0;
    return out;
  } catch (const std::exception& e) {
    return fallback(std::format("pricing LP error: {}", e.what()));
  }
}

void LinearInterface::install_pricing_duals(PricingDuals pricing)
{
  auto& outcome = pricing.outcome;
  if (outcome.applied != PricingMode::fixed) {
    const auto ncols = static_cast<std::size_t>(get_numcols());
    const auto nrows = static_cast<std::size_t>(get_numrows());
    if (m_duals_unavailable_) {
      // The polish bailed: the primal is the raw incumbent and the
      // pricing duals were computed for it, but keep the uniform
      // "duals unavailable" contract of a bailed cell.
      outcome.applied = PricingMode::fixed;
      outcome.fallback = true;
      outcome.reason = "fixed-integer polish bailed; duals unavailable";
    } else if (pricing.row_dual_raw.size() != nrows
               || pricing.col_cost_raw.size() != ncols)
    {
      outcome.applied = PricingMode::fixed;
      outcome.fallback = true;
      outcome.reason = "pricing dual size mismatch";
    } else {
      // Keep the current (polished MIP) primal: copy it out first — the
      // span may alias the cache buffer resized below.
      const auto sol_span = get_col_sol_raw();
      const std::vector<double> sol(sol_span.begin(), sol_span.end());
      if (m_cache_.col_low().size() != ncols
          || m_cache_.col_upp().size() != ncols)
      {
        ensure_backend();
        m_backend_->fill_col_lower(m_cache_.col_low_buffer(ncols));
        m_backend_->fill_col_upper(m_cache_.col_upp_buffer(ncols));
      }
      std::ranges::copy(sol, m_cache_.col_sol_buffer(ncols).begin());
      std::ranges::copy(pricing.col_cost_raw,
                        m_cache_.col_cost_buffer(ncols).begin());
      std::ranges::copy(pricing.row_dual_raw,
                        m_cache_.row_dual_buffer(nrows).begin());
      m_cache_.set_is_optimal(/*v=*/true);
      m_pricing_installed_ = true;
    }
  }
  m_last_pricing_ = std::move(outcome);
}

bool LinearInterface::install_solution(std::span<const double> col_sol_raw,
                                       std::span<const double> col_cost_raw,
                                       std::span<const double> row_dual_raw,
                                       double obj_value_raw)
{
  const auto ncols = static_cast<std::size_t>(get_numcols());
  const auto nrows = static_cast<std::size_t>(get_numrows());
  const auto all_finite = [](std::span<const double> v)
  { return std::ranges::all_of(v, [](double x) { return std::isfinite(x); }); };
  if (col_sol_raw.size() != ncols || col_cost_raw.size() != ncols
      || row_dual_raw.size() != nrows || !std::isfinite(obj_value_raw)
      || !all_finite(col_sol_raw) || !all_finite(col_cost_raw)
      || !all_finite(row_dual_raw))
  {
    return false;
  }
  // Column bounds for the physical clamp of `get_col_sol()` (same
  // source as `install_pricing_duals`).
  if (m_cache_.col_low().size() != ncols || m_cache_.col_upp().size() != ncols)
  {
    ensure_backend();
    m_backend_->fill_col_lower(m_cache_.col_low_buffer(ncols));
    m_backend_->fill_col_upper(m_cache_.col_upp_buffer(ncols));
  }
  std::ranges::copy(col_sol_raw, m_cache_.col_sol_buffer(ncols).begin());
  std::ranges::copy(col_cost_raw, m_cache_.col_cost_buffer(ncols).begin());
  std::ranges::copy(row_dual_raw, m_cache_.row_dual_buffer(nrows).begin());
  m_cache_.set_obj_value(obj_value_raw);
  m_cache_.set_numrows(static_cast<Index>(nrows));
  m_cache_.set_numcols(static_cast<Index>(ncols));
  m_cache_.set_is_optimal(/*v=*/true);
  // The backend's buffers hold the infeasible solve: never refresh the
  // cache from them (`release_backend`).
  m_cache_.mark_solution_fresh(/*v=*/false);
  m_duals_unavailable_ = false;
  m_solution_refused_ = false;
  m_col_cost_unchecked_ = false;
  m_row_dual_unchecked_ = false;
  m_solution_installed_ = true;
  return true;
}

std::optional<LinearInterface::MipPolishOutcome>
LinearInterface::publish_fixed_solution(std::span<const double> col_sol_raw,
                                        std::span<const double> col_cost_raw,
                                        std::span<const double> row_dual_raw,
                                        double obj_value_raw,
                                        double incumbent_obj,
                                        bool mip_optimal,
                                        bool interior)
{
  int fixed = 0;
  for (int j = 0; j < static_cast<int>(get_numcols()); ++j) {
    if (is_integer(ColIndex {j})) {
      ++fixed;
    }
  }
  if (fixed == 0
      || !install_solution(
          col_sol_raw, col_cost_raw, row_dual_raw, obj_value_raw))
  {
    return std::nullopt;
  }
  m_last_mip_polish_ = MipPolishOutcome {
      .attempted = true,
      .polished = true,
      .mip_optimal = mip_optimal,
      .no_crossover = interior,
      .incumbent_obj = incumbent_obj,
      .polished_obj = get_obj_value(),
      .fixed_columns = Index {fixed},
  };
  return m_last_mip_polish_;
}

}  // namespace gtopt
