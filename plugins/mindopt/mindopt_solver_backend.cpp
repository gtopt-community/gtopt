/**
 * @file      mindopt_solver_backend.cpp
 * @brief     MindOpt C API solver backend implementation
 * @date      Fri Apr  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <mutex>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include "mindopt_solver_backend.hpp"

#include <Mindopt.h>
#include <dlfcn.h>
#include <gtopt/hardware_info.hpp>
#include <gtopt/log_and_throw.hpp>
#include <gtopt/plugin_interrupt.hpp>
#include <gtopt/plugin_loader.hpp>
#include <gtopt/scoped_stdout_silencer.hpp>
#include <gtopt/sealed_loader.hpp>
#include <gtopt/solver_cfg.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/utils.hpp>
#include <unistd.h>

namespace gtopt
{

namespace
{

/// MindOpt ColBasis/RowBasis status codes.  The SDK headers (MindoptType.h)
/// name the attributes ("ColBasis"/"RowBasis") but do NOT publish symbolic
/// status constants.  Determined empirically against MindOpt 2.3.0 (see the
/// round-trip doctest): MindOpt uses the COIN `CoinWarmStartBasis::Status`
/// convention, NOT the Gurobi one —
///   0 = free/superbasic, 1 = basic, 2 = nonbasic at upper,
///   3 = nonbasic at lower.
/// (A basic var reads 1; a var at its upper bound reads 2; a var/slack at its
/// lower bound reads 3; a free superbasic reads 0.  Writing a Gurobi-style
/// negative code is rejected with MDO_INVALID_BASIS_STATUS = -3003.)
inline constexpr int k_mdo_free = 0;
inline constexpr int k_mdo_basic = 1;
inline constexpr int k_mdo_at_upper = 2;
inline constexpr int k_mdo_at_lower = 3;

/// Map a MindOpt ColBasis/RowBasis status code to the agnostic BasisStatus.
[[nodiscard]] BasisStatus from_mindopt_status(int st) noexcept
{
  switch (st) {
    case k_mdo_basic:
      return BasisStatus::basic;
    case k_mdo_at_upper:
      return BasisStatus::at_upper;
    case k_mdo_free:
      return BasisStatus::free;
    case k_mdo_at_lower:
    default:
      return BasisStatus::at_lower;
  }
}

/// Map an agnostic BasisStatus to a MindOpt ColBasis/RowBasis status code.
[[nodiscard]] int to_mindopt_status(BasisStatus st) noexcept
{
  switch (st) {
    case BasisStatus::basic:
      return k_mdo_basic;
    case BasisStatus::at_upper:
      return k_mdo_at_upper;
    case BasisStatus::free:
      return k_mdo_free;
    case BasisStatus::at_lower:
      return k_mdo_at_lower;
  }
  return k_mdo_at_lower;
}

/// MindOpt's MILP engine, dlopen()ed by libmindopt from `$LIBMILP_PATH`.
constexpr std::string_view k_milp_library = "libmindoptmilp.so";

/// Why this process may not create a MindOpt backend ("" = it may): the
/// `$LIBMILP_PATH` check of `ensure_milp_path` refused it.
std::string& milp_path_problem()
{
  static std::string problem;
  return problem;
}

/// Make MIP solves work without user environment setup, under the trust
/// checks of every other plugin dependency.
///
/// MindOpt's MILP engine (``libmindoptmilp.so``) is dlopen'ed lazily at
/// the first MIP solve, located via ``$LIBMILP_PATH``.  When it is unset,
/// LP solves work fine (``libmindopt.so`` itself is linked via rpath) but
/// every MIP solve fails with "Failed to load mindoptmilp DLL" — observed
/// 2026-07-05 as ~20 MIP/SOS2/commitment test failures.  Setting only
/// ``MINDOPT_HOME`` does NOT help at runtime (the loader then derives an
/// empty path — upstream quirk), so derive ``LIBMILP_PATH`` from the
/// directory of the already-loaded ``libmindopt.so``; never override a
/// user-provided value.
///
/// Under ``--plugin-trust strict`` or in a sealed gtopt (#1214 H11) the
/// library is a plugin dependency like any other
/// (`plugin_load::vendor_library_dir`): ``$LIBMILP_PATH`` may only name
/// the directory of ``libmindopt.so``, the library there must pass the
/// strict ownership / sealed manifest checks, and a sealed gtopt loads it
/// from its verified descriptor first (the SDK's later dlopen of the same
/// file then finds it loaded).  A refusal is kept in
/// `milp_path_problem()` and refuses every MindOpt backend.
void ensure_milp_path()
{
  static std::once_flag flag;
  std::call_once(
      flag,
      []
      {
        const char* env = ::getenv("LIBMILP_PATH");
        std::filesystem::path sdk_dir;
        Dl_info info {};
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        if (::dladdr(reinterpret_cast<void*>(&MDOemptyenv), &info) != 0
            && info.dli_fname != nullptr)
        {
          // A library mapped from a verified descriptor is named
          // /proc/<pid>/fd/<n>: canonical names its real directory.
          std::error_code ec;
          const std::filesystem::path lib {info.dli_fname};
          const auto real = std::filesystem::weakly_canonical(lib, ec);
          sdk_dir = (ec ? lib : real).parent_path();
        }
        const auto trust = plugin_load::running_vendor_library_trust();
        if (sdk_dir.empty() && !trust.strict && !trust.sealed) {
          return;
        }
        auto dir = plugin_load::vendor_library_dir(
            "LIBMILP_PATH",
            env != nullptr ? std::string_view {env} : std::string_view {},
            sdk_dir,
            k_milp_library,
            trust);
        if (!dir) {
          milp_path_problem() = std::format("MindOpt: {}", dir.error());
          return;
        }
        if (trust.sealed) {
          const auto lib = *dir / k_milp_library;
          std::error_code ec;
          if (std::filesystem::exists(lib, ec)) {
            auto handle = sealed::dlopen_running(lib, RTLD_NOW | RTLD_LOCAL);
            if (!handle) {
              milp_path_problem() =
                  std::format("MindOpt: {}: {}", lib.string(), handle.error());
              return;
            }
          }
        }
        if (env == nullptr) {
          // Single-threaded here in practice (first backend construction
          // runs before solver worker pools spin up); overwrite=0 keeps
          // any concurrently-set user value.
          ::setenv("LIBMILP_PATH", dir->c_str(), 0);
        }
      });
}

/// Set one MindOpt parameter from its text value, dispatching on the
/// parameter's type (int / double / string) as `MDOreadparams` does.
void set_mindopt_param(MDOenv* env,
                       const std::string& name,
                       const std::string& value)
{
  const auto* first = value.data();
  const auto* last =
      std::next(first, static_cast<std::ptrdiff_t>(value.size()));
  int ival = 0;
  int imin = 0;
  int imax = 0;
  int idef = 0;
  if (MDOgetintparaminfo(env, name.c_str(), &ival, &imin, &imax, &idef) == 0) {
    if (const auto [ptr, ec] = std::from_chars(first, last, ival);
        ec == std::errc {} && ptr == last)
    {
      MDOsetintparam(env, name.c_str(), ival);
      return;
    }
  } else {
    double dval = 0.0;
    double dmin = 0.0;
    double dmax = 0.0;
    double ddef = 0.0;
    if (MDOgetdblparaminfo(env, name.c_str(), &dval, &dmin, &dmax, &ddef) != 0)
    {
      // Neither int nor double: a string parameter (LogFile) or a name
      // MindOpt does not know, which the setter rejects (rc -4000).
      if (MDOsetstrparam(env, name.c_str(), value.c_str()) != MDO_OKAY) {
        SPDLOG_WARN("MindOpt: unknown parameter '{}' — ignored", name);
      }
      return;
    }
    if (const auto [ptr, ec] = std::from_chars(first, last, dval);
        ec == std::errc {} && ptr == last)
    {
      MDOsetdblparam(env, name.c_str(), dval);
      return;
    }
  }
  SPDLOG_WARN(
      "MindOpt: invalid value '{}' for parameter '{}' — ignored", value, name);
}

/// Clear the error a failed by-name parameter call leaves on @p env.
///
/// MindOpt 2.3.0 keeps the last parameter-call error on an env, and the
/// next MDOoptimize of a model built from that (master) env returns it:
/// an unknown name in `mindopt_warmstart.prm` made the warm solve fail
/// with rc -4000 "Failed to change a parameter value." (measured with
/// the C API: a failed get/set on the master env, then MDOoptimize on
/// its model).  Any successful parameter call clears it; a read of
/// OutputFlag changes nothing.
void clear_mindopt_param_error(MDOenv* env)
{
  int flag = 0;
  std::ignore = MDOgetintparam(env, MDO_INT_PAR_OUTPUT_FLAG, &flag);
}

/// `SolutionTarget` of MindOpt 2.3.0 (range 0 to 1): a basic solution
/// (crossover after the IPM) or the interior one (no crossover).
inline constexpr int k_mdo_target_basic = 0;
inline constexpr int k_mdo_target_interior = 1;

/// Set `SolutionTarget`; a refusal keeps the former value, so warn (once).
void set_solution_target(MDOenv* env, int target)
{
  const int rc = MDOsetintparam(env, MDO_INT_PAR_SOLUTION_TARGET, target);
  if (rc == MDO_OKAY) {
    return;
  }
  clear_mindopt_param_error(env);
  static std::once_flag warned;
  std::call_once(warned,
                 [&]
                 {
                   SPDLOG_WARN(
                       "mindopt: SolutionTarget = {} refused (rc {}): "
                       "solver_options.crossover has no effect",
                       target,
                       rc);
                 });
}

/// Reset MindOpt parameter @p name to its default (int, double; a string
/// parameter has no queried default and is left as is).  Undoes the keys
/// of the `mindopt_warmstart.prm` sibling before a cold solve on a reused
/// env, as the CPLEX (CPXsetdefaults) and HiGHS plugins do
///.
void reset_mindopt_param(MDOenv* env, const std::string& name)
{
  int ival = 0;
  int imin = 0;
  int imax = 0;
  int idef = 0;
  if (MDOgetintparaminfo(env, name.c_str(), &ival, &imin, &imax, &idef) == 0) {
    MDOsetintparam(env, name.c_str(), idef);
    return;
  }
  double dval = 0.0;
  double dmin = 0.0;
  double dmax = 0.0;
  double ddef = 0.0;
  if (MDOgetdblparaminfo(env, name.c_str(), &dval, &dmin, &dmax, &ddef) == 0) {
    MDOsetdblparam(env, name.c_str(), ddef);
  }
}

/// Apply every SolverOptions field onto a *fresh* MindOpt env.
///
/// Pure helper: mutates `env` only, touches no backend members.  Shared
/// between the live `apply_options()` path and the clone path, so any
/// option the caller ever set is replayed onto the new env on clone().
///
/// NOTE: SolverOptions::memory_emphasis has no documented MindOpt C API
/// equivalent.  We deliberately leave it as a no-op here rather than
/// forcing a proxy (e.g. single-threaded or simplex-only) that would
/// slow down all solves.
void apply_options_to_env(MDOenv* env, const SolverOptions& opts)
{
  if (env == nullptr) {
    return;
  }
  if (const auto* warm =
          cached_sibling_param_file(opts.param_file, "mindopt_warmstart.prm"))
  {
    for (const auto& kv : *warm) {
      reset_mindopt_param(env, kv.first);
    }
    clear_mindopt_param_error(env);
  }

  if (opts.threads > 0) {
    MDOsetintparam(env, MDO_INT_PAR_NUM_THREADS, opts.threads);
  } else if (const auto cap = thread_cap(); cap > 0) {
    // $GTOPT_TEST_THREADS: bound the "every core" default (test runners).
    MDOsetintparam(env, MDO_INT_PAR_NUM_THREADS, static_cast<int>(cap));
  }

  MDOsetintparam(env, MDO_INT_PAR_PRESOLVE, opts.presolve ? 1 : 0);

  if (const auto oeps = opts.optimal_eps; oeps && *oeps > 0) {
    MDOsetdblparam(env, MDO_DBL_PAR_SPX_DUAL_TOLERANCE, *oeps);
  }
  if (const auto feps = opts.feasible_eps; feps && *feps > 0) {
    MDOsetdblparam(env, MDO_DBL_PAR_SPX_PRIMAL_TOLERANCE, *feps);
  }
  if (const auto beps = opts.barrier_eps; beps && *beps > 0) {
    MDOsetdblparam(env, MDO_DBL_PAR_IPM_GAP_TOLERANCE, *beps);
  }
  // Target relative / absolute MIP optimality gaps
  // (`MDO_DBL_PAR_MIP_GAP_REL` / `MDO_DBL_PAR_MIP_GAP_ABS`).  The
  // absolute gap is already in raw (scaled) objective units —
  // LinearInterface divides by `scale_objective`.  Ignored on
  // continuous LPs.
  if (const auto gap = opts.mip_gap; gap && *gap >= 0.0) {
    MDOsetdblparam(env, MDO_DBL_PAR_MIP_GAP_REL, *gap);
  }
  if (const auto gap_abs = opts.mip_gap_abs; gap_abs && *gap_abs >= 0.0) {
    MDOsetdblparam(env, MDO_DBL_PAR_MIP_GAP_ABS, *gap_abs);
  }
  if (const auto sols = opts.mip_solution_limit; sols && *sols > 0) {
    MDOsetintparam(env, MDO_INT_PAR_MIP_MAX_SOLS, *sols);
  }
  if (const auto tl = opts.time_limit; tl && *tl > 0.0) {
    MDOsetdblparam(env, MDO_DBL_PAR_MAX_TIME, *tl);
  }

  // Method: -1=auto, 0=primal simplex, 1=dual simplex, 2=barrier, 3=concurrent
  switch (opts.algorithm) {
    case LPAlgo::default_algo:
      MDOsetintparam(env, MDO_INT_PAR_METHOD, -1);  // auto
      break;
    case LPAlgo::primal:
      MDOsetintparam(env, MDO_INT_PAR_METHOD, 0);  // primal simplex
      break;
    case LPAlgo::dual:
      MDOsetintparam(env, MDO_INT_PAR_METHOD, 1);  // dual simplex
      break;
    case LPAlgo::barrier:
      MDOsetintparam(env, MDO_INT_PAR_METHOD, 2);  // barrier/IPM
      break;
    case LPAlgo::automatic:
      // Explicit request for MindOpt's own choice (Method -1, which may
      // run the IPM): solution target as for barrier.
      MDOsetintparam(env, MDO_INT_PAR_METHOD, -1);  // auto
      break;
    case LPAlgo::last_algo:
      break;
  }

  // MindOpt has no primal / dual selector: any mode but `none` crosses
  // over.  Written for every algorithm, so a `none` solve does not leave a
  // later one on the same env without crossover.
  const bool may_use_ipm =
      opts.algorithm == LPAlgo::barrier || opts.algorithm == LPAlgo::automatic;
  set_solution_target(env,
                      may_use_ipm && opts.crossover == CrossoverMode::none
                          ? k_mdo_target_interior
                          : k_mdo_target_basic);

  MDOsetintparam(env, MDO_INT_PAR_OUTPUT_FLAG, opts.log_level > 0 ? 1 : 0);

  // Advanced (warm) basis start — applied LAST so it wins over the
  // algorithm switch above.  Counterpart to the CPLEX `advanced_basis`
  // path (`ADVIND=1` + primal/dual `LPMethod`), but MindOpt's API differs:
  //
  //   * MindOpt has NO explicit "use advanced start" toggle (no ADVIND
  //     analogue).  Its simplex automatically re-optimizes off the basis
  //     resident on the model when one is present — which, after a prior
  //     solve + an in-place column-bound change, is exactly the optimal
  //     basis we want to warm-start from.  So the only thing we MUST do is
  //     force a SIMPLEX method (barrier/IPM cannot warm-start).
  //   * MindOpt's `SPX/CrashStart` builds a *crash* starting basis, which
  //     would DISCARD the resident advanced basis.  We do not touch it
  //     here: its default already prefers the resident basis when present,
  //     and overriding it risks throwing away the warm start.
  //
  // What is supported: simplex method selection (primal/dual) + presolve
  // disabled so the resident basis maps 1:1 onto the (un-reduced) model.
  // What is NOT supported: an explicit advanced-start flag — left as a
  // documented no-op because MindOpt exposes no such parameter (2.3.0).
  if (opts.advanced_basis) {
    // Pick a simplex method from `algorithm`, defaulting to primal when
    // `algorithm` is barrier/default (which cannot warm-start), matching
    // the CPLEX warm path.  MindOpt Method: 0=primal simplex, 1=dual.
    const int warm_method = (opts.algorithm == LPAlgo::dual) ? 1 : 0;
    MDOsetintparam(env, MDO_INT_PAR_METHOD, warm_method);

    // Disable presolve for the warm pass so the resident basis is reused
    // as-is: presolve reductions remap variables/rows and would invalidate
    // the basis currently on the model, defeating the warm start.
    MDOsetintparam(env, MDO_INT_PAR_PRESOLVE, 0);

    // Optional user override of the warm pass: a `mindopt_warmstart.prm`
    // sibling next to the case's main `.prm` (the file named by
    // `opts.param_file`).  Counterpart to the CPLEX `cplex_warmstart.prm`
    // path, in MindOpt's native `ParamName Value` format.  Parsed ONCE per
    // process (`cached_sibling_param_file`) and applied by name with the
    // typed setters (`set_mindopt_param`), so a warm solve neither re-reads
    // nor re-stats the file (`MDOreadparams` did both).  Applied LAST so its
    // values win over the in-code Method / Presolve defaults set just above.
    // Inert when `opts.param_file` is unset or the sibling does not exist.
    if (const auto* warm =
            cached_sibling_param_file(opts.param_file, "mindopt_warmstart.prm"))
    {
      // A pinned method overrides the typed algorithm: say so.
      warn_warm_start_method_conflict_once(
          "mindopt", *warm, opts.algorithm, "mindopt_warmstart.prm");
      for (const auto& [name, value] : *warm) {
        set_mindopt_param(env, name, value);
      }
      clear_mindopt_param_error(env);
    }
  }
}

/// Apply cached log-filename settings to a fresh env.  level<=0 or empty
/// filename leaves the env in its silent default.
void apply_log_filename_to_env(MDOenv* env,
                               const std::string& filename,
                               int level)
{
  if (env == nullptr || level <= 0 || filename.empty()) {
    return;
  }
  const auto log_path = std::format("{}.log", filename);
  MDOsetstrparam(env, MDO_STR_PAR_LOG_FILE, log_path.c_str());
  MDOsetintparam(env, MDO_INT_PAR_OUTPUT_FLAG, 1);
}

}  // namespace

// ── helpers ──────────────────────────────────────────────────────────────

void MindOptSolverBackend::check_error(int rc, const char* func)
{
  if (rc != MDO_OKAY) {
    const char* msg = MDOexplainerror(rc);
    gtopt::log_and_throw(std::format(
        "MindOpt: {} failed (rc={}: {})", func, rc, msg != nullptr ? msg : ""));
  }
}

void MindOptSolverBackend::reset_model_()
{
  if (m_model_ != nullptr) {
    MDOfreemodel(m_model_);
    m_model_ = nullptr;
  }
  const int rc = MDOnewmodel(
      m_env_,
      &m_model_,
      m_prep_.prob_name.empty() ? "gtopt" : m_prep_.prob_name.c_str(),
      0,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr);
  check_error(rc, "MDOnewmodel");
  MDOsetintattr(m_model_, MDO_INT_ATTR_MODEL_SENSE, MDO_MINIMIZE);
  invalidate_problem_data();
}

// ── ctor / dtor ──────────────────────────────────────────────────────────

MindOptSolverBackend::MindOptSolverBackend()
{
  ensure_milp_path();
  if (const auto& problem = milp_path_problem(); !problem.empty()) {
    throw std::runtime_error(problem);
  }

  // Redirect stdout to /dev/null around the MindOpt env creation:
  // MindOpt prints a banner to stdout that cannot be suppressed via API.
  // The RAII silencer is thread-safe (concurrent ctors used to swap the
  // saved fd and leave stdout pointing at /dev/null for good) and
  // restores stdout on every exit path, including the throws below.
  std::optional<ScopedStdoutSilencer> silence_stdout;
  silence_stdout.emplace();

  // MDOstartenv re-validates the license file on every call.  Under heavy
  // parallel load (e.g. ctest -j20 with each process spinning up several
  // backends concurrently) the check fails transiently with
  // MDO_INVALID_LICENSE even though the license is valid — observed
  // 2026-07-04 as 158/4432 scattered test failures that all pass serially.
  // Retry with exponential backoff, recreating the env from scratch each
  // attempt (restarting a failed env has no documented semantics).
  constexpr unsigned max_license_retries = 5;
  int rc = MDO_OKAY;
  for (unsigned attempt = 0;; ++attempt) {
    rc = MDOemptyenv(&m_env_);
    if (rc != MDO_OKAY) {
      silence_stdout.reset();  // restore stdout before logging the error
      gtopt::log_and_throw(
          std::format("MindOpt: MDOemptyenv failed (rc={})", rc));
    }

    MDOsetintparam(m_env_, MDO_INT_PAR_OUTPUT_FLAG, 0);
    MDOsetintparam(m_env_, MDO_INT_PAR_LOG_TO_CONSOLE, 0);

    rc = MDOstartenv(m_env_);
    if (rc != MDO_INVALID_LICENSE || attempt >= max_license_retries) {
      break;
    }
    MDOfreeenv(m_env_);
    m_env_ = nullptr;
    std::this_thread::sleep_for(std::chrono::milliseconds(50U << attempt));
  }

  silence_stdout.reset();  // restore stdout
  if (rc != MDO_OKAY) {
    const char* msg = MDOexplainerror(rc);
    MDOfreeenv(m_env_);
    m_env_ = nullptr;
    gtopt::log_and_throw(
        std::format("MindOpt: MDOstartenv failed (rc={}: {}). "
                    "Set MINDOPT_HOME to your MindOpt installation directory "
                    "and ensure a valid license file (mindopt.lic) is present.",
                    rc,
                    msg != nullptr ? msg : "unknown error"));
  }

  rc = MDOnewmodel(m_env_,
                   &m_model_,
                   "gtopt",
                   0,
                   nullptr,
                   nullptr,
                   nullptr,
                   nullptr,
                   nullptr);
  check_error(rc, "MDOnewmodel");

  // Set minimization
  MDOsetintattr(m_model_, MDO_INT_ATTR_MODEL_SENSE, MDO_MINIMIZE);
}

MindOptSolverBackend::~MindOptSolverBackend()
{
  if (m_model_ != nullptr) {
    MDOfreemodel(m_model_);
  }
  if (m_env_ != nullptr) {
    MDOfreeenv(m_env_);
  }
}

// ── identity ─────────────────────────────────────────────────────────────

std::string_view MindOptSolverBackend::solver_name() const noexcept
{
  return "mindopt";
}

std::string MindOptSolverBackend::solver_version() const
{
  int major = 0;
  int minor = 0;
  int technical = 0;
  MDOversion(&major, &minor, &technical);
  return std::format("{}.{}.{}", major, minor, technical);
}

double MindOptSolverBackend::plugin_infinity() noexcept
{
  return MDO_INFINITY;
}

double MindOptSolverBackend::infinity() const noexcept
{
  return plugin_infinity();
}

bool MindOptSolverBackend::supports_mip() const noexcept
{
  return true;
}

// ── problem name ─────────────────────────────────────────────────────────

void MindOptSolverBackend::set_prob_name(const std::string& name)
{
  m_prep_.prob_name = name;
  MDOsetstrattr(m_model_, MDO_STR_ATTR_MODEL_NAME, name.c_str());
}

std::string MindOptSolverBackend::get_prob_name() const
{
  // NOLINTNEXTLINE(misc-const-correctness) -- MDOgetstrattr takes char**
  char* name = nullptr;
  if (MDOgetstrattr(m_model_, MDO_STR_ATTR_MODEL_NAME, &name) == MDO_OKAY
      && name != nullptr)
  {
    return {name};
  }
  return {};
}

// ── bulk load ────────────────────────────────────────────────────────────

void MindOptSolverBackend::load_problem(int ncols,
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
  // Drop the previous model and create a fresh one replaying cached prob_name.
  reset_model_();

  if (ncols == 0 && nrows == 0) {
    return;
  }

  // MindOpt MDOloadmodel wants sense/rhs per row.  We need to convert
  // from ranged bounds (rowlb, rowub) to sense + rhs.
  // Strategy: drop the empty model and recreate it with columns preloaded.

  if (m_model_ != nullptr) {
    MDOfreemodel(m_model_);
    m_model_ = nullptr;
  }

  // Step 1: create model with columns only (no constraints)
  int rc = MDOnewmodel(
      m_env_,
      &m_model_,
      m_prep_.prob_name.empty() ? "gtopt" : m_prep_.prob_name.c_str(),
      ncols,
      const_cast<double*>(obj),  // NOLINT
      const_cast<double*>(collb),  // NOLINT
      const_cast<double*>(colub),  // NOLINT
      nullptr,  // vtype: all continuous
      nullptr);  // varnames
  check_error(rc, "MDOnewmodel");

  MDOsetintattr(m_model_, MDO_INT_ATTR_MODEL_SENSE, MDO_MINIMIZE);

  // Step 2: convert CSC to CSR and add range constraints in batch
  // Build CSR from CSC
  const bool have_nnz = (ncols > 0 && matbeg != nullptr);
  const auto nnz = have_nnz ? matbeg[ncols] : 0;

  // Count entries per row
  std::vector<int> row_count(static_cast<size_t>(nrows), 0);
  for (int k = 0; k < nnz; ++k) {
    ++row_count[static_cast<size_t>(matind[k])];
  }

  // Build row begin pointers
  std::vector<int> cbeg(static_cast<size_t>(nrows) + 1, 0);
  for (int i = 0; i < nrows; ++i) {
    cbeg[static_cast<size_t>(i) + 1] =
        cbeg[static_cast<size_t>(i)] + row_count[static_cast<size_t>(i)];
  }

  // Fill CSR arrays
  std::vector<int> cind(static_cast<size_t>(nnz));
  std::vector<double> cval(static_cast<size_t>(nnz));
  std::vector<int> pos(static_cast<size_t>(nrows), 0);  // current fill position

  if (have_nnz) {
    for (int col = 0; col < ncols; ++col) {
      const int col_start = matbeg[col];
      const int col_end = matbeg[col + 1];
      for (int k = col_start; k < col_end; ++k) {
        const int row = matind[k];
        const auto row_idx = static_cast<size_t>(row);
        const int dest = cbeg[row_idx] + pos[row_idx];
        cind[static_cast<size_t>(dest)] = col;
        cval[static_cast<size_t>(dest)] = matval[k];
        ++pos[row_idx];
      }
    }
  }

  // Build lower/upper arrays for range constraints
  std::vector<double> lower(static_cast<size_t>(nrows));
  std::vector<double> upper(static_cast<size_t>(nrows));
  for (int i = 0; i < nrows; ++i) {
    const auto idx = static_cast<size_t>(i);
    lower[idx] = rowlb[i];
    upper[idx] = rowub[i];
  }

  rc = MDOaddrangeconstrs(m_model_,
                          nrows,
                          nnz,
                          cbeg.data(),
                          cind.data(),
                          cval.data(),
                          lower.data(),
                          upper.data(),
                          nullptr);
  check_error(rc, "MDOaddrangeconstrs");

  // Re-establish the native objective offset (MDOnewmodel starts it at 0) so a
  // reload keeps it.  The LinearInterface also calls set_obj_offset after load.
  // Only MindOpt's MIP gap sees it: obj_value() adds m_obj_offset_ itself.
  if (m_obj_offset_ != 0.0) {
    MDOsetdblattr(m_model_, MDO_DBL_ATTR_OBJ_CON, m_obj_offset_);
  }
}

void MindOptSolverBackend::set_obj_offset(double raw_offset) noexcept
{
  // ABSOLUTE set.  m_obj_offset_ is the single source of the constant for
  // obj_value(); the live model's MDO_DBL_ATTR_OBJ_CON mirrors it only so
  // MindOpt's MIP relative gap is computed against the true objective.
  m_obj_offset_ = raw_offset;
  if (m_model_ != nullptr) {
    MDOsetdblattr(m_model_, MDO_DBL_ATTR_OBJ_CON, raw_offset);
  }
}

// ── dimensions ───────────────────────────────────────────────────────────

int MindOptSolverBackend::get_num_cols() const
{
  int ncols = 0;
  MDOgetintattr(m_model_, MDO_INT_ATTR_NUM_VARS, &ncols);
  return ncols;
}

int MindOptSolverBackend::get_num_rows() const
{
  int nrows = 0;
  MDOgetintattr(m_model_, MDO_INT_ATTR_NUM_CONSS, &nrows);
  return nrows;
}

// ── column ops ───────────────────────────────────────────────────────────

void MindOptSolverBackend::add_col(double lb, double ub, double obj)
{
  invalidate_problem_data();
  const int rc = MDOaddvar(
      m_model_, 0, nullptr, nullptr, obj, lb, ub, MDO_CONTINUOUS, nullptr);
  check_error(rc, "MDOaddvar");
}

void MindOptSolverBackend::add_cols(int num_cols,
                                    const int* colbeg,
                                    const int* colind,
                                    const double* colval,
                                    const double* collb,
                                    const double* colub,
                                    const double* colobj)
{
  invalidate_problem_data();

  if (num_cols == 0) {
    return;
  }

  // MindOpt's CSC bulk variable API: MDOaddvars takes
  // (vbeg, vind, vval, obj, lb, ub, vtype, varnames) — analogous to
  // GRBaddvars and consumed in one call.  All new vars are continuous
  // (vtype=nullptr defaults to MDO_CONTINUOUS).  Const-cast is safe:
  // the API is non-modifying despite the non-const pointer signature
  // (mirrors the existing `MDOaddrangeconstrs` call site).
  const int nnz = colbeg[num_cols];
  const int rc = MDOaddvars(m_model_,
                            num_cols,
                            nnz,
                            const_cast<int*>(colbeg),  // NOLINT
                            const_cast<int*>(colind),  // NOLINT
                            const_cast<double*>(colval),  // NOLINT
                            const_cast<double*>(colobj),  // NOLINT
                            const_cast<double*>(collb),  // NOLINT
                            const_cast<double*>(colub),  // NOLINT
                            nullptr,  // vtype: all continuous
                            nullptr);  // varnames
  check_error(rc, "MDOaddvars");
}

void MindOptSolverBackend::set_col_lower(int index, double value)
{
  invalidate_problem_data();
  MDOsetdblattrelement(m_model_, MDO_DBL_ATTR_LB, index, value);
}

void MindOptSolverBackend::set_col_upper(int index, double value)
{
  invalidate_problem_data();
  MDOsetdblattrelement(m_model_, MDO_DBL_ATTR_UB, index, value);
}

void MindOptSolverBackend::set_obj_coeff(int index, double value)
{
  invalidate_problem_data();
  MDOsetdblattrelement(m_model_, MDO_DBL_ATTR_OBJ, index, value);
}

void MindOptSolverBackend::set_obj_coeffs(const double* values, int num_cols)
{
  // `MDOsetdblattrarray(model, attr, first, len, values)` takes a
  // contiguous range — exactly the semantics we want here.  The C API
  // is not const-correct on the values pointer, so cast.
  invalidate_problem_data();
  if (num_cols <= 0) {
    return;
  }
  MDOsetdblattrarray(m_model_,
                     MDO_DBL_ATTR_OBJ,
                     0,
                     num_cols,
                     // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
                     const_cast<double*>(values));
}

// ── row ops ──────────────────────────────────────────────────────────────

void MindOptSolverBackend::add_row(int num_elements,
                                   const int* columns,
                                   const double* elements,
                                   double rowlb,
                                   double rowub)
{
  invalidate_row_data();

  const int rc = MDOaddrangeconstr(m_model_,
                                   num_elements,
                                   const_cast<int*>(columns),  // NOLINT
                                   const_cast<double*>(elements),  // NOLINT
                                   rowlb,
                                   rowub,
                                   nullptr);
  check_error(rc, "MDOaddrangeconstr");
}

void MindOptSolverBackend::add_rows(int num_rows,
                                    const int* rowbeg,
                                    const int* rowind,
                                    const double* rowval,
                                    const double* rowlb,
                                    const double* rowub)
{
  invalidate_row_data();

  if (num_rows == 0) {
    return;
  }

  // MindOpt's CSR bulk constraint API: same shape as the LinearInterface
  // hands us (rowbeg/rowind/rowval/rowlb/rowub) — no transpose, no
  // per-row loop.  Already used in `load_problem` for the structural
  // build; reusing it here keeps cut replay (apply_post_load_replay)
  // a single solver call instead of N.  Const-cast is safe: MDO's API
  // is non-modifying despite the non-const pointer signature (mirrors
  // the existing `MDOaddrangeconstrs` call site in `load_problem`).
  const int nnz = rowbeg[num_rows];
  const int rc = MDOaddrangeconstrs(m_model_,
                                    num_rows,
                                    nnz,
                                    const_cast<int*>(rowbeg),  // NOLINT
                                    const_cast<int*>(rowind),  // NOLINT
                                    const_cast<double*>(rowval),  // NOLINT
                                    const_cast<double*>(rowlb),  // NOLINT
                                    const_cast<double*>(rowub),  // NOLINT
                                    nullptr);
  check_error(rc, "MDOaddrangeconstrs");
}

void MindOptSolverBackend::set_row_lower(int index, double value)
{
  invalidate_problem_data();
  MDOsetdblattrelement(m_model_, MDO_DBL_ATTR_LHS, index, value);
}

void MindOptSolverBackend::set_row_upper(int index, double value)
{
  invalidate_problem_data();
  MDOsetdblattrelement(m_model_, MDO_DBL_ATTR_RHS, index, value);
}

void MindOptSolverBackend::set_row_bounds(int index, double lb, double ub)
{
  invalidate_problem_data();
  MDOsetdblattrelement(m_model_, MDO_DBL_ATTR_LHS, index, lb);
  MDOsetdblattrelement(m_model_, MDO_DBL_ATTR_RHS, index, ub);
}

void MindOptSolverBackend::delete_rows(int num, const int* indices)
{
  invalidate_problem_data();

  // MDOdelconstrs takes a mutable int* and may modify the array in-place
  // (e.g. sorting).  Copy to protect the caller's data.
  std::vector<int> buf(indices, indices + num);  // NOLINT
  const int rc = MDOdelconstrs(m_model_, num, buf.data());
  check_error(rc, "MDOdelconstrs");
}

// ── coefficients ─────────────────────────────────────────────────────────

double MindOptSolverBackend::get_coeff(int row, int col) const
{
  double value = 0.0;
  MDOgetcoeff(m_model_, row, col, &value);
  return value;
}

void MindOptSolverBackend::set_coeff(int row, int col, double value)
{
  invalidate_problem_data();
  int cind = row;
  int vind = col;
  double val = value;
  MDOchgcoeffs(m_model_, 1, &cind, &vind, &val);
}

bool MindOptSolverBackend::supports_set_coeff() const noexcept
{
  return true;
}

// ── variable types ───────────────────────────────────────────────────────

void MindOptSolverBackend::set_continuous(int index)
{
  MDOsetcharattrelement(m_model_, MDO_CHAR_ATTR_VTYPE, index, MDO_CONTINUOUS);
}

void MindOptSolverBackend::set_integer(int index)
{
  MDOsetcharattrelement(m_model_, MDO_CHAR_ATTR_VTYPE, index, MDO_INTEGER);
}

bool MindOptSolverBackend::is_continuous(int index) const
{
  char vtype = MDO_CONTINUOUS;
  MDOgetcharattrelement(m_model_, MDO_CHAR_ATTR_VTYPE, index, &vtype);
  return vtype == MDO_CONTINUOUS;
}

bool MindOptSolverBackend::is_integer(int index) const
{
  return !is_continuous(index);
}

// NOTE: add_sos2 is deliberately not implemented — see the rationale in
// mindopt_solver_backend.hpp (MindOpt 2.3.0 SOS2 is unreliable: silent
// non-enforcement and spurious infeasibility on real models).

// ── cache helpers ────────────────────────────────────────────────────────

void MindOptSolverBackend::release_scratch() const noexcept
{
  // Swap with empties: `clear()` would keep the capacity.  The problem-data
  // caches are invalidated too so the next getter refills from the solver.
  invalidate_problem_data();
  std::vector<double> {}.swap(m_collb_);
  std::vector<double> {}.swap(m_colub_);
  std::vector<double> {}.swap(m_obj_);
  std::vector<double> {}.swap(m_rowlb_);
  std::vector<double> {}.swap(m_rowub_);
  std::vector<double> {}.swap(m_col_solution_);
  std::vector<double> {}.swap(m_reduced_cost_);
  std::vector<double> {}.swap(m_row_price_);
}

std::size_t MindOptSolverBackend::scratch_bytes() const noexcept
{
  return (m_collb_.capacity() + m_colub_.capacity() + m_obj_.capacity()
          + m_rowlb_.capacity() + m_rowub_.capacity()
          + m_col_solution_.capacity() + m_reduced_cost_.capacity()
          + m_row_price_.capacity())
      * sizeof(double);
}

void MindOptSolverBackend::invalidate_row_data() const noexcept
{
  m_rowbounds_cached_ = false;
}

void MindOptSolverBackend::invalidate_problem_data() const noexcept
{
  m_collb_cached_ = false;
  m_colub_cached_ = false;
  m_obj_cached_ = false;
  m_rowbounds_cached_ = false;
}

void MindOptSolverBackend::fill_collb_if_needed() const
{
  if (m_collb_cached_) {
    return;
  }
  const int ncols = get_num_cols();
  m_collb_.resize(static_cast<size_t>(ncols));
  if (ncols > 0) {
    MDOgetdblattrarray(m_model_, MDO_DBL_ATTR_LB, 0, ncols, m_collb_.data());
  }
  m_collb_cached_ = true;
}

void MindOptSolverBackend::fill_colub_if_needed() const
{
  if (m_colub_cached_) {
    return;
  }
  const int ncols = get_num_cols();
  m_colub_.resize(static_cast<size_t>(ncols));
  if (ncols > 0) {
    MDOgetdblattrarray(m_model_, MDO_DBL_ATTR_UB, 0, ncols, m_colub_.data());
  }
  m_colub_cached_ = true;
}

void MindOptSolverBackend::fill_obj_if_needed() const
{
  if (m_obj_cached_) {
    return;
  }
  const int ncols = get_num_cols();
  m_obj_.resize(static_cast<size_t>(ncols));
  if (ncols > 0) {
    MDOgetdblattrarray(m_model_, MDO_DBL_ATTR_OBJ, 0, ncols, m_obj_.data());
  }
  m_obj_cached_ = true;
}

void MindOptSolverBackend::fill_row_bounds_if_needed() const
{
  if (m_rowbounds_cached_) {
    return;
  }
  const int nrows = get_num_rows();
  m_rowlb_.resize(static_cast<size_t>(nrows));
  m_rowub_.resize(static_cast<size_t>(nrows));
  if (nrows > 0) {
    MDOgetdblattrarray(m_model_, MDO_DBL_ATTR_LHS, 0, nrows, m_rowlb_.data());
    MDOgetdblattrarray(m_model_, MDO_DBL_ATTR_RHS, 0, nrows, m_rowub_.data());
  }
  m_rowbounds_cached_ = true;
}

// ── solution access ──────────────────────────────────────────────────────

const double* MindOptSolverBackend::col_lower() const
{
  fill_collb_if_needed();
  return m_collb_.data();
}

const double* MindOptSolverBackend::col_upper() const
{
  fill_colub_if_needed();
  return m_colub_.data();
}

const double* MindOptSolverBackend::obj_coefficients() const
{
  fill_obj_if_needed();
  return m_obj_.data();
}

const double* MindOptSolverBackend::row_lower() const
{
  fill_row_bounds_if_needed();
  return m_rowlb_.data();
}

const double* MindOptSolverBackend::row_upper() const
{
  fill_row_bounds_if_needed();
  return m_rowub_.data();
}

// Solution accessors: each refills *only its own* buffer via the
// matching MDOgetdblattrarray.  No cross-accessor work, no validity
// flag, no caching semantics — the buffer is plain scratch storage
// for the C-API write target.  The single caching layer is in
// `LinearInterface::populate_solution_cache_post_solve`.
const double* MindOptSolverBackend::col_solution() const
{
  const int ncols = get_num_cols();
  m_col_solution_.resize(static_cast<size_t>(ncols));
  if (ncols > 0) {
    MDOgetdblattrarray(
        m_model_, MDO_DBL_ATTR_X, 0, ncols, m_col_solution_.data());
  }
  return m_col_solution_.data();
}

const double* MindOptSolverBackend::reduced_cost() const
{
  const int ncols = get_num_cols();
  m_reduced_cost_.resize(static_cast<size_t>(ncols));
  if (ncols > 0) {
    MDOgetdblattrarray(
        m_model_, MDO_DBL_ATTR_RC, 0, ncols, m_reduced_cost_.data());
  }
  return m_reduced_cost_.data();
}

const double* MindOptSolverBackend::row_price() const
{
  const int nrows = get_num_rows();
  m_row_price_.resize(static_cast<size_t>(nrows));
  if (nrows > 0) {
    MDOgetdblattrarray(
        m_model_, MDO_DBL_ATTR_DUAL_SOLN, 0, nrows, m_row_price_.data());
  }
  return m_row_price_.data();
}

// Span-out fills: write directly into the caller's buffer via the
// MindOpt C-API, never touching the per-instance scratch members.

void MindOptSolverBackend::fill_col_sol(std::span<double> out) const
{
  if (out.empty()) {
    return;
  }
  MDOgetdblattrarray(
      m_model_, MDO_DBL_ATTR_X, 0, static_cast<int>(out.size()), out.data());
}

void MindOptSolverBackend::fill_col_cost(std::span<double> out) const
{
  if (out.empty()) {
    return;
  }
  MDOgetdblattrarray(
      m_model_, MDO_DBL_ATTR_RC, 0, static_cast<int>(out.size()), out.data());
}

void MindOptSolverBackend::fill_row_dual(std::span<double> out) const
{
  if (out.empty()) {
    return;
  }
  MDOgetdblattrarray(m_model_,
                     MDO_DBL_ATTR_DUAL_SOLN,
                     0,
                     static_cast<int>(out.size()),
                     out.data());
}

double MindOptSolverBackend::obj_value() const
{
  // Reported objective = c·x* + m_obj_offset_, composed from MindOpt's own
  // primal point (MDO_DBL_ATTR_X) and objective coefficients.  m_obj_offset_
  // is the SINGLE source of the constant; MDO_DBL_ATTR_PRIMAL_OBJ_VAL is
  // deliberately not used because, on MindOpt 2.3.0, it is unreliable as a
  // carrier of the constant:
  //   - it DOES include MDO_DBL_ATTR_OBJ_CON (min 2x+3y, ObjCon=100 →
  //     PrimalObjVal = 109), so `PrimalObjVal + m_obj_offset_` counted the
  //     constant twice whenever the offset was set before the solve (the
  //     load_flat path every gtopt run takes);
  //   - but it bakes in the ObjCon of the last EFFECTIVE optimize: a change
  //     to ObjCon alone does not invalidate the solution, so the next
  //     MDOoptimize is a no-op and PrimalObjVal keeps the stale constant
  //     (ObjCon 100 → 200, re-solve → still 109; a clone reports 109 too).
  //     So neither `PrimalObjVal` nor `PrimalObjVal - ObjCon` is correct in
  //     every path.
  // The native ObjCon is still pushed to the model (set_obj_offset) so that
  // MindOpt's MIP relative gap is measured against the true objective.
  const int ncols = get_num_cols();
  if (ncols <= 0) {
    return m_obj_offset_;
  }
  std::vector<double> x(static_cast<size_t>(ncols));
  if (MDOgetdblattrarray(m_model_, MDO_DBL_ATTR_X, 0, ncols, x.data())
      != MDO_OKAY)
  {
    return m_obj_offset_;  // no primal point available (not solved)
  }
  fill_obj_if_needed();
  return std::inner_product(x.begin(), x.end(), m_obj_.begin(), 0.0)
      + m_obj_offset_;
}

// ── solution hints ───────────────────────────────────────────────────────

void MindOptSolverBackend::set_col_solution(const double* sol)
{
  if (sol == nullptr) {
    return;
  }
  const auto ncols = static_cast<size_t>(get_num_cols());

  // Provide as warm-start hint via Start attribute.  No backend-side
  // primal cache exists anymore; the next col_solution() after a
  // successful resolve will re-fetch via MDO_DBL_ATTR_X.
  MDOsetdblattrarray(m_model_,
                     MDO_DBL_ATTR_START,
                     0,
                     static_cast<int>(ncols),
                     const_cast<double*>(sol));  // NOLINT
}

bool MindOptSolverBackend::set_mip_start(
    const std::span<const double> col_values, MipStartEffort effort)
{
  // MindOpt mirrors the Gurobi C API: the Start attribute IS the MIP start,
  // seeding the incumbent and auto-completing partial assignments.  It has no
  // CPLEX-style MIP-start REPAIR; its repair analog is the MIP heuristics, so
  // under effort=repair we raise MIP/Heuristics (fraction of effort on
  // heuristics) to mend an infeasible start toward a feasible incumbent.
  const auto ncols = static_cast<std::size_t>(get_num_cols());
  if (col_values.size() != ncols) {
    return false;
  }
  if (effort == MipStartEffort::repair) {
    for_each_param_env_(
        [](MDOenv* env)
        { MDOsetdblparam(env, MDO_DBL_PAR_MIP_HEURISTICS, 0.5); });
  }
  MDOsetdblattrarray(m_model_,
                     MDO_DBL_ATTR_START,
                     0,
                     static_cast<int>(ncols),
                     const_cast<double*>(col_values.data()));  // NOLINT
  return true;
}

std::optional<Basis> MindOptSolverBackend::get_basis() const
{
  const int ncols = get_num_cols();
  const int nrows = get_num_rows();
  if (ncols <= 0) {
    return std::nullopt;
  }
  std::vector<int> col_basis(static_cast<std::size_t>(ncols));
  std::vector<int> row_basis(static_cast<std::size_t>(nrows));
  // A non-MDO_OKAY return means no basis is resident (IPM without crossover,
  // or never solved by simplex) — report "none" so callers cold-start.
  if (MDOgetintattrarray(
          m_model_, MDO_INT_ATTR_COL_BASIS, 0, ncols, col_basis.data())
      != MDO_OKAY)
  {
    return std::nullopt;
  }
  if (nrows > 0
      && MDOgetintattrarray(
             m_model_, MDO_INT_ATTR_ROW_BASIS, 0, nrows, row_basis.data())
          != MDO_OKAY)
  {
    return std::nullopt;
  }
  // After an IPM solve without crossover MindOpt 2.3.0 returns MDO_OKAY and
  // the slack basis (every row basic).  That basis puts every column at a
  // bound: with a column strictly inside, it is not the basis of the
  // solution, so report "none".
  if (std::ranges::all_of(row_basis, [](int st) { return st == k_mdo_basic; })
      && std::ranges::none_of(col_basis,
                              [](int st) { return st == k_mdo_basic; }))
  {
    std::vector<double> x(static_cast<std::size_t>(ncols));
    if (MDOgetdblattrarray(m_model_, MDO_DBL_ATTR_X, 0, ncols, x.data())
        == MDO_OKAY)
    {
      const std::span lb {col_lower(), x.size()};
      const std::span ub {col_upper(), x.size()};
      for (std::size_t i = 0; i < x.size(); ++i) {
        const double tol = 1e-6 * std::max(1.0, std::abs(x[i]));
        const bool is_free = lb[i] <= -infinity() && ub[i] >= infinity();
        const bool at_bound = is_free
            ? std::abs(x[i]) <= tol
            : x[i] <= lb[i] + tol || x[i] >= ub[i] - tol;
        if (!at_bound) {
          return std::nullopt;
        }
      }
    }
  }
  Basis basis;
  basis.col_status.resize(static_cast<std::size_t>(ncols));
  basis.row_status.resize(static_cast<std::size_t>(nrows));
  for (std::size_t i = 0; i < basis.col_status.size(); ++i) {
    basis.col_status[i] = from_mindopt_status(col_basis[i]);
  }
  for (std::size_t i = 0; i < basis.row_status.size(); ++i) {
    basis.row_status[i] = from_mindopt_status(row_basis[i]);
  }
  return basis;
}

bool MindOptSolverBackend::set_basis(const Basis& basis)
{
  const auto ncols = static_cast<std::size_t>(get_num_cols());
  const auto nrows = static_cast<std::size_t>(get_num_rows());
  // The LinearInterface reconciles dimensions before calling; a mismatch here
  // means a raw-backend misuse — reject rather than guess.
  if (basis.col_status.size() != ncols || basis.row_status.size() != nrows) {
    return false;
  }
  std::vector<int> col_basis(ncols);
  std::vector<int> row_basis(nrows);
  for (std::size_t i = 0; i < ncols; ++i) {
    col_basis[i] = to_mindopt_status(basis.col_status[i]);
  }
  for (std::size_t i = 0; i < nrows; ++i) {
    row_basis[i] = to_mindopt_status(basis.row_status[i]);
  }
  const bool ok_c = MDOsetintattrarray(m_model_,
                                       MDO_INT_ATTR_COL_BASIS,
                                       0,
                                       static_cast<int>(ncols),
                                       col_basis.data())
      == MDO_OKAY;
  const bool ok_r = nrows == 0
      || MDOsetintattrarray(m_model_,
                            MDO_INT_ATTR_ROW_BASIS,
                            0,
                            static_cast<int>(nrows),
                            row_basis.data())
          == MDO_OKAY;
  return ok_c && ok_r;
}

void MindOptSolverBackend::set_row_price(const double* price)
{
  if (price == nullptr) {
    return;
  }
  // MindOpt doesn't have a direct dual-start API; ignore silently.
}

// ── solve ────────────────────────────────────────────────────────────────

void MindOptSolverBackend::capture_effort_()
{
  // MindOpt exposes solution time but no deterministic work unit, so ticks
  // repeat the time (per the SolveEffort convention).
  double st = 0.0;
  if (MDOgetdblattr(m_model_, MDO_DBL_ATTR_SOLUTION_TIME, &st) == MDO_OKAY) {
    m_last_effort_ = {.seconds = st, .ticks = st};
  }
}

namespace
{
/// `PluginInterruptStopFn` of a MindOpt solve: `MDOterminate` may be
/// called from another thread while `MDOoptimize` runs.
void mindopt_stop_solve(void* model) noexcept
{
  std::ignore = MDOterminate(static_cast<MDOmodel*>(model));
}
}  // namespace

int MindOptSolverBackend::optimize_()
{
  // NumIntVars / NumBinVars, not IsInteger: IsInteger is not a model
  // attribute in 2.3.0, and the failed query left an error that the next
  // MDOoptimize returned (rc -2011).
  auto* env = model_env_();
  int method = -1;
  int n_int = 0;
  int n_bin = 0;
  const bool guard = env != nullptr
      && MDOgetintparam(env, MDO_INT_PAR_METHOD, &method) == MDO_OKAY
      && method == 2
      && MDOgetintattr(m_model_, MDO_INT_ATTR_NUM_INT_VARS, &n_int) == MDO_OKAY
      && MDOgetintattr(m_model_, MDO_INT_ATTR_NUM_BIN_VARS, &n_bin) == MDO_OKAY
      && (n_int + n_bin) > 0;
  if (guard) {
    static std::once_flag warned;
    std::call_once(warned,
                   []
                   {
                     SPDLOG_INFO(
                         "mindopt: barrier (Method 2) is not used on a MIP "
                         "model (MindOpt 2.3.0 crashes on it); the MIP "
                         "solves with Method auto, LP solves keep barrier");
                   });
    MDOsetintparam(env, MDO_INT_PAR_METHOD, -1);
  }
  // Signal manager (internal #1115): while the host arms the interrupt (a
  // monolithic solve), register the model so a stop request terminates it
  // from the signal thread (`gtopt_solver_interrupt_notify`).  A stop
  // raised before the registration gets no notify: terminate here.
  const PluginInterruptGuard interrupt_guard(m_model_, &mindopt_stop_solve);
  if (interrupt_guard.stop_requested_at_start()) {
    std::ignore = MDOterminate(m_model_);
  }
  const int rc = MDOoptimize(m_model_);
  if (guard) {
    MDOsetintparam(env, MDO_INT_PAR_METHOD, method);
  }
  return rc;
}

void MindOptSolverBackend::initial_solve()
{
  const int rc = optimize_();
  if (rc != MDO_OKAY && rc != MDO_NO_SOLN) {
    check_error(rc, "MDOoptimize");
  }
  capture_effort_();
}

void MindOptSolverBackend::resolve()
{
  const int rc = optimize_();
  if (rc != MDO_OKAY && rc != MDO_NO_SOLN) {
    check_error(rc, "MDOoptimize");
  }
  capture_effort_();
}

SolveEffort MindOptSolverBackend::last_solve_effort() const
{
  return m_last_effort_;
}

void MindOptSolverBackend::engage_robust_solve()
{
  auto* const env = model_env_();
  if (env == nullptr) {
    return;
  }

  if (!m_saved_robust_state_.has_value()) {
    RobustState saved {};
    MDOgetdblparam(env, MDO_DBL_PAR_SPX_DUAL_TOLERANCE, &saved.dual_tol);
    MDOgetdblparam(env, MDO_DBL_PAR_SPX_PRIMAL_TOLERANCE, &saved.primal_tol);
    MDOgetdblparam(env, MDO_DBL_PAR_IPM_GAP_TOLERANCE, &saved.ipm_gap_tol);
    saved.engage_count = 0;
    m_saved_robust_state_ = saved;
  }
  ++m_saved_robust_state_->engage_count;

  double cur_dual = 0.0;
  double cur_primal = 0.0;
  double cur_ipm = 0.0;
  MDOgetdblparam(env, MDO_DBL_PAR_SPX_DUAL_TOLERANCE, &cur_dual);
  MDOgetdblparam(env, MDO_DBL_PAR_SPX_PRIMAL_TOLERANCE, &cur_primal);
  MDOgetdblparam(env, MDO_DBL_PAR_IPM_GAP_TOLERANCE, &cur_ipm);

  constexpr double k_max_tol = 1e-1;
  const double dual = std::min(cur_dual * 10.0, k_max_tol);
  const double primal = std::min(cur_primal * 10.0, k_max_tol);
  const double ipm = std::min(cur_ipm * 10.0, k_max_tol);
  for_each_param_env_(
      [&](MDOenv* e)
      {
        MDOsetdblparam(e, MDO_DBL_PAR_SPX_DUAL_TOLERANCE, dual);
        MDOsetdblparam(e, MDO_DBL_PAR_SPX_PRIMAL_TOLERANCE, primal);
        MDOsetdblparam(e, MDO_DBL_PAR_IPM_GAP_TOLERANCE, ipm);
      });
}

void MindOptSolverBackend::disengage_robust_solve() noexcept
{
  if (!m_saved_robust_state_.has_value()) {
    return;
  }
  const auto& s = *m_saved_robust_state_;
  for_each_param_env_(
      [&](MDOenv* e)
      {
        MDOsetdblparam(e, MDO_DBL_PAR_SPX_DUAL_TOLERANCE, s.dual_tol);
        MDOsetdblparam(e, MDO_DBL_PAR_SPX_PRIMAL_TOLERANCE, s.primal_tol);
        MDOsetdblparam(e, MDO_DBL_PAR_IPM_GAP_TOLERANCE, s.ipm_gap_tol);
      });
  m_saved_robust_state_.reset();
}

// ── status ───────────────────────────────────────────────────────────────

namespace
{
int mdo_get_status(MDOmodel* model)
{
  int status = MDO_UNKNOWN;
  MDOgetintattr(model, MDO_INT_ATTR_STATUS, &status);
  return status;
}
}  // namespace

bool MindOptSolverBackend::is_proven_optimal() const
{
  return mdo_get_status(m_model_) == MDO_OPTIMAL;
}

bool MindOptSolverBackend::has_mip_incumbent() const
{
  if (m_model_ == nullptr) {
    return false;
  }
  // `SolCount > 0` on a model with integer columns: MindOpt keeps the
  // incumbent in `X` on every MIP stop that found one.
  int sol_count = 0;
  if (MDOgetintattr(m_model_, MDO_INT_ATTR_SOL_COUNT, &sol_count) != 0
      || sol_count <= 0)
  {
    return false;
  }
  const int ncols = get_num_cols();
  for (int i = 0; i < ncols; ++i) {
    if (is_integer(i)) {
      return true;
    }
  }
  return false;
}

std::optional<SolverBound> MindOptSolverBackend::best_bound() const
{
  if (m_model_ == nullptr) {
    return std::nullopt;
  }
  // MindOpt has no best-bound attribute; `DualObjVal` is the dual
  // objective of an LP and the tree bound of a MIP.
  int num_int = 0;
  int num_bin = 0;
  if (MDOgetintattr(m_model_, MDO_INT_ATTR_NUM_INT_VARS, &num_int) != MDO_OKAY
      || MDOgetintattr(m_model_, MDO_INT_ATTR_NUM_BIN_VARS, &num_bin)
          != MDO_OKAY)
  {
    return std::nullopt;
  }
  const bool is_mip = num_int > 0 || num_bin > 0;
  const int stat = mdo_get_status(m_model_);
  if (is_mip ? (stat == MDO_UNKNOWN || stat == MDO_INFEASIBLE
                || stat == MDO_UNBOUNDED || stat == MDO_INF_OR_UBD)
             : stat != MDO_OPTIMAL)
  {
    return std::nullopt;
  }
  double primal = 0.0;
  double dual = 0.0;
  // Both fail without a solution: a MIP stopped before its first
  // incumbent reports no bound.
  if (MDOgetdblattr(m_model_, MDO_DBL_ATTR_PRIMAL_OBJ_VAL, &primal) != MDO_OKAY
      || MDOgetdblattr(m_model_, MDO_DBL_ATTR_DUAL_OBJ_VAL, &dual) != MDO_OKAY)
  {
    return std::nullopt;
  }
  // Both carry the ObjCon of the last effective optimize, which can be
  // stale (see obj_value()): their difference does not.
  return SolverBound {
      .value = obj_value() - (primal - dual),
      .from_mip = is_mip,
      .approximate = !is_mip && duality_gap_is_open(primal, dual),
  };
}

std::optional<bool> MindOptSolverBackend::accepted_relaxed_tolerance() const
{
  // Only MDO_OPTIMAL is accepted; MDO_SUB_OPTIMAL is not.
  return false;
}

bool MindOptSolverBackend::is_abandoned() const
{
  const int stat = mdo_get_status(m_model_);
  return stat == MDO_ITERATION_LIMIT || stat == MDO_TIME_LIMIT
      || stat == MDO_NODE_LIMIT || stat == MDO_INTERRUPTED;
}

bool MindOptSolverBackend::is_proven_primal_infeasible() const
{
  const int stat = mdo_get_status(m_model_);
  return stat == MDO_INFEASIBLE || stat == MDO_INF_OR_UBD;
}

bool MindOptSolverBackend::is_proven_dual_infeasible() const
{
  const int stat = mdo_get_status(m_model_);
  return stat == MDO_UNBOUNDED || stat == MDO_INF_OR_UBD;
}

// ── solver options ───────────────────────────────────────────────────────

void MindOptSolverBackend::apply_options(const SolverOptions& opts)
{
  warn_dual_pricing_ignored_once("mindopt", opts.dual_pricing);
  m_prep_.options = opts;
  m_algorithm_ = opts.algorithm;
  m_threads_ = opts.threads;
  m_presolve_ = opts.presolve;
  m_log_level_ = opts.log_level;

  // On m_env_ AND the live model's env copy: options applied after the
  // model exists (the usual order) used to stay on m_env_ only, so the
  // solve ignored the algorithm, tolerances, presolve, threads and
  // limits.
  for_each_param_env_([&](MDOenv* env) { apply_options_to_env(env, opts); });
}

MDOenv* MindOptSolverBackend::model_env_() const noexcept
{
  if (m_model_ == nullptr) {
    return m_env_;
  }
  return MDOgetenv(m_model_);
}

SolverOptions MindOptSolverBackend::optimal_options() const
{
  return {
      .algorithm = LPAlgo::barrier,
      .threads = 4,
      .presolve = true,
      .scaling = SolverScaling::automatic,
      .max_fallbacks = 2,
  };
}

LPAlgo MindOptSolverBackend::get_algorithm() const
{
  return m_algorithm_;
}

int MindOptSolverBackend::get_threads() const
{
  return m_threads_;
}

bool MindOptSolverBackend::get_presolve() const
{
  return m_presolve_;
}

int MindOptSolverBackend::get_log_level() const
{
  return m_log_level_;
}

std::optional<double> MindOptSolverBackend::get_mip_gap_abs() const
{
  double value = 0.0;
  auto* const env = model_env_();
  if (env == nullptr
      || MDOgetdblparam(env, MDO_DBL_PAR_MIP_GAP_ABS, &value) != 0)
  {
    return std::nullopt;
  }
  return value;
}

auto MindOptSolverBackend::get_native_option(std::string_view name) const
    -> std::optional<NativeOptionValue>
{
  // The live model's env copy (what the next solve reads).  MindOpt has no
  // type query: try int, double, string in turn (a typed getter fails on
  // a parameter of another type).
  auto* const env = model_env_();
  if (env == nullptr) {
    return std::nullopt;
  }
  const std::string key {name};
  if (int v = 0; MDOgetintparam(env, key.c_str(), &v) == 0) {
    return NativeOptionValue {static_cast<std::int64_t>(v)};
  }
  if (double v = 0.0; MDOgetdblparam(env, key.c_str(), &v) == 0) {
    return NativeOptionValue {v};
  }
  if (std::array<char, MDO_MAX_STRLEN> v {};
      MDOgetstrparam(env, key.c_str(), v.data()) == 0)
  {
    return NativeOptionValue {std::string {v.data()}};
  }
  return std::nullopt;
}

// ── diagnostics ──────────────────────────────────────────────────────────

std::optional<double> MindOptSolverBackend::get_kappa() const
{
  // MindOpt does not expose a condition number (kappa) query — return
  // nullopt so callers skip this backend in max-kappa aggregation.
  return std::nullopt;
}

// ── logging ──────────────────────────────────────────────────────────────

void MindOptSolverBackend::open_log(FILE* /*file*/, int level)
{
  for_each_param_env_(
      [&](MDOenv* env)
      { MDOsetintparam(env, MDO_INT_PAR_OUTPUT_FLAG, level > 0 ? 1 : 0); });
}

void MindOptSolverBackend::close_log()
{
  for_each_param_env_([](MDOenv* env)
                      { MDOsetintparam(env, MDO_INT_PAR_OUTPUT_FLAG, 0); });
}

void MindOptSolverBackend::set_log_filename(const std::string& filename,
                                            int level)
{
  m_prep_.log_filename = filename;
  m_prep_.log_level = level;
  if (level > 0 && !filename.empty()) {
    const auto log_path = std::format("{}.log", filename);
    for_each_param_env_(
        [&](MDOenv* env)
        {
          MDOsetstrparam(env, MDO_STR_PAR_LOG_FILE, log_path.c_str());
          MDOsetintparam(env, MDO_INT_PAR_OUTPUT_FLAG, 1);
        });
  }
}

void MindOptSolverBackend::clear_log_filename()
{
  m_prep_.log_filename.clear();
  m_prep_.log_level = 0;
  for_each_param_env_(
      [](MDOenv* env)
      {
        MDOsetstrparam(env, MDO_STR_PAR_LOG_FILE, "");
        MDOsetintparam(env, MDO_INT_PAR_OUTPUT_FLAG, 0);
      });
}

// ── names & LP output ────────────────────────────────────────────────────

void MindOptSolverBackend::push_names(const std::vector<std::string>& col_names,
                                      const std::vector<std::string>& row_names)
{
  for (int i = 0; std::cmp_less(i, col_names.size()); ++i) {
    if (!col_names[static_cast<size_t>(i)].empty()) {
      MDOsetstrattrelement(m_model_,
                           MDO_STR_ATTR_VAR_NAME,
                           i,
                           const_cast<char*>(  // NOLINT
                               col_names[static_cast<size_t>(i)].c_str()));
    }
  }

  for (int i = 0; std::cmp_less(i, row_names.size()); ++i) {
    if (!row_names[static_cast<size_t>(i)].empty()) {
      MDOsetstrattrelement(m_model_,
                           MDO_STR_ATTR_CONSTR_NAME,
                           i,
                           const_cast<char*>(  // NOLINT
                               row_names[static_cast<size_t>(i)].c_str()));
    }
  }
}

bool MindOptSolverBackend::write_lp(const char* filename, LpFileFormat format)
{
  // MDOwrite picks the format from the extension (.lp / .mps).  It must
  // only be given a path that can be created: MindOpt 2.3 aborts the
  // process (double free) when the open fails.  LinearInterface::write_lp
  // checks the path before calling the backend.
  const auto file = lp_file_path(filename, format);
  return MDOwrite(m_model_, file.c_str()) == MDO_OKAY;
}

// ── deep copy ────────────────────────────────────────────────────────────

std::unique_ptr<SolverBackend> MindOptSolverBackend::clone() const
{
  auto cloned = std::make_unique<MindOptSolverBackend>();

  if (cloned->m_model_ != nullptr) {
    MDOfreemodel(cloned->m_model_);
  }
  cloned->m_model_ = MDOcopymodel(m_model_);
  if (cloned->m_model_ == nullptr) {
    gtopt::log_and_throw("MindOpt: MDOcopymodel failed");
  }

  // Replay every cached piece of backend state so the clone owns an env
  // indistinguishable from this one after a load_problem() cycle.  MindOpt
  // env parameters do NOT survive MDOcopymodel (clone owns a fresh env),
  // so this is essential.
  cloned->m_prep_ = m_prep_;
  cloned->m_algorithm_ = m_algorithm_;
  cloned->m_threads_ = m_threads_;
  cloned->m_presolve_ = m_presolve_;
  cloned->m_log_level_ = m_log_level_;
  // MDOcopymodel deep-copies MDO_DBL_ATTR_OBJ_CON natively; mirror the cached
  // scalar so a later set_obj_offset/reload on the clone is consistent.
  cloned->m_obj_offset_ = m_obj_offset_;

  // MDOcopymodel gives the copy its own env: replay onto it too.
  cloned->for_each_param_env_(
      [&](MDOenv* env)
      {
        if (cloned->m_prep_.options.has_value()) {
          apply_options_to_env(env, *cloned->m_prep_.options);
        }
        apply_log_filename_to_env(
            env, cloned->m_prep_.log_filename, cloned->m_prep_.log_level);
      });
  if (!cloned->m_prep_.prob_name.empty()) {
    MDOsetstrattr(cloned->m_model_,
                  MDO_STR_ATTR_MODEL_NAME,
                  cloned->m_prep_.prob_name.c_str());
  }

  return cloned;
}

}  // namespace gtopt
