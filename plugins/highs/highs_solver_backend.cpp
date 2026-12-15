/**
 * @file      highs_solver_backend.cpp
 * @brief     HiGHS native solver backend implementation
 * @date      Sun Mar 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <format>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "highs_solver_backend.hpp"

#ifdef _WIN32
#  include <process.h>
#else
#  include <unistd.h>
#endif

#include <HConfig.h>
#include <Highs.h>
#include <gtopt/hardware_info.hpp>
#include <gtopt/log_and_throw.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/solver_cfg.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

namespace
{

/// Create a Highs instance with all output suppressed.
/// The constructor itself does not print, but passModel() and run()
/// call logHeader() which prints the banner when output_flag is true.
/// We disable output immediately so that any subsequent passModel()
/// or run() call will not produce a banner.
/// HiGHS `small_matrix_value`: |a_ij| at or below it is silently treated
/// as zero by `passModel` / `addRow(s)`.  The HiGHS default (1e-9) is
/// above gtopt's own tiny-coefficient threshold (LP validator
/// `coeff_warn_min`, 1e-10), so a cut coefficient in (1e-10, 1e-9] —
/// which gtopt keeps — was dropped WITHOUT the bound relaxation that
/// `drop_tiny_cut_coeffs` applies below 1e-10, and coefficients gtopt
/// deliberately keeps (unbounded column, ranged row,
/// `drop_tiny_cut_coeffs = false`) vanished: a dropped term with no
/// relaxation can turn a valid cut into an invalid one.  1e-12 is the
/// smallest value HiGHS accepts, two orders below gtopt's threshold, so
/// what drops a coefficient is gtopt's own rule (the other backends keep
/// every coefficient too).
constexpr double kHighsSmallMatrixValue = 1e-12;

/// Options every gtopt HiGHS instance carries regardless of the caller's
/// SolverOptions: no console output and `kHighsSmallMatrixValue`.
/// `Highs::clear()` (load_problem) resets every option to the HiGHS
/// default, so this runs after it too, not only at construction.
void apply_fixed_highs_options(Highs& highs)
{
  highs.setOptionValue("output_flag", false);
  highs.setOptionValue("log_to_console", false);
  highs.setOptionValue("small_matrix_value", kHighsSmallMatrixValue);
}

auto make_quiet_highs() -> std::unique_ptr<Highs>
{
  auto highs = std::make_unique<Highs>();
  apply_fixed_highs_options(*highs);
  return highs;
}

/// True when the loaded libhighs can run HiPO (its parallel interior
/// point): HiGHS accepts `solver = hipo` only when libhighs_extras with
/// HiPO loaded from libhighs's directory.  Probed once per process on a
/// throw-away, silent instance.
[[nodiscard]] bool highs_hipo_available()
{
  static const bool available = []
  {
    Highs probe;
    apply_fixed_highs_options(probe);
    return probe.setOptionValue("solver", "hipo") == HighsStatus::kOk;
  }();
  return available;
}

/// One line per process when a barrier solve asks for HiPO
/// (`barrier_solver: hipo`, the opt-in): info when HiPO runs, a warning
/// when this HiGHS has no HiPO and IPX stands in.  The default (`auto`
/// = IPX) and `ipx` log nothing: no claim of HiPO.
void report_highs_barrier_code_once(std::optional<BarrierSolver> bs)
{
  if (resolve_barrier_solver(bs) != BarrierSolver::hipo) {
    return;
  }
  static std::once_flag once;
  std::call_once(
      once,
      []
      {
        if (highs_hipo_available()) {
          SPDLOG_INFO("HiGHS barrier: HiPO (parallel interior point)");
        } else {
          SPDLOG_WARN(
              "HiGHS barrier: barrier_solver=hipo but HiPO is NOT "
              "available in this "
              "HiGHS (built without -DHIPO=ON, or "
              "libhighs_extras.so / libopenblas missing next to "
              "libhighs); barrier solves run the serial IPX");
        }
      });
}

/// Apply a SolverOptions bundle onto a Highs instance.  Pure Highs-level
/// mutation — never touches backend member fields.  Factored out so both
/// apply_options() (live path) and clone() (replay onto fresh instance)
/// can reuse the exact same parameter wiring.
///
/// Note on SolverOptions::memory_emphasis: HiGHS has no direct equivalent
/// to CPLEX `CPX_PARAM_MEMORYEMPHASIS` or any documented memory-compression
/// setting, so the option is accepted but intentionally ignored here.  See
/// solver_options.hpp: "HiGHS: no direct equivalent (ignored)".
/// HiGHS `solver` / `mip_lp_solver` value of a barrier solve.
[[nodiscard]] constexpr std::string_view highs_ipm_name(
    std::optional<BarrierSolver> bs) noexcept
{
  // `auto` = IPX; HiGHS's own "ipm" would pick HiPO.
  switch (resolve_barrier_solver(bs)) {
    case BarrierSolver::hipo:
      return "hipo";
    case BarrierSolver::ipx:
    case BarrierSolver::automatic:
      break;
  }
  return "ipx";
}

/// HiGHS `simplex_dual_edge_weight_strategy` of a `DualPricing`.
[[nodiscard]] constexpr int highs_dual_pricing(DualPricing dp) noexcept
{
  switch (dp) {
    case DualPricing::dantzig:
      return 0;
    case DualPricing::devex:
      return 1;
    case DualPricing::steepest:
      return 2;
    case DualPricing::automatic:
      break;
  }
  return -1;  // choose
}

/// Reset HiGHS option @p name to its default value.  Used to undo the
/// keys of the `highs_warmstart.opts` sibling before a cold solve: HiGHS
/// options persist across run() calls, so a warm-only key (an iteration
/// limit, a pricing rule) would otherwise leak into the next cold solve of
/// the same object.
void reset_highs_option(Highs& highs, const std::string& name)
{
  HighsOptionType type {};
  if (highs.getOptionType(name, &type) != HighsStatus::kOk) {
    return;
  }
  switch (type) {
    case HighsOptionType::kBool: {
      bool def = false;
      if (highs.getBoolOptionValues(name, nullptr, &def) == HighsStatus::kOk) {
        highs.setOptionValue(name, def);
      }
      break;
    }
    case HighsOptionType::kInt: {
      HighsInt def = 0;
      if (highs.getIntOptionValues(name, nullptr, nullptr, nullptr, &def)
          == HighsStatus::kOk)
      {
        highs.setOptionValue(name, def);
      }
      break;
    }
    case HighsOptionType::kDouble: {
      double def = 0.0;
      if (highs.getDoubleOptionValues(name, nullptr, nullptr, nullptr, &def)
          == HighsStatus::kOk)
      {
        highs.setOptionValue(name, def);
      }
      break;
    }
    case HighsOptionType::kString: {
      std::string def;
      if (highs.getStringOptionValues(name, nullptr, &def) == HighsStatus::kOk)
      {
        highs.setOptionValue(name, def);
      }
      break;
    }
  }
}

/// Info line, once per process and file, naming the warm param file and
/// the solve class it applies to.
void log_highs_warm_file_once(const std::optional<std::string>& param_file)
{
  static std::mutex mutex;
  static std::set<std::string, std::less<>> seen;
  if (!param_file.has_value()) {
    return;
  }
  const auto path = (std::filesystem::path {*param_file}.parent_path()
                     / "highs_warmstart.opts")
                        .string();
  const std::scoped_lock lock {mutex};
  if (seen.insert(path).second) {
    SPDLOG_INFO(
        "HiGHS: loaded parameter file '{}' for warm (advanced-basis) "
        "re-solves, applied last",
        path);
  }
}

/// HiGHS options that `apply_options_to_highs` writes only when the
/// bundle sets the matching field.  HiGHS options persist across run()
/// calls, so without a reset a value of an earlier bundle (a MIP gap, a
/// time limit, a tolerance, a scaling) reaches every later solve of the
/// same object. Left out:
/// - `mip_heuristic_effort`: a `mip_start_effort = repair` start raises
///   it as session state;
/// - `simplex_strategy`: a barrier / default bundle keeps the strategy of
///   the last simplex bundle.  Resetting it to the HiGHS default changes
///   the dual vertex the SDDP aperture chain lands on, and the warm
///   feasibility-cut path of test_sddp_aperture_dedup then ends with
/// LB > UB (a path-dependence of that path).
/// HiGHS `simplex_scale_strategy` values used by the plugin (HConst.h,
/// `SimplexScaleStrategy`, HiGHS 1.16.1).
constexpr HighsInt kHighsScaleStrategyOff = 0;
constexpr HighsInt kHighsScaleStrategyForcedEquilibration = 3;

constexpr std::array<std::string_view, 8> kHighsBundleOptions {
    "dual_feasibility_tolerance",
    "primal_feasibility_tolerance",
    "mip_rel_gap",
    "mip_abs_gap",
    "mip_max_improving_sols",
    "time_limit",
    "simplex_scale_strategy",
    "ipm_optimality_tolerance",
};

void apply_options_to_highs(Highs& highs, const SolverOptions& opts)
{
  // Back to the HiGHS defaults for every option this bundle may leave
  // unset (`reset_native_params`, default on; off = the old behaviour).
  if (opts.reset_native_params_enabled()) {
    for (const auto name : kHighsBundleOptions) {
      reset_highs_option(highs, std::string {name});
    }
  }

  // Undo the warm sibling's keys first (no-op without a sibling): the
  // typed fields below and, on a warm solve, the sibling itself then
  // re-set what they own.
  if (const auto* warm =
          cached_sibling_param_file(opts.param_file, "highs_warmstart.opts"))
  {
    for (const auto& kv : *warm) {
      reset_highs_option(highs, kv.first);
    }
  }

  if (const auto oeps = opts.optimal_eps; oeps && *oeps > 0) {
    highs.setOptionValue("dual_feasibility_tolerance", *oeps);
  }
  if (const auto feps = opts.feasible_eps; feps && *feps > 0) {
    highs.setOptionValue("primal_feasibility_tolerance", *feps);
  }
  // Target relative / absolute MIP optimality gaps (`mip_rel_gap`,
  // `mip_abs_gap`).  Ignored for continuous LPs.  `mip_gap_abs`
  // arrives already in the solver's raw objective units: LinearInterface
  // divides the physical value by `scale_objective` before
  // `apply_options` (see `scale_mip_gap_abs_for_objective`).
  if (const auto gap = opts.mip_gap; gap && *gap > 0) {
    highs.setOptionValue("mip_rel_gap", *gap);
  }
  if (const auto gap_abs = opts.mip_gap_abs; gap_abs && *gap_abs > 0.0) {
    highs.setOptionValue("mip_abs_gap", *gap_abs);
  }
  if (const auto sols = opts.mip_solution_limit; sols && *sols > 0) {
    highs.setOptionValue("mip_max_improving_sols", *sols);
  }
  if (const auto tl = opts.time_limit; tl && *tl > 0.0) {
    highs.setOptionValue("time_limit", *tl);
  }
  if (opts.threads > 0) {
    highs.setOptionValue("threads", opts.threads);
  }

  highs.setOptionValue("presolve", opts.presolve ? "on" : "off");

  // HiGHS simplex_scale_strategy (HighsOptions.h / HConst.h, 1.16.1):
  // 0 = off, 1 = choose, 2 = equilibration (the default), 3 = forced
  // equilibration, 4 = max value.  `automatic` restores HiGHS's own
  // default (read from HiGHS, never hard-coded, so a later HiGHS keeps
  // it right even with `reset_native_params = false`); `aggressive` is
  // forced equilibration, which `scaleLp` never abandons for a poor
  // improvement (strategies 1, 2 and 4 may drop the scaling).
  if (opts.scaling.has_value()) {
    switch (*opts.scaling) {
      case SolverScaling::none:
        highs.setOptionValue("simplex_scale_strategy", kHighsScaleStrategyOff);
        break;
      case SolverScaling::automatic:
        reset_highs_option(highs, "simplex_scale_strategy");
        break;
      case SolverScaling::aggressive:
        highs.setOptionValue("simplex_scale_strategy",
                             kHighsScaleStrategyForcedEquilibration);
        break;
    }
  }

  {
    switch (opts.algorithm) {
      case LPAlgo::default_algo:
        highs.setOptionValue("solver", "choose");
        break;
      case LPAlgo::primal:
        highs.setOptionValue("solver", "simplex");
        highs.setOptionValue("simplex_strategy", 4);  // primal
        break;
      case LPAlgo::dual:
        highs.setOptionValue("solver", "simplex");
        highs.setOptionValue("simplex_strategy", 1);  // dual
        break;
      case LPAlgo::barrier:
        // barrier_solver auto / ipx = IPX (the default in every method);
        // "hipo" = HiPO (the parallel factorisation-based
        // IPM, opt-in) when the HiGHS build ships it (`-DHIPO=ON`,
        // libhighs_extras next to libhighs).
        // A HiGHS built without HiPO rejects "hipo" and keeps the
        // previous `solver` value (simplex by default); pin IPX then so
        // the request stays an interior-point solve.
        report_highs_barrier_code_once(opts.barrier_solver);
        if (highs.setOptionValue(
                "solver", std::string {highs_ipm_name(opts.barrier_solver)})
            != HighsStatus::kOk)
        {
          highs.setOptionValue("solver", "ipx");
        }
        if (const auto beps = opts.barrier_eps; beps && *beps > 0) {
          highs.setOptionValue("ipm_optimality_tolerance", *beps);
        }
        break;
      case LPAlgo::last_algo:
        break;
    }
  }

  // MIP root LP and IPM choice.  Set on every apply (HiGHS options
  // persist across run() calls); unset = HiGHS's own default `choose`.
  {
    std::string_view mip_lp = "choose";
    if (opts.mip_lp_algorithm.has_value()) {
      switch (*opts.mip_lp_algorithm) {
        case LPAlgo::primal:
        case LPAlgo::dual:
          mip_lp = "simplex";
          break;
        case LPAlgo::barrier:
          mip_lp = highs_ipm_name(opts.barrier_solver);
          break;
        case LPAlgo::default_algo:
        case LPAlgo::last_algo:
          break;
      }
    }
    if (highs.setOptionValue("mip_lp_solver", std::string {mip_lp})
        != HighsStatus::kOk)
    {
      highs.setOptionValue("mip_lp_solver", "ipx");  // no HiPO in this build
    }
    // auto = IPX here too: HiGHS's "choose" would pick HiPO (#1111).
    if (highs.setOptionValue("mip_ipm_solver",
                             std::string {highs_ipm_name(opts.barrier_solver)})
        != HighsStatus::kOk)
    {
      highs.setOptionValue("mip_ipm_solver", "ipx");
    }
  }
  // Only when set: unset leaves HiGHS's default (0.05) or the value a
  // `mip_start_effort = repair` start raised it to (set_mip_start).
  if (const auto he = opts.mip_heuristic_effort; he && *he >= 0.0) {
    highs.setOptionValue("mip_heuristic_effort", std::min(*he, 1.0));
  }

  // Crossover is set on EVERY apply, in both directions.  The same Highs
  // object is re-solved with different option bundles (SDDP forward
  // with `crossover = none`, then backward / aperture with crossover on),
  // and HiGHS options persist across run() calls, so setting only "off"
  // left every later solve of that object without crossover: interior
  // duals and no basis where the caller asked for a vertex.
  highs.setOptionValue("run_crossover",
                       opts.crossover == CrossoverMode::none ? "off" : "on");

  // Dual simplex pricing (`dual_pricing`): set on every apply (HiGHS
  // options persist across run() calls); unset = HiGHS's default
  // (`choose`), the value a fresh object has.  Before the warm block, so
  // `highs_warmstart.opts` still wins for a key it lists.
  highs.setOptionValue(
      "simplex_dual_edge_weight_strategy",
      highs_dual_pricing(opts.dual_pricing.value_or(DualPricing::automatic)));

  // Warm-start (advanced-basis) re-solve.  Applied LAST so it wins over the
  // `solver`/`simplex_strategy`/`presolve`/`run_crossover` settings chosen
  // above (mirrors the CPLEX plugin applying `apply_cplex_warmstart` after
  // the `.prm`).  See SolverOptions::advanced_basis: re-optimize off the
  // basis already resident on this `Highs` object after a small (typically
  // column-bound) modification, instead of a cold solve.
  //
  // HiGHS retains the basis across `run()` calls on the same `Highs`
  // instance and warm-starts the simplex automatically when presolve and
  // crossover are off — there is no explicit "load basis" call needed.  The
  // key is therefore: force SIMPLEX (the IPM/interior-point solver cannot
  // warm-start), and turn OFF presolve and crossover so HiGHS reuses the
  // resident basis rather than re-presolving from scratch.
  //
  // Only when there IS a resident basis, though (unless
  // `cold_solve_without_basis = false`, the previous behaviour).  On a fresh
  // model (the first SDDP forward solve of a cell, a reloaded backend without a
  // basis) the "warm" solve is a cold one, and a cold dual simplex with
  // presolve OFF is 2-3x slower than with presolve on (CEN 2y cell:
  // 2.1 s / 12.5 k iterations vs 0.9 s / 8 k).  Without a basis the
  // advanced-basis request therefore falls through to the normal cold
  // settings chosen above (algorithm, presolve).
  if (opts.advanced_basis
      && (highs.getBasis().valid
          || !opts.cold_solve_without_basis.value_or(true)))
  {
    highs.setOptionValue("solver", "simplex");
    // Re-optimize off the resident basis: presolve would discard it and
    // re-reduce from scratch; crossover is a barrier-only post-step that
    // has no role in a warm simplex re-solve.
    highs.setOptionValue("presolve", "off");
    highs.setOptionValue("run_crossover", "off");
    // Map the warm method from `algorithm` when a clean primal/dual choice
    // exists.  HiGHS `simplex_strategy`: 1 = dual, 4 = primal (same mapping
    // used for the cold simplex path above).  Default to PRIMAL when the
    // algorithm is barrier/default (those cannot warm-start, and primal is
    // the documented warm default — matching the CPLEX plugin).
    if (opts.algorithm == LPAlgo::dual) {
      highs.setOptionValue("simplex_strategy", 1);  // dual
    } else {
      highs.setOptionValue("simplex_strategy", 4);  // primal
    }

    // Optional user override: a `highs_warmstart.opts` sibling next to the
    // case's main param file (`opts.param_file`).  Mirrors the CPLEX plugin's
    // `apply_cplex_warmstart` (`cplex_warmstart.prm`).  Plain `key = value`
    // text (the HiGHS `--options_file` format), parsed ONCE per process
    // (`cached_sibling_param_file`) and applied with the string
    // `setOptionValue` (HiGHS converts to the option's type), so a warm
    // solve neither re-reads nor re-stats the file.  Applied LAST so its
    // values win over the in-code warm defaults set just above.  Inert when
    // `param_file` is unset or the sibling does not exist.
    if (const auto* warm =
            cached_sibling_param_file(opts.param_file, "highs_warmstart.opts"))
    {
      // A pinned method overrides the typed algorithm: say so.
      warn_warm_start_method_conflict_once(
          "highs", *warm, opts.algorithm, "highs_warmstart.opts");
      log_highs_warm_file_once(opts.param_file);
      for (const auto& [name, value] : *warm) {
        highs.setOptionValue(name, value);
      }
    }
  } else if (opts.force_barrier_crossover && !opts.advanced_basis) {
    // Cold-canonical anchor (no basis): force interior point + crossover so
    // the solve lands on a deterministic vertex basis (the SDDP
    // coordinated-seed first-aperture solve).  Mirrors the CPLEX plugin.
    highs.setOptionValue("solver",
                         std::string {highs_ipm_name(opts.barrier_solver)});
    highs.setOptionValue("run_crossover", "on");
  }

  // Never enable console output here — logging is managed by the
  // LogFileGuard / HandlerGuard RAII wrappers in LinearInterface, which
  // direct output to a log file when log_mode is enabled.
  highs.setOptionValue("output_flag", false);
  highs.setOptionValue("log_to_console", false);
}

/// Enable HiGHS file logging with the provided basename + level.  When
/// level==0 or filename is empty the Highs instance stays silent.
void apply_log_filename_to_highs(Highs& highs,
                                 const std::string& filename,
                                 int level)
{
  if (level > 0 && !filename.empty()) {
    const auto log_path = std::format("{}.log", filename);
    highs.setOptionValue("log_file", log_path);
    highs.setOptionValue("output_flag", true);
    highs.setOptionValue("log_to_console", false);
  }
}

/// Id of this process (detects a thread-local value inherited across
/// fork()).
[[nodiscard]] std::int64_t current_process_id() noexcept
{
#ifdef _WIN32
  return static_cast<std::int64_t>(::_getpid());
#else
  return static_cast<std::int64_t>(::getpid());
#endif
}

/// Size the calling thread's HiGHS task scheduler for `highs` before a
/// run().
///
/// HiGHS keeps one task executor per OS thread (despite the name
/// "resetGlobalScheduler"), built on the thread's first run() with the
/// `threads` option of that Highs instance (0 = every physical core).
/// Once built, a run() whose `threads` option differs returns kError
/// ("the scheduler has already been initialized to use N threads") and
/// the solve ends with model status 'Not Set'.  So the executor is reset
/// whenever the option differs from the size this thread last ran with.
///
/// This must run on the thread that calls run(), right before it: the
/// options may have been applied on another thread (SDDP clones), and a
/// Highs instance that never saw apply_options() (threads = 0, default)
/// still builds an executor that the next instance must match.
///
/// fork(): the child's copy of the forking thread keeps this thread's
/// scheduler, but none of its worker threads.  Resetting it there joins
/// threads that do not exist (SIGSEGV in `pthread_clockjoin_ex`), so a
/// scheduler recorded by another process is never reset; a run() of a
/// different size then fails cleanly (kError) instead of crashing.  gtopt's
/// validation probe runs on a fresh thread of the fork child
/// (solver_registry.cpp), which has no inherited scheduler; this guard is the
/// second line.
void sync_thread_scheduler(const Highs& highs)
{
  struct SchedulerState
  {
    HighsInt threads {0};
    std::int64_t pid {0};
  };
  static thread_local std::optional<SchedulerState> tl_scheduler;
  HighsInt threads = 0;
  if (highs.getOptionValue("threads", threads) != HighsStatus::kOk) {
    return;
  }
  const auto pid = current_process_id();
  if (tl_scheduler.has_value() && tl_scheduler->pid != pid) {
    // Inherited across fork(): its workers are not threads of this
    // process.  Never reset (join) it, and keep it marked as foreign.
    if (tl_scheduler->threads != threads) {
      SPDLOG_WARN(
          "HiGHS: thread scheduler inherited across fork() ({} threads, "
          "run asks {}); not reset in the child",
          tl_scheduler->threads,
          threads);
    }
    return;
  }
  if (tl_scheduler.has_value() && tl_scheduler->threads != threads) {
    Highs::resetGlobalScheduler(/*blocking=*/true);
  }
  tl_scheduler = SchedulerState {
      .threads = threads,
      .pid = pid,
  };
}

}  // namespace

HighsSolverBackend::HighsSolverBackend()
    : m_highs_(make_quiet_highs())
{
}

HighsSolverBackend::~HighsSolverBackend() = default;

std::string_view HighsSolverBackend::solver_name() const noexcept
{
  return "highs";
}

std::string HighsSolverBackend::solver_version() const
{
  // Version of the libhighs actually loaded (not the HConfig.h macros the
  // plugin was compiled with) so the run log names what really ran.
  return std::format("{}.{}.{}",
                     highsVersionMajor(),
                     highsVersionMinor(),
                     highsVersionPatch());
}

double HighsSolverBackend::plugin_infinity() noexcept
{
  return kHighsInf;
}

double HighsSolverBackend::infinity() const noexcept
{
  return plugin_infinity();
}

bool HighsSolverBackend::supports_mip() const noexcept
{
  return true;
}

void HighsSolverBackend::set_prob_name(const std::string& name)
{
  m_prep_.prob_name = name;
}

std::string HighsSolverBackend::get_prob_name() const
{
  return m_prep_.prob_name;
}

void HighsSolverBackend::load_problem(int ncols,
                                      int nrows,
                                      const int* matbeg,
                                      const int* matind,
                                      const double* matval,
                                      const double* collb,
                                      const double* colub,
                                      const double* obj,
                                      const double* rowlb,
                                      const double* rowub)
{
  // A new load is a fresh chance: a single failed passModel (e.g. one
  // scenario with a coefficient at HiGHS's large_matrix_value) used to
  // latch m_load_failed_ forever and brick this object for every later
  // solve of the run (issue #1079).
  m_load_failed_ = false;
  // clear() drops the model AND resets every HiGHS option to its default
  // (threads, tolerances, time limit, log file, ...).  Replay the cached
  // option set right away so `apply_options -> load_problem -> solve`
  // keeps the caller's settings (the same replay clone() does).  The log
  // file is re-attached only after passModel(), so the startup banner it
  // prints stays out of the log.
  m_highs_->clear();
  // clear() resets output_flag to true (HiGHS default) and
  // small_matrix_value to 1e-9.  Suppress output again before passModel()
  // (which prints the startup banner) and restore the matrix threshold
  // before passModel() drops anything.
  apply_fixed_highs_options(*m_highs_);
  if (m_prep_.options.has_value()) {
    const auto eff_opts = resolved_options(*m_prep_.options);
    m_threads_ = eff_opts.threads;
    apply_options_to_highs(*m_highs_, eff_opts);
  }
  // An engaged robust solve (loosened tolerances, forced presolve /
  // scaling) outlives a reload, like the caller's options above.
  reapply_robust_state();
  const auto reattach_log = [this]
  {
    apply_log_filename_to_highs(
        *m_highs_, m_prep_.log_filename, m_prep_.log_level);
    if (m_open_log_level_ > 0) {
      m_highs_->setOptionValue("output_flag", true);
    }
  };

  if (ncols == 0 && nrows == 0) {
    reattach_log();
    return;  // Empty problem — nothing to load
  }

  // Build HighsLp from CSC (column-sparse) format
  HighsLp lp;
  lp.num_col_ = ncols;
  lp.num_row_ = nrows;
  lp.sense_ = ObjSense::kMinimize;
  // Native objective offset — HiGHS reports `Σ cⱼ xⱼ + offset_` and prices its
  // MIP relative-gap against it.  Re-established on every (re)load; the
  // LinearInterface also calls set_obj_offset right after load.
  lp.offset_ = m_obj_offset_;

  lp.col_cost_.assign(obj, obj + ncols);
  lp.col_lower_.assign(collb, collb + ncols);
  lp.col_upper_.assign(colub, colub + ncols);
  lp.row_lower_.assign(rowlb, rowlb + nrows);
  lp.row_upper_.assign(rowub, rowub + nrows);

  // Normalize bounds: clamp any value beyond ±kHighsInf to avoid
  // HiGHS warnings ("bounds >= 1e20 treated as +Infinity").
  // This is a safety net for callers that did not set
  // LinearProblem::set_infinity() before building.
  const auto clamp_inf = [](double v)
  {
    if (v >= kHighsInf) {
      return kHighsInf;
    }
    return v <= -kHighsInf ? -kHighsInf : v;
  };
  std::ranges::transform(lp.col_lower_, lp.col_lower_.begin(), clamp_inf);
  std::ranges::transform(lp.col_upper_, lp.col_upper_.begin(), clamp_inf);
  std::ranges::transform(lp.row_lower_, lp.row_lower_.begin(), clamp_inf);
  std::ranges::transform(lp.row_upper_, lp.row_upper_.begin(), clamp_inf);

  // CSC matrix
  lp.a_matrix_.format_ = MatrixFormat::kColwise;
  if (ncols > 0) {
    lp.a_matrix_.start_.assign(matbeg, matbeg + ncols + 1);
    const auto nnz = lp.a_matrix_.start_.back();
    lp.a_matrix_.index_.assign(matind, matind + nnz);
    lp.a_matrix_.value_.assign(matval, matval + nnz);
  }

  const auto status = m_highs_->passModel(std::move(lp));
  if (status == HighsStatus::kError) {
    m_load_failed_ = true;
  }
  reattach_log();
}

int HighsSolverBackend::get_num_cols() const
{
  return m_highs_->getNumCol();
}

int HighsSolverBackend::get_num_rows() const
{
  return m_highs_->getNumRow();
}

void HighsSolverBackend::add_col(double lb, double ub, double obj)
{
  m_highs_->addCol(obj, lb, ub, 0, nullptr, nullptr);
}

void HighsSolverBackend::add_cols(int num_cols,
                                  const int* colbeg,
                                  const int* colind,
                                  const double* colval,
                                  const double* collb,
                                  const double* colub,
                                  const double* colobj)
{
  if (num_cols == 0) {
    return;
  }
  // HiGHS's CSC bulk variable API: same shape as the LinearInterface
  // hands us (colbeg/colind/colval/collb/colub/colobj).  Single call
  // replaces a per-column add_col loop and the associated reallocations
  // of HiGHS's column metadata vectors.
  const int nnz = colbeg[num_cols];
  m_highs_->addCols(
      num_cols, colobj, collb, colub, nnz, colbeg, colind, colval);
}

void HighsSolverBackend::set_col_lower(int index, double value)
{
  const auto& lp = m_highs_->getLp();
  const auto idx = static_cast<size_t>(index);
  const double current_upper =
      idx < lp.col_upper_.size() ? lp.col_upper_[idx] : kHighsInf;
  m_highs_->changeColBounds(index, value, current_upper);
}

void HighsSolverBackend::set_col_upper(int index, double value)
{
  const auto& lp = m_highs_->getLp();
  const auto idx = static_cast<size_t>(index);
  const double current_lower =
      idx < lp.col_lower_.size() ? lp.col_lower_[idx] : 0.0;
  m_highs_->changeColBounds(index, current_lower, value);
}

void HighsSolverBackend::set_obj_offset(double raw_offset) noexcept
{
  // ABSOLUTE set.  Store for the next passModel (load_problem / clone) and
  // push live onto the current model so an already-loaded LP reflects it.
  m_obj_offset_ = raw_offset;
  if (m_highs_->getNumCol() > 0 || m_highs_->getNumRow() > 0) {
    m_highs_->changeObjectiveOffset(raw_offset);
  }
}

void HighsSolverBackend::set_obj_coeff(int index, double value)
{
  m_highs_->changeColCost(index, value);
}

void HighsSolverBackend::set_obj_coeffs(const double* values, int num_cols)
{
  // `changeColsCost(from_col, to_col, values)` is range-based; one call
  // updates [0, num_cols) verbatim.  No index array allocation needed
  // (unlike CPLEX).
  if (num_cols <= 0) {
    return;
  }
  m_highs_->changeColsCost(0, num_cols - 1, values);
}

void HighsSolverBackend::set_col_bounds_bulk(int num,
                                             const int* indices,
                                             const char* lu,
                                             const double* values)
{
  // HiGHS' bulk-by-set API,
  //   changeColsBounds(num_set_entries, set, lower, upper)
  // (the C++ wrapper for `Highs_changeColsBoundsBySet`), requires *both*
  // bounds for every column in the set.  We synthesize the unmodified
  // side from the live LP state (or from an earlier override on the same
  // column when duplicate entries appear), then dispatch one bulk call --
  // collapsing N per-element `changeColBounds` calls into a single
  // changeColsBounds dispatch.  Mirrors the CPLEX plugin's CPXchgbds
  // override added in commit b85011e1.
  if (num <= 0) {
    return;
  }
  const auto& lp = m_highs_->getLp();
  const auto ncols = lp.col_lower_.size();

  // Override table keyed by column index storing the running
  // (lower, upper) override.  Seeded from the live LP state on first
  // touch and updated in iteration order so duplicate entries against
  // the same column see the previous override (mirrors the per-element
  // semantics of the base-class fallback).
  std::unordered_map<int, std::pair<double, double>> pending;
  pending.reserve(static_cast<size_t>(num));

  for (int i = 0; i < num; ++i) {
    const int col = indices[i];
    if (col < 0 || std::cmp_greater_equal(col, ncols)) {
      // Skip out-of-range indices: the per-element fallback would
      // call `set_col_lower(col, ...)` which is undefined for such
      // inputs.  Dispatching garbage bounds to HiGHS is strictly
      // worse, so drop these entries entirely.
      continue;
    }
    const auto cidx = static_cast<size_t>(col);
    auto [it, inserted] = pending.try_emplace(
        col, std::pair {lp.col_lower_[cidx], lp.col_upper_[cidx]});
    switch (lu[i]) {
      case 'L':
        it->second.first = values[i];
        break;
      case 'U':
        it->second.second = values[i];
        break;
      case 'B':
        it->second.first = values[i];
        it->second.second = values[i];
        break;
      default:
        // Unknown side selector: drop the freshly-inserted entry so we
        // don't issue a no-op change for this column.
        if (inserted) {
          pending.erase(it);
        }
        break;
    }
  }

  if (pending.empty()) {
    return;
  }
  std::vector<HighsInt> set;
  std::vector<double> lower;
  std::vector<double> upper;
  set.reserve(pending.size());
  lower.reserve(pending.size());
  upper.reserve(pending.size());
  for (const auto& [col, bnds] : pending) {
    set.push_back(static_cast<HighsInt>(col));
    lower.push_back(bnds.first);
    upper.push_back(bnds.second);
  }
  m_highs_->changeColsBounds(static_cast<HighsInt>(set.size()),
                             set.data(),
                             lower.data(),
                             upper.data());
}

void HighsSolverBackend::add_row(int num_elements,
                                 const int* columns,
                                 const double* elements,
                                 double rowlb,
                                 double rowub)
{
  m_highs_->addRow(rowlb, rowub, num_elements, columns, elements);
}

void HighsSolverBackend::add_rows(int num_rows,
                                  const int* rowbeg,
                                  const int* rowind,
                                  const double* rowval,
                                  const double* rowlb,
                                  const double* rowub)
{
  const int nnz = rowbeg[num_rows];
  m_highs_->addRows(num_rows, rowlb, rowub, nnz, rowbeg, rowind, rowval);
}

void HighsSolverBackend::set_row_lower(int index, double value)
{
  const auto& lp = m_highs_->getLp();
  const auto idx = static_cast<size_t>(index);
  const double current_upper =
      idx < lp.row_upper_.size() ? lp.row_upper_[idx] : kHighsInf;
  m_highs_->changeRowBounds(index, value, current_upper);
}

void HighsSolverBackend::set_row_upper(int index, double value)
{
  const auto& lp = m_highs_->getLp();
  const auto idx = static_cast<size_t>(index);
  const double current_lower =
      idx < lp.row_lower_.size() ? lp.row_lower_[idx] : -kHighsInf;
  m_highs_->changeRowBounds(index, current_lower, value);
}

void HighsSolverBackend::set_row_bounds(int index, double lb, double ub)
{
  m_highs_->changeRowBounds(index, lb, ub);
}

void HighsSolverBackend::delete_rows(int num, const int* indices)
{
  // HiGHS deleteRows takes a set of indices
  m_highs_->deleteRows(num, indices);
}

double HighsSolverBackend::get_coeff(int row, int col) const
{
  double value = 0;
  m_highs_->getCoeff(row, col, value);
  return value;
}

void HighsSolverBackend::get_row_coeffs(int row,
                                        std::vector<int>& cols,
                                        std::vector<double>& vals) const
{
  HighsInt num_row = 0;
  HighsInt num_nz = 0;
  HighsInt start = 0;
  // First call: the row's nonzero count only.
  m_highs_->getRows(
      row, row, num_row, nullptr, nullptr, num_nz, &start, nullptr, nullptr);
  std::vector<HighsInt> index(static_cast<std::size_t>(num_nz));
  vals.assign(static_cast<std::size_t>(num_nz), 0.0);
  if (num_nz > 0) {
    m_highs_->getRows(row,
                      row,
                      num_row,
                      nullptr,
                      nullptr,
                      num_nz,
                      &start,
                      index.data(),
                      vals.data());
  }
  cols.assign(index.begin(), index.end());
}

void HighsSolverBackend::set_coeff(int row, int col, double value)
{
  m_highs_->changeCoeff(row, col, value);
}

bool HighsSolverBackend::supports_set_coeff() const noexcept
{
  return true;
}

void HighsSolverBackend::set_continuous(int index)
{
  m_highs_->changeColIntegrality(index, HighsVarType::kContinuous);
}

void HighsSolverBackend::set_integer(int index)
{
  m_highs_->changeColIntegrality(index, HighsVarType::kInteger);
}

bool HighsSolverBackend::is_continuous(int index) const
{
  HighsVarType type {};
  // HiGHS doesn't have a direct "is continuous" check;
  // query integrality status
  const auto& lp = m_highs_->getLp();
  if (std::cmp_less(index, lp.integrality_.size())) {
    type = lp.integrality_[static_cast<size_t>(index)];
  }
  return type == HighsVarType::kContinuous;
}

bool HighsSolverBackend::is_integer(int index) const
{
  return !is_continuous(index);
}

int HighsSolverBackend::relax_all_integers()
{
  // HiGHS exposes a true single-call relaxation: `clearIntegrality()`
  // empties the LP's `integrality_` vector, which marks every column
  // as continuous in HiGHS's view (any column not covered by the
  // integrality vector is treated as kContinuous).  Count the
  // currently-integer columns first so we can return a meaningful
  // result without re-scanning afterward.
  const auto& lp = m_highs_->getLp();
  int relaxed = 0;
  for (const auto t : lp.integrality_) {
    if (t != HighsVarType::kContinuous) {
      ++relaxed;
    }
  }
  m_highs_->clearIntegrality();
  return relaxed;
}

// Problem-data and solution accessors all delegate directly to HiGHS
// internal storage — no plugin-level buffer is needed.  HiGHS's
// `getLp()` and `getSolution()` return `const HighsLp&` /
// `const HighsSolution&` whose `col_lower_/col_upper_/.../col_value/...`
// are `std::vector<double>` whose internal buffer is valid until the
// next mutation through the `Highs` instance.  The pointer returned
// here therefore satisfies the SolverBackend contract ("valid until
// the next call that mutates the LP") without any copy.
const double* HighsSolverBackend::col_lower() const
{
  return m_highs_->getLp().col_lower_.data();
}

const double* HighsSolverBackend::col_upper() const
{
  return m_highs_->getLp().col_upper_.data();
}

const double* HighsSolverBackend::obj_coefficients() const
{
  return m_highs_->getLp().col_cost_.data();
}

const double* HighsSolverBackend::row_lower() const
{
  return m_highs_->getLp().row_lower_.data();
}

const double* HighsSolverBackend::row_upper() const
{
  return m_highs_->getLp().row_upper_.data();
}

const double* HighsSolverBackend::col_solution() const
{
  return m_highs_->getSolution().col_value.data();
}

const double* HighsSolverBackend::reduced_cost() const
{
  return m_highs_->getSolution().col_dual.data();
}

const double* HighsSolverBackend::row_price() const
{
  return m_highs_->getSolution().row_dual.data();
}

double HighsSolverBackend::obj_value() const
{
  return m_highs_->getObjectiveValue();
}

void HighsSolverBackend::set_col_solution(const double* sol)
{
  if (sol == nullptr) {
    return;
  }
  HighsSolution solution;
  const auto ncols = m_highs_->getNumCol();
  solution.col_value.assign(sol, sol + ncols);
  solution.value_valid = true;
  m_highs_->setSolution(solution);
}

void HighsSolverBackend::set_row_price(const double* price)
{
  if (price == nullptr) {
    return;
  }
  // HiGHS can accept dual values as part of the solution
  HighsSolution solution;
  const auto nrows = m_highs_->getNumRow();
  solution.row_dual.assign(price, price + nrows);
  solution.dual_valid = true;
  m_highs_->setSolution(solution);
}

bool HighsSolverBackend::set_mip_start(const std::span<const double> col_values,
                                       MipStartEffort effort)
{
  // HiGHS uses a provided primal solution as the MIP user-start: when the
  // model has integer columns it seeds the initial incumbent (and otherwise
  // primes the LP).  HiGHS has no CPLEX-style MIP-start REPAIR; its repair
  // analog is its primal MIP heuristics, so under effort=repair we raise
  // `mip_heuristic_effort` (default 0.05) to spend more work mending an
  // infeasible start toward a feasible incumbent.
  const auto ncols = static_cast<std::size_t>(m_highs_->getNumCol());
  if (col_values.size() != ncols) {
    return false;
  }
  if (effort == MipStartEffort::repair) {
    m_highs_->setOptionValue("mip_heuristic_effort", 0.5);
  }
  HighsSolution solution;
  solution.col_value.assign(col_values.begin(), col_values.end());
  solution.value_valid = true;
  m_highs_->setSolution(solution);
  return true;
}

namespace
{
/// Map a HiGHS basis status to the solver-agnostic BasisStatus.
[[nodiscard]] BasisStatus from_highs_status(HighsBasisStatus status) noexcept
{
  switch (status) {
    case HighsBasisStatus::kBasic:
      return BasisStatus::basic;
    case HighsBasisStatus::kUpper:
      return BasisStatus::at_upper;
    case HighsBasisStatus::kZero:
    case HighsBasisStatus::kNonbasic:
      return BasisStatus::free;
    case HighsBasisStatus::kLower:
    default:
      return BasisStatus::at_lower;
  }
}

/// Map a solver-agnostic BasisStatus to a HiGHS basis status.
[[nodiscard]] HighsBasisStatus to_highs_status(BasisStatus status) noexcept
{
  switch (status) {
    case BasisStatus::basic:
      return HighsBasisStatus::kBasic;
    case BasisStatus::at_upper:
      return HighsBasisStatus::kUpper;
    case BasisStatus::free:
      return HighsBasisStatus::kNonbasic;
    case BasisStatus::at_lower:
      return HighsBasisStatus::kLower;
  }
  return HighsBasisStatus::kLower;
}
}  // namespace

std::optional<Basis> HighsSolverBackend::get_basis() const
{
  const auto& hbasis = m_highs_->getBasis();
  if (!hbasis.valid) {
    return std::nullopt;
  }
  Basis basis;
  basis.col_status.reserve(hbasis.col_status.size());
  for (const auto status : hbasis.col_status) {
    basis.col_status.push_back(from_highs_status(status));
  }
  basis.row_status.reserve(hbasis.row_status.size());
  for (const auto status : hbasis.row_status) {
    basis.row_status.push_back(from_highs_status(status));
  }
  return basis;
}

void HighsSolverBackend::clear_basis()
{
  if (m_highs_ == nullptr) {
    return;
  }
  // Invalidates the resident basis and solution: the next run() presolves
  // and solves from scratch instead of restarting from the basis an
  // abandoned solve left behind.
  m_highs_->clearSolver();
  m_run_error_ = false;
}

bool HighsSolverBackend::set_basis(const Basis& basis)
{
  const auto ncols = static_cast<std::size_t>(m_highs_->getNumCol());
  const auto nrows = static_cast<std::size_t>(m_highs_->getNumRow());
  // The LinearInterface reconciles dimensions before calling.
  if (basis.col_status.size() != ncols || basis.row_status.size() != nrows) {
    return false;
  }
  HighsBasis hbasis;
  hbasis.valid = true;
  hbasis.col_status.reserve(ncols);
  for (const auto status : basis.col_status) {
    hbasis.col_status.push_back(to_highs_status(status));
  }
  hbasis.row_status.reserve(nrows);
  for (const auto status : basis.row_status) {
    hbasis.row_status.push_back(to_highs_status(status));
  }
  return m_highs_->setBasis(hbasis) == HighsStatus::kOk;
}

namespace
{

/// The HiGHS interrupt callback types the signal manager uses.
constexpr std::array k_highs_interrupt_callbacks {
    kCallbackSimplexInterrupt,
    kCallbackIpmInterrupt,
    kCallbackMipInterrupt,
    kCallbackPdlpInterrupt,
};

}  // namespace

void HighsSolverBackend::sync_interrupt_callback()
{
  // Installed only while the host runs an interruptible (monolithic)
  // solve: the callbacks fire every simplex / IPM iteration and MIP node.
  // Re-installed on every armed run (a clear() or a clone may have
  // dropped it; a monolithic solve runs few times).
  const bool want = plugin_interrupt_armed();
  if (!want && !m_interrupt_cb_) {
    return;
  }
  if (want) {
    (void)m_highs_->setCallback(
        [](int /*type*/,
           const std::string& /*message*/,
           const HighsCallbackOutput* /*out*/,
           HighsCallbackInput* in,
           void* /*user*/)
        {
          if (in != nullptr && plugin_interrupt_requested()) {
            in->user_interrupt = true;
          }
        });
    for (const auto type : k_highs_interrupt_callbacks) {
      (void)m_highs_->startCallback(type);
    }
  } else {
    for (const auto type : k_highs_interrupt_callbacks) {
      (void)m_highs_->stopCallback(type);
    }
  }
  m_interrupt_cb_ = want;
}

void HighsSolverBackend::initial_solve()
{
  if (m_load_failed_) {
    return;
  }
  // getRunTime() is cumulative; the delta is this solve's wall time.  HiGHS
  // has no deterministic work unit, so ticks repeat the time.
  refresh_auto_threads();
  sync_thread_scheduler(*m_highs_);
  const double t0 = m_highs_->getRunTime();
  sync_interrupt_callback();
  const auto status = m_highs_->run();
  m_last_effort_.seconds = m_highs_->getRunTime() - t0;
  m_last_effort_.ticks = m_last_effort_.seconds;
  {
    const auto& info = m_highs_->getInfo();
    m_last_effort_.iterations =
        std::max<long>(info.simplex_iteration_count, info.ipm_iteration_count);
  }
  // kError is an abandoned solve (numerical trouble, a backend abort),
  // not an exception: report it through `is_abandoned()` so the caller's
  // algorithm-fallback cycle can retry instead of losing the LP to an
  // exception that skips every fallback.
  m_run_error_ = status == HighsStatus::kError;
  if (m_run_error_) {
    SPDLOG_DEBUG(
        "HiGHS: run() returned kError during initial_solve (model "
        "status {}), reporting the solve as abandoned",
        m_highs_->modelStatusToString(m_highs_->getModelStatus()));
  }
}

void HighsSolverBackend::resolve()
{
  // HiGHS automatically warm-starts from previous basis
  if (m_load_failed_) {
    // passModel failed (e.g. contradictory bounds) — skip run so
    // is_proven_optimal() returns false and the caller reports
    // infeasibility.
    return;
  }
  refresh_auto_threads();
  sync_thread_scheduler(*m_highs_);
  const double t0 = m_highs_->getRunTime();
  sync_interrupt_callback();
  const auto status = m_highs_->run();
  m_last_effort_.seconds = m_highs_->getRunTime() - t0;
  m_last_effort_.ticks = m_last_effort_.seconds;
  {
    const auto& info = m_highs_->getInfo();
    m_last_effort_.iterations =
        std::max<long>(info.simplex_iteration_count, info.ipm_iteration_count);
  }
  // kError is an abandoned solve (numerical trouble, a backend abort),
  // not an exception: report it through `is_abandoned()` so the caller's
  // algorithm-fallback cycle can retry instead of losing the LP to an
  // exception that skips every fallback.
  m_run_error_ = status == HighsStatus::kError;
  if (m_run_error_) {
    SPDLOG_DEBUG(
        "HiGHS: run() returned kError during resolve (model "
        "status {}), reporting the solve as abandoned",
        m_highs_->modelStatusToString(m_highs_->getModelStatus()));
  }
}

SolveEffort HighsSolverBackend::last_solve_effort() const
{
  return m_last_effort_;
}

void HighsSolverBackend::engage_robust_solve()
{
  if (m_highs_ == nullptr) {
    return;
  }

  // Helper: query a HiGHS double option, falling back to the default
  // if HiGHS reports an error (older versions may rename the option).
  const auto get_double = [&](const std::string& key, double fallback) -> double
  {
    double v = fallback;
    if (m_highs_->getOptionValue(key, v) != HighsStatus::kOk) {
      return fallback;
    }
    return v;
  };

  if (!m_saved_robust_state_.has_value()) {
    RobustState saved {};
    saved.primal_feasibility_tolerance =
        get_double("primal_feasibility_tolerance", 1e-7);
    saved.dual_feasibility_tolerance =
        get_double("dual_feasibility_tolerance", 1e-7);
    saved.ipm_optimality_tolerance =
        get_double("ipm_optimality_tolerance", 1e-8);
    {
      std::string presolve_val = "on";
      m_highs_->getOptionValue("presolve", presolve_val);
      saved.presolve = presolve_val;
    }
    {
      HighsInt strategy = 2;  // HiGHS default: equilibration
      m_highs_->getOptionValue("simplex_scale_strategy", strategy);
      saved.simplex_scale_strategy = strategy;
    }
    saved.engage_count = 0;
    m_saved_robust_state_ = saved;
  }
  ++m_saved_robust_state_->engage_count;

  // Compound the loosening — read live values, multiply by 10, clamp to
  // a sensible upper bound (HiGHS rejects tolerances above 1e-1).
  const double cur_pft =
      get_double("primal_feasibility_tolerance",
                 m_saved_robust_state_->primal_feasibility_tolerance);
  const double cur_dft =
      get_double("dual_feasibility_tolerance",
                 m_saved_robust_state_->dual_feasibility_tolerance);
  const double cur_ipm =
      get_double("ipm_optimality_tolerance",
                 m_saved_robust_state_->ipm_optimality_tolerance);

  constexpr double k_max_tol = 1e-1;
  auto& rs = *m_saved_robust_state_;
  rs.active_primal_feasibility_tolerance = std::min(cur_pft * 10.0, k_max_tol);
  rs.active_dual_feasibility_tolerance = std::min(cur_dft * 10.0, k_max_tol);
  rs.active_ipm_optimality_tolerance = std::min(cur_ipm * 10.0, k_max_tol);
  reapply_robust_state();
}

void HighsSolverBackend::reapply_robust_state()
{
  if (!m_saved_robust_state_.has_value()) {
    return;
  }
  const auto& rs = *m_saved_robust_state_;
  m_highs_->setOptionValue("primal_feasibility_tolerance",
                           rs.active_primal_feasibility_tolerance);
  m_highs_->setOptionValue("dual_feasibility_tolerance",
                           rs.active_dual_feasibility_tolerance);
  m_highs_->setOptionValue("ipm_optimality_tolerance",
                           rs.active_ipm_optimality_tolerance);
  // Force aggressive presolve (HiGHS has no separate "more passes" knob)
  // and force simplex_scale_strategy=3 (HiGHS' forced equilibration, the
  // closest analogue to CPLEX NUMERICALEMPHASIS for poorly-scaled LPs).
  m_highs_->setOptionValue("presolve", std::string {"on"});
  m_highs_->setOptionValue("simplex_scale_strategy",
                           kHighsScaleStrategyForcedEquilibration);
}

void HighsSolverBackend::disengage_robust_solve() noexcept
{
  if (!m_saved_robust_state_.has_value()) {
    return;
  }
  if (m_highs_ == nullptr) {
    m_saved_robust_state_.reset();
    return;
  }

  const auto& s = *m_saved_robust_state_;
  // setOptionValue may return an error on bad input but cannot throw,
  // so the noexcept contract is fine.
  m_highs_->setOptionValue("primal_feasibility_tolerance",
                           s.primal_feasibility_tolerance);
  m_highs_->setOptionValue("dual_feasibility_tolerance",
                           s.dual_feasibility_tolerance);
  m_highs_->setOptionValue("ipm_optimality_tolerance",
                           s.ipm_optimality_tolerance);
  m_highs_->setOptionValue("presolve", s.presolve);
  m_highs_->setOptionValue("simplex_scale_strategy", s.simplex_scale_strategy);
  m_saved_robust_state_.reset();
}

bool HighsSolverBackend::is_proven_optimal() const
{
  return !m_run_error_
      && m_highs_->getModelStatus() == HighsModelStatus::kOptimal;
}

bool HighsSolverBackend::has_mip_incumbent() const
{
  if (m_highs_ == nullptr) {
    return false;
  }
  // A MIP (some non-continuous integrality entry) whose last run left a
  // FEASIBLE primal solution — HiGHS reports the incumbent there on every
  // MIP stop (optimal, time / node / solution limit, interrupt).
  return model_is_mip()
      && m_highs_->getInfo().primal_solution_status == kSolutionStatusFeasible;
}

bool HighsSolverBackend::model_is_mip() const
{
  if (m_highs_ == nullptr) {
    return false;
  }
  return std::ranges::any_of(m_highs_->getLp().integrality_,
                             [](HighsVarType t)
                             { return t != HighsVarType::kContinuous; });
}

std::pair<int, std::string> HighsSolverBackend::raw_status() const
{
  const auto status = m_highs_->getModelStatus();
  return {static_cast<int>(status), m_highs_->modelStatusToString(status)};
}

bool HighsSolverBackend::is_abandoned() const
{
  const auto status = m_highs_->getModelStatus();
  return m_run_error_ || status == HighsModelStatus::kSolveError
      || status == HighsModelStatus::kUnknown;
}

bool HighsSolverBackend::is_proven_primal_infeasible() const
{
  return m_highs_->getModelStatus() == HighsModelStatus::kInfeasible;
}

bool HighsSolverBackend::is_proven_dual_infeasible() const
{
  return m_highs_->getModelStatus() == HighsModelStatus::kUnbounded;
}

LPAlgo HighsSolverBackend::get_algorithm() const
{
  return m_algorithm_;
}

int HighsSolverBackend::get_threads() const
{
  return m_threads_;
}

bool HighsSolverBackend::get_presolve() const
{
  return m_presolve_;
}

int HighsSolverBackend::get_log_level() const
{
  return m_log_level_;
}

std::optional<double> HighsSolverBackend::get_mip_gap_abs() const
{
  double value = 0.0;
  if (m_highs_->getOptionValue("mip_abs_gap", value) != HighsStatus::kOk) {
    return std::nullopt;
  }
  return value;
}

SolverOptions HighsSolverBackend::optimal_options() const
{
  return {
      .algorithm = LPAlgo::default_algo,
      // 0 = resolved in apply_options(): every physical core for a MIP
      // (HiGHS >= 1.16 runs one tree-search worker per scheduler thread),
      // kLpDefaultThreads for an LP (HiGHS simplex/IPX are serial, and
      // SDDP runs many LPs at once).
      .threads = 0,
      .presolve = true,
      .scaling = SolverScaling::automatic,
      .max_fallbacks = 2,
  };
}

SolverOptions HighsSolverBackend::resolved_options(
    const SolverOptions& opts) const
{
  // threads == 0 (no user value): a MIP gets every physical core, so
  // HiGHS's parallel MIP (on by default since 1.16, one tree-search
  // worker per scheduler thread) is not capped; an LP keeps a small
  // pool, since HiGHS's simplex and IPX run serially anyway and SDDP
  // solves many LPs concurrently.  An explicit user value always wins,
  // but is clamped to the machine: HiGHS sizes its task executor from
  // `threads` BEFORE the solve's try/catch (initializeMultiThreading
  // runs outside optimizeModelTryCatch), so a hostile case setting
  // solver_options.threads = 1e9 aborted the whole run with bad_alloc —
  // a resource DoS even though gtopt contained the exception (issue
  // #1079).  0 (auto) is resolved above and never clamped.
  constexpr int kLpDefaultThreads = 4;
  auto eff_opts = opts;
  if (eff_opts.threads <= 0) {
    eff_opts.threads = model_is_mip()
        ? std::max(1, static_cast<int>(physical_concurrency()))
        : kLpDefaultThreads;
  } else {
    // The bound is the MACHINE (logical CPUs, SMT included), not the
    // budgeted physical_concurrency(): an explicit threads value within
    // the hardware is the operator's choice (and the test suite caps the
    // budget at GTOPT_TEST_THREADS), only an absurd one is a DoS.
    const int max_threads = std::max({
        1,
        static_cast<int>(std::thread::hardware_concurrency()),
        static_cast<int>(detected_physical_concurrency()),
    });
    if (eff_opts.threads > max_threads) {
      static std::once_flag warned;
      std::call_once(warned,
                     [&]
                     {
                       SPDLOG_WARN(
                           "HiGHS: solver_options.threads = {} exceeds the "
                           "{} available cores — clamped to {}",
                           eff_opts.threads,
                           max_threads,
                           max_threads);
                     });
      eff_opts.threads = max_threads;
    }
  }
  return eff_opts;
}

void HighsSolverBackend::refresh_auto_threads()
{
  // The automatic thread count depends on the model (MIP or LP), which
  // may change after apply_options (options applied before load_problem,
  // integers added / relaxed by the MIP-start stage, a clone).  The
  // caller's value is kept in m_prep_.options and re-resolved here, right
  // before each run(), so it is never pinned to the model of the moment
  // the options were applied.
  if (!m_prep_.options.has_value() || m_prep_.options->threads > 0) {
    return;
  }
  const auto threads = resolved_options(*m_prep_.options).threads;
  m_highs_->setOptionValue("threads", threads);
  m_threads_ = threads;
}

void HighsSolverBackend::apply_options(const SolverOptions& opts)
{
  const auto eff_opts = resolved_options(opts);

  // Store the caller's options (threads unresolved): the replays in
  // load_problem / clone and refresh_auto_threads resolve them again.
  m_prep_.options = opts;
  m_algorithm_ = eff_opts.algorithm;
  m_threads_ = eff_opts.threads;
  m_presolve_ = opts.presolve;
  m_log_level_ = opts.log_level;

  // The thread's HiGHS task scheduler is sized right before each run()
  // (sync_thread_scheduler), on the thread that runs the solve.
  apply_options_to_highs(*m_highs_, eff_opts);
  if (eff_opts.reset_native_params_enabled()) {
    // The reset cleared an engaged robust solve's tolerances: it is
    // session state on top of the options (as after a reload).
    reapply_robust_state();
  }
  ++m_param_stats_.applies;
}

std::optional<double> HighsSolverBackend::get_kappa() const
{
  double kappa = 0.0;
  // Highs::getKappa(exact=false) returns the Hager estimate of the basis
  // condition number (a handful of FTRAN/BTRAN passes), the same kind of
  // estimate CPLEX reports as CPX_KAPPA.  exact=true only under
  // `kappa_mode = exact` (diagnostics): it runs one FTRAN per basis row
  // (an explicit ||B^-1||_1), and LinearInterface asks for kappa after
  // every solve — on the CEN SDDP cells (~10^4 rows) it was ~75% of all
  // HiGHS CPU, several times the simplex itself.  `off` skips it.
  // When HiGHS has no basis (e.g. IPM without crossover) it returns
  // kWarning/kError; we propagate that as nullopt so callers never
  // confuse "unavailable" with a legitimate kappa of 1.0.
  const auto mode = m_prep_.options.has_value()
      ? m_prep_.options->effective_kappa_mode()
      : KappaMode::estimate;
  if (mode == KappaMode::off) {
    return std::nullopt;
  }
  if (m_highs_->getKappa(kappa, /*exact=*/mode == KappaMode::exact)
      != HighsStatus::kOk)
  {
    return std::nullopt;
  }
  return kappa;
}

void HighsSolverBackend::open_log(FILE* /*file*/, int level)
{
  // Enable solver output only when requested, but never to the console.
  // All solver output is directed to a log file via set_log_filename().
  m_open_log_level_ = std::max(level, 0);
  m_highs_->setOptionValue("output_flag", level > 0);
  m_highs_->setOptionValue("log_to_console", false);
}

void HighsSolverBackend::close_log()
{
  m_open_log_level_ = 0;
  m_highs_->setOptionValue("output_flag", false);
}

auto HighsSolverBackend::get_native_option(std::string_view name) const
    -> std::optional<NativeOptionValue>
{
  const std::string key {name};
  HighsOptionType type {};
  if (m_highs_->getOptionType(key, &type) != HighsStatus::kOk) {
    return std::nullopt;
  }
  switch (type) {
    case HighsOptionType::kBool: {
      bool v = false;
      m_highs_->getOptionValue(key, v);
      return NativeOptionValue {v};
    }
    case HighsOptionType::kInt: {
      HighsInt v = 0;
      m_highs_->getOptionValue(key, v);
      return NativeOptionValue {static_cast<std::int64_t>(v)};
    }
    case HighsOptionType::kDouble: {
      double v = 0.0;
      m_highs_->getOptionValue(key, v);
      return NativeOptionValue {v};
    }
    case HighsOptionType::kString: {
      std::string v;
      m_highs_->getOptionValue(key, v);
      return NativeOptionValue {std::move(v)};
    }
  }
  return std::nullopt;
}

void HighsSolverBackend::set_log_filename(const std::string& filename,
                                          int level)
{
  if (level > 0 && !filename.empty()) {
    m_prep_.log_filename = filename;
    m_prep_.log_level = level;
    apply_log_filename_to_highs(*m_highs_, filename, level);
  }
}

void HighsSolverBackend::clear_log_filename()
{
  m_prep_.log_filename.clear();
  m_prep_.log_level = 0;
  m_highs_->setOptionValue("log_file", std::string {});
  m_highs_->setOptionValue("output_flag", false);
}

void HighsSolverBackend::push_names(const std::vector<std::string>& col_names,
                                    const std::vector<std::string>& row_names)
{
  for (int i = 0; std::cmp_less(i, col_names.size()); ++i) {
    if (!col_names[static_cast<size_t>(i)].empty()) {
      m_highs_->passColName(i, col_names[static_cast<size_t>(i)]);
    }
  }
  for (int i = 0; std::cmp_less(i, row_names.size()); ++i) {
    if (!row_names[static_cast<size_t>(i)].empty()) {
      m_highs_->passRowName(i, row_names[static_cast<size_t>(i)]);
    }
  }
}

bool HighsSolverBackend::write_lp(const char* filename, LpFileFormat format)
{
  // HiGHS picks the writer from the extension; names set through
  // passColName/passRowName and integrality (MARKER sections) are kept.
  const auto file = lp_file_path(filename, format);
  return m_highs_->writeModel(file) != HighsStatus::kError;
}

std::unique_ptr<SolverBackend> HighsSolverBackend::clone() const
{
  auto cloned = std::make_unique<HighsSolverBackend>();

  // Propagate the full preparation state (options, log filename, log level,
  // prob name) and the per-getter cached scalars.  The previous version
  // only copied m_prob_name_ and silently dropped applied SolverOptions,
  // so a clone could fall back to HiGHS defaults (e.g. algorithm=choose)
  // while get_algorithm() still returned the source's value — diverging
  // backend state from solver state.
  cloned->m_prep_ = m_prep_;
  cloned->m_algorithm_ = m_algorithm_;
  cloned->m_threads_ = m_threads_;
  cloned->m_presolve_ = m_presolve_;
  cloned->m_log_level_ = m_log_level_;
  // passModel(getLp()) below carries HighsLp::offset_ natively; mirror the
  // cached scalar so a later set_obj_offset/reload on the clone is consistent.
  cloned->m_obj_offset_ = m_obj_offset_;

  // Suppress banner before passModel() (constructor's settings were
  // already applied by make_quiet_highs, but be explicit).
  cloned->m_highs_->setOptionValue("output_flag", false);
  cloned->m_highs_->setOptionValue("log_to_console", false);

  // Replay options + logging from the prep cache onto the fresh Highs
  // instance so the clone actually solves with the same settings as the
  // source.
  if (cloned->m_prep_.options.has_value()) {
    // The automatic thread count is re-resolved before the clone's run()
    // (refresh_auto_threads), once its model is loaded below.
    apply_options_to_highs(*cloned->m_highs_,
                           cloned->resolved_options(*cloned->m_prep_.options));
  }
  apply_log_filename_to_highs(*cloned->m_highs_,
                              cloned->m_prep_.log_filename,
                              cloned->m_prep_.log_level);

  // Re-create the model in the clone
  const auto& lp = m_highs_->getLp();
  cloned->m_highs_->passModel(lp);

  // Transfer basis if available
  const auto& basis = m_highs_->getBasis();
  if (basis.valid) {
    cloned->m_highs_->setBasis(basis);
  }

  return cloned;
}

}  // namespace gtopt
