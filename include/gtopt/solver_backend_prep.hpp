/**
 * @file      solver_backend_prep.hpp
 * @brief     State a solver backend caches to re-prepare its native model
 * @date      2026-12-16
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The CPLEX, HiGHS, Gurobi, MindOpt and OSI plugins each kept an
 * identical copy of this struct (``CplexPrep``, ``HighsPrep``, …); they
 * now alias this one.
 */

#pragma once

#include <optional>
#include <string>

#include <gtopt/solver_options.hpp>

namespace gtopt
{

/// What a backend replays onto a freshly created native model (after
/// ``load_problem()`` or in ``clone()``): the applied options, the log
/// file and level, and the problem name.
struct SolverBackendPrep
{
  std::optional<SolverOptions> options {};
  std::string log_filename {};
  int log_level {0};
  std::string prob_name {};

  /// ``kappa_mode`` of the applied options; ``estimate`` before any
  /// ``apply_options()``.
  [[nodiscard]] constexpr KappaMode kappa_mode() const noexcept
  {
    return options.has_value() ? options->effective_kappa_mode()
                               : KappaMode::estimate;
  }
};

}  // namespace gtopt
