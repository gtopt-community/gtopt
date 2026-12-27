/**
 * @file      cplex_solver_backend.cpp
 * @brief     CPLEX C Callable Library solver backend implementation
 * @date      Tue Mar 25 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "cplex_solver_backend.hpp"

#include <gtopt/hardware_info.hpp>
#include <gtopt/log_and_throw.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/solver_cfg.hpp>
#include <gtopt/solver_options.hpp>
#include <ilcplex/cplex.h>

namespace gtopt
{

namespace
{

/// Convert ranged-row bounds (lb, ub) to CPLEX sense + rhs + range.
///
/// CPLEX stores rows as   sense  rhs  [rangeval]
///   'L' : row <= rhs
///   'G' : row >= rhs
///   'E' : row == rhs
///   'R' : rhs <= row <= rhs + |rangeval|
///
/// @param lb       Row lower bound (use -cpx_inf for no lower bound)
/// @param ub       Row upper bound (use +cpx_inf for no upper bound)
/// @param cpx_inf  CPLEX infinity constant (CPX_INFBOUND)
/// @param sense    [out] CPLEX constraint sense character
/// @param rhs      [out] CPLEX right-hand-side value
/// @param range    [out] CPLEX range value (only used for 'R' sense)
void bounds_to_cplex(double lb,
                     double ub,
                     double cpx_inf,
                     char& sense,
                     double& rhs,
                     double& range)
{
  const bool lb_inf = (lb <= -cpx_inf);
  const bool ub_inf = (ub >= cpx_inf);

  if (lb_inf && ub_inf) {
    // Free row: -inf <= row <= +inf  →  any sense works; use 'G' with -inf
    sense = 'G';
    rhs = -cpx_inf;
    range = 0.0;
  } else if (lb_inf) {
    sense = 'L';
    rhs = ub;
    range = 0.0;
  } else if (ub_inf) {
    sense = 'G';
    rhs = lb;
    range = 0.0;
  } else if (std::abs(ub - lb) < 1e-12) {
    sense = 'E';
    rhs = lb;
    range = 0.0;
  } else {
    // Ranged row: lb <= row <= ub
    sense = 'R';
    rhs = lb;
    range = ub - lb;
  }
}

/// Recover row lower bound from CPLEX sense/rhs/range.
double cplex_row_lb(char sense, double rhs, double range, double cpx_inf)
{
  switch (sense) {
    case 'L':
      return -cpx_inf;
    case 'G':
    case 'E':
      return rhs;
    case 'R':
      return (range > 0) ? rhs : rhs + range;
    default:
      return -cpx_inf;
  }
}

/// Recover row upper bound from CPLEX sense/rhs/range.
double cplex_row_ub(char sense, double rhs, double range, double cpx_inf)
{
  switch (sense) {
    case 'L':
    case 'E':
      return rhs;
    case 'G':
      return cpx_inf;
    case 'R':
      return rhs + std::abs(range);
    default:
      return cpx_inf;
  }
}

/// One parameter of a CPLEX `.prm` file, resolved to its CPLEX number and
/// converted to its typed value.
struct CplexParam
{
  int num {};
  std::variant<int, CPXLONG, double, std::string> value;
};
using CplexParams = std::vector<CplexParam>;

/// Resolve the `.prm` file at @p path into typed CPLEX parameters — ONCE per
/// process and path (thread-safe; the text comes from the shared
/// `cached_solver_param_file`).  Unknown names and unparsable values are
/// warned about once, here, and dropped.  Returns nullptr when the file
/// cannot be read (also warned once).
///
/// This replaces `CPXreadcopyparam`, which (a) re-read the file from disk
/// for every new env / clone / warm-start solve, and (b) RESETS every CPLEX
/// parameter to its default before applying the file — verified on CPLEX
/// 22.1.1: Threads 1→0, EpOpt 1e-7→1e-6, PreInd 0→1, TiLim 123→1e75 after
/// reading a file containing only `CPXPARAM_LPMethod 1`.
[[nodiscard]] const CplexParams* cached_cplex_params(
    const cpxenv* env, const std::string& path, std::string_view solve_class)
{
  static std::mutex mutex;
  static std::map<std::string, std::optional<CplexParams>, std::less<>> cache;
  const std::scoped_lock lock {mutex};
  if (const auto it = cache.find(path); it != cache.end()) {
    return it->second.has_value() ? &*it->second : nullptr;
  }
  auto& slot = cache[path];
  const auto* pairs = cached_solver_param_file(path);
  if (pairs == nullptr) {
    SPDLOG_WARN(
        "CPLEX: CANNOT READ parameter file '{}' — solving with CPLEX/gtopt "
        "DEFAULT parameters, NOT the case's tuning",
        path);
    return nullptr;
  }
  CplexParams params;
  params.reserve(pairs->size());
  for (const auto& [name, text] : *pairs) {
    int num = 0;
    int type = CPX_PARAMTYPE_NONE;
    if (CPXgetparamnum(env, name.c_str(), &num) != 0
        || CPXgetparamtype(env, num, &type) != 0)
    {
      SPDLOG_WARN(
          "CPLEX: unknown parameter '{}' in '{}' — ignored", name, path);
      continue;
    }
    const auto* first = text.data();
    const auto* last =
        std::next(first, static_cast<std::ptrdiff_t>(text.size()));
    const auto parse = [&]<typename T> -> std::optional<CplexParam>
    {
      T v {};
      const auto [ptr, ec] = std::from_chars(first, last, v);
      if (ec != std::errc {} || ptr != last) {
        return std::nullopt;
      }
      return CplexParam {.num = num, .value = v};
    };
    std::optional<CplexParam> param;
    switch (type) {
      case CPX_PARAMTYPE_INT:
        param = parse.template operator()<int>();
        break;
      case CPX_PARAMTYPE_LONG:
        param = parse.template operator()<CPXLONG>();
        break;
      case CPX_PARAMTYPE_DOUBLE:
        param = parse.template operator()<double>();
        break;
      case CPX_PARAMTYPE_STRING:
        param = CplexParam {.num = num, .value = text};
        break;
      default:
        break;
    }
    if (param.has_value()) {
      params.push_back(std::move(*param));
    } else {
      SPDLOG_WARN(
          "CPLEX: invalid value '{}' for parameter '{}' in '{}' — ignored",
          text,
          name,
          path);
    }
  }
  slot = std::move(params);
  SPDLOG_INFO("CPLEX: loaded parameter file '{}' ({} parameters) for {}",
              path,
              slot->size(),
              solve_class);
  return &*slot;
}

/// Apply resolved parameters onto @p env — memory only, never resets the
/// parameters the file does not list.
void apply_cplex_params(cpxenv* env, const CplexParams& params)
{
  for (const auto& p : params) {
    std::visit(
        [&](const auto& v)
        {
          using T = std::decay_t<decltype(v)>;
          if constexpr (std::is_same_v<T, int>) {
            CPXsetintparam(env, p.num, v);
          } else if constexpr (std::is_same_v<T, CPXLONG>) {
            CPXsetlongparam(env, p.num, v);
          } else if constexpr (std::is_same_v<T, double>) {
            CPXsetdblparam(env, p.num, v);
          } else {
            CPXsetstrparam(env, p.num, v.c_str());
          }
        },
        p.value);
  }
}

/// CPLEX `CPX_PARAM_DPRIIND` (`CPXPARAM_Simplex_DGradient`) of a
/// `DualPricing`.
[[nodiscard]] constexpr int cplex_dual_pricing(DualPricing dp) noexcept
{
  switch (dp) {
    case DualPricing::dantzig:
      return CPX_DPRIIND_FULL;
    case DualPricing::devex:
      return CPX_DPRIIND_DEVEX;
    case DualPricing::steepest:
      return CPX_DPRIIND_STEEP;
    case DualPricing::automatic:
      break;
  }
  return CPX_DPRIIND_AUTO;
}

/// Configure a warm (advanced-basis) simplex re-solve on `env`.  Shared by
/// the two warm-start paths so they stay in lock-step:
///   1. the `SolverOptions::advanced_basis` option (SDDP aperture
///      warm-start — re-optimize off the previous aperture's basis after a
///      column-bound change), and
///   2. the fixed-MILP dual-extraction pass (`fix_mip_and_resolve_duals` —
///      re-optimize off the incumbent node's basis after fixing integers).
/// Both re-optimize off a basis already resident on the problem object,
/// which only the simplex methods can do — barrier cannot warm-start.
///
/// In-code default: `ADVIND=1` + primal/dual simplex (per `opts.algorithm`,
/// default primal — empirically best on the GTEP subproblems).  Users can
/// override the whole warm pass with a `cplex_warmstart.prm` sibling next
/// to the case's main `.prm` — the SINGLE shared warm-start param file
/// (`CPXPARAM_Advance 1`; plp2gtopt's copy deliberately pins no `LPMethod`
/// so the typed `algorithm` keeps choosing the warm method), shipped by
/// plp2gtopt / plexos2gtopt and loaded for BOTH warm paths.  Call this AFTER
/// the main `.prm` so it wins over a pinned `LPMethod` (the bundled
/// `cplex.prm` forces barrier).
void apply_cplex_warmstart(cpxenv* env, const SolverOptions& opts)
{
  CPXsetintparam(env, CPX_PARAM_ADVIND, 1);
  const int warm_method =
      (opts.algorithm == LPAlgo::dual) ? CPX_ALG_DUAL : CPX_ALG_PRIMAL;
  CPXsetintparam(env, CPX_PARAM_LPMETHOD, warm_method);
  // CRITICAL for the MIP root-basis cache: `CPX_PARAM_LPMETHOD` steers the
  // *continuous* solve (`CPXlpopt`), but under `CPXmipopt` the ROOT node LP
  // algorithm is governed by `CPX_PARAM_STARTALG` (StartAlgorithm) — with the
  // bundled cplex.prm pinning barrier there, an installed basis would be
  // IGNORED (barrier starts from the analytic center, never a basis).  Force
  // the MIP root onto the same warm simplex method so `CPXcopybase` is
  // honored and the root enters at the cached optimal vertex.  Harmless for
  // pure-LP solves (StartAlg is a MIP-only parameter that CPXlpopt ignores).
  CPXsetintparam(env, CPX_PARAM_STARTALG, warm_method);

  // Optional user override: the case's `cplex_warmstart.prm` sibling (next
  // to its main `cplex.prm`) — the single shared warm-start param file
  // (`Advance 1`; neither converter's copy pins `LPMethod`), shipped by
  // plp2gtopt / plexos2gtopt
  // and used by BOTH the fixed-MILP dual pass and the aperture warm-start.
  // Loaded last so it wins over the in-code defaults above.  Applies ONLY
  // the keys the file lists (parsed once per process): the old
  // `CPXreadcopyparam` here reset every other parameter to its CPLEX
  // default, silently dropping the main `.prm` and every typed gtopt option
  // (threads, tolerances, presolve, time limit, …) on every warm solve.
  if (opts.param_file.has_value() && !opts.param_file->empty()) {
    const auto warm_path =
        (std::filesystem::path {*opts.param_file}.parent_path()
         / "cplex_warmstart.prm")
            .string();
    // The existence check is cached too: no stat per warm solve.
    if (const auto* pairs = cached_solver_param_file(warm_path)) {
      // A pinned LPMethod overrides the typed algorithm: say so.
      warn_warm_start_method_conflict_once(
          "cplex", *pairs, opts.algorithm, warm_path);
      if (const auto* params = cached_cplex_params(
              env, warm_path, "warm (advanced-basis) re-solves, applied last"))
      {
        apply_cplex_params(env, *params);
      }
    }
  }
}

/// Restore every CPLEX parameter to its default, keeping the env plumbing
/// that is not tuning: the screen indicator (owned by the log setters) and
/// the disabled clone log.
void reset_cplex_params(cpxenv* env)
{
  int scrind = CPX_OFF;
  CPXgetintparam(env, CPX_PARAM_SCRIND, &scrind);
  CPXsetdefaults(env);
  CPXsetintparam(env, CPX_PARAM_SCRIND, scrind);
  CPXsetintparam(env, CPX_PARAM_CLONELOG, -1);
}

/// Apply a SolverOptions bundle onto a CPLEX env.  Pure env-level mutation
/// — never touches backend member fields.  Shared between CplexEnvLp's
/// ctor (fresh env preparation) and CplexSolverBackend::apply_options()
/// (live in-place tweaks).
void apply_options_to_env(cpxenv* env, const SolverOptions& opts)
{
  // Apply the user-supplied .prm FIRST so it forms the BASE that the typed
  // gtopt SolverOptions below OVERRIDE — matching the field doc
  // ("param_file applied before the fields above, so the typed gtopt fields
  // keep priority on conflict").  The file is parsed ONCE per process
  // (`cached_cplex_params`) instead of `CPXreadcopyparam` re-reading it for
  // every new env / clone.  `CPXreadcopyparam`'s semantics are kept: reset
  // every parameter to its CPLEX default (`CPXsetdefaults`), then apply the
  // file — so a reused env never carries a residual setting (warm-start
  // LPMethod, a previous time limit, …) into the next solve.  The screen
  // indicator and clone-log setting are env plumbing, not tuning: they are
  // kept across the reset.  Params the .prm does not mention (e.g. the
  // tuned LPMethod / Gomory cuts in the bundled cplex.prm) survive, provided
  // gtopt does not also set them — see the ``default_algo`` case below,
  // which deliberately leaves LPMethod to the .prm.
  //
  // The reset runs whenever a param_file is set, whether or not it parses:
  // an unreadable file must not leave a reused env with the residual
  // settings of an earlier bundle (warm-start LPMethod / ADVIND, a
  // previous .prm's cuts, ...) that the typed path below does not touch.
  // Without a param_file it runs too unless `reset_native_params = false`
  // (#1007): the typed path writes only the fields a bundle
  // sets, so a MIP gap, time limit, BarEpComp, scaling, memory emphasis
  // or MIP StartAlg of an earlier bundle on this env would otherwise
  // reach every later solve of the same backend.
  const bool has_param_file =
      opts.param_file.has_value() && !opts.param_file->empty();
  if (has_param_file || opts.reset_native_params_enabled()) {
    reset_cplex_params(env);
  }
  if (has_param_file) {
    if (const auto* params = cached_cplex_params(
            env, *opts.param_file, "every solve (cold base, under warm)"))
    {
      apply_cplex_params(env, *params);
    }
    // The typed fields below are written on top of the file, so a `.prm`
    // line for the same parameter is dead: PREIND is always written from
    // the `presolve` bool, LPMETHOD whenever the algorithm is not `default`
    // (the SDDP passes never are, `apply_sddp_pass_defaults`).  Say so once
    // per file and key instead of letting the line look effective.
    if (const auto* pairs = cached_solver_param_file(*opts.param_file)) {
      warn_cplex_param_file_overrides_once(
          *opts.param_file,
          *pairs,
          CplexTypedParams {
              .algorithm = opts.algorithm,
              .presolve = opts.presolve,
              .threads = opts.threads,
              .parallel_mode = opts.deterministic_parallel_enabled()
                  ? CPX_PARALLEL_DETERMINISTIC
                  : CPX_PARALLEL_OPPORTUNISTIC,
              .crossover = opts.crossover,
          });
    }
  }

  if (opts.threads > 0) {
    CPXsetintparam(env, CPX_PARAM_THREADS, opts.threads);
  } else if (const auto cap = thread_cap(); cap > 0) {
    // $GTOPT_TEST_THREADS (test runners): bound CPLEX's "every core"
    // default so concurrent test processes do not oversubscribe the host.
    CPXsetintparam(env, CPX_PARAM_THREADS, static_cast<int>(cap));
  }

  // Force opportunistic parallel mode (-1, ``CPX_PARALLEL_OPPORTUNISTIC``)
  // by default.  CPLEX's own default is deterministic
  // (``+1``) which serialises some internal phases for run-to-run
  // reproducibility — opportunistic relaxes that and can produce
  // slightly different floating-point results between runs but
  // converges to the same optimum within tolerance.  Acceptable for
  // SDDP because individual cell solves are themselves wrapped in a
  // tolerance-based convergence test, not a bit-exact compare.
  //
  // `deterministic_parallel = true` selects deterministic mode (+1)
  // instead: on a degenerate LP the opportunistic barrier + crossover
  // ends on a load-dependent optimal basis, so the duals / reduced costs
  // change between runs (exp_bat_4b_24 at load ~50-70: 6 of 100 runs).
  CPXsetintparam(env,
                 CPX_PARAM_PARALLELMODE,
                 opts.deterministic_parallel_enabled()
                     ? CPX_PARALLEL_DETERMINISTIC
                     : CPX_PARALLEL_OPPORTUNISTIC);

  CPXsetintparam(env, CPX_PARAM_PREIND, opts.presolve ? CPX_ON : CPX_OFF);

  if (opts.scaling.has_value()) {
    int scaind = 0;
    switch (*opts.scaling) {
      case SolverScaling::none:
        scaind = -1;
        break;
      case SolverScaling::automatic:
      // Resolved by LinearInterface before it reaches a backend; as a
      // value it means the solver default.
      case SolverScaling::auto_equilibrated:
      case SolverScaling::auto_equilibrated_with_cuts:
        scaind = 0;
        break;
      case SolverScaling::aggressive:
        scaind = 1;
        break;
    }
    CPXsetintparam(env, CPX_PARAM_SCAIND, scaind);
  }

  if (const auto oeps = opts.optimal_eps; oeps && *oeps > 0) {
    CPXsetdblparam(env, CPX_PARAM_EPOPT, *oeps);
  }
  if (const auto feps = opts.feasible_eps; feps && *feps > 0) {
    CPXsetdblparam(env, CPX_PARAM_EPRHS, *feps);
  }
  // Target relative MIP optimality gap (CPLEX `CPX_PARAM_EPGAP`).
  // Continuous LPs ignore the parameter so we can apply it
  // unconditionally.  An explicit zero is applied too: it turns the
  // relative test off for a run that stops on `mip_gap_abs`; ignored, it
  // left the 1 % of a bundled `cplex.prm` in force.  Apply BEFORE the algorithm
  // switch so a barrier override does not silently drop it.
  if (const auto gap = opts.mip_gap; gap && *gap >= 0.0) {
    CPXsetdblparam(env, CPX_PARAM_EPGAP, *gap);
  }
  // Target ABSOLUTE MIP optimality gap (CPLEX `CPX_PARAM_EPAGAP`).
  // Unlike the relative EPGAP, the absolute gap is invariant to a constant
  // objective offset (e.g. an FCF cost-to-go folded in via
  // `add_obj_constant`), so it stays meaningful when the objective carries
  // a large baseline.  Value is in the solver's (scale_objective-scaled)
  // objective units: LinearInterface divides the user's physical value
  // by `scale_objective` before `apply_options`.  The bundled
  // `cplex.prm` may also set
  // `CPXPARAM_MIP_Tolerances_AbsMIPGap`, which overrides this.
  if (const auto gap_abs = opts.mip_gap_abs; gap_abs && *gap_abs >= 0.0) {
    CPXsetdblparam(env, CPX_PARAM_EPAGAP, *gap_abs);
  }
  // MIP integrality tolerance (`CPX_PARAM_EPINT`, default 1e-5, range
  // [0, 0.5]): a big-M row leaks `M · EPINT` (#1167).
  if (const auto eps_int = opts.integrality_tolerance;
      eps_int && *eps_int >= 0.0)
  {
    CPXsetdblparam(env, CPX_PARAM_EPINT, std::min(*eps_int, 0.5));
  }
  if (const auto sols = opts.mip_solution_limit; sols && *sols > 0) {
    CPXsetlongparam(env, CPX_PARAM_INTSOLLIM, *sols);
  }
  if (const auto tl = opts.time_limit; tl && *tl > 0.0) {
    CPXsetdblparam(env, CPX_PARAM_TILIM, *tl);
  }

  // Only touch CPX_PARAM_MEMORYEMPHASIS when the user explicitly set
  // SolverOptions::memory_emphasis — otherwise leave CPLEX's own default.
  if (const auto me = opts.memory_emphasis; me.has_value()) {
    CPXsetintparam(env, CPX_PARAM_MEMORYEMPHASIS, *me ? CPX_ON : CPX_OFF);
  }

  {
    switch (opts.algorithm) {
      case LPAlgo::default_algo:
        // No explicit algorithm preference.  Reached only by solves that
        // bypass LinearInterface: LinearInterface lays the user options on
        // top of optimal_options(), whose algorithm is barrier, so a
        // monolithic or SDDP LP never arrives here with default_algo.  A
        // ``.prm`` read above may have pinned LPMethod — leave that in place.
        // But with NO ``.prm`` we must still set CPLEX's automatic explicitly:
        // this env is frequently REUSED / cloned across solves, so an
        // unconditional skip would let it inherit a residual LPMethod from a
        // prior solve (a dual/barrier leftover), which shifted a large case's
        // otherwise deterministic ticks and is non-reproducible.
        if (!opts.param_file.has_value() || opts.param_file->empty()) {
          CPXsetintparam(env, CPX_PARAM_LPMETHOD, CPX_ALG_AUTOMATIC);
        }
        break;
      case LPAlgo::primal:
        CPXsetintparam(env, CPX_PARAM_LPMETHOD, CPX_ALG_PRIMAL);
        break;
      case LPAlgo::dual:
        CPXsetintparam(env, CPX_PARAM_LPMETHOD, CPX_ALG_DUAL);
        break;
      case LPAlgo::barrier:
        CPXsetintparam(env, CPX_PARAM_LPMETHOD, CPX_ALG_BARRIER);
        if (const auto beps = opts.barrier_eps; beps && *beps > 0) {
          CPXsetdblparam(env, CPX_PARAM_BAREPCOMP, *beps);
        }
        break;
      case LPAlgo::automatic:
        // Explicit request for CPLEX's own automatic choice (LPMethod 0):
        // written after the .prm like every typed algorithm, so it wins
        // over a .prm LPMethod and over the backend-optimal barrier.
        CPXsetintparam(env, CPX_PARAM_LPMETHOD, CPX_ALG_AUTOMATIC);
        if (const auto beps = opts.barrier_eps; beps && *beps > 0) {
          CPXsetdblparam(env, CPX_PARAM_BAREPCOMP, *beps);
        }
        break;
      case LPAlgo::last_algo:
        break;
    }

    // MIP root-relaxation algorithm (`mip_lp_algorithm`).  Only when set:
    // unset keeps whatever the .prm / CPLEX default says.
    if (opts.mip_lp_algorithm.has_value()) {
      int start_alg = CPX_ALG_AUTOMATIC;
      switch (*opts.mip_lp_algorithm) {
        case LPAlgo::primal:
          start_alg = CPX_ALG_PRIMAL;
          break;
        case LPAlgo::dual:
          start_alg = CPX_ALG_DUAL;
          break;
        case LPAlgo::barrier:
          start_alg = CPX_ALG_BARRIER;
          break;
        case LPAlgo::default_algo:
        case LPAlgo::automatic:
        case LPAlgo::last_algo:
          break;
      }
      CPXsetintparam(env, CPX_PARAM_STARTALG, start_alg);
    }

    // Crossover control needs TWO CPLEX parameters working together:
    //
    //   1. CPX_PARAM_SOLUTIONTYPE decides WHETHER to cross over.  NONBASIC
    //      keeps the barrier's interior point (no crossover); AUTO lets CPLEX
    //      cross over to a basic/vertex solution.  The obvious-looking
    //      `CPX_PARAM_BARCROSSALG = CPX_ALG_NONE (-1)` does NOT disable
    //      crossover — per the CPLEX docs that value is DEPRECATED and
    //      `CPXsetintparam` rejects it with `CPXERR_PARAM_TOO_SMALL` (rc
    //      1014), leaving BarCrossAlg at its default 0.  SolutionType is the
    //      supported switch — `CrossoverMode::none` maps here.
    //
    //   2. CPX_PARAM_BARCROSSALG decides WHICH crossover runs WHEN one is
    //      performed: automatic(0) / primal(1) / dual(2).  Set every solve
    //      because the env is reused / cloned and could otherwise inherit a
    //      stale value; irrelevant when crossover is off (SolutionType=NONBASIC
    //      skips crossover, so BarCrossAlg never runs).
    //
    // SolutionType applies to LP/QP; CPLEX ignores it for problems that need
    // a basic solution, so it is safe to set before CPXlpopt or CPXmipopt.
    const bool no_crossover = opts.crossover == CrossoverMode::none;
    CPXsetintparam(env,
                   CPX_PARAM_SOLUTIONTYPE,
                   no_crossover ? CPX_NONBASIC_SOLN : CPX_AUTO_SOLN);
    int barcross = CPX_ALG_AUTOMATIC;
    switch (opts.crossover) {
      case CrossoverMode::primal:
        barcross = CPX_ALG_PRIMAL;
        break;
      case CrossoverMode::dual:
        barcross = CPX_ALG_DUAL;
        break;
      case CrossoverMode::automatic:
      case CrossoverMode::none:
        barcross = CPX_ALG_AUTOMATIC;
        break;
    }
    CPXsetintparam(env, CPX_PARAM_BARCROSSALG, barcross);
  }

  // SCRIND is intentionally NOT toggled here.  The screen-indicator is
  // owned by `apply_log_filename_to_env` (which turns it on only when
  // both `log_level > 0` AND a filename is set) and by the
  // `CplexEnvLp()` ctor (which forces it off as the silent default).
  // Toggling SCRIND on here based on `log_level` alone is the path
  // that lets CPLEX fall back to `./cplex.log` (and `clone1.log` /
  // `clone2.log` after `CPXcloneprob`) in the cwd of any caller that
  // bumps log_level without configuring a destination.

  // Dual simplex pricing (`dual_pricing`).  Typed field: after the main
  // .prm, before the warm sibling (which still wins for the keys it
  // lists).  Unset with a .prm: CPXsetdefaults + the file above already
  // set DGradient.  Unset without a .prm: write CPLEX's default so a
  // reused env never keeps a previous bundle's rule (same value as a
  // fresh env, so the solve is unchanged).
  if (opts.dual_pricing.has_value()) {
    CPXsetintparam(
        env, CPX_PARAM_DPRIIND, cplex_dual_pricing(*opts.dual_pricing));
  } else if (!opts.param_file.has_value() || opts.param_file->empty()) {
    CPXsetintparam(env, CPX_PARAM_DPRIIND, CPX_DPRIIND_AUTO);
  }

  // Advanced (warm) basis start — applied LAST (after the main .prm) via
  // the shared helper, so it wins over any LPMethod the .prm pins (the
  // bundled cplex.prm forces barrier, which cannot warm-start).  Reuses
  // the basis resident on this problem object after a column-bound change.
  if (opts.advanced_basis) {
    apply_cplex_warmstart(env, opts);
  } else if (opts.force_barrier_crossover) {
    // Cold-canonical anchor (no basis to warm-start): force barrier + primal
    // crossover AFTER the .prm so it wins over a pinned LPMethod (e.g. the
    // bundled cplex.prm forces dual simplex).  Produces a deterministic vertex
    // basis fast — the SDDP coordinated-seed scheme's first-aperture solve.
    CPXsetintparam(env, CPX_PARAM_LPMETHOD, CPX_ALG_BARRIER);
    CPXsetintparam(env, CPX_PARAM_BARCROSSALG, CPX_ALG_PRIMAL);
    // A FORCED crossover crosses over whatever `crossover` says: an
    // inherited `crossover = none` (e.g. a case's
    // `mip_start.relax.solver_options.crossover`, copied into the verify
    // LP's options) wrote SolutionType NONBASIC above, which silently
    // skipped the crossover (`dive.verify_crossover` without effect).
    CPXsetintparam(env, CPX_PARAM_SOLUTIONTYPE, CPX_AUTO_SOLN);
  }
}

/// Enable CPLEX file logging with the provided basename + level.  When
/// level==0 or filename is empty, nothing is written — CPLEX stays silent
/// and no cplex.log is created.
void apply_log_filename_to_env(cpxenv* env,
                               const std::string& filename,
                               int level)
{
  if (level > 0 && !filename.empty()) {
    const auto log_path = std::format("{}.log", filename);
    CPXsetlogfilename(env, log_path.c_str(), "a");
    CPXsetintparam(env, CPX_PARAM_SCRIND, CPX_ON);
  }
}

}  // namespace

// ============================================================
// CplexEnvLp — RAII for a CPLEX environment + problem pair.
// Its ctor is the single point where a fresh env+lp is opened,
// configured, and named; its dtor releases every byte CPLEX
// allocated for that pair.
// ============================================================

CplexEnvLp::CplexEnvLp()
{
  int status = 0;
  m_env_ = CPXopenCPLEX(&status);
  if (m_env_ == nullptr) {
    gtopt::log_and_throw(
        std::format("CPLEX: CPXopenCPLEX failed with status {}", status));
  }
  // Silent by default: no screen output, no log file.  Callers must
  // explicitly opt in via SolverOptions::log_level or set_log_filename().
  CPXsetintparam(m_env_, CPX_PARAM_SCRIND, CPX_OFF);
  // Suppress CPLEX's automatic per-clone log files (clone1.log,
  // clone2.log, ...) that `CPXcloneprob` would otherwise drop into the
  // process cwd whenever SCRIND happens to be on without a configured
  // logfile.  -1 = clone log disabled.
  CPXsetintparam(m_env_, CPX_PARAM_CLONELOG, -1);
  // Signal manager: CPLEX polls the host's interrupt word during every
  // optimisation and returns CPX_STAT_ABORT_USER / CPXMIP_ABORT_FEAS
  // (incumbent kept) once it is non-zero.  The word only turns non-zero
  // on a stop request during an interruptible (monolithic) solve.
  if (int* word =
          gtopt::plugin_interrupt_slot().load(std::memory_order_acquire);
      word != nullptr)
  {
    (void)CPXsetterminate(m_env_, word);
  }

  m_lp_ = CPXcreateprob(m_env_, &status, "gtopt");
  if (m_lp_ == nullptr) {
    CPXcloseCPLEX(&m_env_);
    gtopt::log_and_throw(
        std::format("CPLEX: CPXcreateprob failed with status {}", status));
  }
}

CplexEnvLp::CplexEnvLp(const CplexPrep& prep)
    : CplexEnvLp()
{
  if (prep.options.has_value()) {
    apply_options_to_env(m_env_, *prep.options);
  }
  apply_log_filename_to_env(m_env_, prep.log_filename, prep.log_level);
  if (!prep.prob_name.empty()) {
    CPXchgprobname(m_env_, m_lp_, prep.prob_name.c_str());
  }
}

CplexEnvLp::~CplexEnvLp()
{
  if (m_lp_ != nullptr) {
    CPXfreeprob(m_env_, &m_lp_);
  }
  if (m_env_ != nullptr) {
    CPXcloseCPLEX(&m_env_);
  }
}

CplexEnvLp::CplexEnvLp(CplexEnvLp&& other) noexcept
    : m_env_(std::exchange(other.m_env_, nullptr))
    , m_lp_(std::exchange(other.m_lp_, nullptr))
{
}

CplexEnvLp& CplexEnvLp::operator=(CplexEnvLp&& other) noexcept
{
  if (this != &other) {
    if (m_lp_ != nullptr) {
      CPXfreeprob(m_env_, &m_lp_);
    }
    if (m_env_ != nullptr) {
      CPXcloseCPLEX(&m_env_);
    }
    m_env_ = std::exchange(other.m_env_, nullptr);
    m_lp_ = std::exchange(other.m_lp_, nullptr);
  }
  return *this;
}

void CplexEnvLp::reset_lp(cpxlp* new_lp) noexcept
{
  if (m_lp_ != nullptr) {
    CPXfreeprob(m_env_, &m_lp_);
  }
  m_lp_ = new_lp;
}

// ============================================================
// CplexSolverBackend
// ============================================================

CplexSolverBackend::CplexSolverBackend() = default;
CplexSolverBackend::~CplexSolverBackend() = default;

namespace
{
/// Process-wide env / parameter bookkeeping of the CPLEX plugin: every
/// clone, low_memory reload and `load_problem` opens a fresh env, which
/// pays CPXopenCPLEX + the full parameter application (the `.prm` text is
/// parsed once per process, `cached_cplex_params`).  Reported every
/// `kReportEvery` envs when `GTOPT_CPLEX_PARAM_STATS` is set.
struct CplexProcessStats
{
  std::atomic<std::uint64_t> envs {0};
  std::atomic<std::uint64_t> applies {0};
  std::atomic<std::uint64_t> resets {0};
  std::atomic<double> env_seconds {0.0};
  std::atomic<double> apply_seconds {0.0};
};

CplexProcessStats& cplex_process_stats() noexcept
{
  static CplexProcessStats stats;
  return stats;
}

void note_cplex_param_apply(double seconds, bool reset) noexcept
{
  auto& st = cplex_process_stats();
  st.applies.fetch_add(1, std::memory_order_relaxed);
  if (reset) {
    st.resets.fetch_add(1, std::memory_order_relaxed);
  }
  st.apply_seconds.fetch_add(seconds, std::memory_order_relaxed);
}

void note_cplex_env_open(double seconds)
{
  constexpr std::uint64_t kReportEvery = 500;
  static const bool report = std::getenv("GTOPT_CPLEX_PARAM_STATS") != nullptr;
  auto& st = cplex_process_stats();
  st.env_seconds.fetch_add(seconds, std::memory_order_relaxed);
  const auto n = st.envs.fetch_add(1, std::memory_order_relaxed) + 1;
  if (report && n % kReportEvery == 0) {
    SPDLOG_INFO(
        "CPLEX param stats: {} envs opened ({:.3f} s, {:.3f} ms each, "
        "params included), {} param applies on live envs ({} resets, "
        "{:.3f} s)",
        n,
        st.env_seconds.load(std::memory_order_relaxed),
        1e3 * st.env_seconds.load(std::memory_order_relaxed)
            / static_cast<double>(n),
        st.applies.load(std::memory_order_relaxed),
        st.resets.load(std::memory_order_relaxed),
        st.apply_seconds.load(std::memory_order_relaxed));
  }
}
}  // namespace

void CplexSolverBackend::reset_env_lp()
{
  const auto t0 = std::chrono::steady_clock::now();
  m_env_lp_ = CplexEnvLp {m_prep_};
  // The ctor applied `*m_prep_.options` to the fresh env.
  m_env_options_current_ = m_prep_.options.has_value();
  note_cplex_env_open(
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count());
}

std::string_view CplexSolverBackend::solver_name() const noexcept
{
  return "cplex";
}

std::string CplexSolverBackend::solver_version() const
{
  // CPX_VERSION format: VVRRMMFF (e.g. 22010100 → 22.1.1)
  constexpr int ver = CPX_VERSION;
  return std::format(
      "{}.{}.{}", ver / 1000000, (ver / 10000) % 100, (ver / 100) % 100);
}

double CplexSolverBackend::plugin_infinity() noexcept
{
  return CPX_INFBOUND;
}

double CplexSolverBackend::infinity() const noexcept
{
  return plugin_infinity();
}

bool CplexSolverBackend::supports_mip() const noexcept
{
  return true;
}

void CplexSolverBackend::set_prob_name(const std::string& name)
{
  m_prep_.prob_name = name;
  CPXchgprobname(m_env_lp_.env(), m_env_lp_.lp(), name.c_str());
}

std::string CplexSolverBackend::get_prob_name() const
{
  std::array<char, 256> buf {};
  int surplus = 0;
  if (CPXgetprobname(m_env_lp_.env(),
                     m_env_lp_.lp(),
                     buf.data(),
                     static_cast<int>(buf.size()),
                     &surplus)
      == 0)
  {
    return {buf.data()};
  }
  return {};
}

void CplexSolverBackend::load_problem(int ncols,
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
  clear_fixed_mip();
  m_fixed_sos_cols_.clear();
  invalidate_problem_data();
  m_solve_status_ = 0;

  // Cycle the entire CPLEX env+lp pair so every byte of per-LP state that
  // CPLEX allocated for the previous problem is released.  The new pair
  // is re-prepared (options, log filename, prob name) via m_prep_ inside
  // CplexEnvLp's constructor — one centralized place for env/lp setup.
  reset_env_lp();
  restore_session_state();

  if (ncols == 0 && nrows == 0) {
    return;
  }

  int status = 0;

  // Convert row bounds to CPLEX sense/rhs/range
  std::vector<char> sense(static_cast<size_t>(nrows));
  std::vector<double> rhs(static_cast<size_t>(nrows));
  std::vector<double> range(static_cast<size_t>(nrows));
  const auto cpx_inf = CPX_INFBOUND;

  for (int i = 0; i < nrows; ++i) {
    const auto idx = static_cast<size_t>(i);
    bounds_to_cplex(
        rowlb[i], rowub[i], cpx_inf, sense[idx], rhs[idx], range[idx]);
  }

  // CPLEX requires sorted row indices within each column (CSC format).
  // `LinearProblem::flatten()` already produces sorted output: its
  // outer loop iterates rows in ascending `RowIndex` order, and the
  // per-column write cursor `colpos[c]` appends each entry as the
  // outer loop visits row r — so each column's `matind` slice is
  // automatically ascending in row index.
  //
  // Fast path: trust the caller and pass the buffers through to
  // `CPXcopylp` directly with NO copy, NO sort.  Saves on every
  // reconstruct under `LowMemoryMode::compress`:
  //   * 2 vector copies of the full matind/matval buffers
  //     (32k × (4+8) bytes ≈ 380 KB on the large hydrothermal case).
  //   * Per-column allocation of `perm` / `temp_ind` / `temp_val`
  //     (3 small vectors × ~half of all cols ≈ 38k allocs per
  //     call on the large hydrothermal case), and the sort within each column.
  //
  // Defensive path: a `GTOPT_CPLEX_VERIFY_MATIND_SORTED=1` env var
  // re-enables a debug-only verification pass that walks every
  // column and asserts ascending row indices.  Use this on a new
  // backend or after a flatten refactor to confirm the invariant
  // before relying on the fast path.
  const auto nnz =
      (ncols > 0) ? static_cast<size_t>(matbeg[ncols]) : size_t {0};

  if (const auto* verify = std::getenv("GTOPT_CPLEX_VERIFY_MATIND_SORTED");
      verify != nullptr && *verify == '1' && matind != nullptr)
  {
    for (int col = 0; col < ncols; ++col) {
      const auto begin = static_cast<size_t>(matbeg[col]);
      const auto end =
          (col + 1 < ncols) ? static_cast<size_t>(matbeg[col + 1]) : nnz;
      for (auto k = begin + 1; k < end; ++k) {
        if (matind[k] < matind[k - 1]) {
          gtopt::log_and_throw(
              std::format("CPLEX: matind not sorted within column {} "
                          "(matind[{}]={} < matind[{}]={})",
                          col,
                          k,
                          matind[k],
                          k - 1,
                          matind[k - 1]));
        }
      }
    }
  }

  // CPLEX requires all pointers to be non-null, even for zero-element
  // matrices.  Provide safe defaults when the caller passes nullptr —
  // but only allocate the fallback buffer for the pointer that is
  // actually missing, since in production every `load_problem` caller
  // hands over real arrays for all six and unconditional allocations
  // were pure waste (≈6 × ncols × 8 B per call).
  const auto ncols_sz = static_cast<size_t>(ncols);

  std::vector<int> buf_matbeg;
  std::array<int, 1> buf_matind {0};
  std::array<double, 1> buf_matval {0.0};
  std::vector<double> buf_obj;
  std::vector<double> buf_collb;
  std::vector<double> buf_colub;

  const int* safe_matbeg = matbeg;
  if (safe_matbeg == nullptr) {
    buf_matbeg.assign(ncols_sz + 1, 0);
    safe_matbeg = buf_matbeg.data();
  }
  const int* safe_matind =
      (matind != nullptr && nnz > 0) ? matind : buf_matind.data();
  const double* safe_matval =
      (matval != nullptr && nnz > 0) ? matval : buf_matval.data();
  const double* safe_obj = obj;
  if (safe_obj == nullptr) {
    buf_obj.assign(ncols_sz, 0.0);
    safe_obj = buf_obj.data();
  }
  const double* safe_collb = collb;
  if (safe_collb == nullptr) {
    buf_collb.assign(ncols_sz, 0.0);
    safe_collb = buf_collb.data();
  }
  const double* safe_colub = colub;
  if (safe_colub == nullptr) {
    buf_colub.assign(ncols_sz, 0.0);
    safe_colub = buf_colub.data();
  }

  // Compute matcnt from matbeg differences (CPLEX 22.1 requires it).
  std::vector<int> matcnt(ncols_sz, 0);
  for (int c = 0; c < ncols; ++c) {
    matcnt[static_cast<size_t>(c)] = safe_matbeg[c + 1] - safe_matbeg[c];
  }

  // CPLEX expects column-sparse format via CPXcopylp
  status = CPXcopylp(m_env_lp_.env(),
                     m_env_lp_.lp(),
                     ncols,
                     nrows,
                     CPX_MIN,  // minimization
                     safe_obj,
                     rhs.data(),
                     sense.data(),
                     safe_matbeg,
                     matcnt.data(),
                     safe_matind,
                     safe_matval,
                     safe_collb,
                     safe_colub,
                     range.data());

  if (status != 0) {
    gtopt::log_and_throw(
        std::format("CPLEX: CPXcopylp failed with status {}", status));
  }

  // CPXcopylp resets the objective offset to 0 — re-establish the stored
  // native offset so a reload (compress reconstruct) keeps it.  The
  // LinearInterface also calls set_obj_offset right after load, so this is
  // belt-and-suspenders; harmless when m_obj_offset_ == 0.
  if (m_obj_offset_ != 0.0) {
    CPXchgobjoffset(m_env_lp_.env(), m_env_lp_.lp(), m_obj_offset_);
  }
}

int CplexSolverBackend::get_num_cols() const
{
  return CPXgetnumcols(m_env_lp_.env(), m_env_lp_.lp());
}

int CplexSolverBackend::get_num_rows() const
{
  return CPXgetnumrows(m_env_lp_.env(), m_env_lp_.lp());
}

void CplexSolverBackend::add_col(double lb, double ub, double obj)
{
  leave_fixed_view();
  invalidate_problem_data();
  const int matbeg = 0;
  CPXaddcols(m_env_lp_.env(),
             m_env_lp_.lp(),
             1,
             0,
             &obj,
             &matbeg,
             nullptr,
             nullptr,
             &lb,
             &ub,
             nullptr);
}

void CplexSolverBackend::add_cols(int num_cols,
                                  const int* colbeg,
                                  const int* colind,
                                  const double* colval,
                                  const double* collb,
                                  const double* colub,
                                  const double* colobj)
{
  leave_fixed_view();
  invalidate_problem_data();

  if (num_cols == 0) {
    return;
  }

  // CPXaddcols takes the CSC format directly: ccnt, nzcnt, obj, cmatbeg,
  // cmatind, cmatval, lb, ub.  Single call replaces what would be N
  // per-column CPXaddcols invocations — each of those reallocates the
  // internal column metadata array, so the bulk path is materially
  // faster on cold-start LPs with thousands of columns.
  const int nzcnt = colbeg[num_cols];
  const int status = CPXaddcols(m_env_lp_.env(),
                                m_env_lp_.lp(),
                                num_cols,
                                nzcnt,
                                colobj,
                                colbeg,
                                colind,
                                colval,
                                collb,
                                colub,
                                nullptr);
  if (status != 0) {
    gtopt::log_and_throw(
        std::format("CPLEX: CPXaddcols failed with status {}", status));
  }
}

void CplexSolverBackend::set_col_lower(int index, double value)
{
  leave_fixed_view();
  invalidate_problem_data();
  const char bound_type = 'L';
  CPXchgbds(m_env_lp_.env(), m_env_lp_.lp(), 1, &index, &bound_type, &value);
}

void CplexSolverBackend::set_col_upper(int index, double value)
{
  leave_fixed_view();
  invalidate_problem_data();
  const char bound_type = 'U';
  CPXchgbds(m_env_lp_.env(), m_env_lp_.lp(), 1, &index, &bound_type, &value);
}

void CplexSolverBackend::set_obj_coeff(int index, double value)
{
  leave_fixed_view();
  invalidate_problem_data();
  CPXchgobj(m_env_lp_.env(), m_env_lp_.lp(), 1, &index, &value);
}

void CplexSolverBackend::set_obj_coeffs(const double* values, int num_cols)
{
  // CPXchgobj takes parallel `indices` and `values` arrays; there is no
  // "set all" form.  Build {0, 1, …, num_cols-1} once and dispatch a
  // single bulk call.  Use `std::iota` for clarity; the allocation is
  // amortised across `num_cols` per-element bookkeeping events that the
  // loop variant would have triggered.
  leave_fixed_view();
  invalidate_problem_data();
  if (num_cols <= 0) {
    return;
  }
  std::vector<int> indices(static_cast<size_t>(num_cols));
  std::ranges::iota(indices, 0);
  CPXchgobj(m_env_lp_.env(), m_env_lp_.lp(), num_cols, indices.data(), values);
}

void CplexSolverBackend::set_obj_offset(double raw_offset) noexcept
{
  // ABSOLUTE set.  Store for re-application after any CPXcopylp (load_problem)
  // and for clone(), then push to CPLEX now.  CPXchgobjoffset makes CPLEX add
  // `raw_offset` to every reported objective, so the MIP relative-gap is
  // computed against the true objective rather than a near-zero residual.
  m_obj_offset_ = raw_offset;
  if (m_env_lp_.lp() != nullptr) {
    try {
      leave_fixed_view();
    } catch (const std::exception& e) {
      // noexcept: spdlog may throw while formatting, plain stdio does not.
      std::ignore = std::fputs("CplexSolverBackend::set_obj_offset: ", stderr);
      std::ignore = std::fputs(e.what(), stderr);
      std::ignore = std::fputs("\n", stderr);
    } catch (...) {
      std::ignore = std::fputs(
          "CplexSolverBackend::set_obj_offset: unknown error\n", stderr);
    }
    invalidate_problem_data();
    CPXchgobjoffset(m_env_lp_.env(), m_env_lp_.lp(), raw_offset);
  }
}

void CplexSolverBackend::set_col_bounds_bulk(int num,
                                             const int* indices,
                                             const char* lu,
                                             const double* values)
{
  // CPXchgbds accepts parallel `(indices, lu, bd)` arrays in one call.
  // The 'B' (both) case is expanded into one 'L' + one 'U' pair because
  // CPXchgbds doesn't accept 'B' directly — it interprets each row of
  // `lu` as a single side selector.  For chunks with no 'B' entries
  // (the typical aperture pending-bound replay path) the values arrays
  // are forwarded verbatim, costing one CPXchgbds dispatch instead of
  // N virtual calls.
  leave_fixed_view();
  invalidate_problem_data();
  if (num <= 0) {
    return;
  }
  // Fast path: no 'B' (both-sides) entries — forward parallel arrays
  // unchanged.  Single allocation-free CPXchgbds dispatch.
  bool has_both = false;
  for (int i = 0; i < num; ++i) {
    if (lu[i] == 'B') {
      has_both = true;
      break;
    }
  }
  if (!has_both) {
    CPXchgbds(m_env_lp_.env(), m_env_lp_.lp(), num, indices, lu, values);
    return;
  }
  // Expand 'B' into 'L'+'U' pairs.  Worst case the expanded vectors are
  // 2× the input; reserve up front to skip reallocations.
  std::vector<int> idx;
  std::vector<char> sides;
  std::vector<double> vals;
  idx.reserve(static_cast<size_t>(num) * 2U);
  sides.reserve(static_cast<size_t>(num) * 2U);
  vals.reserve(static_cast<size_t>(num) * 2U);
  for (int i = 0; i < num; ++i) {
    const char c = lu[i];
    if (c == 'B') {
      idx.push_back(indices[i]);
      sides.push_back('L');
      vals.push_back(values[i]);
      idx.push_back(indices[i]);
      sides.push_back('U');
      vals.push_back(values[i]);
    } else {
      idx.push_back(indices[i]);
      sides.push_back(c);
      vals.push_back(values[i]);
    }
  }
  CPXchgbds(m_env_lp_.env(),
            m_env_lp_.lp(),
            static_cast<int>(idx.size()),
            idx.data(),
            sides.data(),
            vals.data());
}

void CplexSolverBackend::add_row(int num_elements,
                                 const int* columns,
                                 const double* elements,
                                 double rowlb,
                                 double rowub)
{
  leave_fixed_view();
  invalidate_row_data();

  char sense {};
  double rhs {};
  double range {};
  bounds_to_cplex(rowlb, rowub, CPX_INFBOUND, sense, rhs, range);

  const int rmatbeg = 0;
  int status = CPXaddrows(m_env_lp_.env(),
                          m_env_lp_.lp(),
                          0,
                          1,
                          num_elements,
                          &rhs,
                          &sense,
                          &rmatbeg,
                          columns,
                          elements,
                          nullptr,
                          nullptr);
  if (status != 0) {
    gtopt::log_and_throw(
        std::format("CPLEX: CPXaddrows failed with status {}", status));
  }

  // Set range value for ranged rows
  if (sense == 'R' && std::abs(range) > 1e-20) {
    const int row_idx = CPXgetnumrows(m_env_lp_.env(), m_env_lp_.lp()) - 1;
    CPXchgrngval(m_env_lp_.env(), m_env_lp_.lp(), 1, &row_idx, &range);
  }
}

void CplexSolverBackend::add_rows(int num_rows,
                                  const int* rowbeg,
                                  const int* rowind,
                                  const double* rowval,
                                  const double* rowlb,
                                  const double* rowub)
{
  leave_fixed_view();
  invalidate_row_data();

  // Convert lb/ub bounds to CPLEX sense/rhs/range vectors
  std::vector<char> senses(static_cast<size_t>(num_rows));
  std::vector<double> rhs_vec(static_cast<size_t>(num_rows));
  std::vector<double> range_vec(static_cast<size_t>(num_rows));

  for (int r = 0; r < num_rows; ++r) {
    bounds_to_cplex(
        rowlb[r], rowub[r], CPX_INFBOUND, senses[r], rhs_vec[r], range_vec[r]);
  }

  int status = CPXaddrows(m_env_lp_.env(),
                          m_env_lp_.lp(),
                          0,
                          num_rows,
                          rowbeg[num_rows],
                          rhs_vec.data(),
                          senses.data(),
                          rowbeg,
                          rowind,
                          rowval,
                          nullptr,
                          nullptr);
  if (status != 0) {
    gtopt::log_and_throw(
        std::format("CPLEX: CPXaddrows failed with status {}", status));
  }

  // Set range values for ranged rows
  const int first_new_row =
      CPXgetnumrows(m_env_lp_.env(), m_env_lp_.lp()) - num_rows;
  for (int r = 0; r < num_rows; ++r) {
    if (senses[r] == 'R' && std::abs(range_vec[r]) > 1e-20) {
      const int row_idx = first_new_row + r;
      CPXchgrngval(m_env_lp_.env(), m_env_lp_.lp(), 1, &row_idx, &range_vec[r]);
    }
  }
}

void CplexSolverBackend::set_row_lower(int index, double value)
{
  leave_fixed_view();
  invalidate_problem_data();

  // Get current row upper bound to recompute sense/rhs/range
  char old_sense {};
  double old_rhs {};
  double old_range {};
  CPXgetrowinfeas(m_env_lp_.env(),
                  m_env_lp_.lp(),
                  nullptr,
                  nullptr,
                  0,
                  0);  // ensure internal state
  CPXgetsense(m_env_lp_.env(), m_env_lp_.lp(), &old_sense, index, index);
  CPXgetrhs(m_env_lp_.env(), m_env_lp_.lp(), &old_rhs, index, index);
  CPXgetrngval(m_env_lp_.env(), m_env_lp_.lp(), &old_range, index, index);

  const double old_ub =
      cplex_row_ub(old_sense, old_rhs, old_range, CPX_INFBOUND);

  char new_sense {};
  double new_rhs {};
  double new_range {};
  bounds_to_cplex(value, old_ub, CPX_INFBOUND, new_sense, new_rhs, new_range);

  CPXchgsense(m_env_lp_.env(), m_env_lp_.lp(), 1, &index, &new_sense);
  CPXchgrhs(m_env_lp_.env(), m_env_lp_.lp(), 1, &index, &new_rhs);
  CPXchgrngval(m_env_lp_.env(), m_env_lp_.lp(), 1, &index, &new_range);
}

void CplexSolverBackend::set_row_upper(int index, double value)
{
  leave_fixed_view();
  invalidate_problem_data();

  char old_sense {};
  double old_rhs {};
  double old_range {};
  CPXgetsense(m_env_lp_.env(), m_env_lp_.lp(), &old_sense, index, index);
  CPXgetrhs(m_env_lp_.env(), m_env_lp_.lp(), &old_rhs, index, index);
  CPXgetrngval(m_env_lp_.env(), m_env_lp_.lp(), &old_range, index, index);

  const double old_lb =
      cplex_row_lb(old_sense, old_rhs, old_range, CPX_INFBOUND);

  char new_sense {};
  double new_rhs {};
  double new_range {};
  bounds_to_cplex(old_lb, value, CPX_INFBOUND, new_sense, new_rhs, new_range);

  CPXchgsense(m_env_lp_.env(), m_env_lp_.lp(), 1, &index, &new_sense);
  CPXchgrhs(m_env_lp_.env(), m_env_lp_.lp(), 1, &index, &new_rhs);
  CPXchgrngval(m_env_lp_.env(), m_env_lp_.lp(), 1, &index, &new_range);
}

void CplexSolverBackend::set_row_bounds(int index, double lb, double ub)
{
  leave_fixed_view();
  invalidate_problem_data();

  char new_sense {};
  double new_rhs {};
  double new_range {};
  bounds_to_cplex(lb, ub, CPX_INFBOUND, new_sense, new_rhs, new_range);

  CPXchgsense(m_env_lp_.env(), m_env_lp_.lp(), 1, &index, &new_sense);
  CPXchgrhs(m_env_lp_.env(), m_env_lp_.lp(), 1, &index, &new_rhs);
  CPXchgrngval(m_env_lp_.env(), m_env_lp_.lp(), 1, &index, &new_range);
}

void CplexSolverBackend::delete_rows(int num, const int* indices)
{
  leave_fixed_view();
  invalidate_problem_data();

  // CPXdelrows expects a sorted range [begin, end].
  // We need to delete individual indices — use CPXdelsetrows with a delstat
  // array.
  const int nrows = CPXgetnumrows(m_env_lp_.env(), m_env_lp_.lp());
  std::vector<int> delstat(static_cast<size_t>(nrows), 0);
  for (int i = 0; i < num; ++i) {
    const auto idx = static_cast<size_t>(indices[i]);
    if (idx < delstat.size()) {
      delstat[idx] = 1;
    }
  }
  CPXdelsetrows(m_env_lp_.env(), m_env_lp_.lp(), delstat.data());
}

double CplexSolverBackend::get_coeff(int row, int col) const
{
  double value = 0.0;
  CPXgetcoef(m_env_lp_.env(), m_env_lp_.lp(), row, col, &value);
  return value;
}

void CplexSolverBackend::get_row_coeffs(int row,
                                        std::vector<int>& cols,
                                        std::vector<double>& vals) const
{
  // First call sizes the row (CPXERR_NEGATIVE_SURPLUS, surplus = -nnz).
  int nzcnt = 0;
  int beg = 0;
  int surplus = 0;
  CPXgetrows(m_env_lp_.env(),
             m_env_lp_.lp(),
             &nzcnt,
             &beg,
             nullptr,
             nullptr,
             0,
             &surplus,
             row,
             row);
  const int space = surplus < 0 ? -surplus : 0;
  cols.assign(static_cast<std::size_t>(space), 0);
  vals.assign(static_cast<std::size_t>(space), 0.0);
  nzcnt = 0;
  if (space > 0) {
    CPXgetrows(m_env_lp_.env(),
               m_env_lp_.lp(),
               &nzcnt,
               &beg,
               cols.data(),
               vals.data(),
               space,
               &surplus,
               row,
               row);
  }
  cols.resize(static_cast<std::size_t>(std::max(nzcnt, 0)));
  vals.resize(static_cast<std::size_t>(std::max(nzcnt, 0)));
}

void CplexSolverBackend::set_coeff(int row, int col, double value)
{
  leave_fixed_view();
  invalidate_problem_data();
  CPXchgcoef(m_env_lp_.env(), m_env_lp_.lp(), row, col, value);
}

bool CplexSolverBackend::supports_set_coeff() const noexcept
{
  return true;
}

void CplexSolverBackend::set_continuous(int index)
{
  leave_fixed_view();
  // If problem is MIP, change column type to continuous
  const int cplex_type = CPXgetprobtype(m_env_lp_.env(), m_env_lp_.lp());
  if (cplex_type == CPXPROB_MILP || cplex_type == CPXPROB_MIQP) {
    const char ctype = CPX_CONTINUOUS;
    CPXchgctype(m_env_lp_.env(), m_env_lp_.lp(), 1, &index, &ctype);
  }
}

void CplexSolverBackend::set_integer(int index)
{
  leave_fixed_view();
  // Promote to MIP if needed
  const int cplex_type = CPXgetprobtype(m_env_lp_.env(), m_env_lp_.lp());
  if (cplex_type != CPXPROB_MILP && cplex_type != CPXPROB_MIQP) {
    CPXchgprobtype(m_env_lp_.env(), m_env_lp_.lp(), CPXPROB_MILP);
  }
  const char ctype = CPX_INTEGER;
  CPXchgctype(m_env_lp_.env(), m_env_lp_.lp(), 1, &index, &ctype);
}

bool CplexSolverBackend::is_continuous(int index) const
{
  const int cplex_type = CPXgetprobtype(m_env_lp_.env(), m_env_lp_.lp());
  if (cplex_type != CPXPROB_MILP && cplex_type != CPXPROB_MIQP) {
    return true;  // All continuous in LP
  }
  char ctype {};
  CPXgetctype(m_env_lp_.env(), m_env_lp_.lp(), &ctype, index, index);
  return ctype == CPX_CONTINUOUS;
}

bool CplexSolverBackend::is_integer(int index) const
{
  return !is_continuous(index);
}

void CplexSolverBackend::add_sos2(std::span<const int> columns)
{
  // SOS2 declaration is a structural mutation — flush every per-call
  // cache the way ``invalidate_problem_data()`` would.  The native
  // ``CPXaddsos`` does not touch the LP matrix itself, but it does
  // change the problem type to MIP if it was pure LP, which the
  // bound/obj caches do depend on.
  if (columns.size() < 2) {
    return;
  }
  leave_fixed_view();
  invalidate_problem_data();

  // CPLEX expects one (sostype, beg, ind, wt) record per call.  We
  // emit a single SOS2 here, so:
  //   numsos = 1, numsosnz = columns.size(), sosbeg = {0}
  //   sostype = "2"  (CPX_TYPE_SOS2)
  //   sosind  = columns (caller-owned, contiguous)
  //   soswt   = {1, 2, …, N}  geometric breakpoint order; gtopt
  //                            does not expose custom weights since
  //                            the LP-side segment widths already
  //                            encode the breakpoint distances.
  const int num_sos = 1;
  const int num_nnz = static_cast<int>(columns.size());
  const int sosbeg = 0;
  const char sostype = CPX_TYPE_SOS2;

  std::vector<double> wt;
  wt.reserve(columns.size());
  for (std::size_t i = 0; i < columns.size(); ++i) {
    wt.push_back(static_cast<double>(i + 1));
  }

  // Promote to MIP if needed — CPXaddsos auto-promotes on most CPLEX
  // versions but we mirror set_integer's defensive flip so the SOS2
  // contract is symmetric with the integer-column contract.
  const int cplex_type = CPXgetprobtype(m_env_lp_.env(), m_env_lp_.lp());
  if (cplex_type != CPXPROB_MILP && cplex_type != CPXPROB_MIQP) {
    CPXchgprobtype(m_env_lp_.env(), m_env_lp_.lp(), CPXPROB_MILP);
  }

  const int rc = CPXaddsos(m_env_lp_.env(),
                           m_env_lp_.lp(),
                           num_sos,
                           num_nnz,
                           &sostype,
                           &sosbeg,
                           columns.data(),
                           wt.data(),
                           nullptr);
  if (rc != 0) {
    std::array<char, CPXMESSAGEBUFSIZE> err_buf {};
    CPXgeterrorstring(m_env_lp_.env(), rc, err_buf.data());
    gtopt::log_and_throw(
        std::format("CplexSolverBackend::add_sos2 CPXaddsos failed "
                    "(rc={}, n={}): {}",
                    rc,
                    num_nnz,
                    err_buf.data()));
  }
}

int CplexSolverBackend::relax_all_integers()
{
  leave_fixed_view();
  // Single-call bulk relaxation: switch the problem type from
  // MILP/MIQP to LP/QP — CPLEX internally flips every integer
  // column to continuous as part of `CPXchgprobtype`, far cheaper
  // than per-column `CPXchgctype` round-trips.  Already-LP
  // problems are a no-op.
  const int cplex_type = CPXgetprobtype(m_env_lp_.env(), m_env_lp_.lp());
  if (cplex_type != CPXPROB_MILP && cplex_type != CPXPROB_MIQP) {
    return 0;  // pure LP / QP — nothing to relax
  }

  // Count integer columns BEFORE the flip — `CPXgetnumint` is O(1)
  // (CPLEX maintains the count internally).  After
  // `CPXchgprobtype(... CPXPROB_LP)` every column is continuous.
  const int int_count = CPXgetnumint(m_env_lp_.env(), m_env_lp_.lp());
  const int bin_count = CPXgetnumbin(m_env_lp_.env(), m_env_lp_.lp());
  const int relaxed = int_count + bin_count;

  // `CPXchgprobtype(... CPXPROB_LP)` also drops every SOS set: save them
  // so `restore_integers` can put them back (see `m_relaxed_sos_`).
  save_sos_sets();

  const int target_type =
      (cplex_type == CPXPROB_MIQP) ? CPXPROB_QP : CPXPROB_LP;
  CPXchgprobtype(m_env_lp_.env(), m_env_lp_.lp(), target_type);
  return relaxed;
}

void CplexSolverBackend::save_sos_sets()
{
  auto* env = m_env_lp_.env();
  auto* lp = m_env_lp_.lp();
  const int numsos = CPXgetnumsos(env, lp);
  if (numsos <= 0) {
    m_relaxed_sos_.reset();
    return;
  }
  // Size query: sosspace = 0 returns CPXERR_NEGATIVE_SURPLUS and the
  // (negated) number of members in `surplus`.
  int numsosnz = 0;
  int surplus = 0;
  (void)CPXgetsos(env,
                  lp,
                  &numsosnz,
                  nullptr,
                  nullptr,
                  nullptr,
                  nullptr,
                  0,
                  &surplus,
                  0,
                  numsos - 1);
  const int space = -surplus;
  SavedSos saved {
      .type = std::vector<char>(static_cast<std::size_t>(numsos)),
      .beg = std::vector<int>(static_cast<std::size_t>(numsos)),
      .ind = std::vector<int>(static_cast<std::size_t>(std::max(space, 0))),
      .wt = std::vector<double>(static_cast<std::size_t>(std::max(space, 0))),
  };
  const int rc = CPXgetsos(env,
                           lp,
                           &numsosnz,
                           saved.type.data(),
                           saved.beg.data(),
                           saved.ind.data(),
                           saved.wt.data(),
                           space,
                           &surplus,
                           0,
                           numsos - 1);
  if (rc != 0) {
    std::array<char, CPXMESSAGEBUFSIZE> err_buf {};
    CPXgeterrorstring(env, rc, err_buf.data());
    gtopt::log_and_throw(
        std::format("CplexSolverBackend::relax_all_integers CPXgetsos failed "
                    "(rc={}, numsos={}): {}",
                    rc,
                    numsos,
                    err_buf.data()));
  }
  saved.ind.resize(static_cast<std::size_t>(numsosnz));
  saved.wt.resize(static_cast<std::size_t>(numsosnz));
  m_relaxed_sos_ = std::move(saved);
}

void CplexSolverBackend::restore_sos_sets()
{
  if (!m_relaxed_sos_.has_value()) {
    return;
  }
  auto saved = std::move(*m_relaxed_sos_);
  m_relaxed_sos_.reset();
  auto* env = m_env_lp_.env();
  auto* lp = m_env_lp_.lp();
  if (CPXgetnumsos(env, lp) > 0) {
    return;  // still present (e.g. a CPLEX version that kept them)
  }
  const int rc = CPXaddsos(env,
                           lp,
                           static_cast<int>(saved.type.size()),
                           static_cast<int>(saved.ind.size()),
                           saved.type.data(),
                           saved.beg.data(),
                           saved.ind.data(),
                           saved.wt.data(),
                           nullptr);
  if (rc != 0) {
    std::array<char, CPXMESSAGEBUFSIZE> err_buf {};
    CPXgeterrorstring(env, rc, err_buf.data());
    gtopt::log_and_throw(
        std::format("CplexSolverBackend::restore_integers CPXaddsos failed "
                    "(rc={}, numsos={}): {}",
                    rc,
                    saved.type.size(),
                    err_buf.data()));
  }
}

int CplexSolverBackend::fix_mip_and_resolve_duals(
    const SolverOptions& opts, const std::span<const int> sos_member_cols)
{
  m_env_options_current_ = false;  // sets ADVIND / LPMETHOD directly
  auto* env = m_env_lp_.env();
  auto* lp = m_env_lp_.lp();

  // 1. Pure LP / QP — nothing to fix; caller's duals are already valid.
  const int cplex_type = CPXgetprobtype(env, lp);
  if (cplex_type != CPXPROB_MILP && cplex_type != CPXPROB_MIQP) {
    return 0;
  }

  // 2. Require an incumbent.  `CPXPROB_FIXEDMILP` needs the MIP to have
  //    found (and stored) an integer-feasible solution; without one there
  //    is nothing to fix and the caller must keep the MIP result.  Any
  //    stop that holds one qualifies — optimal, or a time / node / memory
  //    / solution limit or abort with an incumbent (`CPXMIP_TIME_LIM_FEAS`
  //    and friends): the polish of a non-optimal incumbent is exactly the
  //    same fixed-LP pass (see `has_mip_incumbent`).
  if (!has_mip_incumbent()) {
    return -1;
  }

  // 3. Count the discrete columns BEFORE switching problem type
  //    (`CPXgetnumint` / `CPXgetnumbin` are O(1)).  After the type flip
  //    every column is continuous, so the counts must be read now.
  const int fixed = CPXgetnumint(env, lp) + CPXgetnumbin(env, lp);

  // 3a. Integer incumbent values OFF the integer lattice.  CPLEX accepts
  //     an integer column within `EPINT` (default 1e-5) of an integer, and
  //     `CPXPROB_FIXEDMILP` fixes it at that UNROUNDED value — while the
  //     portable pass (`SolverBackend::fix_mip_and_resolve_duals`) and
  //     `leave_fixed_view` pin `std::round(x)`.  With a big-M row the gap
  //     matters: a LineCommitment KVL disjunction (M = 2·theta_max) at
  //     u = 1 − 1e-5 let a closed 110 kV line carry 2.56 MW off Kirchhoff
  //     (#1167).  Remember the incumbent; step 9 re-solves the
  //     fixed LP at the rounded values when any value is off-lattice.
  constexpr double lattice_tol = 1e-9;
  std::vector<double> incumbent;
  int n_off_lattice = 0;
  double max_off_lattice = 0.0;
  if (fixed > 0) {
    const int nc = CPXgetnumcols(env, lp);
    incumbent.resize(static_cast<std::size_t>(std::max(nc, 0)));
    std::vector<char> ctype(incumbent.size());
    if (nc > 0 && CPXgetx(env, lp, incumbent.data(), 0, nc - 1) == 0
        && CPXgetctype(env, lp, ctype.data(), 0, nc - 1) == 0)
    {
      for (std::size_t c = 0; c < incumbent.size(); ++c) {
        if (ctype[c] != CPX_INTEGER && ctype[c] != CPX_BINARY) {
          continue;
        }
        const double off = std::abs(incumbent[c] - std::round(incumbent[c]));
        if (off > lattice_tol) {
          ++n_off_lattice;
          max_off_lattice = std::max(max_off_lattice, off);
        }
      }
    } else {
      incumbent.clear();  // unreadable: keep the plain FIXEDMILP result
    }
  }

  // 3b. Snapshot the incumbent values of every SOS-member column BEFORE
  //     the type flip.  `CPXPROB_FIXEDMILP` fixes the incumbent's
  //     DISCRETE decisions — the integer/binary columns AND the SOS
  //     support: members at zero in the incumbent are pinned to [0, 0],
  //     while the (at most two, adjacent for SOS2) nonzero members keep
  //     their original bounds so movement within the chosen segment
  //     stays feasible.  That is exactly the committed-solution dual
  //     semantic (duals conditional on the chosen segment pair) —
  //     verified empirically on CPLEX 22.1.1.  A direct `CPXchgbds`
  //     re-pin on the fixed problem is NOT possible: while the
  //     FIXEDMILP view is active every modification routine fails with
  //     CPXERR_NOT_ONE_PROBLEM ("Not a single problem").  So instead of
  //     pinning we VERIFY after the fixed solve that the incumbent's
  //     SOS support survived, and bail to the MIP result if a CPLEX
  //     version ever leaves the support free (an unpinned SOS2 λ ladder
  //     re-inflates line losses to the envelope ceiling under negative
  //     bus-dual pair-sums — see test_fix_integers_sos2_duals.cpp).
  const int ncols = CPXgetnumcols(env, lp);
  std::vector<double> sos_incumbent;
  if (!sos_member_cols.empty() && ncols > 0) {
    std::vector<double> x(static_cast<std::size_t>(ncols));
    if (CPXgetx(env, lp, x.data(), 0, ncols - 1) != 0) {
      return -1;
    }
    sos_incumbent.reserve(sos_member_cols.size());
    for (const int c : sos_member_cols) {
      sos_incumbent.push_back(
          (c >= 0 && c < ncols) ? x[static_cast<std::size_t>(c)] : 0.0);
    }
  }

  // 4. `CPXPROB_FIXEDMILP` fixes every discrete variable to its incumbent
  //    value AND installs the incumbent node's optimal simplex basis.  A
  //    warm simplex off that basis is a handful of pivots — no barrier, no
  //    crossover.  If the conversion fails, no state changed: bail out and
  //    let the caller keep the MIP result.
  const int saved_solve_status = m_solve_status_;
  m_fixed_from_type_ = cplex_type;
  if (CPXchgprobtype(env, lp, CPXPROB_FIXEDMILP) != 0) {
    return -1;
  }

  // Every bail-out AFTER the (in-place) FIXEDMILP flip must NOT leave the
  // live problem as the solved fixed LP: the flip mutates the one live
  // CPLEX object, and under `LowMemoryMode::off` (invariant I6) that live
  // object is the single source of truth for every downstream read
  // (`populate_solution_cache_post_solve`, `get_col_sol_raw`, write-out).
  // Returning -1 without restoring would therefore PUBLISH the corrupted
  // fixed-LP vertex — exactly the leak observed in production when the
  // 8b verification fired.  Flip the problem type back to the original
  // MILP: CPLEX restores integrality and the original bounds of every
  // discrete + SOS-member column and re-exposes the retained MIP
  // incumbent (`CPXgetstat`/`CPXgetx` return the MIP solution again).
  // Duals remain UNAVAILABLE on the restored MILP — `CPXgetpi` fails on
  // a MIP by design; that is the correct, explicit contract of a bail
  // (the caller reports "MIP primal preserved; duals unavailable").
  const auto bail_restore_mip = [&] -> int
  {
    if (const int rc = CPXchgprobtype(env, lp, cplex_type); rc != 0) {
      // Should be impossible (FIXEDMILP -> MILP is always legal); log
      // loudly because the live problem would stay a fixed LP.
      SPDLOG_ERROR(
          "CplexSolverBackend::fix_mip_and_resolve_duals: could not "
          "restore problem type {} after fixed-LP bail (CPXchgprobtype "
          "rc={}) — live problem left as the fixed LP",
          cplex_type,
          rc);
    }
    // The restore rewrote bounds/ctypes back to the MIP's — drop the
    // per-call problem-data caches (again) so later readers see the
    // restored MILP, not the fixed LP.
    invalidate_problem_data();
    // The fixed-LP attempt overwrote the solve rc; restore the MIP's so
    // status readers reflect the (still valid) MIP solve.
    m_solve_status_ = saved_solve_status;
    return -1;
  };

  // The type flip rewrote column bounds (discrete + zero-SOS-member
  // columns are now fixed) and ctypes — drop the per-call bound/obj
  // caches so later readers see the fixed problem, not the MIP.
  invalidate_problem_data();

  // 5. Apply the caller options for the fixed pass, but DO NOT re-read the
  //    bundled barrier `cplex.prm` — that file forces `LPMethod 4` (barrier)
  //    and, re-loaded here, would re-presolve the fixed LP from scratch
  //    (barrier root relaxation, crossover), turning the supposedly-warm
  //    fixed pass into a full cold re-solve as expensive as the MIP itself.
  SolverOptions fixed_opts = opts;
  fixed_opts.param_file.reset();

  // Save the current LP method (the cold MIP-root barrier setting) and
  // restore it afterwards so subsequent cold solves keep using barrier.
  int saved_lpmethod = CPX_ALG_AUTOMATIC;
  CPXgetintparam(env, CPX_PARAM_LPMETHOD, &saved_lpmethod);
  int saved_advance = 1;
  CPXgetintparam(env, CPX_PARAM_ADVIND, &saved_advance);
  // `apply_cplex_warmstart` now also sets CPX_PARAM_STARTALG (MIP root LP
  // method); save/restore it too so a reused env keeps its cold MIP-root
  // barrier StartAlg for subsequent solves.
  int saved_startalg = CPX_ALG_AUTOMATIC;
  CPXgetintparam(env, CPX_PARAM_STARTALG, &saved_startalg);

  apply_options(fixed_opts);

  // Method of the fixed LP (`mip_polish_algorithm`).
  //
  // barrier: COLD barrier + crossover with presolve (ADVIND=0), the method
  // of the MIP-start verify LP.  With every integer fixed, presolve removes
  // most of a UC model, while a warm simplex off an advanced basis cannot
  // presolve: on the PCP week 2025-10-05 the same fixed LP took 47 s cold
  // (verify) vs 686 s warm primal (this pass); on 12 h / 24 h slices the
  // warm pass wins (0.9 s vs 5.2 s, 8.4 s vs 22.6 s), hence the
  // size-based default and the option.  `apply_options` above
  // already set presolve, threads and crossover (the polish asks for
  // `crossover = automatic`: vertex duals).
  //
  // primal / dual / default: warm simplex off the incumbent basis.  The
  // four requirements that make `CPXPROB_FIXEDMILP` warm: (1) same live
  // object / no reconstruct between MIP solve and here [caller], (2)
  // ADVIND=1 to USE the incumbent's advanced basis, (3) simplex (a few
  // pivots off the incumbent basis), not barrier, (4) an incumbent
  // [checked above].  (2)+(3) are configured by the SHARED
  // `apply_cplex_warmstart` helper — the SAME warm-start path the
  // `advanced_basis` option uses for SDDP apertures — applied AFTER
  // `apply_options` so it wins over any loaded `.prm`.  Pass the ORIGINAL
  // `opts` (with its `param_file`) so the helper can resolve the optional
  // `cplex_warmstart.prm` sibling relative to the case's main `.prm`.
  // Unset ⇒ automatic by size (`mip_polish_barrier_min_rows`).
  const auto polish_algo = opts.mip_polish_algorithm.value_or(
      CPXgetnumrows(env, lp) >= mip_polish_barrier_min_rows
          ? LPAlgo::barrier
          : LPAlgo::default_algo);
  const bool polish_cold_barrier = polish_algo == LPAlgo::barrier;
  if (polish_cold_barrier) {
    CPXsetintparam(env, CPX_PARAM_ADVIND, 0);
    CPXsetintparam(env, CPX_PARAM_LPMETHOD, CPX_ALG_BARRIER);
    // Cross over by default: the published duals are vertex duals and the
    // problem keeps a basis, also for a caller whose pass runs
    // `crossover = none` (the SDDP forward pass).  `mip_polish_crossover`
    // decides when set: `none` keeps the barrier's interior optimum
    // (CPX_NONBASIC_SOLN: status CPX_STAT_OPTIMAL, duals readable, no
    // basis), the others pick the crossover algorithm.
    const auto polish_xo =
        opts.mip_polish_crossover.value_or(CrossoverMode::automatic);
    CPXsetintparam(
        env,
        CPX_PARAM_SOLUTIONTYPE,
        polish_xo == CrossoverMode::none ? CPX_NONBASIC_SOLN : CPX_AUTO_SOLN);
    int barcross = CPX_ALG_AUTOMATIC;
    if (polish_xo == CrossoverMode::primal) {
      barcross = CPX_ALG_PRIMAL;
    } else if (polish_xo == CrossoverMode::dual) {
      barcross = CPX_ALG_DUAL;
    }
    CPXsetintparam(env, CPX_PARAM_BARCROSSALG, barcross);
  } else {
    SolverOptions warm_opts = opts;
    if (polish_algo == LPAlgo::primal || polish_algo == LPAlgo::dual) {
      warm_opts.algorithm = polish_algo;
    }
    apply_cplex_warmstart(env, warm_opts);
  }

  // 6. Solve the fixed LP (cold barrier, or warm simplex off the incumbent
  //    basis).  If it does not reach a usable status, retry once with the
  //    other family (warm → barrier, barrier → dual simplex) on the
  //    still-fixed problem as a safety net — TIME-BOUNDED (see below).
  //
  //    Acceptable statuses for dual extraction:
  //      * CPX_STAT_OPTIMAL        — the normal case.
  //      * CPX_STAT_OPTIMAL_INFEAS — optimal, but with residual
  //        infeasibilities after unscaling.  The primal AND dual solution
  //        vectors are available and satisfy the tolerances in the scaled
  //        space; for marginal-price extraction on an already-committed
  //        incumbent this is as good as OPTIMAL.  Rejecting it (the old
  //        behaviour) sent tight-tolerance runs (e.g. a 1e-9 `.prm`) into
  //        an unbounded no-presolve barrier retry — 32 min of silence on
  //        the production pcp SOS2 case.
  const auto usable_stat = [](int s) noexcept
  { return s == CPX_STAT_OPTIMAL || s == CPX_STAT_OPTIMAL_INFEAS; };
  // A barrier without crossover that stalls (CPX_STAT_NUM_BEST: "numeric
  // difficulties, best solution returned") can still hold a point that is
  // optimal far below the solver's tolerances: on the CEN 168 h UC week the
  // fixed LP ended NUM_BEST with a relative primal infeasibility of 3e-11,
  // dual 2e-10 and complementarity 3e-13 (objective within 4e-9 of the
  // vertex).  Its duals are the LMPs we publish, so the bar is strict and
  // measured on the point itself: relative primal <= 1e-9, relative dual
  // <= 1e-8, complementarity <= 1e-10 x max|x| x max|pi|.
  const auto stalled_but_optimal = [&](int s) -> bool
  {
    if (s != CPX_STAT_NUM_BEST) {
      return false;
    }
    const auto q = solution_quality();
    if (!q || !q->comp_slack || !q->max_pi) {
      return false;
    }
    // Capped: a diverging barrier inflates both and would loosen the bar.
    const double mx = std::clamp(q->max_x, 1.0, 1e7);
    const double mp = std::clamp(*q->max_pi, 1.0, 1e6);
    const bool good = q->primal_infeas <= 1e-9 * mx
        && q->dual_infeas <= 1e-8 * mp && *q->comp_slack <= 1e-10 * mx * mp;
    SPDLOG_INFO(
        "CplexSolverBackend::fix_mip_and_resolve_duals: fixed LP stalled "
        "(status {}): primal infeas {:.3g}, dual {:.3g}, comp slack {:.3g}, "
        "max|x| {:.3g}, max|pi| {:.3g} — {}",
        s,
        q->primal_infeas,
        q->dual_infeas,
        *q->comp_slack,
        q->max_x,
        *q->max_pi,
        good ? "optimal within the strict residual bar, accepted"
             : "residuals above the strict bar, not accepted");
    return good;
  };

  using Clock = std::chrono::steady_clock;
  const auto t0 = Clock::now();
  m_solve_status_ = CPXlpopt(env, lp);
  int fixed_stat = CPXgetstat(env, lp);
  const double warm_secs =
      std::chrono::duration<double>(Clock::now() - t0).count();

  if (!usable_stat(fixed_stat) && !stalled_but_optimal(fixed_stat)) {
    // Safety-net barrier retry, bounded by the remaining time budget so
    // a pathological fixed LP cannot silently eat the run: cap at the
    // caller's own time limit when one is set, and at a fixed ceiling
    // otherwise (the fixed LP is supposed to be a handful of warm
    // pivots — if barrier cannot finish it in this budget, bailing to
    // the MIP result is the better trade).
    constexpr double fixed_retry_cap_s = 300.0;
    double saved_tilim = 0.0;
    CPXgetdblparam(env, CPX_PARAM_TILIM, &saved_tilim);
    const double retry_limit = std::min(
        opts.time_limit.value_or(fixed_retry_cap_s), fixed_retry_cap_s);
    SPDLOG_INFO(
        "CplexSolverBackend::fix_mip_and_resolve_duals: {} fixed-LP "
        "solve unusable (status {}, {:.1f}s) — {} safety-net retry "
        "(time limit {:.0f}s)",
        polish_cold_barrier ? "barrier" : "warm",
        fixed_stat,
        warm_secs,
        polish_cold_barrier ? "dual simplex" : "barrier",
        retry_limit);
    CPXsetintparam(env,
                   CPX_PARAM_LPMETHOD,
                   polish_cold_barrier ? CPX_ALG_DUAL : CPX_ALG_BARRIER);
    CPXsetdblparam(env, CPX_PARAM_TILIM, retry_limit);
    const auto t1 = Clock::now();
    m_solve_status_ = CPXlpopt(env, lp);
    fixed_stat = CPXgetstat(env, lp);
    CPXsetdblparam(env, CPX_PARAM_TILIM, saved_tilim);
    SPDLOG_INFO(
        "CplexSolverBackend::fix_mip_and_resolve_duals: {} retry "
        "finished (status {}, {:.1f}s)",
        polish_cold_barrier ? "dual simplex" : "barrier",
        fixed_stat,
        std::chrono::duration<double>(Clock::now() - t1).count());
  } else if (fixed_stat == CPX_STAT_OPTIMAL_INFEAS) {
    SPDLOG_INFO(
        "CplexSolverBackend::fix_mip_and_resolve_duals: fixed-LP status "
        "CPX_STAT_OPTIMAL_INFEAS ({:.1f}s) — accepted for dual "
        "extraction (primal/dual available within scaled tolerances)",
        warm_secs);
  }

  // 7. Restore the saved LP method + advance flag so subsequent cold solves
  //    keep barrier / their prior advanced-start behaviour.
  CPXsetintparam(env, CPX_PARAM_LPMETHOD, saved_lpmethod);
  CPXsetintparam(env, CPX_PARAM_ADVIND, saved_advance);
  CPXsetintparam(env, CPX_PARAM_STARTALG, saved_startalg);
  m_env_options_current_ = false;

  // 8. Bail (restoring the live MILP + incumbent) if the fixed-LP solve
  //    still produced no usable dual solution.
  if (!usable_stat(fixed_stat) && !stalled_but_optimal(fixed_stat)) {
    SPDLOG_WARN(
        "CplexSolverBackend::fix_mip_and_resolve_duals: fixed-LP solve "
        "failed (status {}) — restoring the MIP incumbent; duals "
        "unavailable",
        fixed_stat);
    return bail_restore_mip();
  }

  // 8b. Verify the incumbent's SOS support survived the fixed pass:
  //     members that were (near) zero in the incumbent must still be
  //     (near) zero.  Members inside the support may move within their
  //     segment — that is the documented FIXEDMILP dual semantic, not a
  //     violation.  On violation the fixed-LP primal is NOT the
  //     committed solution (SOS-infeasible arbitrage vertex): bail out
  //     so the caller keeps the MIP result untouched.
  //
  // TEST-ONLY: `GTOPT_TEST_FORCE_SOS_BAIL=1` simulates the verification
  // firing (the production trigger: FIXEDMILP un-pins the SOS support
  // on some CPLEX versions) so tests can exercise the full bail
  // contract — FIXEDMILP → MILP restore, incumbent republish,
  // `duals_unavailable` latch, dual outputs skipped at write-out —
  // without a CPLEX version that actually exhibits the defect.
  if (test_force_fix_duals_bail()) {
    SPDLOG_WARN(
        "CplexSolverBackend::fix_mip_and_resolve_duals: forced bail "
        "(GTOPT_TEST_FORCE_SOS_BAIL=1, test-only) — restoring the MIP "
        "incumbent; duals unavailable");
    return bail_restore_mip();
  }
  if (!sos_incumbent.empty()) {
    std::vector<double> x(static_cast<std::size_t>(ncols));
    if (CPXgetx(env, lp, x.data(), 0, ncols - 1) != 0) {
      return bail_restore_mip();
    }
    constexpr double support_tol = 1e-6;
    for (std::size_t k = 0; k < sos_member_cols.size(); ++k) {
      const int c = sos_member_cols[k];
      if (c < 0 || c >= ncols) {
        continue;
      }
      if (std::abs(sos_incumbent[k]) <= support_tol
          && std::abs(x[static_cast<std::size_t>(c)]) > support_tol)
      {
        SPDLOG_WARN(
            "CplexSolverBackend::fix_mip_and_resolve_duals: fixed-LP "
            "solve moved SOS-member column {} off the incumbent support "
            "({} -> {}) — FIXEDMILP did not pin the SOS support on this "
            "CPLEX version; restoring the MIP incumbent (duals "
            "unavailable)",
            c,
            sos_incumbent[k],
            x[static_cast<std::size_t>(c)]);
        return bail_restore_mip();
      }
    }
  }

  // Include the SOS-member columns in the reported count: an SOS-only
  // MIP (no integer columns) must still report > 0 so the caller
  // refreshes its solution/dual cache from the fixed-LP solve.
  m_fixed_sos_cols_.assign(sos_member_cols.begin(), sos_member_cols.end());
  m_fixed_count_ = fixed + static_cast<int>(sos_member_cols.size());

  // 9. Off-lattice incumbent (step 3a): re-solve at the rounded values.
  if (n_off_lattice > 0 && !incumbent.empty()) {
    return snap_fixed_pass_to_lattice(
        incumbent, n_off_lattice, max_off_lattice, saved_solve_status);
  }
  return m_fixed_count_;
}

int CplexSolverBackend::snap_fixed_pass_to_lattice(
    std::span<const double> incumbent,
    int n_off_lattice,
    double max_off_lattice,
    int saved_solve_status)
{
  auto* const env = m_env_lp_.env();
  auto* const lp = m_env_lp_.lp();

  // The optimal basis of the (unrounded) fixed LP: the rounded LP differs
  // only in the bounds of a few pinned columns, so a dual simplex from it
  // is a handful of pivots.
  const int ncols = CPXgetnumcols(env, lp);
  const int nrows = CPXgetnumrows(env, lp);
  std::vector<int> cstat(static_cast<std::size_t>(std::max(ncols, 0)));
  std::vector<int> rstat(static_cast<std::size_t>(std::max(nrows, 0)));
  const bool have_basis = CPXgetbase(env, lp, cstat.data(), rstat.data()) == 0;

  // FIXEDMILP -> MILP, every integer pinned to round(x), every SOS member
  // to its incumbent value, integrality relaxed: the portable post-fix
  // state (`record_fixed_mip`), which `unfix_mip` releases.
  leave_fixed_view();

  int saved_lpmethod = CPX_ALG_AUTOMATIC;
  int saved_advance = 1;
  CPXgetintparam(env, CPX_PARAM_LPMETHOD, &saved_lpmethod);
  CPXgetintparam(env, CPX_PARAM_ADVIND, &saved_advance);
  if (have_basis) {
    CPXsetintparam(env, CPX_PARAM_ADVIND, 1);
    CPXcopybase(env, lp, cstat.data(), rstat.data());
  }
  CPXsetintparam(env, CPX_PARAM_LPMETHOD, CPX_ALG_DUAL);
  m_solve_status_ = CPXlpopt(env, lp);
  const int stat = CPXgetstat(env, lp);
  CPXsetintparam(env, CPX_PARAM_LPMETHOD, saved_lpmethod);
  CPXsetintparam(env, CPX_PARAM_ADVIND, saved_advance);
  m_env_options_current_ = false;
  invalidate_problem_data();

  if (stat == CPX_STAT_OPTIMAL || stat == CPX_STAT_OPTIMAL_INFEAS) {
    SPDLOG_INFO(
        "CplexSolverBackend::fix_mip_and_resolve_duals: {} integer "
        "column(s) of the incumbent off the integer lattice (max {:.3g}, "
        "CPLEX integrality tolerance) — fixed LP re-solved at the rounded "
        "values (status {})",
        n_off_lattice,
        max_off_lattice,
        stat);
    return m_fixed_count_;
  }

  // The rounded plan has no usable LP solution: the incumbent is feasible
  // only through the integrality leak.  Bail like the portable pass:
  // original bounds + integrality back, incumbent re-installed, duals
  // unavailable (`LinearInterface` republishes the incumbent primal).
  SPDLOG_WARN(
      "CplexSolverBackend::fix_mip_and_resolve_duals: the incumbent's "
      "integers rounded ({} off the lattice, max {:.3g}) give no usable "
      "fixed LP (status {}) — the plan relies on the integrality "
      "tolerance; restoring the MIP incumbent (duals unavailable).  Set "
      "solver_options.integrality_tolerance (e.g. 1e-9) to forbid it",
      n_off_lattice,
      max_off_lattice,
      stat);
  std::ignore = unfix_mip();
  invalidate_problem_data();
  set_col_solution(incumbent.data());
  m_solve_status_ = saved_solve_status;
  return -1;
}

void CplexSolverBackend::leave_fixed_view()
{
  // A successful `fix_mip_and_resolve_duals` leaves the live problem in
  // the `CPXPROB_FIXEDMILP` view.  While that view is active every CPLEX
  // modification routine fails with CPXERR_NOT_ONE_PROBLEM (status 1023).
  // Before the first edit, turn the view into the SAME state the portable
  // `SolverBackend::fix_mip_and_resolve_duals` leaves (the post-fix
  // contract on `SolverBackend::unfix_mip`): the frozen-plan LP with every
  // integer column pinned to its rounded incumbent value and every SOS
  // member to its incumbent value, integrality relaxed.  Results after an
  // edit are therefore identical on every backend.
  auto* const env = m_env_lp_.env();
  auto* const lp = m_env_lp_.lp();
  if (lp == nullptr) {
    return;
  }
  const int type = CPXgetprobtype(env, lp);
  if (type != CPXPROB_FIXEDMILP && type != CPXPROB_FIXEDMIQP) {
    return;
  }
  const int mip_type = fixed_view_mip_type(type);
  // FIXEDMILP -> MILP restores integrality and the original bounds and
  // re-exposes the retained MIP incumbent (`CPXgetx`).
  if (const int rc = CPXchgprobtype(env, lp, mip_type); rc != 0) {
    gtopt::log_and_throw(std::format(
        "CplexSolverBackend::leave_fixed_view: CPXchgprobtype({}) from the "
        "fixed view failed (rc={})",
        mip_type,
        rc));
  }
  invalidate_problem_data();

  const int ncols = CPXgetnumcols(env, lp);
  if (ncols <= 0) {
    return;
  }
  std::vector<double> x(static_cast<std::size_t>(ncols));
  std::vector<char> ctype(static_cast<std::size_t>(ncols));
  std::vector<double> lb(static_cast<std::size_t>(ncols));
  std::vector<double> ub(static_cast<std::size_t>(ncols));
  if (CPXgetx(env, lp, x.data(), 0, ncols - 1) != 0
      || CPXgetctype(env, lp, ctype.data(), 0, ncols - 1) != 0
      || CPXgetlb(env, lp, lb.data(), 0, ncols - 1) != 0
      || CPXgetub(env, lp, ub.data(), 0, ncols - 1) != 0)
  {
    gtopt::log_and_throw(
        "CplexSolverBackend::leave_fixed_view: cannot read the MIP incumbent "
        "to pin the frozen plan");
  }

  std::vector<int> pinned;
  std::vector<int> integer_cols;
  std::vector<char> sides;
  std::vector<double> vals;
  const auto pin = [&](int c, double v)
  {
    pinned.push_back(c);
    sides.push_back('B');
    vals.push_back(v);
  };
  for (int c = 0; c < ncols; ++c) {
    const char t = ctype[static_cast<std::size_t>(c)];
    if (t == CPX_INTEGER || t == CPX_BINARY) {
      integer_cols.push_back(c);
      pin(c, std::round(x[static_cast<std::size_t>(c)]));
    }
  }
  for (const int c : m_fixed_sos_cols_) {
    if (c < 0 || c >= ncols) {
      continue;
    }
    const char t = ctype[static_cast<std::size_t>(c)];
    if (t == CPX_INTEGER || t == CPX_BINARY) {
      continue;  // already pinned as an integer
    }
    pin(c, x[static_cast<std::size_t>(c)]);
  }
  if (!pinned.empty()) {
    CPXchgbds(env,
              lp,
              static_cast<int>(pinned.size()),
              pinned.data(),
              sides.data(),
              vals.data());
  }
  record_fixed_mip(pinned, lb, ub, std::move(integer_cols));
  // Relax integrality (saves the SOS sets for `restore_integers`).
  relax_all_integers();
  invalidate_problem_data();
}

int CplexSolverBackend::fixed_view_mip_type(int fixed_type) const noexcept
{
  if (fixed_type == CPXPROB_FIXEDMIQP || m_fixed_from_type_ == CPXPROB_MIQP) {
    return CPXPROB_MIQP;
  }
  return CPXPROB_MILP;
}

int CplexSolverBackend::unfix_mip()
{
  auto* const env = m_env_lp_.env();
  auto* const lp = m_env_lp_.lp();
  if (lp != nullptr) {
    const int type = CPXgetprobtype(env, lp);
    if (type == CPXPROB_FIXEDMILP || type == CPXPROB_FIXEDMIQP) {
      // Never edited since the pass: the native flip restores bounds,
      // integrality and SOS sets in one call.
      if (const int rc = CPXchgprobtype(env, lp, fixed_view_mip_type(type));
          rc != 0)
      {
        gtopt::log_and_throw(
            std::format("CplexSolverBackend::unfix_mip: CPXchgprobtype from "
                        "the fixed view failed (rc={})",
                        rc));
      }
      invalidate_problem_data();
      clear_fixed_mip();
      return m_fixed_count_;
    }
  }
  return SolverBackend::unfix_mip();
}

bool CplexSolverBackend::mip_fixed()
{
  if (m_env_lp_.lp() != nullptr) {
    const int type = CPXgetprobtype(m_env_lp_.env(), m_env_lp_.lp());
    if (type == CPXPROB_FIXEDMILP || type == CPXPROB_FIXEDMIQP) {
      return true;
    }
  }
  return SolverBackend::mip_fixed();
}

void CplexSolverBackend::release_scratch() const noexcept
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

std::size_t CplexSolverBackend::scratch_bytes() const noexcept
{
  return (m_collb_.capacity() + m_colub_.capacity() + m_obj_.capacity()
          + m_rowlb_.capacity() + m_rowub_.capacity()
          + m_col_solution_.capacity() + m_reduced_cost_.capacity()
          + m_row_price_.capacity())
      * sizeof(double);
}

void CplexSolverBackend::invalidate_row_data() const noexcept
{
  m_rowbounds_cached_ = false;
}

void CplexSolverBackend::invalidate_problem_data() const noexcept
{
  m_collb_cached_ = false;
  m_colub_cached_ = false;
  m_obj_cached_ = false;
  m_rowbounds_cached_ = false;
}

void CplexSolverBackend::fill_collb_if_needed() const
{
  if (m_collb_cached_) {
    return;
  }
  const int ncols = CPXgetnumcols(m_env_lp_.env(), m_env_lp_.lp());
  m_collb_.resize(static_cast<size_t>(ncols));
  if (ncols > 0) {
    CPXgetlb(m_env_lp_.env(), m_env_lp_.lp(), m_collb_.data(), 0, ncols - 1);
  }
  m_collb_cached_ = true;
}

void CplexSolverBackend::fill_colub_if_needed() const
{
  if (m_colub_cached_) {
    return;
  }
  const int ncols = CPXgetnumcols(m_env_lp_.env(), m_env_lp_.lp());
  m_colub_.resize(static_cast<size_t>(ncols));
  if (ncols > 0) {
    CPXgetub(m_env_lp_.env(), m_env_lp_.lp(), m_colub_.data(), 0, ncols - 1);
  }
  m_colub_cached_ = true;
}

void CplexSolverBackend::fill_obj_if_needed() const
{
  if (m_obj_cached_) {
    return;
  }
  const int ncols = CPXgetnumcols(m_env_lp_.env(), m_env_lp_.lp());
  m_obj_.resize(static_cast<size_t>(ncols));
  if (ncols > 0) {
    CPXgetobj(m_env_lp_.env(), m_env_lp_.lp(), m_obj_.data(), 0, ncols - 1);
  }
  m_obj_cached_ = true;
}

void CplexSolverBackend::fill_row_bounds_if_needed() const
{
  if (m_rowbounds_cached_) {
    return;
  }
  const int nrows = CPXgetnumrows(m_env_lp_.env(), m_env_lp_.lp());
  m_rowlb_.resize(static_cast<size_t>(nrows));
  m_rowub_.resize(static_cast<size_t>(nrows));
  if (nrows > 0) {
    std::vector<char> sense(static_cast<size_t>(nrows));
    std::vector<double> rhs(static_cast<size_t>(nrows));
    std::vector<double> range(static_cast<size_t>(nrows));
    CPXgetsense(m_env_lp_.env(), m_env_lp_.lp(), sense.data(), 0, nrows - 1);
    CPXgetrhs(m_env_lp_.env(), m_env_lp_.lp(), rhs.data(), 0, nrows - 1);
    CPXgetrngval(m_env_lp_.env(), m_env_lp_.lp(), range.data(), 0, nrows - 1);
    for (int i = 0; i < nrows; ++i) {
      const auto idx = static_cast<size_t>(i);
      m_rowlb_[idx] =
          cplex_row_lb(sense[idx], rhs[idx], range[idx], CPX_INFBOUND);
      m_rowub_[idx] =
          cplex_row_ub(sense[idx], rhs[idx], range[idx], CPX_INFBOUND);
    }
  }
  m_rowbounds_cached_ = true;
}

const double* CplexSolverBackend::col_lower() const
{
  fill_collb_if_needed();
  return m_collb_.data();
}

const double* CplexSolverBackend::col_upper() const
{
  fill_colub_if_needed();
  return m_colub_.data();
}

const double* CplexSolverBackend::obj_coefficients() const
{
  fill_obj_if_needed();
  return m_obj_.data();
}

const double* CplexSolverBackend::row_lower() const
{
  fill_row_bounds_if_needed();
  return m_rowlb_.data();
}

const double* CplexSolverBackend::row_upper() const
{
  fill_row_bounds_if_needed();
  return m_rowub_.data();
}

// Solution accessors: each refills *only its own* buffer via the
// matching CPXget* call.  No cross-accessor work, no validity flag,
// no caching semantics — the buffer is plain scratch storage for the
// C-API write target.  The single caching layer is in
// `LinearInterface::populate_solution_cache_post_solve`.
const double* CplexSolverBackend::col_solution() const
{
  const int ncols = CPXgetnumcols(m_env_lp_.env(), m_env_lp_.lp());
  m_col_solution_.resize(static_cast<size_t>(ncols));
  if (ncols > 0) {
    CPXgetx(
        m_env_lp_.env(), m_env_lp_.lp(), m_col_solution_.data(), 0, ncols - 1);
  }
  return m_col_solution_.data();
}

const double* CplexSolverBackend::reduced_cost() const
{
  const int ncols = CPXgetnumcols(m_env_lp_.env(), m_env_lp_.lp());
  m_reduced_cost_.resize(static_cast<size_t>(ncols));
  if (ncols > 0) {
    CPXgetdj(
        m_env_lp_.env(), m_env_lp_.lp(), m_reduced_cost_.data(), 0, ncols - 1);
  }
  return m_reduced_cost_.data();
}

const double* CplexSolverBackend::row_price() const
{
  const int nrows = CPXgetnumrows(m_env_lp_.env(), m_env_lp_.lp());
  m_row_price_.resize(static_cast<size_t>(nrows));
  if (nrows > 0) {
    CPXgetpi(
        m_env_lp_.env(), m_env_lp_.lp(), m_row_price_.data(), 0, nrows - 1);
  }
  return m_row_price_.data();
}

// Span-out fills: write directly into the caller's buffer via the
// CPLEX C-API, never touching the per-instance scratch members.
// Used by `LinearInterface::populate_solution_cache_post_solve` in
// compress / rebuild mode so the LI's `m_cached_*` is the sole
// destination — no plugin-side allocation, no second copy.

void CplexSolverBackend::fill_col_sol(std::span<double> out) const
{
  if (out.empty()) {
    return;
  }
  CPXgetx(m_env_lp_.env(),
          m_env_lp_.lp(),
          out.data(),
          0,
          static_cast<int>(out.size()) - 1);
}

void CplexSolverBackend::fill_col_cost(std::span<double> out) const
{
  if (out.empty()) {
    return;
  }
  CPXgetdj(m_env_lp_.env(),
           m_env_lp_.lp(),
           out.data(),
           0,
           static_cast<int>(out.size()) - 1);
}

void CplexSolverBackend::fill_row_dual(std::span<double> out) const
{
  if (out.empty()) {
    return;
  }
  CPXgetpi(m_env_lp_.env(),
           m_env_lp_.lp(),
           out.data(),
           0,
           static_cast<int>(out.size()) - 1);
}

void CplexSolverBackend::fill_col_lower(std::span<double> out) const
{
  if (out.empty()) {
    return;
  }
  CPXgetlb(m_env_lp_.env(),
           m_env_lp_.lp(),
           out.data(),
           0,
           static_cast<int>(out.size()) - 1);
}

void CplexSolverBackend::fill_col_upper(std::span<double> out) const
{
  if (out.empty()) {
    return;
  }
  CPXgetub(m_env_lp_.env(),
           m_env_lp_.lp(),
           out.data(),
           0,
           static_cast<int>(out.size()) - 1);
}

double CplexSolverBackend::obj_value() const
{
  double val = 0.0;
  CPXgetobjval(m_env_lp_.env(), m_env_lp_.lp(), &val);
  return val;
}

void CplexSolverBackend::set_col_solution(const double* sol)
{
  if (sol == nullptr) {
    return;
  }
  // Provide the solution to CPLEX as a warm-start hint.  The
  // backend no longer maintains an internal solution cache; the next
  // `col_solution()` call after a successful resolve will re-fetch
  // via `CPXgetx`.  This was previously stuffed into m_col_solution_
  // so a "read-without-solve" path could observe the hint, but no
  // production caller actually reads the primal between
  // set_col_solution and resolve — the test path is always
  // set → solve → read.
  CPXcopystart(m_env_lp_.env(),
               m_env_lp_.lp(),
               nullptr,  // cstat (basis statuses for columns)
               nullptr,  // rstat (basis statuses for rows)
               sol,  // primal values
               nullptr,  // dual values
               nullptr,  // slack values
               nullptr);  // dj values
}

void CplexSolverBackend::set_row_price(const double* price)
{
  if (price == nullptr) {
    return;
  }
  CPXcopystart(m_env_lp_.env(),
               m_env_lp_.lp(),
               nullptr,  // cstat
               nullptr,  // rstat
               nullptr,  // primal
               price,  // dual
               nullptr,  // slack
               nullptr);  // dj
}

bool CplexSolverBackend::set_mip_start(std::span<const double> col_values,
                                       MipStartEffort effort)
{
  const int ncols = CPXgetnumcols(m_env_lp_.env(), m_env_lp_.lp());
  if (col_values.empty() || std::cmp_not_equal(col_values.size(), ncols)) {
    return false;
  }

  // Map the gtopt effort enum onto CPLEX's CPX_MIPSTART_* effort level.
  int effortlevel = CPX_MIPSTART_CHECKFEAS;
  switch (effort) {
    case MipStartEffort::check_feasibility:
      effortlevel = CPX_MIPSTART_CHECKFEAS;
      break;
    case MipStartEffort::solve_fixed:
      effortlevel = CPX_MIPSTART_SOLVEFIXED;
      break;
    case MipStartEffort::solve_mip:
      effortlevel = CPX_MIPSTART_SOLVEMIP;
      break;
    case MipStartEffort::repair:
      effortlevel = CPX_MIPSTART_REPAIR;
      break;
    case MipStartEffort::no_check:
      effortlevel = CPX_MIPSTART_NOCHECK;
      break;
  }

  // Start shape depends on what the effort level PROMISES CPLEX:
  //
  //  - CHECKFEAS / NOCHECK trust the caller's values verbatim, so they get
  //    the COMPLETE dense start (all columns).  CPLEX cannot check the
  //    feasibility of a PARTIAL start — a sparse integer-only start under
  //    CHECKFEAS is discarded at mipopt with "No solution found from N MIP
  //    starts" even when the integers are the exact optimum (the CEN UC
  //    round-trip bug).  The caller contract for these efforts is a
  //    complete, consistent solution (e.g. a `FileMipStart` replay of a
  //    dumped optimum), which CHECKFEAS verifies and accepts.
  //
  //  - SOLVEFIXED / SOLVEMIP / REPAIR recompute the continuous dispatch, so
  //    they keep the SPARSE start over the INTEGER columns only: the dense
  //    vector's continuous entries are typically the LP-relaxation dispatch
  //    (round+rules candidate), inconsistent with the rounded integers, and
  //    would only mislead the repair.  Feeding only the integer (status /
  //    startup / shutdown / …) columns lets CPLEX complete a consistent
  //    continuous dispatch itself — the intended "seed the commitment, let
  //    the solver dispatch" behaviour.  Continuous columns are identified by
  //    their ctype (restored by restore_integers before this call).
  const bool trust_values = effort == MipStartEffort::check_feasibility
      || effort == MipStartEffort::no_check;
  std::vector<int> indices;
  std::vector<double> values;
  indices.reserve(static_cast<std::size_t>(ncols));
  values.reserve(static_cast<std::size_t>(ncols));
  if (trust_values) {
    for (int j = 0; j < ncols; ++j) {
      indices.push_back(j);
      values.push_back(col_values[static_cast<std::size_t>(j)]);
    }
  } else {
    std::vector<char> ctype(static_cast<std::size_t>(ncols));
    if (CPXgetctype(m_env_lp_.env(), m_env_lp_.lp(), ctype.data(), 0, ncols - 1)
        != 0)
    {
      return false;  // no ctype info (pure LP / not a MIP) — nothing to seed
    }
    for (int j = 0; j < ncols; ++j) {
      if (ctype[static_cast<std::size_t>(j)] != CPX_CONTINUOUS) {
        indices.push_back(j);
        values.push_back(col_values[static_cast<std::size_t>(j)]);
      }
    }
  }
  if (indices.empty()) {
    return false;  // no integer columns to seed
  }
  const int nz = static_cast<int>(indices.size());
  const int beg = 0;

  const int rc = CPXaddmipstarts(m_env_lp_.env(),
                                 m_env_lp_.lp(),
                                 1,  // mcnt: one start set
                                 nz,  // nzcnt: integer columns only
                                 &beg,  // beg
                                 indices.data(),
                                 values.data(),
                                 &effortlevel,
                                 nullptr);  // mipstartname
  if (rc != 0) {
    std::array<char, CPXMESSAGEBUFSIZE> err_buf {};
    CPXgeterrorstring(m_env_lp_.env(), rc, err_buf.data());
    gtopt::log_and_throw(
        std::format("CplexSolverBackend::set_mip_start CPXaddmipstarts "
                    "failed (rc={}, nz={}/{}): {}",
                    rc,
                    nz,
                    ncols,
                    err_buf.data()));
  }
  return true;
}

int CplexSolverBackend::restore_integers(std::span<const int> integer_cols)
{
  // Inverse of relax_all_integers()'s CPXchgprobtype(LP).  That relaxation
  // resets EVERY column's ctype to CPX_CONTINUOUS, so the problem-type flip
  // alone does NOT bring integrality back — flipping to MILP/MIQP leaves all
  // columns continuous (is_integer() reads CPX_CONTINUOUS, and a subsequent
  // solve would ignore integrality).  Re-impose CPX_INTEGER on the
  // caller-snapshotted columns in one bulk CPXchgctype call (still O(1)
  // CPLEX round-trips, not per-column).  Binary columns are restored as
  // CPX_INTEGER; their [0,1] bounds already encode binariness.
  const int cplex_type = CPXgetprobtype(m_env_lp_.env(), m_env_lp_.lp());
  if (cplex_type == CPXPROB_LP) {
    CPXchgprobtype(m_env_lp_.env(), m_env_lp_.lp(), CPXPROB_MILP);
  } else if (cplex_type == CPXPROB_QP) {
    CPXchgprobtype(m_env_lp_.env(), m_env_lp_.lp(), CPXPROB_MIQP);
  }
  // The LP flip also dropped the SOS sets; re-add the ones saved by
  // relax_all_integers (no-op when there were none).
  restore_sos_sets();
  if (integer_cols.empty()) {
    return 0;
  }
  const std::vector<char> ctypes(integer_cols.size(), CPX_INTEGER);
  CPXchgctype(m_env_lp_.env(),
              m_env_lp_.lp(),
              static_cast<int>(integer_cols.size()),
              integer_cols.data(),
              ctypes.data());
  return static_cast<int>(integer_cols.size());
}

namespace
{
/// Map a CPLEX cstat/rstat code to the solver-agnostic BasisStatus.
[[nodiscard]] BasisStatus from_cplex_status(int cstat) noexcept
{
  switch (cstat) {
    case CPX_BASIC:
      return BasisStatus::basic;
    case CPX_AT_UPPER:
      return BasisStatus::at_upper;
    case CPX_FREE_SUPER:
      return BasisStatus::free;
    case CPX_AT_LOWER:
    default:
      return BasisStatus::at_lower;
  }
}

/// Map a solver-agnostic BasisStatus to the CPLEX cstat/rstat code.
[[nodiscard]] int to_cplex_status(BasisStatus status) noexcept
{
  switch (status) {
    case BasisStatus::basic:
      return CPX_BASIC;
    case BasisStatus::at_upper:
      return CPX_AT_UPPER;
    case BasisStatus::free:
      return CPX_FREE_SUPER;
    case BasisStatus::at_lower:
      return CPX_AT_LOWER;
  }
  return CPX_AT_LOWER;
}
}  // namespace

std::optional<Basis> CplexSolverBackend::get_basis() const
{
  const int ncols = CPXgetnumcols(m_env_lp_.env(), m_env_lp_.lp());
  const int nrows = CPXgetnumrows(m_env_lp_.env(), m_env_lp_.lp());
  if (ncols <= 0) {
    return std::nullopt;
  }
  std::vector<int> cstat(static_cast<std::size_t>(ncols));
  std::vector<int> rstat(static_cast<std::size_t>(nrows));
  // Nonzero status (e.g. CPXERR_NO_BASIS) → the LP carries no basis (interior
  // point without crossover, or never solved) → report "none".
  if (CPXgetbase(m_env_lp_.env(), m_env_lp_.lp(), cstat.data(), rstat.data())
      != 0)
  {
    return std::nullopt;
  }
  Basis basis;
  basis.col_status.resize(static_cast<std::size_t>(ncols));
  basis.row_status.resize(static_cast<std::size_t>(nrows));
  for (std::size_t i = 0; i < basis.col_status.size(); ++i) {
    basis.col_status[i] = from_cplex_status(cstat[i]);
  }
  for (std::size_t i = 0; i < basis.row_status.size(); ++i) {
    basis.row_status[i] = from_cplex_status(rstat[i]);
  }
  return basis;
}

bool CplexSolverBackend::set_basis(const Basis& basis)
{
  const auto ncols =
      static_cast<std::size_t>(CPXgetnumcols(m_env_lp_.env(), m_env_lp_.lp()));
  const auto nrows =
      static_cast<std::size_t>(CPXgetnumrows(m_env_lp_.env(), m_env_lp_.lp()));
  // The LinearInterface reconciles dimensions before calling; a mismatch here
  // means a misuse (raw backend caller) — reject rather than guess.
  if (basis.col_status.size() != ncols || basis.row_status.size() != nrows) {
    return false;
  }
  std::vector<int> cstat(ncols);
  std::vector<int> rstat(nrows);
  for (std::size_t i = 0; i < ncols; ++i) {
    cstat[i] = to_cplex_status(basis.col_status[i]);
  }
  for (std::size_t i = 0; i < nrows; ++i) {
    rstat[i] = to_cplex_status(basis.row_status[i]);
  }
  // Installs the advanced start; the next CPXlpopt honours it when
  // CPX_PARAM_ADVIND=1 (SolverOptions::advanced_basis).  A basis installed
  // after `clear_basis` is meant to be used: the pending cold start ends.
  const bool ok =
      CPXcopybase(m_env_lp_.env(), m_env_lp_.lp(), cstat.data(), rstat.data())
      == 0;
  if (ok) {
    m_cold_start_pending_ = false;
  }
  return ok;
}

void CplexSolverBackend::clear_basis()
{
  // CPLEX has no call that drops the resident start, and with its default
  // ADVIND = 1 a CPXlpopt after a barrier without crossover crosses over
  // straight from that interior point on the UNPRESOLVED model (no new
  // presolve, no barrier): the cold fixed-integer LP of the CEN weekly UC
  // took 402-410 s that way vs 94-100 s with ADVIND = 0.  The next solve
  // therefore runs with ADVIND = 0 (`CplexColdStartScope` in the solve calls).
  m_cold_start_pending_ = true;
}

namespace
{
/// ADVIND = 0 for one solve when a cold start is pending; the env's
/// previous value is restored on exit, so later (warm) solves see the
/// parameters `apply_options` wrote.
class CplexColdStartScope
{
public:
  CplexColdStartScope(cpxenv* env, bool& pending) noexcept
      : m_env_(env)
  {
    if (!pending || env == nullptr) {
      return;
    }
    pending = false;
    if (CPXgetintparam(env, CPX_PARAM_ADVIND, &m_saved_) == 0
        && CPXsetintparam(env, CPX_PARAM_ADVIND, 0) == 0)
    {
      m_active_ = true;
    }
  }
  ~CplexColdStartScope()
  {
    if (m_active_) {
      CPXsetintparam(m_env_, CPX_PARAM_ADVIND, m_saved_);
    }
  }
  CplexColdStartScope(const CplexColdStartScope&) = delete;
  CplexColdStartScope& operator=(const CplexColdStartScope&) = delete;
  CplexColdStartScope(CplexColdStartScope&&) = delete;
  CplexColdStartScope& operator=(CplexColdStartScope&&) = delete;

private:
  cpxenv* m_env_ {nullptr};
  int m_saved_ {1};
  bool m_active_ {false};
};
}  // namespace

std::optional<std::vector<std::string>>
CplexSolverBackend::diagnose_infeasibility(int max_items)
{
  auto* env = m_env_lp_.env();
  auto* lp = m_env_lp_.lp();

  const int nrows = CPXgetnumrows(env, lp);
  const int ncols = CPXgetnumcols(env, lp);
  if (nrows <= 0) {
    return std::nullopt;
  }

  // Refine the conflict: CPLEX computes a minimal infeasible subsystem (IIS)
  // of the current (infeasible) problem.  Non-zero rc ⇒ refiner unavailable
  // for this problem; report "unsupported" rather than throwing.
  int confnumrows = 0;
  int confnumcols = 0;
  if (CPXrefineconflict(env, lp, &confnumrows, &confnumcols) != 0) {
    return std::nullopt;
  }

  // Retrieve which rows / cols are members of the conflict.
  int confstat = 0;
  int outrows = 0;
  int outcols = 0;
  std::vector<int> rowind(static_cast<std::size_t>(std::max(nrows, 1)));
  std::vector<int> rowbdstat(static_cast<std::size_t>(std::max(nrows, 1)));
  std::vector<int> colind(static_cast<std::size_t>(std::max(ncols, 1)));
  std::vector<int> colbdstat(static_cast<std::size_t>(std::max(ncols, 1)));
  if (CPXgetconflict(env,
                     lp,
                     &confstat,
                     rowind.data(),
                     rowbdstat.data(),
                     &outrows,
                     colind.data(),
                     colbdstat.data(),
                     &outcols)
      != 0)
  {
    return std::nullopt;
  }

  // Resolve a single row's name (or a synthetic "row_<i>" fallback).
  const auto row_name = [&](int i) -> std::string
  {
    std::array<char, 256> store {};
    // NOLINTNEXTLINE(misc-const-correctness) -- CPXgetrowname takes char**
    char* nameptr = nullptr;
    int surplus = 0;
    const int rc = CPXgetrowname(env,
                                 lp,
                                 &nameptr,
                                 store.data(),
                                 static_cast<int>(store.size()),
                                 &surplus,
                                 i,
                                 i);
    if (rc == 0 && nameptr != nullptr) {
      return std::string {nameptr};
    }
    return std::format("row_{}", i);
  };

  std::vector<std::string> conflicts;
  const int cap = (max_items > 0) ? max_items : outrows;
  conflicts.reserve(static_cast<std::size_t>(std::min(outrows, cap)));
  for (int k = 0; k < outrows && std::cmp_less(conflicts.size(), cap); ++k) {
    if (rowbdstat[static_cast<std::size_t>(k)] == CPX_CONFLICT_MEMBER) {
      conflicts.push_back(row_name(rowind[static_cast<std::size_t>(k)]));
    }
  }
  return conflicts;
}

namespace
{
// Iterations of the last optimization, read without tripping a CPLEX
// error.  `CPXgetitcnt` / `CPXgetbaritcnt` count LP iterations only and
// fail with CPXERR_NO_SOLN (1217) -- printed as "CPLEX Error  1217: No
// solution exists." on the error channel -- after ANY MIP solve (even an
// optimal one) and after an LP that stopped without a solution
// (presolve-detected infeasibility, a limit before the first iterate).
// The pair followed every PCP MIP time-limit stop and every infeasible
// MIP-start probe and read like a failed solution query.  MIP: the
// branch-and-cut simplex iteration count (`CPXgetmipitcnt`, always
// valid).  LP: only when CPLEX holds a solution (`CPXsolninfo`); simplex
// iterations (phase I + II), else barrier iterations when the barrier
// ran without crossover pivots.
[[nodiscard]] long cplex_solve_iterations(const cpxenv* env, const cpxlp* lp)
{
  const int type = CPXgetprobtype(env, lp);
  if (type == CPXPROB_MILP || type == CPXPROB_MIQP || type == CPXPROB_MIQCP) {
    return std::max(static_cast<long>(CPXgetmipitcnt(env, lp)), 0L);
  }
  int method = 0;
  int soln_type = CPX_NO_SOLN;
  int primal_feas = 0;
  int dual_feas = 0;
  if (CPXsolninfo(env, lp, &method, &soln_type, &primal_feas, &dual_feas) != 0
      || soln_type == CPX_NO_SOLN)
  {
    return 0;
  }
  long iterations = CPXgetitcnt(env, lp);
  if (iterations == 0) {
    iterations = CPXgetbaritcnt(env, lp);
  }
  return iterations;
}

// Capture a solve's solver-reported wall time (CPXgettime) + deterministic
// ticks (CPXgetdettime) as a per-solve delta on the env.  The generic
// SolveEffort accounting (SolveEffortTotals, accumulated in LinearInterface)
// reads this via last_solve_effort().
[[nodiscard]] SolveEffort capture_cplex_effort(const cpxenv* env,
                                               const cpxlp* lp,
                                               double t0_ticks,
                                               double t0_secs)
{
  SolveEffort e;
  e.iterations = cplex_solve_iterations(env, lp);
  double t1 = 0.0;
  if (CPXgetdettime(env, &t1) == 0) {
    e.ticks = t1 - t0_ticks;
  }
  double s1 = 0.0;
  if (CPXgettime(env, &s1) == 0) {
    e.seconds = s1 - t0_secs;
  }
  return e;
}
}  // namespace

void CplexSolverBackend::initial_solve()
{
  const CplexColdStartScope cold {m_env_lp_.env(), m_cold_start_pending_};
  double t0 = 0.0;
  double s0 = 0.0;
  CPXgetdettime(m_env_lp_.env(), &t0);
  CPXgettime(m_env_lp_.env(), &s0);
  m_optimal_infeas_warned_ = false;
  const int cplex_type = CPXgetprobtype(m_env_lp_.env(), m_env_lp_.lp());
  if (cplex_type == CPXPROB_MILP || cplex_type == CPXPROB_MIQP) {
    m_solve_status_ = CPXmipopt(m_env_lp_.env(), m_env_lp_.lp());
  } else {
    m_solve_status_ = CPXlpopt(m_env_lp_.env(), m_env_lp_.lp());
  }
  m_last_effort_ =
      capture_cplex_effort(m_env_lp_.env(), m_env_lp_.lp(), t0, s0);
}

void CplexSolverBackend::resolve()
{
  const CplexColdStartScope cold {m_env_lp_.env(), m_cold_start_pending_};
  double t0 = 0.0;
  double s0 = 0.0;
  CPXgetdettime(m_env_lp_.env(), &t0);
  CPXgettime(m_env_lp_.env(), &s0);
  m_optimal_infeas_warned_ = false;
  const int cplex_type = CPXgetprobtype(m_env_lp_.env(), m_env_lp_.lp());
  if (cplex_type == CPXPROB_MILP || cplex_type == CPXPROB_MIQP) {
    m_solve_status_ = CPXmipopt(m_env_lp_.env(), m_env_lp_.lp());
  } else {
    // CPXlpopt respects CPX_PARAM_LPMETHOD set by apply_options().
    m_solve_status_ = CPXlpopt(m_env_lp_.env(), m_env_lp_.lp());
  }
  m_last_effort_ =
      capture_cplex_effort(m_env_lp_.env(), m_env_lp_.lp(), t0, s0);
}

SolveEffort CplexSolverBackend::last_solve_effort() const
{
  return m_last_effort_;
}

void CplexSolverBackend::engage_robust_solve()
{
  m_env_options_current_ = false;
  auto* env = m_env_lp_.env();
  if (env == nullptr) {
    return;
  }

  // Capture baseline parameters on the *first* engage so that disengage
  // always restores the very first state we observed.  Subsequent
  // engages (escalations) bump tolerances another × 10 without
  // overwriting the baseline snapshot.
  if (!m_saved_robust_state_.has_value()) {
    RobustState saved {};
    CPXgetdblparam(env, CPX_PARAM_EPOPT, &saved.epopt);
    CPXgetdblparam(env, CPX_PARAM_EPRHS, &saved.eprhs);
    CPXgetdblparam(env, CPX_PARAM_BAREPCOMP, &saved.barepcomp);
    CPXgetintparam(env, CPX_PARAM_NUMERICALEMPHASIS, &saved.numerical_emphasis);
    CPXgetintparam(env, CPX_PARAM_PERIND, &saved.perind);
    CPXgetintparam(env, CPX_PARAM_REPEATPRESOLVE, &saved.repeat_presolve);
    CPXgetintparam(env, CPX_PARAM_SCAIND, &saved.scaind);
    CPXgetdblparam(env, CPX_PARAM_EPMRK, &saved.epmrk);
    saved.engage_count = 0;
    m_saved_robust_state_ = saved;
  }
  ++m_saved_robust_state_->engage_count;

  // Loosen tolerances by an additional × 10 multiplier per engage.  The
  // base values must come from the live env (after any previous engage)
  // so the chain naturally compounds: ×10 → ×100 → ×1000.
  double cur_epopt = 0.0;
  double cur_eprhs = 0.0;
  double cur_barepcomp = 0.0;
  CPXgetdblparam(env, CPX_PARAM_EPOPT, &cur_epopt);
  CPXgetdblparam(env, CPX_PARAM_EPRHS, &cur_eprhs);
  CPXgetdblparam(env, CPX_PARAM_BAREPCOMP, &cur_barepcomp);

  // CPLEX caps EPOPT/EPRHS at 1e-1 — clamp to the documented upper bound.
  constexpr double k_max_simplex_tol = 1e-1;
  constexpr double k_max_barrier_tol = 1e-1;
  auto& rs = *m_saved_robust_state_;
  rs.active_epopt = std::min(cur_epopt * 10.0, k_max_simplex_tol);
  rs.active_eprhs = std::min(cur_eprhs * 10.0, k_max_simplex_tol);
  rs.active_barepcomp = std::min(cur_barepcomp * 10.0, k_max_barrier_tol);
  reapply_robust_state();
}

void CplexSolverBackend::reapply_robust_state()
{
  auto* env = m_env_lp_.env();
  if (env == nullptr || !m_saved_robust_state_.has_value()) {
    return;
  }
  m_env_options_current_ = false;
  const auto& rs = *m_saved_robust_state_;
  CPXsetdblparam(env, CPX_PARAM_EPOPT, rs.active_epopt);
  CPXsetdblparam(env, CPX_PARAM_EPRHS, rs.active_eprhs);
  CPXsetdblparam(env, CPX_PARAM_BAREPCOMP, rs.active_barepcomp);

  // Numerical emphasis: trade speed for stability.  Perturbation index
  // forces simplex to perturb bounds preemptively (helps degenerate LPs).
  // RepeatPresolve=3 = aggressively re-presolve at the root.
  CPXsetintparam(env, CPX_PARAM_NUMERICALEMPHASIS, CPX_ON);
  CPXsetintparam(env, CPX_PARAM_PERIND, CPX_ON);
  CPXsetintparam(env, CPX_PARAM_REPEATPRESOLVE, 3);
  // Aggressive scaling and a high Markowitz tolerance (more stable LU
  // pivots, CPLEX documents 0.9 for numerically difficult LPs).
  constexpr double k_robust_markowitz = 0.9;
  CPXsetintparam(env, CPX_PARAM_SCAIND, 1);
  CPXsetdblparam(env, CPX_PARAM_EPMRK, k_robust_markowitz);
}

void CplexSolverBackend::restore_session_state()
{
  // The fresh env holds the caller's options, log file and prob name
  // (`m_prep_`, CplexEnvLp ctor); an engaged robust solve and an open log
  // are session state on top of them.  clone() does not call this: a
  // clone starts from the caller's options, never mid robust retry.
  reapply_robust_state();
  if (m_open_log_level_ > 0) {
    m_env_options_current_ = false;
    CPXsetintparam(m_env_lp_.env(), CPX_PARAM_SCRIND, CPX_ON);
  }
}

void CplexSolverBackend::disengage_robust_solve() noexcept
{
  m_env_options_current_ = false;
  if (!m_saved_robust_state_.has_value()) {
    return;
  }
  auto* env = m_env_lp_.env();
  if (env == nullptr) {
    m_saved_robust_state_.reset();
    return;
  }

  const auto& s = *m_saved_robust_state_;
  CPXsetdblparam(env, CPX_PARAM_EPOPT, s.epopt);
  CPXsetdblparam(env, CPX_PARAM_EPRHS, s.eprhs);
  CPXsetdblparam(env, CPX_PARAM_BAREPCOMP, s.barepcomp);
  CPXsetintparam(env, CPX_PARAM_NUMERICALEMPHASIS, s.numerical_emphasis);
  CPXsetintparam(env, CPX_PARAM_PERIND, s.perind);
  CPXsetintparam(env, CPX_PARAM_REPEATPRESOLVE, s.repeat_presolve);
  CPXsetintparam(env, CPX_PARAM_SCAIND, s.scaind);
  CPXsetdblparam(env, CPX_PARAM_EPMRK, s.epmrk);
  m_saved_robust_state_.reset();
}

bool CplexSolverBackend::is_proven_optimal() const
{
  const int stat = CPXgetstat(m_env_lp_.env(), m_env_lp_.lp());
  bool status_optimal = stat == CPX_STAT_OPTIMAL || stat == CPXMIP_OPTIMAL
      || stat == CPXMIP_OPTIMAL_TOL;
  // CPX_STAT_OPTIMAL_INFEAS (5): optimal for the scaled LP, but the
  // unscaled solution violates a tolerance.  Not optimal by default (the
  // fallback cycle re-solves); `accept_optimal_infeas` accepts it.
  if (stat == CPX_STAT_OPTIMAL_INFEAS && m_prep_.options.has_value()
      && m_prep_.options->accept_optimal_infeas_enabled())
  {
    status_optimal = true;
    if (!m_optimal_infeas_warned_) {
      m_optimal_infeas_warned_ = true;
      double max_primal = -1.0;
      double max_dual = -1.0;
      (void)CPXgetdblquality(
          m_env_lp_.env(), m_env_lp_.lp(), &max_primal, CPX_MAX_PRIMAL_INFEAS);
      (void)CPXgetdblquality(
          m_env_lp_.env(), m_env_lp_.lp(), &max_dual, CPX_MAX_DUAL_INFEAS);
      SPDLOG_WARN(
          "CPLEX: CPX_STAT_OPTIMAL_INFEAS (optimal with unscaled "
          "infeasibilities) accepted as optimal (accept_optimal_infeas): "
          "max unscaled primal infeasibility {:.3g}, dual {:.3g}",
          max_primal,
          max_dual);
    }
  }
  if (!status_optimal) {
    return false;
  }
  // Guard against CPLEX reporting an OPTIMAL status with a non-finite
  // objective.  On numerically ill-posed models (observed on the SDDP
  // forced-infeasibility elastic clones) CPLEX can return status OPTIMAL yet
  // an objective of NaN/±Inf — a corrupt "optimum" that is not usable.
  // Reporting it as optimal let the NaN propagate into forward objectives /
  // cut construction and hung the SDDP elastic backtracking.  Treating it as
  // NOT optimal keeps the "optimal ⇒ finite objective" contract, so the
  // LinearInterface algorithm-fallback ladder re-solves (and, failing that,
  // the SDDP elastic/fallback path handles it) instead of trusting NaN.
  double obj = 0.0;
  return CPXgetobjval(m_env_lp_.env(), m_env_lp_.lp(), &obj) == 0
      && std::isfinite(obj);
}

bool CplexSolverBackend::has_mip_incumbent() const
{
  auto* env = m_env_lp_.env();
  auto* lp = m_env_lp_.lp();
  if (env == nullptr || lp == nullptr) {
    return false;
  }
  const int type = CPXgetprobtype(env, lp);
  if (type != CPXPROB_MILP && type != CPXPROB_MIQP) {
    return false;
  }
  // Every MIP termination status that leaves an integer-feasible
  // incumbent stored on the problem object (CPLEX docs, "MIP solution
  // status codes": the `*_FEAS` family plus the optimal / solution-limit
  // stops).  The `*_INFEAS` / `*_NO_TREE`-without-incumbent counterparts
  // and the infeasible / unbounded statuses carry none.
  switch (CPXgetstat(env, lp)) {
    case CPXMIP_OPTIMAL:
    case CPXMIP_OPTIMAL_TOL:
    case CPXMIP_OPTIMAL_INFEAS:
    case CPXMIP_SOL_LIM:
    case CPXMIP_NODE_LIM_FEAS:
    case CPXMIP_TIME_LIM_FEAS:
    case CPXMIP_DETTIME_LIM_FEAS:
    case CPXMIP_FAIL_FEAS:
    case CPXMIP_MEM_LIM_FEAS:
    case CPXMIP_ABORT_FEAS:
    case CPXMIP_FAIL_FEAS_NO_TREE:
    case CPXMIP_FEASIBLE:
      break;
    default:
      return false;
  }
  // Belt-and-braces: the status says an incumbent exists; confirm CPLEX
  // can hand back a primal-feasible solution.
  int method = 0;
  int soln_type = CPX_NO_SOLN;
  int primal_feas = 0;
  int dual_feas = 0;
  return CPXsolninfo(env, lp, &method, &soln_type, &primal_feas, &dual_feas)
      == 0
      && soln_type != CPX_NO_SOLN && primal_feas != 0;
}

std::optional<SolverBound> CplexSolverBackend::best_bound() const
{
  auto* env = m_env_lp_.env();
  auto* lp = m_env_lp_.lp();
  if (env == nullptr || lp == nullptr) {
    return std::nullopt;
  }
  const int type = CPXgetprobtype(env, lp);
  const int stat = CPXgetstat(env, lp);
  if (type == CPXPROB_MILP || type == CPXPROB_MIQP) {
    // Only the ends of a branch and bound on the problem as given: the
    // infeasible / unbounded ones prove no lower bound, the `*_RELAXED_*`
    // ones belong to a relaxed problem.
    switch (stat) {
      case CPXMIP_OPTIMAL:
      case CPXMIP_OPTIMAL_TOL:
      case CPXMIP_OPTIMAL_INFEAS:
      case CPXMIP_SOL_LIM:
      case CPXMIP_NODE_LIM_FEAS:
      case CPXMIP_NODE_LIM_INFEAS:
      case CPXMIP_TIME_LIM_FEAS:
      case CPXMIP_TIME_LIM_INFEAS:
      case CPXMIP_DETTIME_LIM_FEAS:
      case CPXMIP_DETTIME_LIM_INFEAS:
      case CPXMIP_FAIL_FEAS:
      case CPXMIP_FAIL_INFEAS:
      case CPXMIP_FAIL_FEAS_NO_TREE:
      case CPXMIP_FAIL_INFEAS_NO_TREE:
      case CPXMIP_MEM_LIM_FEAS:
      case CPXMIP_MEM_LIM_INFEAS:
      case CPXMIP_ABORT_FEAS:
      case CPXMIP_ABORT_INFEAS:
      case CPXMIP_FEASIBLE:
        break;
      default:
        return std::nullopt;
    }
    double bound = 0.0;
    if (CPXgetbestobjval(env, lp, &bound) != 0) {
      return std::nullopt;
    }
    return SolverBound {
        .value = bound,
        .from_mip = true,
        .approximate = stat == CPXMIP_OPTIMAL_INFEAS,
    };
  }
  // An LP: a fixed-integer one (`CPXPROB_FIXEDMILP`) included, its bound
  // is that of the LP solved.  CPX_STAT_OPTIMAL_INFEAS and
  // CPX_STAT_NUM_BEST prove nothing.
  if (stat != CPX_STAT_OPTIMAL) {
    return std::nullopt;
  }
  int method = 0;
  int soln_type = CPX_NO_SOLN;
  int primal_feas = 0;
  int dual_feas = 0;
  double value = 0.0;
  if (CPXsolninfo(env, lp, &method, &soln_type, &primal_feas, &dual_feas) != 0)
  {
    return std::nullopt;
  }
  if (soln_type == CPX_BASIC_SOLN) {
    // An optimal basis: the objective is the dual objective too.
    if (CPXgetobjval(env, lp, &value) != 0) {
      return std::nullopt;
    }
    return SolverBound {.value = value};
  }
  // CPX_DUAL_OBJ exists only for a barrier solution without crossover; it
  // includes the objective offset, like CPXgetobjval.
  if (soln_type != CPX_NONBASIC_SOLN
      || CPXgetdblquality(env, lp, &value, CPX_DUAL_OBJ) != 0)
  {
    return std::nullopt;
  }
  return SolverBound {.value = value, .from_mip = false, .approximate = true};
}

std::optional<bool> CplexSolverBackend::accepted_relaxed_tolerance() const
{
  return m_env_lp_.lp() != nullptr
      && CPXgetstat(m_env_lp_.env(), m_env_lp_.lp()) == CPX_STAT_OPTIMAL_INFEAS
      && is_proven_optimal();
}

std::pair<int, std::string> CplexSolverBackend::raw_status() const
{
  auto* env = m_env_lp_.env();
  auto* lp = m_env_lp_.lp();
  if (env == nullptr || lp == nullptr) {
    return {-1, "no problem"};
  }
  const int stat = CPXgetstat(env, lp);
  std::array<char, CPXMESSAGEBUFSIZE> buf {};
  if (CPXgetstatstring(env, stat, buf.data()) == nullptr) {
    return {stat, "unknown"};
  }
  return {stat, std::string {buf.data()}};
}

std::optional<SolutionQuality> CplexSolverBackend::solution_quality() const
{
  auto* env = m_env_lp_.env();
  auto* lp = m_env_lp_.lp();
  if (env == nullptr || lp == nullptr) {
    return std::nullopt;
  }
  int method = 0;
  int soln_type = CPX_NO_SOLN;
  int primal_feas = 0;
  int dual_feas = 0;
  if (CPXsolninfo(env, lp, &method, &soln_type, &primal_feas, &dual_feas) != 0
      || soln_type == CPX_NO_SOLN)
  {
    return std::nullopt;
  }
  SolutionQuality q;
  const auto [code, name] = raw_status();
  q.status_code = code;
  q.status_name = name;
  const auto get = [&](int what, double& out)
  { return CPXgetdblquality(env, lp, &out, what) == 0; };
  // Residual-based measures cover every row and bound of the point
  // (barrier without crossover included); a failed read leaves 0, which
  // a caller must not mistake for "good": all six must read.
  bool ok = true;
  ok = get(CPX_MAX_PRIMAL_INFEAS, q.primal_infeas) && ok;
  ok = get(CPX_MAX_SCALED_PRIMAL_INFEAS, q.scaled_primal_infeas) && ok;
  ok = get(CPX_MAX_DUAL_INFEAS, q.dual_infeas) && ok;
  ok = get(CPX_MAX_SCALED_DUAL_INFEAS, q.scaled_dual_infeas) && ok;
  double cs = 0.0;
  const bool have_cs = get(CPX_MAX_COMP_SLACK, cs);
  ok = get(CPX_MAX_X, q.max_x) && ok;
  double pi = 0.0;
  const bool have_pi = get(CPX_MAX_PI, pi);
  if (have_cs) {
    q.comp_slack = cs;
  }
  if (have_pi) {
    q.max_pi = pi;
  }
  if (!ok) {
    return std::nullopt;
  }
  (void)CPXgetobjval(env, lp, &q.obj);
  return q;
}

bool CplexSolverBackend::is_abandoned() const
{
  const int stat = CPXgetstat(m_env_lp_.env(), m_env_lp_.lp());
  return stat == CPX_STAT_ABORT_USER || stat == CPX_STAT_ABORT_IT_LIM
      || stat == CPX_STAT_ABORT_TIME_LIM || stat == CPX_STAT_ABORT_OBJ_LIM
      || stat == CPX_STAT_NUM_BEST;
}

bool CplexSolverBackend::is_proven_primal_infeasible() const
{
  const int stat = CPXgetstat(m_env_lp_.env(), m_env_lp_.lp());
  return stat == CPX_STAT_INFEASIBLE || stat == CPXMIP_INFEASIBLE;
}

bool CplexSolverBackend::is_proven_dual_infeasible() const
{
  const int stat = CPXgetstat(m_env_lp_.env(), m_env_lp_.lp());
  return stat == CPX_STAT_UNBOUNDED || stat == CPXMIP_UNBOUNDED;
}

LPAlgo CplexSolverBackend::get_algorithm() const
{
  return m_algorithm_;
}

int CplexSolverBackend::get_threads() const
{
  return m_threads_;
}

bool CplexSolverBackend::get_presolve() const
{
  return m_presolve_;
}

int CplexSolverBackend::get_log_level() const
{
  return m_log_level_;
}

std::optional<double> CplexSolverBackend::get_mip_gap_abs() const
{
  double value = 0.0;
  if (CPXgetdblparam(m_env_lp_.env(), CPX_PARAM_EPAGAP, &value) != 0) {
    return std::nullopt;
  }
  return value;
}

SolverOptions CplexSolverBackend::optimal_options() const
{
  return {
      .algorithm = LPAlgo::barrier,
      .threads = 0,
      .presolve = true,
      .scaling = SolverScaling::automatic,
      .max_fallbacks = 2,
  };
}

void CplexSolverBackend::apply_options(const SolverOptions& opts)
{
  if (m_env_options_current_ && m_prep_.options == opts) {
    ++m_param_stats_.skips;
    return;  // env already holds exactly these parameters
  }
  const auto t0 = std::chrono::steady_clock::now();
  m_prep_.options = opts;
  m_algorithm_ = opts.algorithm;
  m_threads_ = opts.threads;
  m_presolve_ = opts.presolve;
  m_log_level_ = opts.log_level;
  apply_options_to_env(m_env_lp_.env(), opts);
  const bool reset = opts.reset_native_params_enabled()
      || (opts.param_file.has_value() && !opts.param_file->empty());
  if (reset) {
    // The reset cleared an engaged robust solve's tolerances: it is
    // session state on top of the options (as after a reload).
    reapply_robust_state();
  }
  m_env_options_current_ = true;
  ++m_param_stats_.applies;
  if (reset) {
    ++m_param_stats_.resets;  // apply_options_to_env: CPXsetdefaults
  }
  const double dt =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();
  m_param_stats_.apply_seconds += dt;
  note_cplex_param_apply(dt, reset);
}

auto CplexSolverBackend::get_native_option(std::string_view name) const
    -> std::optional<NativeOptionValue>
{
  // CPXgetparamnum takes both spellings: `CPXPARAM_Threads` (V12.6+) and
  // `CPX_PARAM_THREADS`.
  auto* const env = m_env_lp_.env();
  if (env == nullptr) {
    return std::nullopt;
  }
  const std::string key {name};
  int num = 0;
  int type = CPX_PARAMTYPE_NONE;
  if (CPXgetparamnum(env, key.c_str(), &num) != 0
      || CPXgetparamtype(env, num, &type) != 0)
  {
    return std::nullopt;
  }
  switch (type) {
    case CPX_PARAMTYPE_INT: {
      int v = 0;
      if (CPXgetintparam(env, num, &v) == 0) {
        return NativeOptionValue {static_cast<std::int64_t>(v)};
      }
      break;
    }
    case CPX_PARAMTYPE_LONG: {
      CPXLONG v = 0;
      if (CPXgetlongparam(env, num, &v) == 0) {
        return NativeOptionValue {static_cast<std::int64_t>(v)};
      }
      break;
    }
    case CPX_PARAMTYPE_DOUBLE: {
      double v = 0.0;
      if (CPXgetdblparam(env, num, &v) == 0) {
        return NativeOptionValue {v};
      }
      break;
    }
    case CPX_PARAMTYPE_STRING: {
      std::array<char, CPX_STR_PARAM_MAX> buf {};
      if (CPXgetstrparam(env, num, buf.data()) == 0) {
        return NativeOptionValue {std::string {buf.data()}};
      }
      break;
    }
    default:
      break;
  }
  return std::nullopt;
}

std::optional<double> CplexSolverBackend::get_kappa() const
{
  // CPX_KAPPA requires a valid basis.  After a barrier solve without
  // crossover CPLEX has no basis and CPXgetdblquality returns a non-zero
  // status; we propagate that as nullopt.  We do NOT try to sniff the
  // solution method here — the CPXgetdblquality return code is the
  // authoritative signal.
  const auto mode = m_prep_.kappa_mode();
  if (mode == KappaMode::off) {
    return std::nullopt;
  }
  const int what = mode == KappaMode::exact ? CPX_EXACT_KAPPA : CPX_KAPPA;
  double kappa = 0.0;
  if (CPXgetdblquality(m_env_lp_.env(), m_env_lp_.lp(), &kappa, what) != 0) {
    return std::nullopt;
  }
  // Status 0 does not mean a finite value: when CPLEX cannot bound the
  // condition of the final basis (numerically singular: the log then
  // shows "Repairing basis singularity" / a raised Markowitz threshold)
  // it fills its huge-value sentinel 1e75.  That is "no condition
  // number", not kappa = 1e75.
  if (is_infinite_kappa(kappa)) {
    static std::atomic_flag warned = ATOMIC_FLAG_INIT;
    if (!warned.test_and_set(std::memory_order_relaxed)) {
      SPDLOG_WARN(
          "CPLEX: {} returned its infinity sentinel {:g}: the final basis "
          "is numerically singular (no finite condition estimate); kappa "
          "is reported as unavailable (logged once)",
          what == CPX_EXACT_KAPPA ? "CPX_EXACT_KAPPA" : "CPX_KAPPA",
          kappa);
    }
    return std::nullopt;
  }
  return finite_kappa(kappa);
}

void CplexSolverBackend::open_log(FILE* /*file*/, int level)
{
  m_env_options_current_ = false;
  m_open_log_level_ = std::max(level, 0);
  CPXsetintparam(
      m_env_lp_.env(), CPX_PARAM_SCRIND, level > 0 ? CPX_ON : CPX_OFF);
}

void CplexSolverBackend::close_log()
{
  m_env_options_current_ = false;
  m_open_log_level_ = 0;
  CPXsetintparam(m_env_lp_.env(), CPX_PARAM_SCRIND, CPX_OFF);
}

void CplexSolverBackend::set_log_filename(const std::string& filename,
                                          int level)
{
  m_env_options_current_ = false;
  // Only enable file logging when the caller actually wants it.  Otherwise
  // leave CPLEX silent — critical for avoiding a spurious cplex.log in the
  // working directory.
  if (level > 0 && !filename.empty()) {
    m_prep_.log_filename = filename;
    m_prep_.log_level = level;
    apply_log_filename_to_env(m_env_lp_.env(), filename, level);
  }
}

void CplexSolverBackend::clear_log_filename()
{
  m_env_options_current_ = false;
  m_prep_.log_filename.clear();
  m_prep_.log_level = 0;
  CPXsetlogfilename(m_env_lp_.env(), nullptr, nullptr);
  CPXsetintparam(m_env_lp_.env(), CPX_PARAM_SCRIND, CPX_OFF);
}

void CplexSolverBackend::push_names(const std::vector<std::string>& col_names,
                                    const std::vector<std::string>& row_names)
{
  // CPXchgcolname / CPXchgrowname walk an internal CPLEX name table on
  // every call, so the previous per-column / per-row loop became O(N^2)
  // and dominated `write_lp` on large cases before the file was even
  // opened.
  // Fix: pack non-empty (index, name) pairs into a single bulk-array
  // call.  Empty entries are skipped to preserve the previous "leave
  // unnamed columns blank" behaviour.
  const auto push =
      [&](const std::vector<std::string>& names, auto chg_fn, const char* kind)
  {
    std::vector<int> indices;
    std::vector<char*> name_ptrs;
    std::vector<std::string> name_bufs;
    indices.reserve(names.size());
    name_ptrs.reserve(names.size());
    name_bufs.reserve(names.size());
    for (size_t i = 0; i < names.size(); ++i) {
      if (names[i].empty()) {
        continue;
      }
      name_bufs.emplace_back(names[i]);
      indices.push_back(static_cast<int>(i));
    }
    name_ptrs.resize(name_bufs.size());
    for (size_t k = 0; k < name_bufs.size(); ++k) {
      name_ptrs[k] = name_bufs[k].data();
    }
    if (indices.empty()) {
      return;
    }
    const int status = chg_fn(m_env_lp_.env(),
                              m_env_lp_.lp(),
                              static_cast<int>(indices.size()),
                              indices.data(),
                              name_ptrs.data());
    if (status != 0) {
      SPDLOG_WARN("CPLEX: bulk {} rename failed with status {}", kind, status);
    }
  };

  push(col_names, &CPXchgcolname, "column");
  push(row_names, &CPXchgrowname, "row");
}

bool CplexSolverBackend::write_lp(const char* filename, LpFileFormat format)
{
  // CPLEX writes both with their names; MPS gets MARKER sections for the
  // integer columns.
  const auto file = lp_file_path(filename, format);
  const char* type = format == LpFileFormat::mps ? "MPS" : "LP";
  return CPXwriteprob(m_env_lp_.env(), m_env_lp_.lp(), file.c_str(), type) == 0;
}

std::unique_ptr<SolverBackend> CplexSolverBackend::clone() const
{
  auto cloned = std::make_unique<CplexSolverBackend>();

  // The clone owns its own env+lp pair — no sharing with the source.
  //
  //   1. Propagate the preparation state so the new env mirrors the
  //      source's options, log settings, and prob name.
  //   2. Rebuild env+lp through CplexEnvLp's ctor: a fresh CPXopenCPLEX
  //      call yields an independent environment, and a fresh
  //      CPXcreateprob gives it an empty problem.
  //   3. Deep-copy the source problem into the clone's own environment
  //      via CPXcloneprob, replacing the empty lp.
  //
  // When the returned clone is destroyed, CplexEnvLp's destructor calls
  // CPXfreeprob on its own lp and CPXcloseCPLEX on its own env — no
  // aliasing with the source, so destruction is always clean.
  cloned->m_prep_ = m_prep_;
  cloned->m_algorithm_ = m_algorithm_;
  cloned->m_threads_ = m_threads_;
  cloned->m_presolve_ = m_presolve_;
  cloned->m_log_level_ = m_log_level_;
  // CPXcloneprob deep-copies the objective offset natively; mirror the cached
  // scalar so a later set_obj_offset/reload on the clone stays consistent.
  cloned->m_obj_offset_ = m_obj_offset_;
  cloned->reset_env_lp();

  int status = 0;
  cpxlp* const cloned_lp =
      CPXcloneprob(cloned->m_env_lp_.env(), m_env_lp_.lp(), &status);
  if (cloned_lp == nullptr) {
    gtopt::log_and_throw(
        std::format("CPLEX: CPXcloneprob failed with status {}", status));
  }
  cloned->m_env_lp_.reset_lp(cloned_lp);

  return cloned;
}

}  // namespace gtopt
