/**
 * @file      cuopt_solver_backend.cpp
 * @brief     NVIDIA cuOpt (GPU) solver backend implementation
 * @date      Tue Jun 10 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See cuopt_solver_backend.hpp for the buffer-and-replay design rationale.
 * The mutator buffering, CSR lowering, GPU solve, and primal/dual/RC
 * snapshot are implemented here.  Items still requiring validation /
 * hardening are flagged `TODO(cuopt)` and summarized at the bottom.
 */

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "cuopt_solver_backend.hpp"

// cuOpt ≥ 25.12 renamed the C-API include tree from linear_programming/ to
// mathematical_optimization/ (the old cuopt_c.h remains as a deprecated
// shim, constants.h was removed outright); support both layouts.
#if __has_include(<cuopt/mathematical_optimization/cuopt_c.h>)
#  include <cuopt/mathematical_optimization/constants.h>
#  include <cuopt/mathematical_optimization/cuopt_c.h>
#else
#  include <cuopt/linear_programming/constants.h>
#  include <cuopt/linear_programming/cuopt_c.h>
#endif
#include <dlfcn.h>
// Pluggable-backend keys (cuOpt fork with CUOPT_GTLU_FACTOR / HiGHS crossover);
// older cuOpt headers do not define them and reject the keys at run time.
#ifndef CUOPT_SIMPLEX_FACTOR_BACKEND
#  define CUOPT_SIMPLEX_FACTOR_BACKEND "simplex_factor_backend"
#endif
#ifndef CUOPT_CROSSOVER_BACKEND
#  define CUOPT_CROSSOVER_BACKEND "crossover_backend"
#endif
// Barrier tolerances (cuOpt fork); older headers do not define the keys.
#ifndef CUOPT_BARRIER_FEASIBILITY_TOLERANCE
#  define CUOPT_BARRIER_FEASIBILITY_TOLERANCE "barrier_feasibility_tolerance"
#endif
#ifndef CUOPT_BARRIER_COMPLEMENTARITY_TOLERANCE
#  define CUOPT_BARRIER_COMPLEMENTARITY_TOLERANCE \
    "barrier_complementarity_tolerance"
#endif
#ifndef CUOPT_BARRIER_OBJECTIVE_GAP_TOLERANCE
#  define CUOPT_BARRIER_OBJECTIVE_GAP_TOLERANCE \
    "barrier_objective_gap_tolerance"
#endif
#ifndef CUOPT_CROSSOVER_HIGHS_CLEANUP
#  define CUOPT_CROSSOVER_HIGHS_CLEANUP "crossover_highs_cleanup"
#endif
// The libhighs this gtopt was built with ("" without the HiGHS plugin).
#ifndef GTOPT_CUOPT_HIGHS_LIBRARY
#  define GTOPT_CUOPT_HIGHS_LIBRARY ""
#endif
#include <gtopt/cuda_gpu_probe.hpp>
#include <gtopt/cuopt_backend_options.hpp>
#include <gtopt/cuopt_barrier_interior.hpp>
#include <gtopt/cuopt_interrupt.hpp>
#include <gtopt/cuopt_mip_defaults.hpp>
#include <gtopt/cuopt_mip_start.hpp>
#include <gtopt/cuopt_pdlp_scaling.hpp>
#include <gtopt/cuopt_point_check.hpp>
#include <gtopt/cuopt_presolve_default.hpp>
#include <gtopt/cuopt_remote_guard.hpp>
#include <gtopt/cuopt_solution_read.hpp>
#include <gtopt/cuopt_solve_attempt.hpp>
#include <gtopt/cuopt_stopping_criterion.hpp>
#include <gtopt/cuopt_tolerances.hpp>
#include <gtopt/cuopt_version.hpp>
#include <gtopt/cuopt_vertex_check.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/log_and_throw.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/solver_cfg.hpp>
#include <gtopt/solver_unavailable_error.hpp>

namespace gtopt
{

namespace
{

/// gtopt's conventional "no bound" sentinel.  cuOpt's own CUOPT_INFINITY is
/// `inf`, but gtopt data and `auto_scale_*` use 1e30, so we report 1e30 from
/// `infinity()` / `plugin_infinity()` and clamp magnitudes >= 1e30 to
/// CUOPT_INFINITY when lowering bounds into the problem object.
constexpr double k_gtopt_inf = 1e30;

/// Map gtopt magnitudes at/above the sentinel to cuOpt's infinity so the
/// GPU solver treats them as "unbounded" rather than a finite 1e30 bound.
[[nodiscard]] double to_cuopt_bound(double v) noexcept
{
  if (v >= k_gtopt_inf) {
    return CUOPT_INFINITY;
  }
  if (v <= -k_gtopt_inf) {
    return -CUOPT_INFINITY;
  }
  return v;
}

/// Log and throw on a non-success cuOpt status code, naming the failing call.
/// Follows the gtopt convention (format the message once, log it, then throw
/// the same text) so cuOpt API failures land in the log before propagating.
void check(cuopt_int_t status, const char* what)
{
  if (status != CUOPT_SUCCESS) {
    log_and_throw(std::format("cuopt: {} failed with status {}", what, status));
  }
}

/// Process-global serialization mutex for every cuOpt C-API interaction.
///
/// cuOpt's library-global state is NOT thread-safe: its `rapids_logger`
/// singleton and the lazy cuBLAS/raft handle init are shared across threads.
/// gtopt's SDDP work pool dispatches multiple scene solves concurrently, so
/// two overlapping `cuOptSolve`/`cuOptSet*` calls race — observed as either a
/// pure-virtual abort (the logger's sink vtable mutated mid-call) or a hang
/// (two threads in `cublasLtCtxInit` at once).  The single GPU time-slices
/// kernels across contexts in Default compute mode, so serializing solves
/// costs no real throughput.  See TODO(cuopt) S8 at the bottom of this file.
///
/// MULTI-GPU: this lock is *process-global* by design, not per-device, and is
/// correct on any GPU count.  The `rapids_logger` singleton (root cause #1)
/// lives in host memory and is shared across every device, so a per-GPU mutex
/// would still race on it — a global lock is mandatory for correctness.  The
/// trade-off is that it also serializes the GPU-compute portion across all
/// devices, so it does NOT exploit multi-GPU parallelism.  That is acceptable
/// today because this backend has no device-assignment logic (every
/// `cuOptSolve` targets the default CUDA device).  True multi-GPU *scaling*
/// requires per-instance device pinning (`cudaSetDevice`/CUDA_VISIBLE_DEVICES)
/// plus a two-tier lock — a process-global lock only around the logger/settings
/// init and a per-device lock around the solve — which is deferred to the
/// GPU-aware work-pool work (see the resource-manager proposal, phase P1).
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::mutex g_cuopt_global_mutex;

/// Host-side CSR lowering of a `CuOptModel`, ready for
/// `cuOptCreateRangedProblem`.  Pure host work — build it OUTSIDE
/// `g_cuopt_global_mutex` so it can overlap another thread's GPU solve.
struct LoweredModel
{
  std::vector<cuopt_int_t> row_offsets {};
  std::vector<cuopt_int_t> col_indices {};
  std::vector<cuopt_float_t> coeff_values {};
  std::vector<cuopt_float_t> con_lb {};
  std::vector<cuopt_float_t> con_ub {};
  std::vector<cuopt_float_t> var_lb {};
  std::vector<cuopt_float_t> var_ub {};
};

[[nodiscard]] LoweredModel lower_model(const CuOptModel& model)
{
  const int ncols = model.num_cols;
  const int nrows = model.num_rows;

  // Every array handed to cuOpt is read with the dimensions alone: a
  // mismatch, an out-of-range column, or more nonzeros than cuopt_int_t
  // holds (int32 in the 26.x wheels) would make cuOpt read past a host
  // buffer or wrap the CSR offsets.  Refuse such a model here.
  const auto un = static_cast<size_t>(ncols);
  const auto um = static_cast<size_t>(nrows);
  if (ncols < 0 || nrows < 0 || model.col_lb.size() != un
      || model.col_ub.size() != un || model.col_obj.size() != un
      || model.col_type.size() != un || model.row_lb.size() != um
      || model.row_ub.size() != um || model.row_entries.size() != um)
  {
    log_and_throw(std::format(
        "cuopt: inconsistent host model ({} cols, {} rows)", ncols, nrows));
  }
  size_t nnz = 0;
  for (const auto& entries : model.row_entries) {
    nnz += entries.size();
  }
  if (nnz > static_cast<size_t>(std::numeric_limits<cuopt_int_t>::max())) {
    log_and_throw(
        std::format("cuopt: {} nonzeros exceed the {}-bit index type of this "
                    "cuOpt build",
                    nnz,
                    sizeof(cuopt_int_t) * 8));
  }

  LoweredModel lm;
  lm.row_offsets.reserve(um + 1);
  lm.col_indices.reserve(nnz);
  lm.coeff_values.reserve(nnz);
  lm.row_offsets.push_back(0);
  for (int r = 0; r < nrows; ++r) {
    for (const auto& [col, val] : model.row_entries[static_cast<size_t>(r)]) {
      if (col < 0 || col >= ncols) {
        log_and_throw(std::format(
            "cuopt: row {} references column {} (model has {} columns)",
            r,
            col,
            ncols));
      }
      lm.col_indices.push_back(col);
      lm.coeff_values.push_back(val);
    }
    lm.row_offsets.push_back(static_cast<cuopt_int_t>(lm.col_indices.size()));
  }

  lm.con_lb.resize(static_cast<size_t>(nrows));
  lm.con_ub.resize(static_cast<size_t>(nrows));
  for (int r = 0; r < nrows; ++r) {
    lm.con_lb[static_cast<size_t>(r)] = to_cuopt_bound(model.row_lb[r]);
    lm.con_ub[static_cast<size_t>(r)] = to_cuopt_bound(model.row_ub[r]);
  }

  lm.var_lb.resize(static_cast<size_t>(ncols));
  lm.var_ub.resize(static_cast<size_t>(ncols));
  for (int j = 0; j < ncols; ++j) {
    lm.var_lb[static_cast<size_t>(j)] = to_cuopt_bound(model.col_lb[j]);
    lm.var_ub[static_cast<size_t>(j)] = to_cuopt_bound(model.col_ub[j]);
  }
  return lm;
}

// ---- cuOpt tuning-file named values ----------------------------------------
//
// Per-key EnumEntry tables (the project's named-enum framework — see
// enum_option.hpp) so ``cuopt.cfg`` / legacy ``cuopt.prm`` can use the
// documented names instead of integer codes.  The integer values are cuOpt's
// own codes from ``constants.h``; ``is_alias`` entries tolerate the common
// alternate spellings.  Loading + translation is the shared
// ``gtopt::load_solver_cfg`` (solver_cfg.hpp): numbers always pass through,
// unknown symbolic values are dropped with an expected-names warning, and
// any key OUTSIDE these tables still accepts generic true/false/on/off.

inline constexpr auto cuopt_method_entries = std::to_array<EnumEntry<int>>({
    {.name = "concurrent", .value = CUOPT_METHOD_CONCURRENT},
    {.name = "pdlp", .value = CUOPT_METHOD_PDLP},
    {.name = "dual_simplex", .value = CUOPT_METHOD_DUAL_SIMPLEX},
    {.name = "barrier", .value = CUOPT_METHOD_BARRIER},
    {.name = "primal", .value = CUOPT_METHOD_PDLP, .is_alias = true},
    {.name = "dual", .value = CUOPT_METHOD_DUAL_SIMPLEX, .is_alias = true},
});

inline constexpr auto cuopt_presolve_entries = std::to_array<EnumEntry<int>>({
    {.name = "default", .value = CUOPT_PRESOLVE_DEFAULT},
    {.name = "off", .value = CUOPT_PRESOLVE_OFF},
    {.name = "papilo", .value = CUOPT_PRESOLVE_PAPILO},
    {.name = "pslp", .value = CUOPT_PRESOLVE_PSLP},
    {.name = "none", .value = CUOPT_PRESOLVE_OFF, .is_alias = true},
});

inline constexpr auto cuopt_pdlp_mode_entries = std::to_array<EnumEntry<int>>({
    {.name = "stable1", .value = CUOPT_PDLP_SOLVER_MODE_STABLE1},
    {.name = "stable2", .value = CUOPT_PDLP_SOLVER_MODE_STABLE2},
    {.name = "methodical1", .value = CUOPT_PDLP_SOLVER_MODE_METHODICAL1},
    {.name = "fast1", .value = CUOPT_PDLP_SOLVER_MODE_FAST1},
    {.name = "stable3", .value = CUOPT_PDLP_SOLVER_MODE_STABLE3},
});

inline constexpr auto cuopt_precision_entries = std::to_array<EnumEntry<int>>({
    {.name = "default", .value = CUOPT_PDLP_DEFAULT_PRECISION},
    {.name = "single", .value = CUOPT_PDLP_SINGLE_PRECISION},
    {.name = "double", .value = CUOPT_PDLP_DOUBLE_PRECISION},
    {.name = "mixed", .value = CUOPT_PDLP_MIXED_PRECISION},
    {.name = "fp32", .value = CUOPT_PDLP_SINGLE_PRECISION, .is_alias = true},
    {.name = "fp64", .value = CUOPT_PDLP_DOUBLE_PRECISION, .is_alias = true},
});

inline constexpr auto cuopt_determinism_entries =
    std::to_array<EnumEntry<int>>({
        {.name = "opportunistic", .value = CUOPT_MODE_OPPORTUNISTIC},
        {.name = "deterministic", .value = CUOPT_MODE_DETERMINISTIC},
    });

inline constexpr auto cuopt_mip_scaling_entries =
    std::to_array<EnumEntry<int>>({
        {.name = "off", .value = CUOPT_MIP_SCALING_OFF},
        {.name = "on", .value = CUOPT_MIP_SCALING_ON},
        {.name = "no_objective", .value = CUOPT_MIP_SCALING_NO_OBJECTIVE},
    });

inline constexpr auto cuopt_cfg_enum_keys = std::to_array<SolverCfgEnumKey>({
    {.key = CUOPT_METHOD, .entries = cuopt_method_entries},
    {.key = CUOPT_PRESOLVE, .entries = cuopt_presolve_entries},
    {.key = CUOPT_PDLP_SOLVER_MODE, .entries = cuopt_pdlp_mode_entries},
    {.key = CUOPT_PDLP_PRECISION, .entries = cuopt_precision_entries},
    {.key = CUOPT_MIP_DETERMINISM_MODE, .entries = cuopt_determinism_entries},
    {.key = CUOPT_MIP_SCALING, .entries = cuopt_mip_scaling_entries},
    {.key = CUOPT_SIMPLEX_FACTOR_BACKEND,
     .entries = cuopt_factor_backend_entries},
    {.key = CUOPT_CROSSOVER_BACKEND,
     .entries = cuopt_crossover_backend_entries},
    {.key = CUOPT_CROSSOVER_HIGHS_CLEANUP,
     .entries = cuopt_crossover_highs_cleanup_entries},
});

static_assert(std::string_view {CUOPT_SIMPLEX_FACTOR_BACKEND}
              == k_cuopt_simplex_factor_backend);
static_assert(std::string_view {CUOPT_CROSSOVER_BACKEND}
              == k_cuopt_crossover_backend);
static_assert(std::string_view {CUOPT_CROSSOVER_HIGHS_CLEANUP}
              == k_cuopt_crossover_highs_cleanup);

/// The libhighs of gtopt's HiGHS plugin (`cuopt_highs_library`): this
/// plugin sits next to it.  Looked up once per process.
[[nodiscard]] const std::filesystem::path& own_highs_library()
{
  static const std::filesystem::path library = []
  {
    Dl_info info {};
    std::filesystem::path plugin_dir;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    if (::dladdr(reinterpret_cast<const void*>(&own_highs_library), &info) != 0
        && info.dli_fname != nullptr)
    {
      std::error_code ec;
      plugin_dir = std::filesystem::absolute(info.dli_fname, ec).parent_path();
    }
    return cuopt_highs_library(plugin_dir, GTOPT_CUOPT_HIGHS_LIBRARY);
  }();
  return library;
}

/// The highs_xover_* ABI of @p library.  The handle stays open, as cuOpt's
/// does; a bare name would go through the loader's search path, so only an
/// absolute one is opened.
[[nodiscard]] CuOptHighsXoverProbe probe_highs_library(
    const std::string& library)
{
  void* handle = std::filesystem::path {library}.is_absolute()
      ? ::dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL)
      : nullptr;
  return probe_cuopt_highs_xover(
      [handle](const char* sym) -> void*
      { return handle != nullptr ? ::dlsym(handle, sym) : nullptr; });
}

/// True when the libhighs of gtopt's HiGHS plugin can run cuOpt's
/// crossover.  Looked up once per process.
[[nodiscard]] bool own_highs_has_xover()
{
  static const bool available =
      probe_highs_library(own_highs_library().string()).available;
  return available;
}

/// Warn once (even with solver console logging off) when
/// `crossover_backend = highs` is requested but @p library (what cuOpt will
/// load) does not export the highs_xover_* ABI: cuOpt then degrades to
/// native.
void note_cuopt_highs_xover_availability(const std::string& library)
{
  static std::once_flag once;
  std::call_once(once,
                 [&library]
                 {
                   const auto probe = probe_highs_library(library);
                   if (!probe.available) {
                     SPDLOG_WARN("{} (crossover_highs_library = '{}')",
                                 probe.warning,
                                 library);
                   } else {
                     SPDLOG_DEBUG("cuOpt crossover_backend=highs: {} from {}",
                                  probe.build_info,
                                  library);
                   }
                 });
}

/// `cuOptSetInterruptFlag` of the loaded libcuopt, or nullptr when it does
/// not export it (upstream cuOpt).  Looked up once per process.
[[nodiscard]] cuopt_set_interrupt_flag_fn cuopt_interrupt_setter()
{
  static const cuopt_set_interrupt_flag_fn setter = []
  {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    auto* fn = reinterpret_cast<cuopt_set_interrupt_flag_fn>(
        ::dlsym(RTLD_DEFAULT, k_cuopt_set_interrupt_flag_symbol));
    SPDLOG_DEBUG("cuopt: {} {}",
                 k_cuopt_set_interrupt_flag_symbol,
                 fn != nullptr ? "available: solves are interruptible"
                               : "not exported: solves run to their end");
    return fn;
  }();
  return setter;
}

/// Build the immutable cuOpt problem object from a lowered model.  Ranged
/// form maps gtopt's (row_lb, row_ub) pair directly — no sense/RHS
/// conversion.  Caller must hold `g_cuopt_global_mutex`; @p problem is
/// owned by the caller's `CuOptHandles` (destroyed even when this throws).
void create_ranged_problem(const CuOptModel& model,
                           const LoweredModel& lm,
                           cuOptOptimizationProblem& problem)
{
  check(cuOptCreateRangedProblem(model.num_rows,
                                 model.num_cols,
                                 CUOPT_MINIMIZE,
                                 // The constant goes to cuOpt itself: the
                                 // barrier and PDLP stopping tests are
                                 // relative to |objective| (barrier:
                                 // complementarity / (1 + |c.x + offset|)),
                                 // so solving without it measures them on
                                 // |c.x|, which can be orders of magnitude
                                 // larger than the real objective.
                                 model.obj_offset,
                                 model.col_obj.data(),
                                 lm.row_offsets.data(),
                                 lm.col_indices.data(),
                                 lm.coeff_values.data(),
                                 lm.con_lb.data(),
                                 lm.con_ub.data(),
                                 lm.var_lb.data(),
                                 lm.var_ub.data(),
                                 model.col_type.data(),
                                 &problem),
        "cuOptCreateRangedProblem");
}

/// The three cuOpt objects of one solve, destroyed on every exit path —
/// a throw from a failed cuOptCreateSolverSettings / cuOptAddMIPStart used
/// to leak the problem (and its device copy) on a GPU shared with other
/// tenants.  Declare it AFTER the `g_cuopt_global_mutex` lock so the
/// destroys run while the lock is still held.
struct CuOptHandles
{
  cuOptOptimizationProblem problem {nullptr};
  cuOptSolverSettings settings {nullptr};
  cuOptSolution solution {nullptr};

  CuOptHandles() = default;
  CuOptHandles(const CuOptHandles&) = delete;
  CuOptHandles& operator=(const CuOptHandles&) = delete;
  CuOptHandles(CuOptHandles&&) = delete;
  CuOptHandles& operator=(CuOptHandles&&) = delete;
  ~CuOptHandles()
  {
    if (solution != nullptr) {
      cuOptDestroySolution(&solution);
    }
    if (settings != nullptr) {
      cuOptDestroySolverSettings(&settings);
    }
    if (problem != nullptr) {
      cuOptDestroyProblem(&problem);
    }
  }
};

static_assert(k_cuopt_term_no_termination
              == CUOPT_TERMINATION_STATUS_NO_TERMINATION);
static_assert(k_cuopt_term_numerical_error
              == CUOPT_TERMINATION_STATUS_NUMERICAL_ERROR);
// cuopt_termination_name() (cuopt_solve_attempt.hpp) names these codes.
static_assert(CUOPT_TERMINATION_STATUS_OPTIMAL == 1);
static_assert(CUOPT_TERMINATION_STATUS_INFEASIBLE == 2);
static_assert(CUOPT_TERMINATION_STATUS_UNBOUNDED == 3);
static_assert(CUOPT_TERMINATION_STATUS_ITERATION_LIMIT == 4);
static_assert(CUOPT_TERMINATION_STATUS_TIME_LIMIT == 5);
static_assert(CUOPT_TERMINATION_STATUS_PRIMAL_FEASIBLE == 7);
#ifdef CUOPT_TERMINATION_STATUS_FEASIBLE_FOUND
static_assert(CUOPT_TERMINATION_STATUS_FEASIBLE_FOUND == 8);
#endif
#ifdef CUOPT_TERMINATION_STATUS_INTERRUPTED
static_assert(CUOPT_TERMINATION_STATUS_INTERRUPTED
              == k_cuopt_termination_interrupted);
#endif
static_assert(k_cuopt_presolve_default == CUOPT_PRESOLVE_DEFAULT);
static_assert(k_cuopt_presolve_off == CUOPT_PRESOLVE_OFF);
static_assert(k_cuopt_presolve_pslp == CUOPT_PRESOLVE_PSLP);

/// The loaded cuOpt release (cuopt_version.hpp): the `cuOptGetVersion`
/// triple plus the pre-release flag of the wheel's VERSION file next to
/// the loaded library.  Read once per process.
[[nodiscard]] const CuOptVersion& loaded_cuopt_version()
{
  static const CuOptVersion version = []
  {
    cuopt_int_t maj = 0;
    cuopt_int_t min = 0;
    cuopt_int_t pat = 0;
    cuOptGetVersion(&maj, &min, &pat);
    std::optional<CuOptVersion> file_version;
    Dl_info info {};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    if (dladdr(reinterpret_cast<const void*>(&cuOptGetVersion), &info) != 0
        && info.dli_fname != nullptr)
    {
      std::ifstream in(cuopt_version_file_for_library(
          std::filesystem::path {info.dli_fname}));
      std::string line;
      if (in && std::getline(in, line)) {
        file_version = parse_cuopt_version(line);
      }
    }
    const auto v = cuopt_runtime_version(static_cast<int>(maj),
                                         static_cast<int>(min),
                                         static_cast<int>(pat),
                                         file_version);
    if (v.prerelease) {
      const auto gate = cuopt_gate_version(v);
      SPDLOG_INFO(
          "cuOpt {}.{}.{} is a pre-release: its version-gated fixes are "
          "not assumed (gated as cuOpt {}.{})",
          v.major,
          v.minor,
          v.patch,
          gate.major,
          gate.minor);
    }
    return v;
  }();
  return version;
}

/// "major.minor.patch[-pre]" of the loaded cuOpt, for messages.
[[nodiscard]] std::string loaded_cuopt_version_text()
{
  const auto& v = loaded_cuopt_version();
  return std::format(
      "{}.{}.{}{}", v.major, v.minor, v.patch, v.prerelease ? "-pre" : "");
}

/// Default `CUOPT_PRESOLVE` for an LP / MIP under the loaded cuOpt version
/// (policy and reasons: cuopt_presolve_default.hpp).
[[nodiscard]] cuopt_int_t cuopt_presolve_for_model(bool is_mip)
{
  const auto gate = cuopt_gate_version(loaded_cuopt_version());
  return static_cast<cuopt_int_t>(
      cuopt_default_presolve(is_mip, gate.major, gate.minor));
}

/// Text of a cuOpt C-API return status (`cuopt/status_codes.h`), e.g.
/// " (CUOPT_VALIDATION_ERROR)"; empty for a code the header does not name.
[[nodiscard]] std::string_view cuopt_status_text(cuopt_int_t status) noexcept
{
  switch (status) {
#ifdef CUOPT_INVALID_ARGUMENT
    case CUOPT_INVALID_ARGUMENT:
      return " (CUOPT_INVALID_ARGUMENT)";
#endif
#ifdef CUOPT_MPS_FILE_ERROR
    case CUOPT_MPS_FILE_ERROR:
      return " (CUOPT_MPS_FILE_ERROR)";
#endif
#ifdef CUOPT_MPS_PARSE_ERROR
    case CUOPT_MPS_PARSE_ERROR:
      return " (CUOPT_MPS_PARSE_ERROR)";
#endif
#ifdef CUOPT_VALIDATION_ERROR
    case CUOPT_VALIDATION_ERROR:
      return " (CUOPT_VALIDATION_ERROR)";
#endif
#ifdef CUOPT_OUT_OF_MEMORY
    case CUOPT_OUT_OF_MEMORY:
      return " (CUOPT_OUT_OF_MEMORY: GPU out of memory)";
#endif
#ifdef CUOPT_RUNTIME_ERROR
    case CUOPT_RUNTIME_ERROR:
      return " (CUOPT_RUNTIME_ERROR)";
#endif
    default:
      return "";
  }
}

/// Throw `SolverUnavailableError` ("cuOpt: no NVIDIA GPU available on this
/// host (...)") unless the CUDA driver sees a GPU.  Probed once per process
/// and cached: the answer cannot change while the process runs.
void require_cuda_gpu()
{
  static const std::optional<std::string> no_gpu_reason = probe_cuda_gpu();
  if (no_gpu_reason.has_value()) {
    log_and_throw_unavailable(no_gpu_message(*no_gpu_reason));
  }
}

/// Refuse cuOpt's env-driven remote (gRPC) execution unless explicitly
/// allowed (see cuopt_remote_guard.hpp).  Not cached: the environment is
/// re-read on every backend creation and solve, so a variable set after
/// the first solve is still caught.  The opt-in warning is logged once.
void require_local_cuopt_execution()
{
  const auto check = check_cuopt_remote_env();
  if (check.verdict == CuOptRemoteVerdict::refused) {
    log_and_throw_unavailable(check.message);
  }
  if (check.verdict == CuOptRemoteVerdict::allowed) {
    static std::once_flag warned;
    std::call_once(warned, [&] { SPDLOG_WARN("{}", check.message); });
  }
}

// ---- barrier interior result (internal #1093) ------------------------------

static_assert(CUOPT_METHOD_BARRIER == k_cuopt_solved_by_barrier);
static_assert(CUOPT_METHOD_CONCURRENT == k_cuopt_method_concurrent);
static_assert(CUOPT_METHOD_DUAL_SIMPLEX == k_cuopt_method_dual_simplex);
static_assert(CUOPT_METHOD_BARRIER == k_cuopt_method_barrier);
static_assert(CUOPT_METHOD_PDLP == k_cuopt_method_pdlp);

/// True when this host runs a WSL2 kernel (read once from
/// /proc/sys/kernel/osrelease, else /proc/version).
[[nodiscard]] bool host_is_wsl()
{
  static const bool wsl = []
  {
    for (const char* path : {"/proc/sys/kernel/osrelease", "/proc/version"}) {
      std::ifstream in(path);
      std::string line;
      if (in && std::getline(in, line)) {
        return kernel_string_is_wsl(line);
      }
    }
    return false;
  }();
  return wsl;
}

/// Warn once per process when an LP result is the barrier interior point
/// although crossover was requested (cuopt_result_is_barrier_interior()).
/// Caller holds `g_cuopt_global_mutex`.
void warn_if_barrier_interior(cuOptSolution solution,
                              bool crossover,
                              bool lone_barrier_returns_vertex)
{
  cuopt_int_t solved_by = CUOPT_METHOD_UNSET;
  if (cuOptGetSolutionIntAttribute(
          solution, CUOPT_SOLUTION_ATTR_LP_SOLVED_BY, &solved_by)
      != CUOPT_SUCCESS)
  {
    return;
  }
  if (!cuopt_result_is_barrier_interior(
          static_cast<int>(solved_by), crossover, lone_barrier_returns_vertex))
  {
    return;
  }
  static std::once_flag warned;
  std::call_once(
      warned,
      []
      {
        const auto& v = loaded_cuopt_version();
        SPDLOG_WARN("{}",
                    cuopt_interior_result_warning(v.major, v.minor, v.patch));
      });
}

// ---- LP stopping criterion ------------------------------------------------

#ifdef CUOPT_SOLUTION_ATTR_LP_STOPPING_CRITERION
static_assert(CUOPT_SOLUTION_ATTR_LP_STOPPING_CRITERION
              == k_cuopt_attr_lp_stopping_criterion);
static_assert(CUOPT_SOLUTION_ATTR_LP_RELATIVE_OBJECTIVE_GAP
              == k_cuopt_attr_lp_relative_objective_gap);
static_assert(CUOPT_LP_STOPPING_CRITERION_NOT_REPORTED
              == k_cuopt_criterion_not_reported);
static_assert(CUOPT_LP_STOPPING_CRITERION_REQUESTED
              == k_cuopt_criterion_requested);
static_assert(CUOPT_LP_STOPPING_CRITERION_DEFAULT == k_cuopt_criterion_default);
static_assert(CUOPT_LP_STOPPING_CRITERION_RELAXED == k_cuopt_criterion_relaxed);
static_assert(CUOPT_LP_STOPPING_CRITERION_VERTEX == k_cuopt_criterion_vertex);
#endif

/// What the barrier is asked for by @p settings, tuning file included.
/// Caller holds `g_cuopt_global_mutex`.
[[nodiscard]] CuOptBarrierTolerances read_barrier_tolerances(
    cuOptSolverSettings settings)
{
  const auto read = [settings](const char* name) -> std::optional<double>
  {
    cuopt_float_t value = 0.0;
    return cuOptGetFloatParameter(settings, name, &value) == CUOPT_SUCCESS
        ? std::optional<double> {value}
        : std::nullopt;
  };
  return {
      .feasibility = read(CUOPT_BARRIER_FEASIBILITY_TOLERANCE),
      .complementarity = read(CUOPT_BARRIER_COMPLEMENTARITY_TOLERANCE),
      .objective_gap = read(CUOPT_BARRIER_OBJECTIVE_GAP_TOLERANCE),
  };
}

/// Whether the Optimal LP @p solution missed the requested tolerances
/// (cuopt_stopping_criterion.hpp); warns once per process when it only met
/// the relaxed ones.  Caller holds `g_cuopt_global_mutex`.
[[nodiscard]] std::optional<bool> read_accepted_relaxed_tolerance(
    cuOptSolution solution, cuOptSolverSettings settings)
{
  cuopt_int_t criterion = k_cuopt_criterion_not_reported;
  if (cuOptGetSolutionIntAttribute(
          solution, k_cuopt_attr_lp_stopping_criterion, &criterion)
      != CUOPT_SUCCESS)
  {
    return std::nullopt;
  }
  if (criterion == k_cuopt_criterion_relaxed) {
    static std::once_flag warned;
    std::call_once(
        warned,
        [solution]
        {
          cuopt_float_t gap = 0.0;
          const bool measured =
              cuOptGetSolutionFloatAttribute(
                  solution, k_cuopt_attr_lp_relative_objective_gap, &gap)
              == CUOPT_SUCCESS;
          SPDLOG_WARN(
              "{}",
              cuopt_relaxed_end_warning(measured ? std::optional<double> {gap}
                                                 : std::nullopt));
        });
  }
  return cuopt_accepted_relaxed_tolerance(
      static_cast<int>(criterion),
      cuopt_asked_beyond_default(read_barrier_tolerances(settings)));
}

/// The vertex-check mode: GTOPT_CUOPT_VERTEX_CHECK, default demote; an
/// unknown value warns once and keeps the default.
CuOptVertexCheckMode cuopt_vertex_check_mode()
{
  static const CuOptVertexCheckMode mode = []
  {
    const char* env = std::getenv(k_cuopt_vertex_check_env);
    if (env == nullptr || *env == '\0') {
      return CuOptVertexCheckMode::demote;
    }
    if (const auto m = parse_cuopt_vertex_check_mode(env)) {
      return *m;
    }
    SPDLOG_WARN("cuopt: {}={} is not demote|warn|off; using demote",
                k_cuopt_vertex_check_env,
                env);
    return CuOptVertexCheckMode::demote;
  }();
  return mode;
}

/// Checks an OPTIMAL LP result with crossover requested against the
/// model (cuopt_vertex_check.hpp), at the solve's own primal tolerance
/// @p feasible_eps; a @p robust re-solve (`engage_robust_solve()`) only
/// warns.  Returns false when it must be demoted.
bool cuopt_result_passes_vertex_check(const CuOptModel& model,
                                      const std::vector<double>& x,
                                      double reported_objective,
                                      std::optional<double> feasible_eps,
                                      bool robust)
{
  const auto mode =
      cuopt_vertex_check_effective_mode(cuopt_vertex_check_mode(), robust);
  if (mode == CuOptVertexCheckMode::off) {
    return true;
  }
  const auto r = cuopt_check_vertex_rows(model.col_lb,
                                         model.col_ub,
                                         model.col_obj,
                                         model.row_lb,
                                         model.row_ub,
                                         model.row_entries,
                                         x,
                                         model.obj_offset,
                                         reported_objective,
                                         cuopt_vertex_tolerances(feasible_eps));
  if (r.ok()) {
    return true;
  }
  const bool keep = cuopt_vertex_check_keeps(mode, r);
  SPDLOG_WARN("{}", cuopt_vertex_check_message(r, !keep));
  return keep;
}

/// Check the point of a MIP solve against the model
/// (cuopt_point_check.hpp), at the tolerances @p settings really holds.
/// Returns false when it must be refused.
bool cuopt_mip_point_passes_check(const CuOptModel& model,
                                  const std::vector<double>& x,
                                  cuOptSolverSettings settings,
                                  int termination)
{
  CuOptPointTolerances tol;
  const auto read_back = [settings](const char* name, double& value)
  {
    cuopt_float_t v = 0.0;
    if (cuOptGetFloatParameter(settings, name, &v) == CUOPT_SUCCESS
        && std::isfinite(v) && v >= 0.0)
    {
      value = v;
    }
  };
  read_back(CUOPT_MIP_ABSOLUTE_TOLERANCE, tol.absolute);
  read_back(CUOPT_MIP_RELATIVE_TOLERANCE, tol.relative);
  read_back(CUOPT_MIP_INTEGRALITY_TOLERANCE, tol.integrality);
  cuopt_int_t scaling = -1;  // not readable: assume it is on
  if (cuOptGetIntegerParameter(settings, CUOPT_MIP_SCALING, &scaling)
          == CUOPT_SUCCESS
      && scaling == CUOPT_MIP_SCALING_OFF)
  {
    tol.row_scale = 1.0;
  }
  const auto r = cuopt_check_point(
      model.col_lb,
      model.col_ub,
      model.row_lb,
      model.row_ub,
      model.row_entries,
      [&model](std::size_t j) { return model.col_type[j] == CUOPT_INTEGER; },
      x,
      tol);
  if (!r.ok()) {
    SPDLOG_ERROR(
        "cuopt: the MIP solution (termination status {}) violates {}; "
        "refused, treated as a numerical error",
        termination,
        cuopt_point_violation_text(r.refused));
    return false;
  }
  if (r.tolerated.fault != CuOptPointFault::none) {
    SPDLOG_DEBUG(
        "cuopt: the MIP solution violates {} in the units of the model; "
        "accepted, cuOpt checks scaled rows",
        cuopt_point_violation_text(r.tolerated));
  }
  return true;
}

}  // namespace

// A host without a usable NVIDIA GPU fails here, at construction, with a
// clear message — never later with an opaque cuOptSolve status.  With a GPU
// present the check is a cached no-op and the backend is unchanged.
// cuOpt's remote execution (CUOPT_REMOTE_HOST/PORT) is refused first: it
// would bypass the GPU check and send the problem off-host.
CuOptSolverBackend::CuOptSolverBackend()
{
  require_local_cuopt_execution();
  require_cuda_gpu();
}
CuOptSolverBackend::~CuOptSolverBackend() = default;

// ---- identity -------------------------------------------------------------

std::string_view CuOptSolverBackend::solver_name() const noexcept
{
  return "cuopt";
}

std::string CuOptSolverBackend::solver_version() const
{
  cuopt_int_t maj = 0;
  cuopt_int_t min = 0;
  cuopt_int_t pat = 0;
  const std::scoped_lock cuopt_guard(g_cuopt_global_mutex);
  cuOptGetVersion(&maj, &min, &pat);
  return std::format("{}.{}.{}", maj, min, pat);
}

double CuOptSolverBackend::infinity() const noexcept
{
  return k_gtopt_inf;
}

double CuOptSolverBackend::plugin_infinity() noexcept
{
  return k_gtopt_inf;
}

bool CuOptSolverBackend::supports_mip() const noexcept
{
  return true;  // cuOpt has a GPU branch-and-bound MIP engine.
}

// ---- problem name ---------------------------------------------------------

void CuOptSolverBackend::set_prob_name(const std::string& name)
{
  m_prob_name_ = name;
}

std::string CuOptSolverBackend::get_prob_name() const
{
  return m_prob_name_;
}

// ---- bulk load ------------------------------------------------------------
//
// gtopt hands us the matrix in CSC (Compressed Sparse Column):
//   matbeg[j] .. matbeg[j+1]   → entries of column j
//   matind[k]                  → row index of entry k
//   matval[k]                  → value of entry k
// We transpose into our row-major `CuOptModel`.

void CuOptSolverBackend::load_problem(int ncols,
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
  // The objective offset is backend state, not problem data: it survives a
  // (re)load, as on the native-offset backends (set_obj_offset before
  // load_problem must hold).
  const double obj_offset = m_model_.obj_offset;
  m_model_ = CuOptModel {};
  m_model_.obj_offset = obj_offset;
  m_model_.num_cols = ncols;
  m_model_.num_rows = nrows;

  m_model_.col_lb.assign(collb, collb + ncols);
  m_model_.col_ub.assign(colub, colub + ncols);
  m_model_.col_obj.assign(obj, obj + ncols);
  m_model_.col_type.assign(static_cast<size_t>(ncols), CUOPT_CONTINUOUS);

  m_model_.row_lb.assign(rowlb, rowlb + nrows);
  m_model_.row_ub.assign(rowub, rowub + nrows);
  m_model_.row_entries.assign(static_cast<size_t>(nrows), {});

  for (int j = 0; j < ncols; ++j) {
    for (int k = matbeg[j]; k < matbeg[j + 1]; ++k) {
      const int i = matind[k];
      m_model_.row_entries[static_cast<size_t>(i)][j] = matval[k];
    }
  }
  m_sol_ = CuOptSolutionCache {};
  // A fresh model invalidates every solution-derived hint: the previous
  // snapshot (cleared above) and any explicit warm-start buffers, which
  // were sized/indexed against the OLD column/row layout.
  m_warm_primal_.clear();
  m_warm_dual_.clear();
}

// ---- dimensions -----------------------------------------------------------

int CuOptSolverBackend::get_num_cols() const
{
  return m_model_.num_cols;
}

int CuOptSolverBackend::get_num_rows() const
{
  return m_model_.num_rows;
}

// ---- column ops -----------------------------------------------------------

void CuOptSolverBackend::add_col(double lb, double ub, double obj)
{
  m_model_.col_lb.push_back(lb);
  m_model_.col_ub.push_back(ub);
  m_model_.col_obj.push_back(obj);
  m_model_.col_type.push_back(CUOPT_CONTINUOUS);
  ++m_model_.num_cols;
  m_sol_.on_structure_edited();
}

void CuOptSolverBackend::add_cols(int num_cols,
                                  const int* colbeg,
                                  const int* colind,
                                  const double* colval,
                                  const double* collb,
                                  const double* colub,
                                  const double* colobj)
{
  const int base = m_model_.num_cols;
  for (int j = 0; j < num_cols; ++j) {
    const int new_col = base + j;
    m_model_.col_lb.push_back(collb[j]);
    m_model_.col_ub.push_back(colub[j]);
    m_model_.col_obj.push_back(colobj[j]);
    m_model_.col_type.push_back(CUOPT_CONTINUOUS);
    for (int k = colbeg[j]; k < colbeg[j + 1]; ++k) {
      const int i = colind[k];
      m_model_.row_entries[static_cast<size_t>(i)][new_col] = colval[k];
    }
  }
  m_model_.num_cols += num_cols;
  m_sol_.on_structure_edited();
}

void CuOptSolverBackend::set_col_lower(int index, double value)
{
  m_model_.col_lb[static_cast<size_t>(index)] = value;
}

void CuOptSolverBackend::set_col_upper(int index, double value)
{
  m_model_.col_ub[static_cast<size_t>(index)] = value;
}

void CuOptSolverBackend::set_obj_coeff(int index, double value)
{
  m_model_.col_obj[static_cast<size_t>(index)] = value;
}

void CuOptSolverBackend::set_obj_offset(double raw_offset) noexcept
{
  // ABSOLUTE set.  Handed to cuOpt as objective_offset when the problem
  // object is created (every solve builds a fresh one).  load_problem keeps
  // it and `clone()` deep-copies m_model_, so it survives reloads and
  // clones.
  m_model_.obj_offset = raw_offset;
}

// ---- row ops --------------------------------------------------------------

void CuOptSolverBackend::add_row(int num_elements,
                                 const int* columns,
                                 const double* elements,
                                 double rowlb,
                                 double rowub)
{
  std::map<int, double> entries;
  for (int k = 0; k < num_elements; ++k) {
    entries[columns[k]] = elements[k];
  }
  m_model_.row_entries.push_back(std::move(entries));
  m_model_.row_lb.push_back(rowlb);
  m_model_.row_ub.push_back(rowub);
  ++m_model_.num_rows;
  m_sol_.on_structure_edited();
}

void CuOptSolverBackend::add_rows(int num_rows,
                                  const int* rowbeg,
                                  const int* rowind,
                                  const double* rowval,
                                  const double* rowlb,
                                  const double* rowub)
{
  for (int r = 0; r < num_rows; ++r) {
    std::map<int, double> entries;
    for (int k = rowbeg[r]; k < rowbeg[r + 1]; ++k) {
      entries[rowind[k]] = rowval[k];
    }
    m_model_.row_entries.push_back(std::move(entries));
    m_model_.row_lb.push_back(rowlb[r]);
    m_model_.row_ub.push_back(rowub[r]);
  }
  m_model_.num_rows += num_rows;
  m_sol_.on_structure_edited();
}

void CuOptSolverBackend::set_row_lower(int index, double value)
{
  m_model_.row_lb[static_cast<size_t>(index)] = value;
}

void CuOptSolverBackend::set_row_upper(int index, double value)
{
  m_model_.row_ub[static_cast<size_t>(index)] = value;
}

void CuOptSolverBackend::set_row_bounds(int index, double lb, double ub)
{
  m_model_.row_lb[static_cast<size_t>(index)] = lb;
  m_model_.row_ub[static_cast<size_t>(index)] = ub;
}

void CuOptSolverBackend::delete_rows(int num, const int* indices)
{
  // Mark-and-compact: collect the row indices to drop (sorted desc so
  // erase does not shift not-yet-erased indices), then erase from the
  // parallel row vectors.  Matches OSI/HiGHS delete_rows semantics.
  std::vector<int> drop(indices, indices + num);
  std::ranges::sort(drop, std::greater<>());
  const auto dups = std::ranges::unique(drop);
  drop.erase(dups.begin(), dups.end());
  for (const int r : drop) {
    const auto ur = static_cast<size_t>(r);
    m_model_.row_entries.erase(m_model_.row_entries.begin()
                               + static_cast<std::ptrdiff_t>(ur));
    m_model_.row_lb.erase(m_model_.row_lb.begin()
                          + static_cast<std::ptrdiff_t>(ur));
    m_model_.row_ub.erase(m_model_.row_ub.begin()
                          + static_cast<std::ptrdiff_t>(ur));
  }
  m_model_.num_rows -= static_cast<int>(drop.size());
  // The cached dual is compacted the same way, so the warm start stays
  // aligned; the getters return zeros until the next solve
  // (cuopt_solution_cache.hpp).
  m_sol_.on_rows_deleted(drop);
}

// ---- coefficients ---------------------------------------------------------

double CuOptSolverBackend::get_coeff(int row, int col) const
{
  const auto& entries = m_model_.row_entries[static_cast<size_t>(row)];
  const auto it = entries.find(col);
  return it != entries.end() ? it->second : 0.0;
}

void CuOptSolverBackend::set_coeff(int row, int col, double value)
{
  // CRITICAL: gtopt's SystemLP::update_lp gates ALL its volume-dependent
  // coefficient updates on supports_set_coeff() == true.  We buffer the
  // override straight into the row's sparse map so the next rebuild picks
  // it up — hence supports_set_coeff() returns true below.
  m_model_.row_entries[static_cast<size_t>(row)][col] = value;
}

bool CuOptSolverBackend::supports_set_coeff() const noexcept
{
  return true;
}

// ---- variable types -------------------------------------------------------

void CuOptSolverBackend::set_continuous(int index)
{
  m_model_.col_type[static_cast<size_t>(index)] = CUOPT_CONTINUOUS;
}

void CuOptSolverBackend::set_integer(int index)
{
  m_model_.col_type[static_cast<size_t>(index)] = CUOPT_INTEGER;
}

bool CuOptSolverBackend::is_continuous(int index) const
{
  return m_model_.col_type[static_cast<size_t>(index)] == CUOPT_CONTINUOUS;
}

bool CuOptSolverBackend::is_integer(int index) const
{
  return m_model_.col_type[static_cast<size_t>(index)] == CUOPT_INTEGER;
}

// ---- solution access ------------------------------------------------------
// Bound/obj getters return into the live model; solution getters into the
// post-solve snapshot.  All are stable host memory.

const double* CuOptSolverBackend::col_lower() const
{
  return m_model_.col_lb.data();
}

const double* CuOptSolverBackend::col_upper() const
{
  return m_model_.col_ub.data();
}

const double* CuOptSolverBackend::obj_coefficients() const
{
  return m_model_.col_obj.data();
}

const double* CuOptSolverBackend::row_lower() const
{
  return m_model_.row_lb.data();
}

const double* CuOptSolverBackend::row_upper() const
{
  return m_model_.row_ub.data();
}

const double* CuOptSolverBackend::sized_or_zero_(
    const std::vector<double>& snap, std::vector<double>& zero, int n) const
{
  const auto size = static_cast<std::size_t>(std::max(n, 0));
  if (m_sol_.vector_readable(snap, size)) {
    return snap.data();
  }
  if (zero.size() != size) {
    zero.assign(size, 0.0);
  }
  return zero.data();
}

const double* CuOptSolverBackend::col_solution() const
{
  return sized_or_zero_(m_sol_.primal, m_zero_cols_, m_model_.num_cols);
}

const double* CuOptSolverBackend::reduced_cost() const
{
  return sized_or_zero_(m_sol_.reduced, m_zero_cols_, m_model_.num_cols);
}

const double* CuOptSolverBackend::row_price() const
{
  return sized_or_zero_(m_sol_.dual, m_zero_rows_, m_model_.num_rows);
}

double CuOptSolverBackend::obj_value() const
{
  return m_sol_.obj;
}

// ---- solution hints (vector warm start) ------------------------------------
//
// cuOpt's C API accepts an initial primal/dual pair (PDLP restart) via
// `cuOptSetInitialPrimalSolution` / `cuOptSetInitialDualSolution` on the
// settings object.  These buffers hold EXPLICIT caller hints; when absent,
// `solve_()` falls back to auto-seeding from the previous optimal snapshot.
// The caller passes bare pointers (OSI convention), so the size is taken
// from the CURRENT model dimensions at buffering time.

void CuOptSolverBackend::set_col_solution(const double* sol)
{
  if (sol == nullptr || m_model_.num_cols <= 0) {
    m_warm_primal_.clear();
    return;
  }
  m_warm_primal_.assign(sol, sol + m_model_.num_cols);
}

void CuOptSolverBackend::set_row_price(const double* price)
{
  if (price == nullptr || m_model_.num_rows <= 0) {
    m_warm_dual_.clear();
    return;
  }
  m_warm_dual_.assign(price, price + m_model_.num_rows);
}

bool CuOptSolverBackend::set_mip_start(const std::span<const double> col_values,
                                       MipStartEffort effort)
{
  // cuOpt has no persistent settings object (it is created fresh inside
  // solve_()), so buffer the dense start + effort here and replay them via
  // cuOptAddMIPStart on the new settings.  NOTE: cuOptAddMIPStart is
  // "unsupported with presolve on" (still true in 26.06), so solve_() forces
  // presolve OFF whenever a start is buffered.  `effort` is accepted but not
  // forwarded: cuOpt repairs every injected start natively — its
  // add_user_given_solutions() fixes the start's integer values and
  // LP-solves the continuous part to first-feasible before seeding the
  // heuristic population — so repair/solve_fixed semantics are built in.
  if (col_values.size() != static_cast<std::size_t>(m_model_.num_cols)) {
    m_mip_start_.clear();
    return false;
  }
  m_mip_start_.assign(col_values.begin(), col_values.end());
  m_mip_start_effort_ = effort;
  return true;
}

// ---- solve ----------------------------------------------------------------

void CuOptSolverBackend::initial_solve()
{
  solve_();
}

void CuOptSolverBackend::resolve()
{
  solve_();
}

SolveEffort CuOptSolverBackend::last_solve_effort() const
{
  return m_last_effort_;
}

void CuOptSolverBackend::solve_()
{
  const int ncols = m_model_.num_cols;
  const int nrows = m_model_.num_rows;

  // What describes the last solve only (the vectors stay: warm start).
  m_sol_.bound.reset();
  m_sol_.relaxed_tolerance.reset();

  // 1) Lower the row-major model into cuOpt's CSR ranged-problem arrays.
  const auto lowered = lower_model(m_model_);

  // 1b) Read the cuOpt tuning file (host-side file I/O, outside the GPU
  // mutex): ``<solvers>/cuopt.cfg`` (INI with named values, preferred) or
  // legacy ``<solvers>/cuopt.prm`` — resolution, dialects, and value
  // translation live in the shared ``gtopt::load_solver_cfg``
  // (solver_cfg.hpp); the named-value tables are ``cuopt_cfg_enum_keys``
  // above.  The pairs are applied to the settings object LAST (step 3b) so
  // file values override every gtopt-set default — but two keys interact
  // with the warm-start machinery and are handled up-front:
  //
  //   * ``warmstart`` — PLUGIN-LOCAL (consumed here, never forwarded to
  //     cuOpt): per-case default for the auto warm start.  Precedence:
  //     built-in default (on) < tuning file < GTOPT_CUOPT_WARMSTART env
  //     (the env stays the final triage lever).  Boolean spellings arrive
  //     already normalised to "0"/"1" by the generic translation.
  //   * ``presolve <mode>`` — forwarded to cuOpt as usual, but a non-zero
  //     mode DISABLES the auto warm start for this solve (a seeded start is
  //     empirically wasted under any presolver, and the user's explicit
  //     presolve request wins over the opportunistic seed).  When a MIP
  //     start is buffered the pair is DROPPED instead with a warning:
  //     cuOptAddMIPStart is unsupported with presolve on, and the MIP start
  //     is explicit gtopt machinery (seed pipelines) that must not be
  //     silently broken by a tuning file.
  // Read ONCE per process (`load_solver_cfg_cached`), not on every solve.
  auto prm_pairs = load_solver_cfg_cached(
      m_options_.param_file, solver_name(), cuopt_cfg_enum_keys);
  // A `method` line pins the method of the first attempt only: a fallback
  // retry runs the method of its own algorithm (cuopt_solve_attempt.hpp).
  if (cuopt_drop_cfg_method_on_fallback(prm_pairs, m_options_.fallback_attempt))
  {
    SPDLOG_INFO(
        "cuOpt: fallback attempt {} ignores the tuning-file 'method' and "
        "runs algorithm {}",
        m_options_.fallback_attempt,
        m_options_.algorithm);
  }
  apply_cuopt_backend_env_overrides(
      prm_pairs, [](const char* name) { return std::getenv(name); });
  bool is_mip_model = false;
  for (const char t : m_model_.col_type) {
    if (t != CUOPT_CONTINUOUS) {
      is_mip_model = true;
      break;
    }
  }
  // A buffered start applies to MIP solves only: the fixed-integer LP of a
  // proven start (integers relaxed) keeps the buffer but must not get
  // cuOptAddMIPStart or lose presolve to it (cuopt_mip_start.hpp).
  const bool has_mip_start =
      cuopt_mip_start_applies(is_mip_model, m_mip_start_.size());
  std::optional<bool> prm_warmstart;
  bool prm_presolve_on = false;
  std::erase_if(
      prm_pairs,
      [&](const auto& kv)
      {
        const auto& [name, value] = kv;
        if (name == "warmstart") {
          prm_warmstart = (value != "0");
          return true;  // plugin-local: consume
        }
        if (name == CUOPT_PRESOLVE && value != "0") {
          if (has_mip_start) {
            SPDLOG_WARN(
                "cuOpt: cuopt.prm 'presolve {}' ignored — a MIP start is "
                "set and cuOptAddMIPStart is unsupported with presolve on",
                value);
            return true;  // drop the colliding pair
          }
          prm_presolve_on = true;
        }
        return false;
      });

  // Serialize every cuOpt C-API interaction below: the library's global
  // logger/cuBLAS state is not thread-safe and the SDDP work pool drives
  // several scene solves concurrently (see g_cuopt_global_mutex).  The
  // host-side CSR lowering / prm parsing above is per-instance and stays
  // outside the lock so it can overlap another thread's GPU solve.
  const std::scoped_lock cuopt_guard(g_cuopt_global_mutex);

  // Re-check right before the problem reaches cuOpt: the environment may
  // have changed since the backend was created.
  require_local_cuopt_execution();

  // 2) Build the immutable problem object.  `handles` destroys the
  // problem / settings / solution on every exit path, throws included.
  CuOptHandles handles;
  create_ranged_problem(m_model_, lowered, handles.problem);
  cuOptOptimizationProblem problem = handles.problem;

  // 3) Solver settings from the current SolverOptions.
  check(cuOptCreateSolverSettings(&handles.settings),
        "cuOptCreateSolverSettings");
  cuOptSolverSettings settings = handles.settings;

  // Algorithm: gtopt LPAlgo -> cuOpt method, each option meaning what it
  // says (cuopt_lp_method_for(), internal #1093): default / dual -> dual
  // simplex (a vertex), barrier -> cuOpt's barrier, primal -> dual simplex
  // (cuOpt has no primal simplex; noticed once), automatic -> CONCURRENT
  // (explicit opt-in; a barrier win returns the interior point and is
  // warned).  PDLP only through GTOPT_CUOPT_METHOD or `method` in
  // cuopt.prm.
  // WSL2 guard: cuOpt < 26.10's cuDSS barrier wedged in cuStreamSynchronize
  // on WSL2, so `barrier` runs CONCURRENT there (warned once).
  // Version gates use the gate version: a 26.12.0 pre-release counts as
  // before 26.12 (cuopt_version.hpp).
  const auto gate = cuopt_gate_version(loaded_cuopt_version());
  const int ver_major = gate.major;
  const int ver_minor = gate.minor;
  const bool on_wsl = host_is_wsl();
  auto cuopt_method = static_cast<cuopt_int_t>(cuopt_lp_method_for_host(
      m_options_.algorithm, on_wsl, ver_major, ver_minor));
  if (cuopt_barrier_guarded_on_host(
          m_options_.algorithm, on_wsl, ver_major, ver_minor))
  {
    static std::once_flag warned_wsl_barrier;
    std::call_once(warned_wsl_barrier,
                   []
                   {
                     SPDLOG_WARN(
                         "cuOpt: algorithm barrier runs concurrent on this "
                         "WSL2 host: cuOpt < 26.10's cuDSS barrier hangs in "
                         "cuStreamSynchronize on WSL2 (internal #1093)");
                   });
  }
  if (cuopt_lp_algo_substituted(m_options_.algorithm)) {
    static std::once_flag noticed_primal;
    std::call_once(noticed_primal,
                   []
                   {
                     SPDLOG_INFO(
                         "cuOpt has no primal simplex: algorithm primal "
                         "runs dual simplex");
                   });
  }
  // Optional runtime override: GTOPT_CUOPT_METHOD in
  // {pdlp, dual, barrier, concurrent}.  Provided as a triage lever and a WSL2
  // robustness escape hatch — PDLP's per-iteration device->host convergence
  // poll (`get_norm_squared_delta_dual` -> `cuMemcpyAsync`) can wedge the WSL
  // CUDA driver on some LPs, and a direct method (barrier/dual/concurrent)
  // sidesteps that poll.  It replaces the method of the FIRST attempt only:
  // an algorithm-fallback retry (`fallback_attempt > 0`) runs the method of
  // its own algorithm — before, the barrier / dual fallbacks re-ran PDLP.
  if (const char* env = std::getenv(k_cuopt_method_env); env != nullptr) {
    const int mapped = static_cast<int>(cuopt_method);
    const int chosen =
        cuopt_method_for_attempt(mapped, env, m_options_.fallback_attempt);
    if (chosen != cuopt_method_with_env(mapped, env)) {
      SPDLOG_INFO(
          "cuOpt: fallback attempt {} runs method {} ({}); {}={} applies "
          "to the first attempt only",
          m_options_.fallback_attempt,
          chosen,
          m_options_.algorithm,
          k_cuopt_method_env,
          env);
    }
    cuopt_method = static_cast<cuopt_int_t>(chosen);
  }
  cuOptSetIntegerParameter(settings, CUOPT_METHOD, cuopt_method);
  // Crossover so barrier produces basic (vertex) duals/RC for LMPs.  cuOpt
  // has no primal/dual selector, so any non-none mode enables crossover.
  cuOptSetIntegerParameter(settings,
                           CUOPT_CROSSOVER,
                           m_options_.crossover == CrossoverMode::none ? 0 : 1);

  // The method cuOpt will run: a `method` pair of the tuning file is
  // applied last (3b) and overrides the one set above.
  int effective_method = static_cast<int>(cuopt_method);
  for (const auto& [name, value] : prm_pairs) {
    if (name == CUOPT_METHOD) {
      int m = 0;
      const auto* const end = value.data() + value.size();
      if (const auto [ptr, ec] = std::from_chars(value.data(), end, m);
          ec == std::errc {} && ptr == end)
      {
        effective_method = m;
      }
    }
  }
  // cuOpt >= 26.12 (final): a lone-barrier LP returns the crossover vertex,
  // but only with presolve OFF (#1093).
  const bool lone_barrier_vertex = cuopt_barrier_presolve_off(
      effective_method, is_mip_model, ver_major, ver_minor);

  // A tuning-file `presolve` must not undo the version policy for an LP
  // (cuopt_prm_presolve_decision(), #1082 / #1093): refused with
  // a one-time warning whenever the policy runs this LP with presolve OFF.
  std::erase_if(
      prm_pairs,
      [&](const auto& kv)
      {
        const auto& [name, value] = kv;
        if (name != CUOPT_PRESOLVE) {
          return false;
        }
        const auto decision = cuopt_prm_presolve_decision(
            value, is_mip_model, effective_method, ver_major, ver_minor);
        if (decision == CuOptPrmPresolve::keep) {
          return false;
        }
        static std::once_flag warned_prm_presolve;
        std::call_once(warned_prm_presolve,
                       [&]
                       {
                         SPDLOG_WARN(
                             "{}",
                             cuopt_prm_presolve_message(
                                 decision, value, loaded_cuopt_version_text()));
                       });
        prm_presolve_on = false;
        return true;
      });

  // Lone barrier + crossover returns the INTERIOR point before cuOpt 26.12
  // (no API field or setting yields the vertex; #1093): keep the
  // method the user forced and say so once per process.  From 26.12 on the
  // presolve-OFF lone barrier returns the vertex: no warning.
  if (const auto note = cuopt_barrier_interior_warning(
          effective_method == CUOPT_METHOD_BARRIER,
          m_options_.crossover != CrossoverMode::none,
          lone_barrier_vertex))
  {
    static std::once_flag warned_barrier_interior;
    std::call_once(warned_barrier_interior, [&] { SPDLOG_WARN("{}", *note); });
  }

  if (const auto tl = m_options_.time_limit; tl && *tl > 0.0) {
    cuOptSetFloatParameter(settings, CUOPT_TIME_LIMIT, *tl);
  }
  if (const auto g = m_options_.mip_gap; g && *g >= 0.0) {
    cuOptSetFloatParameter(settings, CUOPT_MIP_RELATIVE_GAP, *g);
  }
  if (const auto ga = m_options_.mip_gap_abs; ga && *ga >= 0.0) {
    cuOptSetFloatParameter(settings, CUOPT_MIP_ABSOLUTE_GAP, *ga);
  }
  const auto tolerances = cuopt_tolerances(m_options_.optimal_eps,
                                           is_mip_model,
                                           m_saved_robust_options_.has_value());
  if (const auto gap = tolerances.relative_gap) {
    cuOptSetFloatParameter(settings, CUOPT_RELATIVE_GAP_TOLERANCE, *gap);
  }
  if (const auto dual = tolerances.absolute_dual) {
    cuOptSetFloatParameter(settings, CUOPT_ABSOLUTE_DUAL_TOLERANCE, *dual);
  }
  if (const auto feps = m_options_.feasible_eps; feps && *feps > 0.0) {
    cuOptSetFloatParameter(settings, CUOPT_ABSOLUTE_PRIMAL_TOLERANCE, *feps);
  }
  // cuOptAddMIPStart is "unsupported with presolve on", so force presolve OFF
  // whenever a MIP start is buffered (and warn if the user had asked for it).
  if (has_mip_start && m_options_.presolve) {
    SPDLOG_WARN(
        "cuOpt: forcing presolve OFF because a MIP start is set "
        "(cuOptAddMIPStart is unsupported with presolve on)");
  }

  // ---- vector warm start (LP only) ----------------------------------------
  //
  // Seed the solve with an initial primal/dual pair — cuOpt's PDLP restart.
  // Source priority: explicit hints buffered by `set_col_solution` /
  // `set_row_price`, else the previous OPTIMAL solution snapshot from this
  // instance (or from the clone parent — `clone()` copies `m_sol_`), which is
  // exactly the SDDP incremental-re-solve shape: same LP plus a new cut row
  // and/or moved bounds.  The dual is zero-padded for rows appended since the
  // snapshot (a fresh cut row starts with dual 0); delete_rows compacts it
  // like the model (CuOptSolutionCache::on_rows_deleted), so it stays
  // aligned through any delete / add sequence.
  //
  // MIP solves are excluded: initial primal/dual is a PDLP (LP) mechanism;
  // the MIP path uses `cuOptAddMIPStart`.
  //
  // Presolve is forced OFF when a start is seeded: measured on this repo's
  // LPs (2026-07-07, RTX 5060), a warm start under PAPILO or PSLP is wasted
  // (≈cold time or slower), while with presolve off it is 5-7x at the
  // unchanged optimum and ~1.7x after an SDDP-aperture-like perturbation.
  // The 26.02 release notes made the same point ("to use PDLP warm start,
  // presolve must now be explicitly disabled").
  //
  // Enable precedence: built-in default (on) < cuopt.prm ``warmstart`` <
  // GTOPT_CUOPT_WARMSTART env (final triage lever).  A cuopt.prm that
  // explicitly turns presolve ON also disables the auto seed for this solve
  // — the two are mutually wasteful (see 1b above).
  bool warm_enabled = prm_warmstart.value_or(true);
  if (warm_enabled && prm_presolve_on) {
    SPDLOG_DEBUG(
        "cuOpt: auto warm start disabled — cuopt.prm requests presolve");
    warm_enabled = false;
  }
  if (const char* env = std::getenv("GTOPT_CUOPT_WARMSTART");
      env != nullptr && env[0] != '\0')
  {
    warm_enabled = (env[0] != '0');
  }
  bool warm_seeded = false;
  // Lifetime: the Set-initial-* docs only promise the pointers refer to
  // host memory, not that the values are copied at Set time — so every
  // seeded buffer must outlive `cuOptSolve` below.  The explicit hints are
  // MOVED into these solve-scoped locals (making them one-shot: consumed
  // here, later solves fall back to the auto snapshot); `m_sol_.*` is a
  // member reset only after the solve; the zero-padded dual gets its own
  // solve-scoped holder.
  const std::vector<double> explicit_primal = std::move(m_warm_primal_);
  const std::vector<double> explicit_dual = std::move(m_warm_dual_);
  m_warm_primal_.clear();  // normalize moved-from state
  m_warm_dual_.clear();
  std::vector<double> padded_dual;
  if (warm_enabled && !is_mip_model) {
    const auto un = static_cast<size_t>(ncols);
    const auto um = static_cast<size_t>(nrows);
    // Primal hint: explicit buffer first, else previous optimal snapshot.
    const std::vector<double>* primal_src = nullptr;
    const std::vector<double>* dual_src = nullptr;
    if (explicit_primal.size() == un) {
      primal_src = &explicit_primal;
      dual_src = explicit_dual.empty() ? nullptr : &explicit_dual;
    } else if (m_sol_.solved
               && m_sol_.termination == CUOPT_TERMINATION_STATUS_OPTIMAL
               && m_sol_.primal.size() == un)
    {
      primal_src = &m_sol_.primal;
      dual_src = m_sol_.dual.empty() ? nullptr : &m_sol_.dual;
    }
    if (primal_src != nullptr) {
      if (cuOptSetInitialPrimalSolution(
              settings, primal_src->data(), static_cast<cuopt_int_t>(un))
          == CUOPT_SUCCESS)
      {
        warm_seeded = true;
      }
      if (warm_seeded && dual_src != nullptr && dual_src->size() <= um) {
        if (dual_src->size() < um) {
          // Rows appended since the snapshot: pad new rows' duals with 0.
          padded_dual = *dual_src;
          padded_dual.resize(um, 0.0);
          dual_src = &padded_dual;
        }
        cuOptSetInitialDualSolution(
            settings, dual_src->data(), static_cast<cuopt_int_t>(um));
      }
      if (warm_seeded) {
        std::string_view dual_kind = "padded";
        if (dual_src == nullptr) {
          dual_kind = "none";
        } else if (padded_dual.empty()) {
          dual_kind = "full";
        }
        SPDLOG_DEBUG(
            "cuOpt: warm start seeded ({} cols, dual {}) — presolve OFF",
            un,
            dual_kind);
      }
    }
  }

  // Presolver selection (cuopt_presolve_default.hpp, internal #1082): LPs
  // use PSLP from cuOpt 26.12 on and no presolve before.  cuOpt 26.10.1's
  // PSLP reports an LP with a row infeasible at its implied bounds OPTIMAL
  // (cases/lng_econ_room_hard_infeasible: "Optimal 5520000", HiGHS and
  // CPLEX "Infeasible"); PAPILO with PDLP + crossover crashes inside
  // cuOptSolve (26.10.1 and 26.12).  MIPs keep cuOpt's default (PAPILO).
  // A `presolve` in cuopt.prm overrides this only where the policy allows
  // presolve (refused above otherwise).  Presolve is OFF whenever a
  // MIP start or a warm start is active (both are unsupported/wasted under
  // presolve — see above), and for a lone-barrier LP on cuOpt >= 26.12,
  // whose barrier returns the exact crossover vertex only without presolve
  // (cuopt_barrier_presolve_off(), internal #1093).
  const bool barrier_needs_no_presolve = lone_barrier_vertex;
  cuOptSetIntegerParameter(settings,
                           CUOPT_PRESOLVE,
                           (m_options_.presolve && !has_mip_start
                            && !warm_seeded && !barrier_needs_no_presolve)
                               ? cuopt_presolve_for_model(is_mip_model)
                               : CUOPT_PRESOLVE_OFF);
  if (has_mip_start) {
    check(cuOptAddMIPStart(settings,
                           m_mip_start_.data(),
                           static_cast<cuopt_int_t>(m_mip_start_.size())),
          "cuOptAddMIPStart");
    SPDLOG_DEBUG("cuOpt: applied MIP start ({} vars, effort={})",
                 m_mip_start_.size(),
                 static_cast<int>(m_mip_start_effort_));
    // No per-effort parameter: CUOPT_FIRST_PRIMAL_FEASIBLE binds ONLY to
    // pdlp_settings (an LP stop-early knob; the MIP path ignores it), and
    // setting it here would truncate every MIP solve at the first incumbent
    // if a future cuOpt ever honours it MIP-wide.  cuOpt already repairs
    // injected starts natively (see set_mip_start), which covers
    // effort=repair — gtopt's default.
  }
  cuOptSetIntegerParameter(
      settings, CUOPT_LOG_TO_CONSOLE, m_options_.log_level > 0 ? 1 : 0);
  if (m_options_.threads > 0) {
    cuOptSetIntegerParameter(
        settings,
        CUOPT_NUM_CPU_THREADS,
        cuopt_cpu_threads(m_options_.threads, is_mip_model));
  }

  // File-based logging: when the framework requested ``log_mode=detailed`` it
  // calls ``set_log_filename`` with a per-(scene/phase) stem; route cuOpt's
  // solve log there via the ``CUOPT_LOG_FILE`` string parameter, mirroring the
  // CPLEX backend's per-solve ``.log`` file.
  // cuOpt truncates the file on every solve, so each fallback attempt gets
  // its own file (`<stem>.fallback<k>.log`, cuopt_solve_attempt.hpp)
  // instead of overwriting the log of the attempt it retries.
  if (!m_log_stem_.empty()) {
    const auto log_path =
        cuopt_attempt_log_path(m_log_stem_, m_options_.fallback_attempt);
    cuOptSetParameter(settings, CUOPT_LOG_FILE, log_path.c_str());
  }

  // 3b) Apply the pre-parsed ``cuopt.prm`` pairs (see 1b for the file
  // format, path resolution, and the two specially-handled keys).  Applied
  // LAST via cuOpt's string-keyed ``cuOptSetParameter`` so file values
  // OVERRIDE every gtopt-set default above — e.g. ``method 1`` for lone
  // PDLP, ``presolve 2`` to pick PSLP explicitly (refused for an LP whose
  // version policy runs presolve OFF, see above), ``pdlp_precision 2`` for
  // mixed precision, ``relative_gap_tolerance 1e-4`` for the fast
  // first-order regime.  The string setter accepts every ``constants.h``
  // parameter regardless of its native type (verified on 26.08); an unknown
  // key logs a warning but does not abort the solve.
  //
  // Built-in MIP default: knapsack cuts OFF — cuOpt 26.10
  // knapsack + MIR / flow-cover cuts yield an invalid dual bound ("Optimal"
  // at a worse objective) and can hang after bound strengthening.  Inserted
  // before the file pairs, so a ``mip_knapsack_cuts`` in cuopt.cfg/.prm
  // still wins.  The plugin ships no defaults file, hence hard-coded here.
  // solver_options.scaling = none on a PDLP LP solve (the auto mode on a
  // gtopt-equilibrated monolithic LP, or explicit): Curtis-Reid scaling
  // off, PDLP's only named scaling parameter (cuopt_pdlp_scaling.hpp).
  // Set before the tuning-file pairs, so a file value still wins.
  static_assert(std::string_view {CUOPT_METHOD} == k_cuopt_method_key);
  if (cuopt_disable_curtis_reid(
          m_options_.scaling,
          cuopt_effective_lp_method(static_cast<int>(cuopt_method),
                                    cuopt_cfg_method(prm_pairs)),
          is_mip_model))
  {
    if (cuOptSetParameter(settings, k_cuopt_pdlp_curtis_reid_param, "false")
        != CUOPT_SUCCESS)
    {
      SPDLOG_WARN("cuOpt: parameter '{}' = false was rejected",
                  k_cuopt_pdlp_curtis_reid_param);
    }
  }
  static_assert(std::string_view {CUOPT_MIP_KNAPSACK_CUTS}
                == k_cuopt_mip_knapsack_cuts);
  if (apply_cuopt_mip_defaults(prm_pairs, is_mip_model)) {
    static std::once_flag noted_knapsack_off;
    std::call_once(noted_knapsack_off,
                   [] { SPDLOG_INFO("{}", k_cuopt_knapsack_off_note); });
  }
  // LP default: the HiGHS crossover, faster than cuOpt's own on every LP
  // measured.  A choice in the tuning file or the environment wins.
  const char* const cuopt_env = std::getenv("CUOPT_CROSSOVER_BACKEND");
  const CuOptCrossoverDefaultInputs xover_inputs {
      .is_mip = is_mip_model,
      .crossover = m_options_.crossover != CrossoverMode::none,
      .chosen_elsewhere = cuopt_env != nullptr && *cuopt_env != '\0',
      .highs_available = own_highs_has_xover(),
      .key_supported = cuOptSetParameter(settings, CUOPT_CROSSOVER_BACKEND, "0")
          == CUOPT_SUCCESS,
  };
  if (apply_cuopt_crossover_default(prm_pairs, xover_inputs)) {
    static std::once_flag noted;
    std::call_once(noted,
                   []
                   {
                     SPDLOG_INFO(
                         "cuOpt: LP crossover by HiGHS (crossover_backend = "
                         "native restores cuOpt's own)");
                   });
  }
  if (cuopt_effective_param(prm_pairs, k_cuopt_crossover_backend) == "1") {
    note_cuopt_highs_xover_availability(
        apply_cuopt_highs_library(prm_pairs, own_highs_library()));
  }
  for (const auto& [name, value] : prm_pairs) {
    if (cuOptSetParameter(settings, name.c_str(), value.c_str())
        != CUOPT_SUCCESS)
    {
      if (const auto hint = cuopt_backend_rejection_hint(name)) {
        SPDLOG_WARN("cuOpt: cuopt.prm parameter '{}' = '{}' was rejected: {}",
                    name,
                    value,
                    *hint);
      } else {
        SPDLOG_WARN(
            "cuOpt: cuopt.prm parameter '{}' = '{}' was rejected "
            "(unknown key or bad value)",
            name,
            value);
      }
    }
  }

  // Knapsack cuts left on by the tuning file make the MIP bound invalid:
  // report none then.  Read back from cuOpt, so a rejected value counts as
  // what cuOpt really holds.
  bool mip_bound_trusted = true;
  if (is_mip_model) {
    cuopt_int_t knapsack = -1;
    const bool known =
        cuOptGetIntegerParameter(settings, CUOPT_MIP_KNAPSACK_CUTS, &knapsack)
        == CUOPT_SUCCESS;
    const auto gate = cuopt_gate_version(loaded_cuopt_version());
    mip_bound_trusted = cuopt_mip_bound_is_trusted(
        known ? std::optional {static_cast<int>(knapsack)} : std::nullopt,
        gate.major,
        gate.minor);
    if (!mip_bound_trusted) {
      static std::once_flag warned_knapsack_bound;
      std::call_once(warned_knapsack_bound,
                     []
                     {
                       SPDLOG_WARN("{}",
                                   cuopt_mip_bound_untrusted_message(
                                       loaded_cuopt_version_text()));
                     });
    }
  }

  // Stop request (SIGTERM / SIGINT during a monolithic solve): let the
  // running solve return early when this libcuopt can be interrupted.
  std::ignore = cuopt_register_interrupt(
      cuopt_interrupt_setter(),
      settings,
      plugin_interrupt_slot().load(std::memory_order_acquire),
      plugin_interrupt_armed());

  // 4) Solve on the GPU.
  const cuopt_int_t solve_status =
      cuOptSolve(problem, settings, &handles.solution);
  cuOptSolution solution = handles.solution;

  // 5) Snapshot termination + primal/dual/RC/obj into host memory, so the
  //    cuOpt objects can be destroyed before the getters are read.
  m_sol_ = CuOptSolutionCache {};
  m_last_effort_ = SolveEffort {};
  // A getter that fails leaves its buffer at the zeros assigned below; with
  // an OPTIMAL termination that would hand gtopt a fabricated solution,
  // so every read is checked and any failure demotes the solve to a
  // numerical error (is_abandoned → the fallback chain).
  bool read_ok = true;
  const auto read = [&](cuopt_int_t status, const char* what)
  {
    if (status != CUOPT_SUCCESS) {
      SPDLOG_WARN("cuopt: {} failed with status {}{}",
                  what,
                  status,
                  cuopt_status_text(status));
      read_ok = false;
    }
  };
  if (solve_status == CUOPT_SUCCESS && solution != nullptr) {
    cuopt_int_t term = CUOPT_TERMINATION_STATUS_NO_TERMINATION;
    read(cuOptGetTerminationStatus(solution, &term),
         "cuOptGetTerminationStatus");
    m_sol_.termination = term;

    // GPU solve time (cuOpt has no deterministic work unit → ticks=time).
    cuopt_float_t solve_time = 0.0;
    cuOptGetSolveTime(solution, &solve_time);  // informational only
    m_last_effort_ = SolveEffort {.seconds = solve_time, .ticks = solve_time};

    // A NUMERICAL_ERROR result (e.g. "Crossover status: A numerical error
    // was encountered") carries invalid device buffers: cuOptGetDualSolution
    // on it SIGSEGVs inside libcuda.  Read no vectors then:
    // the cache stays empty, as after a failed cuOptSolve, and the status
    // still drives the fallback chain.
    if (!read_ok || !cuopt_termination_has_readable_solution(term)) {
      if (!read_ok) {
        m_sol_.termination = CUOPT_TERMINATION_STATUS_NUMERICAL_ERROR;
      }
      SPDLOG_WARN(
          "cuopt: termination status {} carries no readable solution; "
          "primal/dual vectors not read",
          term);
      m_sol_.solved = true;
      return;
    }

    cuopt_float_t obj = 0.0;
    read(cuOptGetObjectiveValue(solution, &obj), "cuOptGetObjectiveValue");
    // cuOpt's objective already includes the constant (objective_offset at
    // create time).
    m_sol_.obj = obj;

    // cuOpt's PDLP + crossover returns x and z with one extra entry per
    // row (the crossover's slack columns) and the getters copy all of
    // them: an n-sized buffer overruns the heap (cuOpt 26.12, the root of
    // #1097's crashes).  cuopt_read_vector() reads into n + m
    // entries and keeps n.
    const auto un = static_cast<size_t>(ncols);
    const auto um = static_cast<size_t>(nrows);
    read(cuopt_read_vector(m_sol_.primal,
                           un,
                           um,
                           [&](double* dst)
                           { return cuOptGetPrimalSolution(solution, dst); }),
         "cuOptGetPrimalSolution");

    // Duals / reduced costs are LP-only.  For a MIP, cuOpt does not return
    // meaningful duals; gtopt's default fix_mip_and_resolve_duals path pins
    // the integers and re-solves the LP, which routes back through solve_()
    // with a continuous model — so these reads are valid on that pass.
    cuopt_int_t is_mip = 0;
    read(cuOptIsMIP(problem, &is_mip), "cuOptIsMIP");
    if (read_ok && is_mip == 0) {
      read(cuopt_read_vector(m_sol_.dual,
                             um,
                             0,
                             [&](double* dst)
                             { return cuOptGetDualSolution(solution, dst); }),
           "cuOptGetDualSolution");
      read(cuopt_read_vector(m_sol_.reduced,
                             un,
                             um,
                             [&](double* dst)
                             { return cuOptGetReducedCosts(solution, dst); }),
           "cuOptGetReducedCosts");
      const bool crossover = m_options_.crossover != CrossoverMode::none;
      warn_if_barrier_interior(solution, crossover, lone_barrier_vertex);
      // cuOpt can report OPTIMAL after a failed crossover (status 4, no
      // C-API field says so): verify the vertex before trusting it.
      if (cuopt_vertex_check_applies(
              crossover, read_ok, term == CUOPT_TERMINATION_STATUS_OPTIMAL)
          && !cuopt_result_passes_vertex_check(
              m_model_,
              m_sol_.primal,
              obj,
              m_options_.feasible_eps,
              m_saved_robust_options_.has_value()))
      {
        m_sol_ = CuOptSolutionCache {};
        m_sol_.solved = true;
        m_sol_.termination = CUOPT_TERMINATION_STATUS_NUMERICAL_ERROR;
        return;
      }
      if (read_ok && term == CUOPT_TERMINATION_STATUS_OPTIMAL) {
        m_sol_.relaxed_tolerance =
            read_accepted_relaxed_tolerance(solution, settings);
        m_sol_.bound = m_sol_.lp_bound(m_model_.row_entries,
                                       m_model_.row_lb,
                                       m_model_.row_ub,
                                       m_model_.col_lb,
                                       m_model_.col_ub,
                                       m_model_.col_obj,
                                       m_model_.obj_offset);
      }
    } else if (read_ok && cuopt_mip_claims_point(term)
               && !cuopt_mip_point_passes_check(
                   m_model_, m_sol_.primal, settings, term))
    {
      m_sol_ = CuOptSolutionCache {};
      m_sol_.solved = true;
      m_sol_.termination = CUOPT_TERMINATION_STATUS_NUMERICAL_ERROR;
      return;
    } else if (read_ok && mip_bound_trusted) {
      // Tree bound, objective offset included; not finite when the solve
      // ended before the root LP.  Approximate: the root LP may come from
      // PDLP, and the C API does not say so.
      cuopt_float_t bound = 0.0;
      if (cuOptGetSolutionBound(solution, &bound) == CUOPT_SUCCESS
          && std::isfinite(bound))
      {
        m_sol_.bound =
            SolverBound {.value = bound, .from_mip = true, .approximate = true};
      }
    }
    m_sol_.solved = true;
    if (!read_ok) {
      m_sol_ = CuOptSolutionCache {};
      m_sol_.solved = true;
      m_sol_.termination = CUOPT_TERMINATION_STATUS_NUMERICAL_ERROR;
    }
  } else {
    // TODO(cuopt) S5 resolved: a failed cuOptSolve — most importantly
    // CUOPT_OUT_OF_MEMORY (VRAM exhaustion on large FP64 LPs) — must read
    // as is_abandoned() so gtopt's algorithm/solver fallback chain engages
    // (retry with another method, or fail over to a CPU backend) instead of
    // an opaque "non-optimal" that would retry-storm the GPU.
    // `m_sol_` was reset above: no primal / dual / reduced-cost values
    // survive a failed solve (the getters return zero buffers, obj 0).
    std::array<char, 1024> err {};
    if (solution != nullptr) {
      std::ignore = cuOptGetErrorString(
          solution, err.data(), static_cast<cuopt_int_t>(err.size() - 1));
    }
    SPDLOG_WARN("cuopt: cuOptSolve failed with status {}{}: {}",
                solve_status,
                cuopt_status_text(solve_status),
                std::string_view {err.data()});
    m_sol_.solved = true;
    m_sol_.termination = CUOPT_TERMINATION_STATUS_NUMERICAL_ERROR;
  }

  // 6) The immutable objects are torn down by `handles` (cuOpt has no
  // reuse path), still under `cuopt_guard`.
}

// ---- robust-solve mode ----------------------------------------------------

void CuOptSolverBackend::engage_robust_solve()
{
  if (!m_saved_robust_options_) {
    m_saved_robust_options_ = m_options_;
  }
  // Loosen tolerances 10x and force a numerically-conservative method.
  const auto loosen = [](std::optional<double>& eps, double factor)
  {
    if (eps && *eps > 0.0) {
      *eps *= factor;
    } else {
      eps = 1e-5 * factor;
    }
  };
  loosen(m_options_.optimal_eps, 10.0);
  loosen(m_options_.feasible_eps, 10.0);
  m_options_.algorithm = LPAlgo::barrier;
  m_options_.crossover = CrossoverMode::primal;
}

void CuOptSolverBackend::disengage_robust_solve() noexcept
{
  if (m_saved_robust_options_) {
    m_options_ = *m_saved_robust_options_;
    m_saved_robust_options_.reset();
  }
}

// ---- status ---------------------------------------------------------------

bool CuOptSolverBackend::is_proven_optimal() const
{
  return m_sol_.solved
      && m_sol_.termination == CUOPT_TERMINATION_STATUS_OPTIMAL;
}

std::optional<SolverBound> CuOptSolverBackend::best_bound() const
{
  return m_sol_.solved ? m_sol_.bound : std::nullopt;
}

std::optional<bool> CuOptSolverBackend::accepted_relaxed_tolerance() const
{
  return m_sol_.solved ? m_sol_.relaxed_tolerance : std::nullopt;
}

bool CuOptSolverBackend::has_mip_incumbent() const
{
  if (!m_sol_.solved
      || std::ranges::find(m_model_.col_type, CUOPT_INTEGER)
          == m_model_.col_type.end())
  {
    return false;
  }
  // cuOpt reports an aborted MIP that found an integer-feasible point as
  // FEASIBLE_FOUND (time / iteration limit with an incumbent).
  return cuopt_mip_claims_point(m_sol_.termination);
}

std::pair<int, std::string> CuOptSolverBackend::raw_status() const
{
  if (!m_sol_.solved) {
    return {-1, "not solved"};
  }
  return {m_sol_.termination,
          std::string {cuopt_termination_name(m_sol_.termination)}};
}

bool CuOptSolverBackend::is_abandoned() const
{
  return m_sol_.solved
      && (m_sol_.termination == CUOPT_TERMINATION_STATUS_NUMERICAL_ERROR
          || m_sol_.termination == CUOPT_TERMINATION_STATUS_TIME_LIMIT
          || m_sol_.termination == CUOPT_TERMINATION_STATUS_ITERATION_LIMIT);
}

bool CuOptSolverBackend::is_proven_primal_infeasible() const
{
  return m_sol_.solved
      && (m_sol_.termination == CUOPT_TERMINATION_STATUS_INFEASIBLE
          || m_sol_.termination
              == CUOPT_TERMINATION_STATUS_UNBOUNDED_OR_INFEASIBLE);
}

bool CuOptSolverBackend::is_proven_dual_infeasible() const
{
  return m_sol_.solved
      && m_sol_.termination == CUOPT_TERMINATION_STATUS_UNBOUNDED;
}

// ---- options --------------------------------------------------------------

void CuOptSolverBackend::apply_options(const SolverOptions& opts)
{
  warn_dual_pricing_ignored_once("cuopt", opts.dual_pricing);
  m_options_ = opts;
}

bool CuOptSolverBackend::skip_scaling_when_equilibrated(
    const SolverOptions& opts) const
{
  // Only PDLP has a scaling knob (Curtis-Reid); the method it runs follows
  // the same precedence as the solve: tuning file > GTOPT_CUOPT_METHOD >
  // algorithm mapping.
  int method = cuopt_lp_method_for(opts.algorithm);
  if (const char* env = std::getenv(k_cuopt_method_env); env != nullptr) {
    method = cuopt_method_for_attempt(method, env, opts.fallback_attempt);
  }
  auto cfg = load_solver_cfg_cached(
      opts.param_file, solver_name(), cuopt_cfg_enum_keys);
  std::ignore = cuopt_drop_cfg_method_on_fallback(cfg, opts.fallback_attempt);
  return cuopt_effective_lp_method(method, cuopt_cfg_method(cfg))
      == k_cuopt_method_pdlp;
}

SolverOptions CuOptSolverBackend::optimal_options() const
{
  // The default algorithm maps to cuOpt's DUAL SIMPLEX
  // (cuopt_lp_method_for(), #1093): it always returns the exact
  // vertex with basic duals, which LMPs and SDDP cuts need.  CONCURRENT is
  // no longer the default: when barrier wins its race with crossover on,
  // cuOpt returns the barrier INTERIOR point (bat_single_flow_118: +4.5e-5
  // relative without presolve, +1e-6 with PSLP, 26.10.1 and 26.12 alike).
  // Lone PDLP is never chosen by gtopt either: its per-iteration
  // device->host convergence poll can wedge the WSL2 CUDA driver (see
  // g_cuopt_global_mutex notes and TODO S8).  Crossover stays on so a
  // barrier / PDLP solve forced by `--algorithm barrier`, cuopt.prm
  // `method` or GTOPT_CUOPT_METHOD still aims for a vertex.
  SolverOptions opts {};
  opts.algorithm = LPAlgo::default_algo;
  opts.crossover = CrossoverMode::primal;
  return opts;
}

LPAlgo CuOptSolverBackend::get_algorithm() const
{
  return m_options_.algorithm;
}

int CuOptSolverBackend::get_threads() const
{
  return m_options_.threads;
}

bool CuOptSolverBackend::get_presolve() const
{
  return m_options_.presolve;
}

int CuOptSolverBackend::get_log_level() const
{
  return m_options_.log_level;
}

std::optional<double> CuOptSolverBackend::get_mip_gap_abs() const
{
  // cuOpt settings are built per solve from these options.
  return m_options_.mip_gap_abs;
}

// ---- diagnostics ----------------------------------------------------------

std::optional<double> CuOptSolverBackend::get_kappa() const
{
  // cuOpt does not expose a basis condition number via the C API.
  return std::nullopt;
}

// ---- logging --------------------------------------------------------------

void CuOptSolverBackend::open_log(FILE* /*file*/, int level)
{
  m_options_.log_level = level;
}

void CuOptSolverBackend::close_log()
{
  m_options_.log_level = 0;
}

void CuOptSolverBackend::set_log_filename(const std::string& filename,
                                          int level)
{
  // Mirror the CPLEX backend: enable file logging only when the caller wants
  // it (level > 0), so we never drop a stray log file otherwise.  The path is
  // applied to ``CUOPT_LOG_FILE`` in ``solve_()`` (the cuOpt settings object
  // lives there); cuOpt writes its solve log to that file.
  if (level > 0 && !filename.empty()) {
    m_log_stem_ = filename;
    m_options_.log_level = level;
  }
}

void CuOptSolverBackend::clear_log_filename()
{
  m_log_stem_.clear();
}

// ---- names & LP output ----------------------------------------------------

void CuOptSolverBackend::push_names(const std::vector<std::string>& col_names,
                                    const std::vector<std::string>& row_names)
{
  // cuOpt's C API problem object carries no names and cuOptWriteProblem
  // writes positional ones, so keep them here for write_mps_file_.
  m_col_names_ = col_names;
  m_row_names_ = row_names;
}

namespace
{

[[nodiscard]] bool is_neg_inf(double v) noexcept
{
  return v <= -k_gtopt_inf || std::isinf(v);
}

[[nodiscard]] bool is_pos_inf(double v) noexcept
{
  return v >= k_gtopt_inf || std::isinf(v);
}

}  // namespace

bool CuOptSolverBackend::write_mps_file_(const char* filename)
{
  // Written by hand from the host model instead of cuOptWriteProblem,
  // which has no way to receive names (it writes C0../R0..) and emits
  // MARKER sections even for a pure LP.  Free MPS: names are
  // whitespace-delimited, so gtopt's long labels are kept verbatim (any
  // whitespace inside a name is replaced by '_').
  if (filename == nullptr) {
    return false;
  }
  const auto& m = m_model_;
  const auto ncols = static_cast<size_t>(m.num_cols);
  const auto nrows = static_cast<size_t>(m.num_rows);
  const auto mps_name = [](const std::vector<std::string>& names,
                           size_t k,
                           char prefix) -> std::string
  {
    if (k >= names.size() || names[k].empty()) {
      return std::format("{}{}", prefix, k);
    }
    auto name = names[k];
    std::ranges::replace_if(
        name, [](unsigned char c) { return std::isspace(c) != 0; }, '_');
    return name;
  };
  const auto col_name = [&](size_t j)
  { return mps_name(m_col_names_, j, 'c'); };
  const auto row_name = [&](size_t i)
  { return mps_name(m_row_names_, i, 'r'); };
  const auto is_free_row = [&](size_t i)
  { return is_neg_inf(m.row_lb[i]) && is_pos_inf(m.row_ub[i]); };
  const auto is_ranged_row = [&](size_t i)
  {
    const auto lo = m.row_lb[i];
    const auto up = m.row_ub[i];
    return lo != up && !is_neg_inf(lo) && !is_pos_inf(up);
  };
  constexpr std::string_view obj_name = "obj";

  // Column-major view of the row-wise matrix.
  std::vector<std::vector<std::pair<size_t, double>>> by_col(ncols);
  for (const auto i : std::views::iota(size_t {0}, nrows)) {
    for (const auto& [j, v] : m.row_entries[i]) {
      by_col[static_cast<size_t>(j)].emplace_back(i, v);
    }
  }

  const auto file = std::format("{}.mps", filename);
  std::ofstream stream(file, std::ios::binary | std::ios::trunc);
  if (!stream) {
    return false;
  }
  // Formatted straight into the file buffer: no in-memory copy of the
  // whole model.
  const auto out = std::ostreambuf_iterator<char> {stream};

  std::format_to(out, "NAME {}\nROWS\n N  {}\n", m_prob_name_, obj_name);
  for (const auto i : std::views::iota(size_t {0}, nrows)) {
    const auto lo = m.row_lb[i];
    const auto up = m.row_ub[i];
    char type = 'E';
    if (lo != up) {
      if (is_free_row(i)) {
        type = 'N';
      } else if (is_neg_inf(lo)) {
        type = 'L';
      } else {
        type = 'G';  // G, or ranged [lo, up] via RANGES
      }
    }
    std::format_to(out, " {}  {}\n", type, row_name(i));
  }

  std::format_to(out, "COLUMNS\n");
  bool in_int = false;
  for (const auto j : std::views::iota(size_t {0}, ncols)) {
    const bool is_int = m.col_type[j] == 'I';
    if (is_int != in_int) {
      std::format_to(
          out, "    MARKER  'MARKER'  {}\n", is_int ? "'INTORG'" : "'INTEND'");
      in_int = is_int;
    }
    const auto name = col_name(j);
    // Always list the column, even without entries, so it is not lost.
    std::format_to(out, "    {}  {}  {}\n", name, obj_name, m.col_obj[j]);
    for (const auto& [i, v] : by_col[j]) {
      std::format_to(out, "    {}  {}  {}\n", name, row_name(i), v);
    }
  }
  if (in_int) {
    std::format_to(out, "    MARKER  'MARKER'  'INTEND'\n");
  }

  std::format_to(out, "RHS\n");
  if (m.obj_offset != 0.0) {
    // Objective constant: RHS of the objective row is minus the constant.
    std::format_to(out, "    RHS  {}  {}\n", obj_name, -m.obj_offset);
  }
  for (const auto i : std::views::iota(size_t {0}, nrows)) {
    if (is_free_row(i)) {
      continue;
    }
    const auto lo = m.row_lb[i];
    const auto up = m.row_ub[i];
    // E and G (and ranged) rows take the lower bound, L rows the upper.
    const double rhs = (lo == up || !is_neg_inf(lo)) ? lo : up;
    if (rhs != 0.0) {
      std::format_to(out, "    RHS  {}  {}\n", row_name(i), rhs);
    }
  }
  if (std::ranges::any_of(std::views::iota(size_t {0}, nrows), is_ranged_row)) {
    std::format_to(out, "RANGES\n");
    for (const auto i : std::views::iota(size_t {0}, nrows)
             | std::views::filter(is_ranged_row))
    {
      std::format_to(
          out, "    RNG  {}  {}\n", row_name(i), m.row_ub[i] - m.row_lb[i]);
    }
  }

  std::format_to(out, "BOUNDS\n");
  for (const auto j : std::views::iota(size_t {0}, ncols)) {
    const auto lo = m.col_lb[j];
    const auto up = m.col_ub[j];
    const auto name = col_name(j);
    const bool is_int = m.col_type[j] == 'I';
    if (lo == up) {
      std::format_to(out, " FX BND  {}  {}\n", name, lo);
      continue;
    }
    if (is_neg_inf(lo) && is_pos_inf(up)) {
      std::format_to(out, " FR BND  {}\n", name);
      continue;
    }
    if (is_neg_inf(lo)) {
      std::format_to(out, " MI BND  {}\n", name);
    } else if (lo != 0.0 || is_int) {
      std::format_to(out, " LO BND  {}  {}\n", name, lo);
    }
    if (!is_pos_inf(up)) {
      std::format_to(out, " UP BND  {}  {}\n", name, up);
    } else if (is_int) {
      // Some readers default integer columns to [0, 1]; say +inf.
      std::format_to(out, " PL BND  {}\n", name);
    }
  }
  std::format_to(out, "ENDATA\n");
  stream.close();
  return !stream.fail();
}

bool CuOptSolverBackend::write_lp(const char* filename, LpFileFormat format)
{
  // cuOpt has no LP-format writer (only CUOPT_FILE_FORMAT_MPS).
  // LinearInterface::write_lp falls back to MPS for the diagnostic dumps
  // and reports an error for an explicit `--lp-format lp`.
  if (format != LpFileFormat::mps) {
    return false;
  }
  return write_mps_file_(filename);
}

// ---- clone ----------------------------------------------------------------

std::unique_ptr<SolverBackend> CuOptSolverBackend::clone() const
{
  auto copy = std::make_unique<CuOptSolverBackend>();
  copy->m_model_ = m_model_;  // deep copy of the mutable host model
  // Copying the snapshot lets clones (SDDP aperture / forward paths)
  // auto-warm-start their first solve from the parent's optimum.
  copy->m_sol_ = m_sol_;
  copy->m_warm_primal_ = m_warm_primal_;
  copy->m_warm_dual_ = m_warm_dual_;
  copy->m_options_ = m_options_;
  copy->m_prob_name_ = m_prob_name_;
  copy->m_col_names_ = m_col_names_;
  copy->m_row_names_ = m_row_names_;
  return copy;
}

}  // namespace gtopt

// ===========================================================================
// Remaining hardening steps.  (Historical S-items already RESOLVED: S5
// failed-solve → is_abandoned() mapping; S8 process-global mutex — see
// g_cuopt_global_mutex.  Shipped 2026-07-08 after empirical GPU validation:
// vector warm start incl. auto-seed + clone inheritance, presolve
// PAPILO→PSLP retirement of the stale infeasibility-hang workaround (since
// 2026-12-14 LPs run presolve OFF before cuOpt 26.12, PSLP from 26.12:
// cuopt_presolve_default.hpp), and
// MPS dump (now written from the host model with names).)
//
//  S2. MIP duals.  Verify gtopt's default fix_mip_and_resolve_duals path
//      (base class) round-trips correctly here: it set_col_lower/upper-pins
//      the integers, relax_all_integers() (default loops set_continuous),
//      apply_options, resolve() — all of which we buffer + rebuild, so the
//      follow-up solve is a pure-LP rebuild that DOES return duals/RC.
//      Add a doctest asserting duals are populated on that second pass.
//
//  S3. Status mapping.  Confirm CUOPT_TERMINATION_STATUS_* → gtopt's
//      is_proven_* against cuOpt's actual codes for marginal cases
//      (PRIMAL_FEASIBLE / FEASIBLE_FOUND on an aborted MIP). gtopt treats
//      "not optimal" as a fallback trigger; map FEASIBLE_FOUND to "optimal
//      enough" only if a MIP gap target was met.
//
//  S4. Rebuild cost.  Every resolve() re-transposes + re-uploads the full
//      matrix to the GPU.  For SDDP (thousands of resolves per phase on a
//      mostly-static matrix) this is the dominant cost.  Optimization:
//      cache the lowered CSR (row_offsets/col_indices/coeff_values) and only
//      patch changed entries; track a dirty flag per mutator.  Functionally
//      correct without this; needed for GPU re-solves to pay off.
//
//  S6. delete_rows + cut indices.  gtopt's SDDP cut store calls delete_rows
//      with absolute row indices; our compact-erase keeps row order, which
//      matches OSI/HiGHS.  Add a doctest mirroring test_*delete_rows* to
//      confirm row-index stability across add_row/delete_rows interleaving.
//
//  S7. set_col_bounds_bulk / set_row_bounds_bulk / set_obj_coeffs.  We
//      inherit the base-class per-element fallbacks (correct).  Override
//      with direct vector writes for speed once S4 caching lands.
//
//  S9. Native-mode PDLP.  With warm start wired, evaluate re-enabling lone
//      PDLP for SDDP re-solves via CUOPT_INFEASIBILITY_DETECTION /
//      CUOPT_STRICT_INFEASIBILITY (added upstream; untested here) — the
//      false-infeasible verdicts were half the reason `primal` maps to
//      CONCURRENT.  The WSL2 convergence-poll wedge needs its own re-probe
//      on current drivers before any default change.
// ===========================================================================
