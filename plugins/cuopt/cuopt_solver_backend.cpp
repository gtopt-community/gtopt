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
#include <cmath>
#include <cstdio>
#include <cstdlib>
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
#include <gtopt/cuda_gpu_probe.hpp>
#include <gtopt/cuopt_barrier_interior.hpp>
#include <gtopt/cuopt_mip_defaults.hpp>
#include <gtopt/cuopt_remote_guard.hpp>
#include <gtopt/cuopt_solution_read.hpp>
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
});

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

const double* CuOptSolverBackend::col_solution() const
{
  return m_sol_.primal.empty() ? nullptr : m_sol_.primal.data();
}

const double* CuOptSolverBackend::reduced_cost() const
{
  return m_sol_.reduced.empty() ? nullptr : m_sol_.reduced.data();
}

const double* CuOptSolverBackend::row_price() const
{
  return m_sol_.dual.empty() ? nullptr : m_sol_.dual.data();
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
  const bool has_mip_start = !m_mip_start_.empty();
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

  // Algorithm: gtopt LPAlgo -> cuOpt method.  cuOpt has a true dual-simplex
  // and barrier (cuDSS) in addition to PDLP; barrier+crossover yields clean
  // vertex duals (what gtopt's LMP path wants).
  cuopt_int_t cuopt_method = CUOPT_METHOD_CONCURRENT;
  switch (m_options_.algorithm) {
    case LPAlgo::primal:
      // "primal" maps to CONCURRENT, NOT lone PDLP.  Lone PDLP (GPU
      // first-order) has two failure modes that break gtopt: (1) it wedges
      // the WSL2 CUDA driver in its per-iteration device->host convergence
      // poll (unrecoverable hang — see g_cuopt_global_mutex / TODO S8), and
      // (2) its infeasibility detection is unreliable, so it falsely reports
      // tight-but-feasible LPs (e.g. an SDDP terminal phase with a hard
      // reservoir target) as INFEASIBLE.  CONCURRENT still runs PDLP (and
      // returns it when it wins the race) but always has a simplex leg that
      // terminates with a correct vertex verdict.  Force true lone PDLP for
      // benchmarking via the GTOPT_CUOPT_METHOD=pdlp env override below.
      cuopt_method = CUOPT_METHOD_CONCURRENT;
      break;
    case LPAlgo::dual:
      cuopt_method = CUOPT_METHOD_DUAL_SIMPLEX;
      break;
    case LPAlgo::barrier:
      // "barrier" also maps to CONCURRENT, NOT lone BARRIER: cuOpt 26.08's
      // cuDSS-based barrier wedges in cuStreamSynchronize inside the sparse
      // Cholesky solve on WSL2 (observed on the algorithm-fallback tests;
      // core backtrace: barrier_solver_t::gpu_compute_search_direction ->
      // sparse_cholesky_cudss_t::solve -> cuStreamSynchronize, unrecoverable).
      // CONCURRENT keeps a simplex leg that terminates.  Force true lone
      // barrier via GTOPT_CUOPT_METHOD=barrier below.
      [[fallthrough]];
    case LPAlgo::default_algo:
    case LPAlgo::last_algo:
      cuopt_method = CUOPT_METHOD_CONCURRENT;
      break;
  }
  // Optional runtime override: GTOPT_CUOPT_METHOD in
  // {pdlp, dual, barrier, concurrent}.  Provided as a triage lever and a WSL2
  // robustness escape hatch — PDLP's per-iteration device->host convergence
  // poll (`get_norm_squared_delta_dual` -> `cuMemcpyAsync`) can wedge the WSL
  // CUDA driver on some LPs, and a direct method (barrier/dual/concurrent)
  // sidesteps that poll.
  if (const char* env = std::getenv(k_cuopt_method_env); env != nullptr) {
    const std::string_view m {env};
    if (m == "pdlp" || m == "primal") {
      cuopt_method = CUOPT_METHOD_PDLP;
    } else if (m == "dual") {
      cuopt_method = CUOPT_METHOD_DUAL_SIMPLEX;
    } else if (cuopt_method_env_selects_barrier(m)) {
      cuopt_method = CUOPT_METHOD_BARRIER;
    } else if (m == "concurrent") {
      cuopt_method = CUOPT_METHOD_CONCURRENT;
    }
  }
  cuOptSetIntegerParameter(settings, CUOPT_METHOD, cuopt_method);
  // Crossover so barrier produces basic (vertex) duals/RC for LMPs.  cuOpt
  // has no primal/dual selector, so any non-none mode enables crossover.
  cuOptSetIntegerParameter(settings,
                           CUOPT_CROSSOVER,
                           m_options_.crossover == CrossoverMode::none ? 0 : 1);
  // Lone barrier + crossover still returns the INTERIOR point in cuOpt
  // 26.10.1 (no API field or setting yields the vertex):
  // keep the method the user forced and say so once per process.
  if (const auto note = cuopt_barrier_interior_warning(
          cuopt_method == CUOPT_METHOD_BARRIER,
          m_options_.crossover != CrossoverMode::none))
  {
    static std::once_flag warned_barrier_interior;
    std::call_once(warned_barrier_interior, [&] { SPDLOG_WARN("{}", *note); });
  }

  if (const auto tl = m_options_.time_limit; tl && *tl > 0.0) {
    cuOptSetFloatParameter(settings, CUOPT_TIME_LIMIT, *tl);
  }
  if (const auto g = m_options_.mip_gap; g && *g > 0.0) {
    cuOptSetFloatParameter(settings, CUOPT_MIP_RELATIVE_GAP, *g);
  }
  if (const auto ga = m_options_.mip_gap_abs; ga && *ga > 0.0) {
    cuOptSetFloatParameter(settings, CUOPT_MIP_ABSOLUTE_GAP, *ga);
  }
  if (const auto oeps = m_options_.optimal_eps; oeps && *oeps > 0.0) {
    cuOptSetFloatParameter(settings, CUOPT_RELATIVE_GAP_TOLERANCE, *oeps);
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
  // snapshot (a fresh cut row starts with dual 0); if rows were DELETED the
  // old dual indexing is unrecoverable, so the dual hint is skipped (the
  // primal hint alone is still valid and useful).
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
  bool is_mip_model = false;
  for (const char t : m_model_.col_type) {
    if (t != CUOPT_CONTINUOUS) {
      is_mip_model = true;
      break;
    }
  }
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

  // Presolver selection.  PSLP (cuOpt's own GPU-side presolver, what
  // CUOPT_PRESOLVE_DEFAULT resolves to for LPs since 26.02) — measured on a
  // real CEN full-network LP (62k cols / 25k rows, 2026-07-08): with
  // crossover on, PSLP 3.3s vs PAPILO 4.0s vs off 6.2s; duals fully
  // postsolved under both.  An earlier cuOpt release could hang after
  // "PSLP declares problem as infeasible" — re-probed on 26.08 with both an
  // infeasible and an unbounded model: PSLP returns the verdict cleanly in
  // ~0.1s (faster than PAPILO or no presolve), so the old PAPILO-forcing
  // workaround is retired.  Presolve is OFF whenever a MIP start or a warm
  // start is active (both are unsupported/wasted under presolve — see above).
  cuOptSetIntegerParameter(
      settings,
      CUOPT_PRESOLVE,
      (m_options_.presolve && !has_mip_start && !warm_seeded)
          ? CUOPT_PRESOLVE_PSLP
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
        settings, CUOPT_NUM_CPU_THREADS, m_options_.threads);
  }

  // File-based logging: when the framework requested ``log_mode=detailed`` it
  // calls ``set_log_filename`` with a per-(scene/phase) stem; route cuOpt's
  // solve log there via the ``CUOPT_LOG_FILE`` string parameter, mirroring the
  // CPLEX backend's per-solve ``.log`` file.
  if (!m_log_filename_.empty()) {
    cuOptSetParameter(settings, CUOPT_LOG_FILE, m_log_filename_.c_str());
  }

  // 3b) Apply the pre-parsed ``cuopt.prm`` pairs (see 1b for the file
  // format, path resolution, and the two specially-handled keys).  Applied
  // LAST via cuOpt's string-keyed ``cuOptSetParameter`` so file values
  // OVERRIDE every gtopt-set default above — e.g. ``method 1`` for lone
  // PDLP, ``presolve 2`` to pick PSLP explicitly, ``pdlp_precision 2`` for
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
  static_assert(std::string_view {CUOPT_MIP_KNAPSACK_CUTS}
                == k_cuopt_mip_knapsack_cuts);
  if (apply_cuopt_mip_defaults(prm_pairs, is_mip_model)) {
    static std::once_flag noted_knapsack_off;
    std::call_once(noted_knapsack_off,
                   [] { SPDLOG_INFO("{}", k_cuopt_knapsack_off_note); });
  }
  for (const auto& [name, value] : prm_pairs) {
    if (cuOptSetParameter(settings, name.c_str(), value.c_str())
        != CUOPT_SUCCESS)
    {
      SPDLOG_WARN(
          "cuOpt: cuopt.prm parameter '{}' = '{}' was rejected "
          "(unknown key or bad value)",
          name,
          value);
    }
  }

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

    m_sol_.primal.assign(static_cast<size_t>(ncols), 0.0);
    read(cuOptGetPrimalSolution(solution, m_sol_.primal.data()),
         "cuOptGetPrimalSolution");

    // Duals / reduced costs are LP-only.  For a MIP, cuOpt does not return
    // meaningful duals; gtopt's default fix_mip_and_resolve_duals path pins
    // the integers and re-solves the LP, which routes back through solve_()
    // with a continuous model — so these reads are valid on that pass.
    cuopt_int_t is_mip = 0;
    read(cuOptIsMIP(problem, &is_mip), "cuOptIsMIP");
    if (read_ok && is_mip == 0) {
      m_sol_.dual.assign(static_cast<size_t>(nrows), 0.0);
      read(cuOptGetDualSolution(solution, m_sol_.dual.data()),
           "cuOptGetDualSolution");
      m_sol_.reduced.assign(static_cast<size_t>(ncols), 0.0);
      read(cuOptGetReducedCosts(solution, m_sol_.reduced.data()),
           "cuOptGetReducedCosts");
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
    // survive a failed solve (the getters return nullptr, obj 0).
    SPDLOG_WARN("cuopt: cuOptSolve failed with status {}{}",
                solve_status,
                cuopt_status_text(solve_status));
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
  return m_sol_.termination == CUOPT_TERMINATION_STATUS_OPTIMAL
#ifdef CUOPT_TERMINATION_STATUS_FEASIBLE_FOUND
      || m_sol_.termination == CUOPT_TERMINATION_STATUS_FEASIBLE_FOUND
#endif
      ;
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

SolverOptions CuOptSolverBackend::optimal_options() const
{
  // Default to CONCURRENT (cuOpt races PDLP + dual-simplex + barrier and
  // returns the first to finish), with crossover so gtopt's LMP/dual
  // consumers still get vertex duals.
  //
  // Why not pure barrier or pure PDLP: on some LPs (e.g. a terminal SDDP
  // phase with a hard reservoir target) cuOpt's barrier reports non-optimal,
  // which trips `LinearInterface::resolve`'s algorithm-fallback cycle
  // (barrier -> dual -> primal).  The primal/PDLP leg then wedges the WSL2
  // CUDA driver in its per-iteration device->host convergence poll (see
  // g_cuopt_global_mutex notes and TODO S8) — an unrecoverable hang.
  // CONCURRENT sidesteps both: it always has a simplex leg that terminates
  // and returns a vertex solution, so no fallback (hence no lone PDLP) is
  // ever needed.  Users can still force a single method via `--algorithm` or
  // the GTOPT_CUOPT_METHOD env override.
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
    m_log_filename_ = filename + ".log";
    m_options_.log_level = level;
  }
}

void CuOptSolverBackend::clear_log_filename()
{
  m_log_filename_.clear();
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
// PAPILO→PSLP retirement of the stale infeasibility-hang workaround, and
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
