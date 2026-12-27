/**
 * @file      osi_solver_backend.cpp
 * @brief     OSI-based solver backend implementation
 * @date      Sun Mar 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "osi_solver_backend.hpp"

#include <coin/ClpConfig.h>
#include <coin/ClpEventHandler.hpp>
#include <coin/Clp_C_Interface.h>
#include <coin/CoinError.hpp>
#include <coin/CoinLpIO.hpp>
#include <coin/CoinMessageHandler.hpp>
#include <coin/CoinMpsIO.hpp>
#include <coin/CoinPackedMatrix.hpp>
#include <coin/CoinPackedVector.hpp>
#include <coin/CoinWarmStartBasis.hpp>
#include <coin/OsiClpSolverInterface.hpp>
#include <coin/OsiSolverInterface.hpp>
#include <gtopt/log_and_throw.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/solver_cfg.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/utils.hpp>

#ifdef GTOPT_OSI_HAS_CBC
#  include <coin/CbcConfig.h>
#  include <coin/CbcEventHandler.hpp>
#  include <coin/CbcModel.hpp>
#  include <coin/OsiCbcSolverInterface.hpp>
#endif

// Check if ClpSimplex is available for CLP-specific optimizations
#include <coin/ClpSimplex.hpp>

namespace gtopt
{

namespace
{

std::shared_ptr<OsiSolverInterface> make_osi_solver(
    OsiSolverBackend::OsiSolverType type)
{
  switch (type) {
    case OsiSolverBackend::OsiSolverType::clp:
      return std::make_shared<OsiClpSolverInterface>();
#ifdef GTOPT_OSI_HAS_CBC
    case OsiSolverBackend::OsiSolverType::cbc:
      return std::make_shared<OsiCbcSolverInterface>();
#endif
    default:
      gtopt::log_and_throw("Unsupported OSI solver type");
  }
}

#ifdef GTOPT_OSI_HAS_CBC
/// The CLP interface wrapped by an OsiCbcSolverInterface, or nullptr.
///
/// `OsiCbcSolverInterface::getRealSolverPtr()` dereferences the CbcModel
/// pointer unconditionally, so check `getModelPtr()` first (flagged by
/// clang-analyzer-core.CallAndMessage).
OsiClpSolverInterface* real_clp_of(OsiCbcSolverInterface* cbc)
{
  if (cbc == nullptr || cbc->getModelPtr() == nullptr) {
    return nullptr;
  }
  return dynamic_cast<OsiClpSolverInterface*>(cbc->getRealSolverPtr());
}
#endif

/// Try to get the underlying OsiClpSolverInterface for CLP-specific ops
OsiClpSolverInterface* as_clp(OsiSolverInterface* solver,
                              OsiSolverBackend::OsiSolverType type)
{
  if (type == OsiSolverBackend::OsiSolverType::clp) {
    return dynamic_cast<OsiClpSolverInterface*>(solver);
  }
#ifdef GTOPT_OSI_HAS_CBC
  if (type == OsiSolverBackend::OsiSolverType::cbc) {
    return real_clp_of(dynamic_cast<OsiCbcSolverInterface*>(solver));
  }
#endif
  return nullptr;
}

/// Apply every SolverOptions field onto a *fresh* OsiSolverInterface.
///
/// Pure helper: mutates `solver` only, touches no backend members.  Shared
/// between the live `apply_options()` path and `reset_solver_()`, so any
/// option the caller ever set is replayed onto the new solver on every
/// load_problem() cycle and on clone().
///
/// NOTE: SolverOptions::memory_emphasis has no documented COIN/CLP
/// equivalent.  We deliberately leave it as a no-op here rather than
/// forcing CLP's "maximizePivots(0)" or similar tweaks that would slow
/// down all solves.
void apply_options_to_solver(OsiSolverInterface* solver,
                             OsiSolverBackend::OsiSolverType type,
                             const SolverOptions& opts)
{
  if (solver == nullptr) {
    return;
  }

  if (const auto oeps = opts.optimal_eps; oeps && *oeps > 0) {
    solver->setDblParam(OsiDualTolerance, *oeps);
  }
  if (const auto feps = opts.feasible_eps; feps && *feps > 0) {
    solver->setDblParam(OsiPrimalTolerance, *feps);
  }

  // Target relative MIP optimality gap.  Only meaningful under CBC —
  // CLP is LP-only and silently ignores integrality, so the param is
  // applied via the CbcModel rather than the OsiSolverInterface.  The
  // `*gap > 0` guard matches the other backends; a misconfigured zero
  // would tell CBC "any feasible MIP solution is acceptable" which is
  // never what the user meant.
#ifdef GTOPT_OSI_HAS_CBC
  if (type == OsiSolverBackend::OsiSolverType::cbc) {
    if (auto* cbc = dynamic_cast<OsiCbcSolverInterface*>(solver);
        cbc != nullptr)
    {
      if (auto* model = cbc->getModelPtr(); model != nullptr) {
        // An unset field restores CBC's own default instead of keeping the
        // last value: the persistent CbcModel (and the copy clone() makes
        // of it) otherwise carries a solution limit / gap of an earlier
        // solve into every later one, and a MIP solved after a
        // `mip_solution_limit = 1` pass stopped at its first incumbent
        // (plugin matrix mip [solver=cbc]: the clone was never proven
        // optimal).  Defaults are read from a default-constructed model.
        static const CbcModel cbc_defaults;
        const auto gap = opts.mip_gap;
        model->setAllowableFractionGap(
            gap && *gap >= 0.0 ? *gap : cbc_defaults.getAllowableFractionGap());
        // Absolute MIP gap (`allowableGap`), already in raw (scaled)
        // objective units — LinearInterface divides by `scale_objective`.
        const auto gap_abs = opts.mip_gap_abs;
        model->setAllowableGap(gap_abs && *gap_abs >= 0.0
                                   ? *gap_abs
                                   : cbc_defaults.getAllowableGap());
        const auto sols = opts.mip_solution_limit;
        model->setMaximumSolutions(
            sols && *sols > 0 ? *sols : cbc_defaults.getMaximumSolutions());
      }
    }
  }
#endif

  // Time limit (CLP supports this natively via ClpSimplex)
  if (const auto tl = opts.time_limit; tl && *tl > 0.0) {
    auto* clp = as_clp(solver, type);
    if (clp != nullptr) {
      clp->getModelPtr()->setMaximumSeconds(*tl);
    }
  }

  // CLP scaling: 0=off, 2=geometric, 3=auto(default).
  if (opts.scaling.has_value()) {
    auto* clp = as_clp(solver, type);
    if (clp != nullptr) {
      auto* clp_model = clp->getModelPtr();
      if (clp_model != nullptr) {
        int mode = 3;  // auto (CLP default)
        switch (*opts.scaling) {
          case SolverScaling::none:
            mode = 0;
            break;
          case SolverScaling::automatic:
          // Resolved by LinearInterface before it reaches a backend; as
          // a value it means the solver default.
          case SolverScaling::auto_equilibrated:
          case SolverScaling::auto_equilibrated_with_cuts:
            mode = 3;
            break;
          case SolverScaling::aggressive:
            mode = 2;
            break;
        }
        clp_model->scaling(mode);
      }
    }
  }

  solver->setHintParam(OsiDoPresolveInInitial, opts.presolve, OsiHintDo);

  constexpr bool On = true;
  constexpr bool Off = false;

  switch (opts.algorithm) {
    case LPAlgo::default_algo:
      break;
    case LPAlgo::automatic:
      // CLP / CBC have no automatic or concurrent method selectable
      // through Osi: run the default (as `default_algo`), noted once.
      note_automatic_algo_unmapped_once(
          type == OsiSolverBackend::OsiSolverType::cbc ? "cbc" : "clp",
          opts.algorithm);
      break;
    case LPAlgo::primal:
      solver->setHintParam(OsiDoDualInInitial, Off, OsiHintDo);
      solver->setHintParam(OsiDoDualInResolve, Off, OsiHintDo);
      break;
    case LPAlgo::dual:
      solver->setHintParam(OsiDoDualInInitial, On, OsiHintDo);
      solver->setHintParam(OsiDoDualInResolve, On, OsiHintDo);
      break;
    case LPAlgo::barrier: {
      // Not a barrier: the solves go through OSI's initialSolve() /
      // resolve(), which run the simplex the hints below ask for, the
      // primal one.  `barrier_eps` must not reach
      // ClpDualTolerance: that is the simplex tolerance (`optimal_eps`).
      warn_osi_barrier_unmapped_once(
          type == OsiSolverBackend::OsiSolverType::cbc ? "cbc" : "clp",
          opts.algorithm);
      auto* clp = as_clp(solver, type);
      if (clp != nullptr) {
        if (auto* clp_model = clp->getModelPtr(); clp_model != nullptr) {
          // CLP's own flag: negative = dual, no value means barrier.  Kept
          // only so that this path solves exactly as before.
          clp_model->setAlgorithm(-1);
        }
      }
      solver->setHintParam(OsiDoDualInInitial, Off, OsiHintDo);
      solver->setHintParam(OsiDoDualInResolve, Off, OsiHintDo);
      break;
    }
    case LPAlgo::last_algo:
      break;
  }

  // Warm-start (advanced-basis) re-solve.  Cross-solver primitive mirroring
  // the CPLEX plugin's `apply_cplex_warmstart` (`ADVIND=1` +
  // `LPMethod=primal|dual`).  Two facts make the CLP mapping much lighter:
  //
  //   1. OsiClpSolverInterface ALWAYS warm-starts the simplex from the
  //      resident basis when the re-solve path calls `resolve()` (as
  //      gtopt's `OsiSolverBackend::resolve()` does) rather than
  //      `initialSolve()`.  The basis is kept on the solver across calls,
  //      so for CLP there is no explicit "use the advanced basis" flag to
  //      flip — warm-starting is the default `resolve()` behaviour.  The
  //      only precondition is that a prior solve left an optimal basis
  //      resident, exactly the doc-comment's precondition.
  //
  //   2. Only the simplex methods can warm-start (barrier cannot).  So the
  //      single thing `advanced_basis` must guarantee on the CLP side is
  //      that the resolve uses a SIMPLEX method, not barrier, and that it
  //      picks primal/dual per `opts.algorithm`.  We therefore force the
  //      `OsiDoDualInResolve` hint here, overriding any barrier selection
  //      the `algorithm` switch above may have left in place.
  //
  // Mapping: dual simplex -> OsiDoDualInResolve = true; primal -> false.
  // Default per `opts.algorithm`: `dual` -> dual; everything else
  // (`primal`, `barrier`, `default_algo`) -> primal, matching the
  // doc-comment's "picks primal when algorithm is default/barrier".
  if (opts.advanced_basis) {
    const bool dual_in_resolve = (opts.algorithm == LPAlgo::dual);
    solver->setHintParam(OsiDoDualInResolve, dual_in_resolve, OsiHintDo);
  }
}

/// Map a COIN `CoinWarmStartBasis::Status` to the solver-agnostic BasisStatus.
[[nodiscard]] BasisStatus from_coin_status(
    CoinWarmStartBasis::Status st) noexcept
{
  switch (st) {
    case CoinWarmStartBasis::basic:
      return BasisStatus::basic;
    case CoinWarmStartBasis::atUpperBound:
      return BasisStatus::at_upper;
    case CoinWarmStartBasis::isFree:
    case CoinWarmStartBasis::superBasic:
      return BasisStatus::free;
    case CoinWarmStartBasis::atLowerBound:
    default:
      return BasisStatus::at_lower;
  }
}

/// Map a solver-agnostic BasisStatus to a COIN `CoinWarmStartBasis::Status`.
[[nodiscard]] CoinWarmStartBasis::Status to_coin_status(BasisStatus st) noexcept
{
  switch (st) {
    case BasisStatus::basic:
      return CoinWarmStartBasis::basic;
    case BasisStatus::at_upper:
      return CoinWarmStartBasis::atUpperBound;
    case BasisStatus::free:
      return CoinWarmStartBasis::isFree;
    case BasisStatus::at_lower:
      return CoinWarmStartBasis::atLowerBound;
  }
  return CoinWarmStartBasis::atLowerBound;
}

}  // namespace

OsiSolverBackend::OsiSolverBackend(OsiSolverType type)
    : m_type_(type)
    , m_solver_(make_osi_solver(type))
    , m_handler_(std::make_unique<CoinMessageHandler>())
{
  m_handler_->setLogLevel(0);
  m_solver_->passInMessageHandler(m_handler_.get());
  m_solver_->setIntParam(OsiNameDiscipline, 0);
}

OsiSolverBackend::OsiSolverBackend(OsiSolverType type,
                                   std::shared_ptr<OsiSolverInterface> solver)
    : m_type_(type)
    , m_solver_(std::move(solver))
    , m_handler_(std::make_unique<CoinMessageHandler>())
{
  m_handler_->setLogLevel(0);
  m_solver_->passInMessageHandler(m_handler_.get());
}

OsiSolverBackend::~OsiSolverBackend() = default;

std::string_view OsiSolverBackend::solver_name() const noexcept
{
  switch (m_type_) {
    case OsiSolverType::clp:
      return "clp";
    case OsiSolverType::cbc:
      return "cbc";
  }
  return "osi";
}

std::string OsiSolverBackend::solver_version() const
{
#ifdef GTOPT_OSI_HAS_CBC
  // CBC has no runtime version API: the CbcConfig.h string the plugin was
  // compiled with (also what `gtopt --solvers` reports for cbc).  Before,
  // cbc reported the CLP version (solver_status.json "cbc/1.17.10").
  if (m_type_ == OsiSolverType::cbc) {
    return CBC_VERSION;
  }
#endif
  // Version of the libClp actually loaded (Clp C interface), not the
  // ClpConfig.h string the plugin was compiled with.
  return Clp_Version();
}

double OsiSolverBackend::plugin_infinity() noexcept
{
  // COIN-OR's OsiSolverInterface::getInfinity() returns 1e+30 for
  // both OsiClpSolverInterface and OsiCbcSolverInterface (their
  // shared base class hard-codes COIN_DBL_MAX = 1e+30).  We
  // mirror it here as a constant so the plugin can answer
  // `gtopt_solver_infinity` without instantiating a backend.
  return 1.0e+30;
}

double OsiSolverBackend::infinity() const noexcept
{
  // Live solver's getInfinity() — kept for parity with the legacy
  // path; equals plugin_infinity() for CLP/CBC by COIN-OR convention.
  return m_solver_->getInfinity();
}

bool OsiSolverBackend::supports_mip() const noexcept
{
  // CLP is a pure LP solver; CBC is the COIN-OR MIP solver.
  return m_type_ == OsiSolverType::cbc;
}

void OsiSolverBackend::set_prob_name(const std::string& name)
{
  m_prep_.prob_name = name;
  m_solver_->setStrParam(OsiProbName, name);
}

std::string OsiSolverBackend::get_prob_name() const
{
  std::string name;
  return m_solver_->getStrParam(OsiProbName, name) ? name : "";
}

void OsiSolverBackend::reset_solver_()
{
  // Replace the OSI solver instance with a fresh one and replay every cached
  // piece of backend state (options, log, prob_name).  Mirrors the CPLEX
  // plugin's reset_env_lp() and guarantees load_problem() starts from a
  // clean solver each time.
  m_solver_ = make_osi_solver(m_type_);
  m_handler_ = std::make_unique<CoinMessageHandler>();
  m_handler_->setLogLevel(0);
  m_solver_->passInMessageHandler(m_handler_.get());
  m_solver_->setIntParam(OsiNameDiscipline, 0);

  if (!m_prep_.prob_name.empty()) {
    m_solver_->setStrParam(OsiProbName, m_prep_.prob_name);
  }
  if (m_prep_.options.has_value()) {
    apply_options_to_solver(m_solver_.get(), m_type_, *m_prep_.options);
  }
  if (m_prep_.log_level > 0 && !m_prep_.log_filename.empty()) {
    const auto log_path = std::format("{}.log", m_prep_.log_filename);
    m_log_file_ptr_.reset(
        std::fopen(  // NOLINT(cppcoreguidelines-owning-memory)
            log_path.c_str(),
            platform::fopen_append_cloexec));
    if (m_log_file_ptr_) {
      m_handler_ = std::make_unique<CoinMessageHandler>(m_log_file_ptr_.get());
      m_handler_->setLogLevel(m_prep_.log_level);
      m_solver_->passInMessageHandler(m_handler_.get());
    }
  }
  // Session state on top of the prep cache: an open log (the caller's
  // FILE*) and an engaged robust solve.  clone() does not replay these: a
  // clone starts from the caller's options, never mid robust retry.
  if (m_open_log_file_ != nullptr) {
    m_handler_ = std::make_unique<CoinMessageHandler>(m_open_log_file_);
    m_handler_->setLogLevel(m_open_log_level_);
    m_solver_->passInMessageHandler(m_handler_.get());
  }
  reapply_robust_state_();
}

void OsiSolverBackend::load_problem(int ncols,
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
  reset_solver_();
  m_solver_->loadProblem(
      ncols, nrows, matbeg, matind, matval, collb, colub, obj, rowlb, rowub);

  // loadProblem resets the ClpModel objective offset — re-establish the stored
  // native offset (negated per ClpModel's subtract convention) so a reload
  // keeps it.  The LinearInterface also calls set_obj_offset right after load.
  if (m_obj_offset_ != 0.0) {
    if (auto* clp = as_clp(m_solver_.get(), m_type_); clp != nullptr) {
      clp->getModelPtr()->setObjectiveOffset(-m_obj_offset_);
    }
  }
}

int OsiSolverBackend::get_num_cols() const
{
  return m_solver_->getNumCols();
}

int OsiSolverBackend::get_num_rows() const
{
  return m_solver_->getNumRows();
}

void OsiSolverBackend::add_col(double lb, double ub, double obj)
{
  const CoinPackedVector empty_vec;
  m_solver_->addCol(empty_vec, lb, ub, obj);
}

void OsiSolverBackend::add_cols(int num_cols,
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

  // The generic OsiSolverInterface exposes only single-column `addCol`,
  // but the two backends gtopt actually loads (CLP via
  // `OsiClpSolverInterface`, CBC via `OsiCbcSolverInterface` →
  // `getRealSolverPtr()`) both wrap CLP, and CLP's
  // `OsiClpSolverInterface::addCols(numcols, columnStarts, rows,
  // elements, collb, colub, obj)` is a true CSC bulk API.  Reach for
  // it via the OsiClp-specific overload and fall back to a per-column
  // loop only when the underlying solver isn't OsiClp (third-party
  // OSI shims).
  //
  // `addCols` takes `const CoinBigIndex*` for `columnStarts`.
  // CoinBigIndex is `int` on standard builds but can be `long` /
  // `long long` under config flags, so we build a typed copy when the
  // types differ (cheap: num_cols + 1 ints).
  auto* osi_clp = dynamic_cast<OsiClpSolverInterface*>(m_solver_.get());
#ifdef GTOPT_OSI_HAS_CBC
  if (osi_clp == nullptr) {
    osi_clp =
        real_clp_of(dynamic_cast<OsiCbcSolverInterface*>(m_solver_.get()));
  }
#endif
  if (osi_clp != nullptr) {
    if constexpr (std::is_same_v<CoinBigIndex, int>) {
      osi_clp->addCols(num_cols, colbeg, colind, colval, collb, colub, colobj);
    } else {
      std::vector<CoinBigIndex> colbeg_big(colbeg, colbeg + num_cols + 1);
      osi_clp->addCols(
          num_cols, colbeg_big.data(), colind, colval, collb, colub, colobj);
    }
    return;
  }

  // Generic OSI fallback — per-column dispatch.
  for (int c = 0; c < num_cols; ++c) {
    const int start = colbeg[c];
    const int count = colbeg[c + 1] - start;
    const CoinPackedVector vec(count, colind + start, colval + start);
    m_solver_->addCol(vec, collb[c], colub[c], colobj[c]);
  }
}

void OsiSolverBackend::set_col_lower(int index, double value)
{
  m_solver_->setColLower(index, value);
}

void OsiSolverBackend::set_col_upper(int index, double value)
{
  m_solver_->setColUpper(index, value);
}

void OsiSolverBackend::set_obj_coeff(int index, double value)
{
  m_solver_->setObjCoeff(index, value);
}

void OsiSolverBackend::set_obj_offset(double raw_offset) noexcept
{
  // ABSOLUTE set (gtopt ADD convention).  ClpModel::getObjValue() computes
  // `Σ cⱼ xⱼ − ClpObjOffset`, so store the NEGATED value to make the reported
  // objective `Σ cⱼ xⱼ + raw_offset`.  Only the CLP-backed solver exposes the
  // offset; a null (non-CLP) result is a benign skip.  LP-only backend, so
  // this never influences a MIP relative-gap.
  m_obj_offset_ = raw_offset;
  if (auto* clp = as_clp(m_solver_.get(), m_type_); clp != nullptr) {
    clp->getModelPtr()->setObjectiveOffset(-raw_offset);
  }
}

void OsiSolverBackend::set_obj_coeffs(const double* values, int num_cols)
{
  // OSI's `setObjective(const double*)` overwrites the entire objective
  // vector — exactly what we want here.  No index array, no per-column
  // dispatch.  CLP/CBC inherit OsiSolverInterface so this lands on both.
  if (num_cols <= 0) {
    return;
  }
  // The pointer-only OSI signature implies the caller-supplied buffer
  // has size = current num_cols; the API doesn't take a length.
  // `num_cols` is unused here other than the no-op guard but kept in
  // the override signature for symmetry with other plugins.
  (void)num_cols;
  m_solver_->setObjective(values);
}

void OsiSolverBackend::add_row(int num_elements,
                               const int* columns,
                               const double* elements,
                               double rowlb,
                               double rowub)
{
  m_solver_->addRow(num_elements, columns, elements, rowlb, rowub);
}

void OsiSolverBackend::add_rows(int num_rows,
                                const int* rowbeg,
                                const int* rowind,
                                const double* rowval,
                                const double* rowlb,
                                const double* rowub)
{
  if (num_rows == 0) {
    return;
  }

  // The generic `OsiSolverInterface` exposes only single-row `addRow`,
  // but the two backends gtopt actually loads (CLP via
  // `OsiClpSolverInterface`, CBC via `OsiCbcSolverInterface` →
  // `getRealSolverPtr()`) both wrap CLP, and CLP's `ClpModel::addRows`
  // is a true CSR bulk API.  Reach for it via the OsiClp-specific
  // CSR-extended `addRows` overload (declared at
  // OsiClpSolverInterface.hpp:823); fall back to a per-row loop only
  // when the underlying solver isn't OsiClp (third-party OSI shims).
  //
  // `OsiClpSolverInterface::addRows(numrows, rowStarts, columns,
  // element, rowlb, rowub)` takes `const CoinBigIndex*` for
  // rowStarts.  CoinBigIndex is `int` on standard builds but can be
  // `long` / `long long` under config flags, so we build a typed copy
  // when the types differ — cheap (`num_rows + 1` ints).
  auto* osi_clp = dynamic_cast<OsiClpSolverInterface*>(m_solver_.get());
#ifdef GTOPT_OSI_HAS_CBC
  if (osi_clp == nullptr) {
    osi_clp =
        real_clp_of(dynamic_cast<OsiCbcSolverInterface*>(m_solver_.get()));
  }
#endif
  if (osi_clp != nullptr) {
    if constexpr (std::is_same_v<CoinBigIndex, int>) {
      osi_clp->addRows(num_rows, rowbeg, rowind, rowval, rowlb, rowub);
    } else {
      std::vector<CoinBigIndex> rowbeg_big(rowbeg, rowbeg + num_rows + 1);
      osi_clp->addRows(
          num_rows, rowbeg_big.data(), rowind, rowval, rowlb, rowub);
    }
    return;
  }

  // Generic OSI fallback — per-row dispatch.
  for (const int r : iota_range(0, num_rows)) {
    const int start = rowbeg[r];
    const int count = rowbeg[r + 1] - start;
    m_solver_->addRow(
        count, rowind + start, rowval + start, rowlb[r], rowub[r]);
  }
}

void OsiSolverBackend::set_row_lower(int index, double value)
{
  m_solver_->setRowLower(index, value);
}

void OsiSolverBackend::set_row_upper(int index, double value)
{
  m_solver_->setRowUpper(index, value);
}

void OsiSolverBackend::set_row_bounds(int index, double lb, double ub)
{
  m_solver_->setRowBounds(index, lb, ub);
}

void OsiSolverBackend::delete_rows(int num, const int* indices)
{
  m_solver_->deleteRows(num, indices);
}

double OsiSolverBackend::get_coeff(int row, int col) const
{
  const auto* matrix = m_solver_->getMatrixByCol();
  if (matrix == nullptr) {
    return 0.0;
  }
  return matrix->getCoefficient(row, col);
}

void OsiSolverBackend::get_row_coeffs(int row,
                                      std::vector<int>& cols,
                                      std::vector<double>& vals) const
{
  cols.clear();
  vals.clear();
  const auto* matrix = m_solver_->getMatrixByRow();
  if (matrix == nullptr) {
    return;
  }
  const auto vec = matrix->getVector(row);
  const auto n = static_cast<std::size_t>(vec.getNumElements());
  const std::span<const int> idx {vec.getIndices(), n};
  const std::span<const double> elm {vec.getElements(), n};
  cols.assign(idx.begin(), idx.end());
  vals.assign(elm.begin(), elm.end());
}

void OsiSolverBackend::set_coeff(int row, int col, double value)
{
  switch (m_type_) {
    case OsiSolverType::clp: {
      auto* clp = dynamic_cast<OsiClpSolverInterface*>(m_solver_.get());
      if (clp != nullptr) {
        clp->modifyCoefficient(row, col, value, false);
      }
      break;
    }
    case OsiSolverType::cbc: {
      auto* clp = as_clp(m_solver_.get(), m_type_);
      if (clp != nullptr) {
        clp->modifyCoefficient(row, col, value, false);
      }
      break;
    }
  }
}

bool OsiSolverBackend::supports_set_coeff() const noexcept
{
  return true;  // All OSI solvers we support have this capability
}

void OsiSolverBackend::set_continuous(int index)
{
  m_solver_->setContinuous(index);
}

void OsiSolverBackend::set_integer(int index)
{
  m_solver_->setInteger(index);
}

bool OsiSolverBackend::is_continuous(int index) const
{
  return m_solver_->isContinuous(index);
}

bool OsiSolverBackend::is_integer(int index) const
{
  return m_solver_->isInteger(index);
}

int OsiSolverBackend::relax_all_integers()
{
  // OsiSolverInterface exposes a bulk overload
  // `setContinuous(const int* indices, int len)` that issues a
  // single backend write for the whole array.  We still need to
  // scan column types to build the index list, but the actual
  // backend mutation is one call instead of N.
  const int ncols = m_solver_->getNumCols();
  std::vector<int> int_cols;
  int_cols.reserve(static_cast<size_t>(ncols));
  for (int i = 0; i < ncols; ++i) {
    if (m_solver_->isInteger(i)) {
      int_cols.push_back(i);
    }
  }
  if (int_cols.empty()) {
    return 0;
  }
  m_solver_->setContinuous(int_cols.data(), static_cast<int>(int_cols.size()));
  return static_cast<int>(int_cols.size());
}

const double* OsiSolverBackend::col_lower() const
{
  return m_solver_->getColLower();
}

const double* OsiSolverBackend::col_upper() const
{
  return m_solver_->getColUpper();
}

const double* OsiSolverBackend::obj_coefficients() const
{
  return m_solver_->getObjCoefficients();
}

const double* OsiSolverBackend::row_lower() const
{
  return m_solver_->getRowLower();
}

const double* OsiSolverBackend::row_upper() const
{
  return m_solver_->getRowUpper();
}

const double* OsiSolverBackend::col_solution() const
{
  return m_solver_->getColSolution();
}

const double* OsiSolverBackend::reduced_cost() const
{
  return m_solver_->getReducedCost();
}

const double* OsiSolverBackend::row_price() const
{
  return m_solver_->getRowPrice();
}

double OsiSolverBackend::obj_value() const
{
  return m_solver_->getObjValue();
}

void OsiSolverBackend::set_col_solution(const double* sol)
{
  m_solver_->setColSolution(sol);
}

void OsiSolverBackend::set_row_price(const double* price)
{
  m_solver_->setRowPrice(price);
}

bool OsiSolverBackend::set_mip_start(const std::span<const double> col_values,
                                     MipStartEffort effort)
{
#ifdef GTOPT_OSI_HAS_CBC
  // Only CBC can use a MIP start; CLP is LP-only.  Buffer the dense start and
  // replay it onto the CbcModel in resolve() right before branchAndBound().
  if (m_type_ == OsiSolverType::cbc) {
    const auto ncols = static_cast<std::size_t>(m_solver_->getNumCols());
    if (col_values.size() != ncols) {
      return false;
    }
    m_mip_start_.assign(col_values.begin(), col_values.end());
    // CBC's setBestSolution validates feasibility unless the caller asks not
    // to; map the only effort distinction CBC honours (no_check => trust it).
    m_mip_start_check_ = (effort != MipStartEffort::no_check);
    // repair: also feed the start as a branching guide so CBC dives toward it
    // (and its heuristics mend it) instead of just discarding an infeasible
    // start on the setBestSolution feasibility check.
    m_mip_start_repair_ = (effort == MipStartEffort::repair);
    return true;
  }
#endif
  (void)col_values;
  (void)effort;
  return false;
}

std::optional<Basis> OsiSolverBackend::get_basis() const
{
  // OSI returns a heap-owned generic CoinWarmStart; for CLP/CBC it is a
  // CoinWarmStartBasis.  Own it via unique_ptr so it is freed on every path.
  const std::unique_ptr<CoinWarmStart> ws {m_solver_->getWarmStart()};
  const auto* wsb = dynamic_cast<const CoinWarmStartBasis*>(ws.get());
  if (wsb == nullptr) {
    return std::nullopt;
  }
  const int ncols = wsb->getNumStructural();
  const int nrows = wsb->getNumArtificial();
  // A never-solved solver hands back an empty (0×0) basis — report "none" so
  // callers treat it as a cold start rather than an all-at-lower seed.
  if (ncols <= 0) {
    return std::nullopt;
  }
  Basis basis;
  basis.col_status.resize(static_cast<std::size_t>(ncols));
  basis.row_status.resize(static_cast<std::size_t>(nrows));
  for (int i = 0; i < ncols; ++i) {
    basis.col_status[static_cast<std::size_t>(i)] =
        from_coin_status(wsb->getStructStatus(i));
  }
  for (int i = 0; i < nrows; ++i) {
    basis.row_status[static_cast<std::size_t>(i)] =
        from_coin_status(wsb->getArtifStatus(i));
  }
  return basis;
}

bool OsiSolverBackend::set_basis(const Basis& basis)
{
  const auto ncols = static_cast<std::size_t>(m_solver_->getNumCols());
  const auto nrows = static_cast<std::size_t>(m_solver_->getNumRows());
  // The LinearInterface reconciles dimensions before calling; a mismatch here
  // means a raw-backend misuse — reject rather than guess.
  if (basis.col_status.size() != ncols || basis.row_status.size() != nrows) {
    return false;
  }
  CoinWarmStartBasis wsb;
  wsb.setSize(static_cast<int>(ncols), static_cast<int>(nrows));
  for (std::size_t i = 0; i < ncols; ++i) {
    wsb.setStructStatus(static_cast<int>(i),
                        to_coin_status(basis.col_status[i]));
  }
  for (std::size_t i = 0; i < nrows; ++i) {
    wsb.setArtifStatus(static_cast<int>(i),
                       to_coin_status(basis.row_status[i]));
  }
  // Installs the advanced start; the next resolve() (which OSI/CLP warm-starts
  // from the resident basis) honours it when a simplex method runs — pair with
  // SolverOptions::advanced_basis so resolve() forces simplex, not barrier.
  return m_solver_->setWarmStart(&wsb);
}

namespace
{

/// CLP event handler of an interruptible solve: stop the simplex at the
/// end of the iteration once the host raised its interrupt word.
class OsiInterruptClpHandler final : public ClpEventHandler
{
public:
  using ClpEventHandler::ClpEventHandler;
  [[nodiscard]] ClpEventHandler* clone() const override
  {
    return new OsiInterruptClpHandler(*this);  // NOLINT(*-owning-memory)
  }
  int event(Event which) override
  {
    // 0 = stop (ClpModel status 5, "stopped by event"), -1 = carry on.
    return which == endOfIteration && plugin_interrupt_requested() ? 0 : -1;
  }
};

#ifdef GTOPT_OSI_HAS_CBC
/// CBC event handler of an interruptible solve: stop branch-and-bound
/// (keeping the incumbent) once the host raised its interrupt word.
class OsiInterruptCbcHandler final : public CbcEventHandler
{
public:
  using CbcEventHandler::CbcEventHandler;
  using CbcEventHandler::event;
  [[nodiscard]] CbcEventHandler* clone() const override
  {
    return new OsiInterruptCbcHandler(*this);  // NOLINT(*-owning-memory)
  }
  CbcAction event(CbcEvent which) override
  {
    // Only at the node / tree-status events: at the solution events the
    // returned action means accept / kill THAT solution, not "stop".
    const bool stop_point = which == node || which == treeStatus;
    return stop_point && plugin_interrupt_requested() ? stop : noAction;
  }
};
#endif

}  // namespace

void OsiSolverBackend::sync_interrupt_handlers()
{
  // Installed only while the host runs an interruptible (monolithic)
  // solve; a default handler replaces ours afterwards (the models clone
  // what they are given).
  const bool want = plugin_interrupt_armed();
  if (!want && !m_interrupt_handlers_) {
    return;
  }
  if (auto* clp = as_clp(m_solver_.get(), m_type_);
      clp != nullptr && clp->getModelPtr() != nullptr)
  {
    if (want) {
      const OsiInterruptClpHandler handler;
      clp->getModelPtr()->passInEventHandler(&handler);
    } else {
      const ClpEventHandler handler;
      clp->getModelPtr()->passInEventHandler(&handler);
    }
  }
#ifdef GTOPT_OSI_HAS_CBC
  if (auto* cbc = dynamic_cast<OsiCbcSolverInterface*>(m_solver_.get());
      cbc != nullptr && cbc->getModelPtr() != nullptr)
  {
    if (want) {
      const OsiInterruptCbcHandler handler;
      cbc->getModelPtr()->passInEventHandler(&handler);
    } else {
      const CbcEventHandler handler;
      cbc->getModelPtr()->passInEventHandler(&handler);
    }
  }
#endif
  m_interrupt_handlers_ = want;
}

void OsiSolverBackend::initial_solve()
{
  // NB: for CBC this solves only the LP relaxation; the MIP branch-and-bound
  // lives in resolve().  Making initial_solve() run branchAndBound() for every
  // CBC MIP was tried and reverted — it pushed otherwise-fast tests into
  // intractable CBC B&B (hangs).  Callers that need an integer solution from a
  // single CBC solve go through resolve(); tests that assert an integer primal
  // straight out of initial_solve() are gated off CBC (see test_mip_start).
  sync_interrupt_handlers();
  m_last_solve_was_bnb_ = false;
  m_solver_->initialSolve();
}

void OsiSolverBackend::resolve()
{
  sync_interrupt_handlers();
#ifdef GTOPT_OSI_HAS_CBC
  // When running CBC with integer variables, invoke branch-and-bound.
  // OsiCbcSolverInterface::resolve() only does an LP re-solve; the MIP
  // solver requires an explicit branchAndBound() call.
  if (m_type_ == OsiSolverType::cbc && m_solver_->getNumIntegers() > 0) {
    // The persistent CbcModel keeps the cutoff / best solution of the
    // previous branch-and-bound.  After the caller edits the problem that
    // stale state prunes the new optimum (a re-solve returned the old
    // plan), so start every B&B after the first from a clean model.
    if (m_cbc_bnb_done_) {
      if (auto* cbc = dynamic_cast<OsiCbcSolverInterface*>(m_solver_.get());
          cbc != nullptr && cbc->getModelPtr() != nullptr)
      {
        cbc->getModelPtr()->resetModel();
      }
    }
    // Replay a buffered MIP start onto the CbcModel that branchAndBound() will
    // use (getModelPtr() is the same persistent model the gap/node options are
    // set on).  setBestSolution seeds the initial incumbent; check=true makes
    // CBC validate feasibility and discard an infeasible start.
    if (!m_mip_start_.empty()) {
      if (auto* cbc = dynamic_cast<OsiCbcSolverInterface*>(m_solver_.get());
          cbc != nullptr)
      {
        if (auto* model = cbc->getModelPtr(); model != nullptr) {
          model->setBestSolution(m_mip_start_.data(),
                                 static_cast<int>(m_mip_start_.size()),
                                 COIN_DBL_MAX,
                                 m_mip_start_check_);
          // repair: also hand CBC the start as a hot-start branching guide so
          // its dive/heuristics mend a start the setBestSolution check rejects
          // (closest CBC analog to CPLEX's MIP-start REPAIR).
          if (m_mip_start_repair_) {
            model->setHotstartSolution(m_mip_start_.data(), nullptr);
          }
        }
      }
    }
    // CbcModel::branchAndBound leaves the column bounds of the shared
    // continuous solver at the final node (an integer column committed at
    // 1 comes back as [1, 1]).  The problem then no longer is the MIP the
    // caller built: a later edit + resolve re-solves with the old plan
    // frozen, and a fix pass snapshots the node bounds as "pre-fix".
    // Every other MIP backend keeps the model's bounds, so restore them.
    const int ncols = m_solver_->getNumCols();
    const double* const lb_ptr = m_solver_->getColLower();
    const double* const ub_ptr = m_solver_->getColUpper();
    const std::vector<double> lb0(lb_ptr, lb_ptr + ncols);
    const std::vector<double> ub0(ub_ptr, ub_ptr + ncols);
    m_solver_->branchAndBound();
    m_cbc_bnb_done_ = true;
    m_last_solve_was_bnb_ = true;
    restore_bounds_after_bnb(lb0, ub0);
    return;
  }
#endif
  m_last_solve_was_bnb_ = false;
  m_solver_->resolve();
}

void OsiSolverBackend::restore_bounds_after_bnb(const std::vector<double>& lb0,
                                                const std::vector<double>& ub0)
{
  const int ncols = m_solver_->getNumCols();
  if (static_cast<std::size_t>(ncols) != lb0.size()) {
    return;
  }
  const double* const lb = m_solver_->getColLower();
  const double* const ub = m_solver_->getColUpper();
  std::vector<int> idx;
  std::vector<double> bnd;  // (lb, ub) pairs for setColSetBounds
  for (int c = 0; c < ncols; ++c) {
    const auto k = static_cast<std::size_t>(c);
    if (lb[k] != lb0[k] || ub[k] != ub0[k]) {
      idx.push_back(c);
      bnd.push_back(lb0[k]);
      bnd.push_back(ub0[k]);
    }
  }
  if (idx.empty()) {
    return;
  }
  // Restoring bounds must not drop the incumbent: keep a copy of the
  // B&B primal and re-install it after the bound edits.
  const double* const x_ptr = m_solver_->getColSolution();
  std::vector<double> x;
  if (x_ptr != nullptr) {
    x.assign(x_ptr, x_ptr + ncols);
  }
  m_solver_->setColSetBounds(idx.data(), idx.data() + idx.size(), bnd.data());
  if (!x.empty()) {
    m_solver_->setColSolution(x.data());
  }
}

void OsiSolverBackend::engage_robust_solve()
{
  if (m_solver_ == nullptr) {
    return;
  }

  if (!m_saved_robust_state_.has_value()) {
    RobustState saved {};
    double dt = 1e-7;
    double pt = 1e-7;
    m_solver_->getDblParam(OsiDualTolerance, dt);
    m_solver_->getDblParam(OsiPrimalTolerance, pt);
    saved.dual_tolerance = dt;
    saved.primal_tolerance = pt;
    saved.presolve_passes = m_presolve_ ? 1 : 0;
    if (auto* clp = as_clp(m_solver_.get(), m_type_); clp != nullptr) {
      if (auto* clp_model = clp->getModelPtr(); clp_model != nullptr) {
        saved.clp_scaling = clp_model->scalingFlag();
      }
    }
    saved.engage_count = 0;
    m_saved_robust_state_ = saved;
  }
  ++m_saved_robust_state_->engage_count;

  // Compound the loosening — read live values, multiply by 10, clamp to
  // 1e-1 (CLP rejects tolerances above this).
  constexpr double k_max_tol = 1e-1;
  double cur_dt = m_saved_robust_state_->dual_tolerance;
  double cur_pt = m_saved_robust_state_->primal_tolerance;
  m_solver_->getDblParam(OsiDualTolerance, cur_dt);
  m_solver_->getDblParam(OsiPrimalTolerance, cur_pt);
  m_saved_robust_state_->active_dual_tolerance =
      std::min(cur_dt * 10.0, k_max_tol);
  m_saved_robust_state_->active_primal_tolerance =
      std::min(cur_pt * 10.0, k_max_tol);
  reapply_robust_state_();
}

void OsiSolverBackend::reapply_robust_state_()
{
  if (m_solver_ == nullptr || !m_saved_robust_state_.has_value()) {
    return;
  }
  const auto& rs = *m_saved_robust_state_;
  m_solver_->setDblParam(OsiDualTolerance, rs.active_dual_tolerance);
  m_solver_->setDblParam(OsiPrimalTolerance, rs.active_primal_tolerance);

  // Force presolve on — CLP's closest analogue to CPLEX REPEATPRESOLVE.
  m_solver_->setHintParam(OsiDoPresolveInInitial, true, OsiHintDo);
  m_solver_->setHintParam(OsiDoPresolveInResolve, true, OsiHintDo);

  // CLP-specific: geometric scaling, more aggressive than auto.
  if (auto* clp = as_clp(m_solver_.get(), m_type_); clp != nullptr) {
    if (auto* clp_model = clp->getModelPtr(); clp_model != nullptr) {
      clp_model->scaling(2);
    }
  }
}

void OsiSolverBackend::disengage_robust_solve() noexcept
{
  if (!m_saved_robust_state_.has_value()) {
    return;
  }
  if (m_solver_ == nullptr) {
    m_saved_robust_state_.reset();
    return;
  }

  // OSI's setHintParam can throw CoinError on invalid hint strength; wrap
  // every call so the noexcept contract is honoured even if a backend
  // rejects a setting on restore.
  try {
    const auto& s = *m_saved_robust_state_;
    m_solver_->setDblParam(OsiDualTolerance, s.dual_tolerance);
    m_solver_->setDblParam(OsiPrimalTolerance, s.primal_tolerance);
    m_solver_->setHintParam(
        OsiDoPresolveInInitial, s.presolve_passes > 0, OsiHintDo);
    m_solver_->setHintParam(
        OsiDoPresolveInResolve, s.presolve_passes > 0, OsiHintDo);
    // The engage forced geometric scaling: put the previous flag back.
    if (auto* clp = as_clp(m_solver_.get(), m_type_);
        clp != nullptr && s.clp_scaling >= 0)
    {
      if (auto* clp_model = clp->getModelPtr(); clp_model != nullptr) {
        clp_model->scaling(s.clp_scaling);
      }
    }
  } catch (...) {
    // Best-effort restore — swallow exceptions to keep noexcept.
  }
  m_saved_robust_state_.reset();
}

bool OsiSolverBackend::is_proven_optimal() const
{
  return m_solver_->isProvenOptimal();
}

bool OsiSolverBackend::has_mip_incumbent() const
{
#ifdef GTOPT_OSI_HAS_CBC
  // Only CBC solves MIPs on this bridge (CLP is LP-only).  CbcModel keeps
  // its best integer solution in `bestSolution()` on every stop that found
  // one (optimal, node / time / solution limit) and copies it into the
  // solver's column solution at the end of `branchAndBound()`.
  if (m_type_ != OsiSolverType::cbc || m_solver_ == nullptr
      || m_solver_->getNumIntegers() <= 0)
  {
    return false;
  }
  if (auto* cbc = dynamic_cast<OsiCbcSolverInterface*>(m_solver_.get());
      cbc != nullptr)
  {
    if (const auto* model = cbc->getModelPtr(); model != nullptr) {
      return model->bestSolution() != nullptr;
    }
  }
#endif
  return false;
}

std::optional<SolverBound> OsiSolverBackend::best_bound() const
{
  if (m_solver_ == nullptr) {
    return std::nullopt;
  }
#ifdef GTOPT_OSI_HAS_CBC
  if (m_type_ == OsiSolverType::cbc && m_last_solve_was_bnb_) {
    auto* cbc = dynamic_cast<OsiCbcSolverInterface*>(m_solver_.get());
    const auto* model = cbc != nullptr ? cbc->getModelPtr() : nullptr;
    if (model == nullptr || model->isProvenInfeasible()
        || model->isContinuousUnbounded() || model->isAbandoned())
    {
      return std::nullopt;
    }
    // +-1e50 (COIN_DBL_MAX) while CBC has none.
    const double bound = model->getBestPossibleObjValue();
    if (!std::isfinite(bound) || std::abs(bound) >= k_no_bound_magnitude) {
      return std::nullopt;
    }
    return SolverBound {.value = bound, .from_mip = true};
  }
#endif
  // The LP of CLP, or the relaxation `initial_solve()` solves under CBC.
  // OSI reports no dual objective and does not say whether the barrier
  // crossed over, so it is computed from the duals.
  if (!m_solver_->isProvenOptimal()
      || accepted_relaxed_tolerance().value_or(false))
  {
    return std::nullopt;
  }
  const auto nc = static_cast<std::size_t>(m_solver_->getNumCols());
  const auto nr = static_cast<std::size_t>(m_solver_->getNumRows());
  const double* const dual = m_solver_->getRowPrice();
  const double* const primal = m_solver_->getColSolution();
  const auto* matrix = m_solver_->getMatrixByCol();  // no copy
  if ((nr > 0 && dual == nullptr) || (nc > 0 && primal == nullptr)
      || matrix == nullptr || !matrix->isColOrdered())
  {
    return std::nullopt;
  }
  double dual_tol = 1e-7;
  m_solver_->getDblParam(OsiDualTolerance, dual_tol);
  const auto value = lp_dual_objective(
      LpDualPoint {
          .row_lb = {m_solver_->getRowLower(), nr},
          .row_ub = {m_solver_->getRowUpper(), nr},
          .col_lb = {m_solver_->getColLower(), nc},
          .col_ub = {m_solver_->getColUpper(), nc},
          .cost = {m_solver_->getObjCoefficients(), nc},
          .row_dual = {dual, nr},
          .primal = {primal, nc},
          .offset = m_obj_offset_,
          .dual_tol = dual_tol,
      },
      [&](auto&& visit)
      {
        const auto n = static_cast<std::size_t>(matrix->getMajorDim());
        const std::span start {matrix->getVectorStarts(), n};
        const std::span length {matrix->getVectorLengths(), n};
        for (std::size_t j = 0; j < n; ++j) {
          const auto first = static_cast<std::size_t>(start[j]);
          const auto count = static_cast<std::size_t>(length[j]);
          const std::span row {matrix->getIndices() + first, count};
          const std::span coeff {matrix->getElements() + first, count};
          for (std::size_t e = 0; e < count; ++e) {
            visit(static_cast<std::size_t>(row[e]), j, coeff[e]);
          }
        }
      });
  if (!value.has_value()) {
    return std::nullopt;
  }
  return SolverBound {
      .value = value->value,
      .from_mip = false,
      .approximate = value->estimated
          || duality_gap_is_open(m_solver_->getObjValue(), value->value),
      .error = value->error,
  };
}

std::optional<bool> OsiSolverBackend::accepted_relaxed_tolerance() const
{
  auto* clp = as_clp(m_solver_.get(), m_type_);
  if (clp == nullptr || clp->getModelPtr() == nullptr) {
    return std::nullopt;  // CBC does not report it
  }
  // CLP calls "optimal" a solution optimal in the scaled model whose
  // unscaled primal (2), dual (3) or both (4) miss the tolerance.
  const auto* model = clp->getModelPtr();
  const int secondary = model->secondaryStatus();
  return model->problemStatus() == 0 && secondary >= 2 && secondary <= 4;
}

bool OsiSolverBackend::is_abandoned() const
{
  return m_solver_->isAbandoned();
}

bool OsiSolverBackend::is_proven_primal_infeasible() const
{
  return m_solver_->isProvenPrimalInfeasible();
}

bool OsiSolverBackend::is_proven_dual_infeasible() const
{
  return m_solver_->isProvenDualInfeasible();
}

LPAlgo OsiSolverBackend::get_algorithm() const
{
  return m_algorithm_;
}

int OsiSolverBackend::get_threads() const
{
  return m_threads_;
}

bool OsiSolverBackend::get_presolve() const
{
  return m_presolve_;
}

int OsiSolverBackend::get_log_level() const
{
  return m_log_level_;
}

std::optional<double> OsiSolverBackend::get_mip_gap_abs() const
{
#ifdef GTOPT_OSI_HAS_CBC
  if (m_type_ == OsiSolverType::cbc) {
    if (auto* cbc = dynamic_cast<OsiCbcSolverInterface*>(m_solver_.get());
        cbc != nullptr)
    {
      if (auto* model = cbc->getModelPtr(); model != nullptr) {
        return model->getAllowableGap();
      }
    }
  }
#endif
  return std::nullopt;  // CLP is LP-only: no MIP gap
}

auto OsiSolverBackend::get_native_option(std::string_view name) const
    -> std::optional<NativeOptionValue>
{
  // OSI has no by-name parameter query: the OSI parameter / hint enums by
  // their enumerator names, plus the CLP model settings the plugin writes
  // (`clp_*`), the CBC MIP settings (`cbc_*`) and the message-handler
  // level (`log_level`).
  if (m_solver_ == nullptr) {
    return std::nullopt;
  }
  using DblEntry = std::pair<std::string_view, OsiDblParam>;
  for (const auto& [key, param] :
       {
           DblEntry {"OsiDualTolerance", OsiDualTolerance},
           DblEntry {"OsiPrimalTolerance", OsiPrimalTolerance},
           DblEntry {"OsiDualObjectiveLimit", OsiDualObjectiveLimit},
           DblEntry {"OsiPrimalObjectiveLimit", OsiPrimalObjectiveLimit},
           DblEntry {"OsiObjOffset", OsiObjOffset},
       })
  {
    if (key == name) {
      double v = 0.0;
      if (m_solver_->getDblParam(param, v)) {
        return NativeOptionValue {v};
      }
      return std::nullopt;
    }
  }
  using IntEntry = std::pair<std::string_view, OsiIntParam>;
  for (const auto& [key, param] :
       {
           IntEntry {"OsiMaxNumIteration", OsiMaxNumIteration},
           IntEntry {"OsiMaxNumIterationHotStart", OsiMaxNumIterationHotStart},
           IntEntry {"OsiNameDiscipline", OsiNameDiscipline},
       })
  {
    if (key == name) {
      int v = 0;
      if (m_solver_->getIntParam(param, v)) {
        return NativeOptionValue {static_cast<std::int64_t>(v)};
      }
      return std::nullopt;
    }
  }
  using HintEntry = std::pair<std::string_view, OsiHintParam>;
  for (const auto& [key, param] :
       {
           HintEntry {"OsiDoPresolveInInitial", OsiDoPresolveInInitial},
           HintEntry {"OsiDoDualInInitial", OsiDoDualInInitial},
           HintEntry {"OsiDoPresolveInResolve", OsiDoPresolveInResolve},
           HintEntry {"OsiDoDualInResolve", OsiDoDualInResolve},
           HintEntry {"OsiDoScale", OsiDoScale},
       })
  {
    if (key == name) {
      bool yes = false;
      OsiHintStrength strength = OsiHintIgnore;
      if (m_solver_->getHintParam(param, yes, strength)) {
        return NativeOptionValue {yes};
      }
      return std::nullopt;
    }
  }
  if (name == "OsiProbName") {
    std::string v;
    if (m_solver_->getStrParam(OsiProbName, v)) {
      return NativeOptionValue {std::move(v)};
    }
    return std::nullopt;
  }
  if (name == "log_level") {
    return NativeOptionValue {static_cast<std::int64_t>(
        m_handler_ != nullptr ? m_handler_->logLevel() : 0)};
  }
  if (auto* clp = as_clp(m_solver_.get(), m_type_); clp != nullptr) {
    if (const auto* model = clp->getModelPtr(); model != nullptr) {
      // CLP stores the time limit as a CPU-time deadline:
      // setMaximumSeconds(t) keeps t + CoinCpuTime() (-1 = none).
      if (name == "clp_maximum_seconds") {
        return NativeOptionValue {model->maximumSeconds()};
      }
      if (name == "clp_scaling") {
        return NativeOptionValue {
            static_cast<std::int64_t>(model->scalingFlag())};
      }
      if (name == "clp_dual_tolerance") {
        return NativeOptionValue {model->dualTolerance()};
      }
      if (name == "clp_primal_tolerance") {
        return NativeOptionValue {model->primalTolerance()};
      }
    }
  }
#ifdef GTOPT_OSI_HAS_CBC
  if (m_type_ == OsiSolverType::cbc) {
    if (auto* cbc = dynamic_cast<OsiCbcSolverInterface*>(m_solver_.get());
        cbc != nullptr)
    {
      if (auto* model = cbc->getModelPtr(); model != nullptr) {
        if (name == "cbc_allowable_fraction_gap") {
          return NativeOptionValue {model->getAllowableFractionGap()};
        }
        if (name == "cbc_allowable_gap") {
          return NativeOptionValue {model->getAllowableGap()};
        }
        if (name == "cbc_maximum_solutions") {
          return NativeOptionValue {
              static_cast<std::int64_t>(model->getMaximumSolutions())};
        }
      }
    }
  }
#endif
  return std::nullopt;
}

SolverOptions OsiSolverBackend::optimal_options() const
{
  return {
      .algorithm = LPAlgo::dual,
      .threads = 1,
      .presolve = true,
      .scaling = SolverScaling::automatic,
      .max_fallbacks = 2,
  };
}

void OsiSolverBackend::apply_options(const SolverOptions& opts)
{
  warn_dual_pricing_ignored_once(solver_name(), opts.dual_pricing);
  m_prep_.options = opts;
  m_algorithm_ = opts.algorithm;
  m_threads_ = opts.threads;
  m_presolve_ = opts.presolve;
  m_log_level_ = opts.log_level;

  apply_options_to_solver(m_solver_.get(), m_type_, opts);
}

std::optional<double> OsiSolverBackend::get_kappa() const
{
  // CLP / CBC never report a condition number, in any kappa_mode (owner
  // decision 2026-12-16).  ClpFactorization::conditionNumber() is absent
  // from multi-factorization builds (the default on Ubuntu), and the only
  // figure left, ClpSimplex::largestDualError(), is a dual error, not a
  // condition number: it read as one in solution.csv `kappa` / `max_kappa`
  // and the kappa diagnostics (0 after a clean solve, kappa >= 1 by
  // definition).  nullopt is the SolverBackend::get_kappa "not available"
  // answer.
  return std::nullopt;
}

void OsiSolverBackend::open_log(FILE* file, int level)
{
  if (file == nullptr) {
    return;
  }
  m_open_log_file_ = file;
  m_open_log_level_ = level;
  m_handler_ = std::make_unique<CoinMessageHandler>(file);
  m_handler_->setLogLevel(level);
  m_solver_->passInMessageHandler(m_handler_.get());
}

void OsiSolverBackend::close_log()
{
  m_open_log_file_ = nullptr;
  m_open_log_level_ = 0;
  m_handler_ = std::make_unique<CoinMessageHandler>();
  m_handler_->setLogLevel(0);
  m_solver_->passInMessageHandler(m_handler_.get());
}

void OsiSolverBackend::set_log_filename(const std::string& filename, int level)
{
  m_prep_.log_filename = filename;
  m_prep_.log_level = level;
  if (level > 0 && !filename.empty()) {
    const auto log_path = std::format("{}.log", filename);
    m_log_file_ptr_.reset(
        std::fopen(  // NOLINT(cppcoreguidelines-owning-memory)
            log_path.c_str(),
            platform::fopen_append_cloexec));
    if (!m_log_file_ptr_) {
      gtopt::log_and_throw(std::format(
          "failed to open solver log file {}: errno {}", log_path, errno));
    }
    m_handler_ = std::make_unique<CoinMessageHandler>(m_log_file_ptr_.get());
    m_handler_->setLogLevel(level);
    m_solver_->passInMessageHandler(m_handler_.get());
  }
}

void OsiSolverBackend::clear_log_filename()
{
  m_prep_.log_filename.clear();
  m_prep_.log_level = 0;
  m_handler_ = std::make_unique<CoinMessageHandler>();
  m_handler_->setLogLevel(0);
  m_solver_->passInMessageHandler(m_handler_.get());
  if (m_log_file_ptr_) {
    (void)std::fflush(m_log_file_ptr_.get());
    m_log_file_ptr_.reset();
  }
}

namespace
{

/// CoinLpIO's name validator rejects:
///   - empty names (gaps in the name vector);
///   - names with characters outside `[A-Za-z0-9_.]` — notably `-`,
///     which appears in gtopt's unknown-uid placeholder `_-1_...`.
/// When *any* name fails validation CoinLpIO discards the *entire*
/// set and falls back to `R1, R2, ...`, breaking LP-file auditing
/// and every downstream tool that relies on the generated labels.
///
/// `sanitise_lp_name` replaces invalid characters with `_` and
/// substitutes a positional placeholder (`prefix_<idx>`) for empty
/// names.  The sanitised form only affects the OSI backend's name
/// storage; authoritative names on `LinearInterface` are preserved.
[[nodiscard]] std::string sanitise_lp_name(std::string_view raw,
                                           std::string_view prefix,
                                           std::size_t idx)
{
  if (raw.empty()) {
    // Synthesise a deterministic placeholder so CoinLpIO accepts the
    // full name vector.  Index-based so two gaps can't collide.
    return std::format("{}{}", prefix, idx);
  }
  std::string out;
  out.reserve(raw.size());
  for (const char c : raw) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9') || c == '_' || c == '.';
    out.push_back(ok ? c : '_');
  }
  return out;
}

}  // namespace

void OsiSolverBackend::push_names(const std::vector<std::string>& col_names,
                                  const std::vector<std::string>& row_names)
{
  // Two name stores are in play on OsiClpSolverInterface:
  //   1. ClpModel's own `m_rowNames_` / `m_columnNames_` (CLP-internal
  //      solver consumers).
  //   2. OSI's base-class name vectors, gated by `OsiNameDiscipline`
  //      (what `OsiSolverInterface::writeLp` actually reads from).
  //
  // A previous `copyNames`-only fast path populated only (1), so cut
  // rows added after `load_flat` had their names ignored by the LP
  // file writer — the generated .lp file carried `R1, R2, ...`
  // defaults instead of `sddp_fcut_...` / `sddp_bcut_...`.  Always
  // populate BOTH stores: the CLP bulk copy for solver-internal
  // consumers, and the OSI per-element path so writeLp() emits real
  // labels.  Both passes are O(ncols + nrows) and negligible next to
  // the solve they precede.
  //
  // We also sanitise names for the OSI store: CoinLpIO's writeLp
  // rejects the whole set if any name contains characters it deems
  // "illegal" (notably `-` in gtopt's `-1_` unknown-uid placeholder),
  // silently falling back to `R1, R2, ...`.  The sanitised form only
  // affects what OSI writes to `.lp` files; `LinearInterface`'s own
  // `m_labels_.row_index_to_name` / `m_labels_.col_index_to_name` maps keep the
  // original names verbatim.
  // Sanitised names live only for the duration of this call: they are
  // copied into both the CLP-internal store (`copyNames`) and the OSI
  // base-class per-element store (`setColName`/`setRowName`), after
  // which the local vectors can be released.
  std::vector<std::string> safe_col_names;
  std::vector<std::string> safe_row_names;
  safe_col_names.reserve(col_names.size());
  safe_row_names.reserve(row_names.size());
  for (std::size_t i = 0; i < col_names.size(); ++i) {
    safe_col_names.push_back(sanitise_lp_name(col_names[i], "c", i));
  }
  for (std::size_t i = 0; i < row_names.size(); ++i) {
    safe_row_names.push_back(sanitise_lp_name(row_names[i], "r", i));
  }

  if (auto* clp = as_clp(m_solver_.get(), m_type_); clp != nullptr) {
    clp->getModelPtr()->copyNames(safe_row_names, safe_col_names);
  }

  m_solver_->setIntParam(OsiNameDiscipline, 2);
  for (std::size_t i = 0; i < safe_col_names.size(); ++i) {
    m_solver_->setColName(static_cast<int>(i), safe_col_names[i]);
  }
  for (std::size_t i = 0; i < safe_row_names.size(); ++i) {
    m_solver_->setRowName(static_cast<int>(i), safe_row_names[i]);
  }
}

OsiSolverInterface& OsiSolverBackend::file_writer_()
{
  // Prefer the concrete OsiClpSolverInterface.  For the CBC backend
  // `m_solver_` is an OsiCbcSolverInterface whose inherited name accessors
  // round-trip through CoinUtils and lose the custom names on recent
  // COIN-OR releases; the ClpModel behind `as_clp` holds the real names
  // (populated by `push_names` via `ClpModel::copyNames`).  Other OSI
  // backends fall back to the generic interface.
  OsiSolverInterface* writer = as_clp(m_solver_.get(), m_type_);
  if (writer == nullptr) {
    writer = m_solver_.get();
  }
  // CoinLpIO / CoinMpsIO treat an empty objective name as invalid and fall
  // back to default labels for everything.
  if (writer->getObjName().empty()) {
    writer->setObjName("obj");
  }
  return *writer;
}

namespace
{

/// Column / row names (objective name last, as CoinLpIO and CoinMpsIO
/// expect) and integrality of the model held by @p writer.
struct OsiModelNames
{
  std::vector<std::string> cols;
  std::vector<std::string> rows;
  std::vector<char> integrality;
};

[[nodiscard]] OsiModelNames collect_model_names(
    const OsiSolverInterface& writer)
{
  const auto col_range = std::views::iota(0, writer.getNumCols());
  OsiModelNames names {
      .cols = col_range
          | std::views::transform([&](int j) { return writer.getColName(j); })
          | std::ranges::to<std::vector>(),
      .rows = std::views::iota(0, writer.getNumRows())
          | std::views::transform([&](int i) { return writer.getRowName(i); })
          | std::ranges::to<std::vector>(),
      .integrality = col_range
          | std::views::transform([&](int j)
                                  { return writer.isInteger(j) ? '\1' : '\0'; })
          | std::ranges::to<std::vector>(),
  };
  names.rows.push_back(writer.getObjName());
  return names;
}

}  // namespace

bool OsiSolverBackend::write_lp_file_(const char* filename)
{
  // Build the CoinLpIO ourselves (as write_mps_file_ does with CoinMpsIO)
  // instead of OsiSolverInterface::writeLp, which drops the objective
  // offset: re-reading such a file gives a different objective value
  // (gtopt stores constants such as the demand-curtailment baseline
  // there).
  const auto& writer = file_writer_();
  const auto names = collect_model_names(writer);
  const auto c_str = [](const std::string& n) { return n.c_str(); };
  const auto col_ptrs = names.cols | std::views::transform(c_str)
      | std::ranges::to<std::vector>();
  const auto row_ptrs = names.rows | std::views::transform(c_str)
      | std::ranges::to<std::vector>();

  const auto file = std::format("{}.lp", filename);
  try {
    CoinLpIO lpio;
    lpio.setInfinity(writer.getInfinity());
    lpio.setLpDataWithoutRowAndColNames(*writer.getMatrixByRow(),
                                        writer.getColLower(),
                                        writer.getColUpper(),
                                        writer.getObjCoefficients(),
                                        names.integrality.data(),
                                        writer.getRowLower(),
                                        writer.getRowUpper());
    lpio.setLpDataRowAndColNames(row_ptrs.data(), col_ptrs.data());
    // OSI's OsiObjOffset is subtracted from c·x; CoinLpIO writes its
    // offset as a constant term of the objective, so flip the sign.
    double offset = 0.0;
    writer.getDblParam(OsiObjOffset, offset);
    lpio.setObjectiveOffset(-offset);
    lpio.setProblemName("gtopt");

    // CoinLpIO 2.11 quirks:
    //  * a row is written as an equality only when `up - low < epsilon`
    //    (strict), so epsilon must be > 0 or every equality becomes a
    //    `<=` row plus a `_low` `>=` row;  1e-12 only affects values that
    //    are integers to 12 digits (written as integers);
    //  * after the objective constant it omits the newline when the term
    //    count is a multiple of numberAcross, gluing "Subject To" to the
    //    objective.  Pick a line width that avoids that count.
    constexpr double k_lp_eps = 1e-12;
    const std::span obj {writer.getObjCoefficients(),
                         static_cast<std::size_t>(writer.getNumCols())};
    const auto is_term = [](double c) { return std::abs(c) > k_lp_eps; };
    const auto terms = static_cast<int>(std::ranges::count_if(obj, is_term))
        + (is_term(offset) ? 1 : 0);
    int across = 10;
    while (terms > 0 && terms % across == 0) {
      ++across;
    }
    return lpio.writeLp(file.c_str(),
                        k_lp_eps,
                        across,
                        /*decimals=*/15,
                        /*useRowNames=*/true)
        == 0;
  } catch (const CoinError& e) {
    // CoinLpIO throws when it cannot open the file.
    SPDLOG_WARN("OSI: writeLp('{}') failed: {}", file, e.message());
    return false;
  }
}

bool OsiSolverBackend::write_mps_file_(const char* filename)
{
  // OsiClpSolverInterface::writeMps / writeMpsNative both end in
  // `CoinMpsIO::writeMps(.., compression = 1, ..)`, which silently emits
  // `<name>.gz`.  Build the CoinMpsIO ourselves and write the exact,
  // uncompressed path; integer columns get MARKER INTORG/INTEND lines from
  // the integrality array.
  const auto& writer = file_writer_();
  const auto names = collect_model_names(writer);

  CoinMpsIO mps;
  mps.setMpsData(*writer.getMatrixByCol(),
                 writer.getInfinity(),
                 writer.getColLower(),
                 writer.getColUpper(),
                 writer.getObjCoefficients(),
                 names.integrality.data(),
                 writer.getRowLower(),
                 writer.getRowUpper(),
                 names.cols,
                 names.rows);
  double offset = 0.0;
  writer.getDblParam(OsiObjOffset, offset);
  mps.setObjectiveOffset(offset);
  mps.setProblemName("gtopt");

  const auto file = std::format("{}.mps", filename);
  try {
    // formatType 1: extra-accuracy numbers (the default 12-character
    // fields round coefficients, e.g. 794.196 re-solves as 794.19600247).
    return mps.writeMps(file.c_str(),
                        /*compression=*/0,
                        /*formatType=*/1)
        == 0;
  } catch (const CoinError& e) {
    // CoinFileOutput throws when it cannot open the file.
    SPDLOG_WARN("OSI: writeMps('{}') failed: {}", file, e.message());
    return false;
  }
}

bool OsiSolverBackend::write_lp(const char* filename, LpFileFormat format)
{
  return format == LpFileFormat::mps ? write_mps_file_(filename)
                                     : write_lp_file_(filename);
}

std::unique_ptr<SolverBackend> OsiSolverBackend::clone() const
{
  // OsiSolverInterface::clone() returns an owning OsiSolverInterface*:
  // adopt it at once (null only when the clone failed).
  std::shared_ptr<OsiSolverInterface> cloned_solver(m_solver_->clone(true));
  if (cloned_solver == nullptr) {
    return std::make_unique<OsiSolverBackend>(m_type_);
  }
  auto cloned =
      std::make_unique<OsiSolverBackend>(m_type_, std::move(cloned_solver));

  // Replay every cached field so the clone owns a backend indistinguishable
  // from this one after a load_problem() cycle.  Options are applied to the
  // freshly-cloned OSI solver via the shared helper; log + prob_name are
  // replayed through the public setters so the clone owns its own FILE*.
  cloned->m_prep_ = m_prep_;
  cloned->m_algorithm_ = m_algorithm_;
  cloned->m_threads_ = m_threads_;
  cloned->m_presolve_ = m_presolve_;
  cloned->m_log_level_ = m_log_level_;
  // OsiSolverInterface::clone(true) deep-copies the ClpModel objective offset
  // natively; mirror the cached scalar so a later set_obj_offset/reload on the
  // clone stays consistent.
  cloned->m_obj_offset_ = m_obj_offset_;
  // The cloned CbcModel copies this one's incumbent and cutoff: a clone
  // of a model that already ran branch-and-bound starts its first B&B
  // from a clean model too (see resolve()).
  cloned->m_cbc_bnb_done_ = m_cbc_bnb_done_;
  cloned->m_last_solve_was_bnb_ = m_last_solve_was_bnb_;

  if (!cloned->m_prep_.prob_name.empty()) {
    cloned->m_solver_->setStrParam(OsiProbName, cloned->m_prep_.prob_name);
  }
  if (cloned->m_prep_.options.has_value()) {
    apply_options_to_solver(
        cloned->m_solver_.get(), m_type_, *cloned->m_prep_.options);
  }
  if (cloned->m_prep_.log_level > 0 && !cloned->m_prep_.log_filename.empty()) {
    cloned->set_log_filename(cloned->m_prep_.log_filename,
                             cloned->m_prep_.log_level);
  }

  return cloned;
}

}  // namespace gtopt
