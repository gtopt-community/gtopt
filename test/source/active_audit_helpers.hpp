// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      active_audit_helpers.hpp
 * @brief     Active-schedule audit: per-stage LP census + a small runner
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every column / row carries a `SparseColLabel` / `SparseRowLabel` with
 * the class name, the element uid and an `LpContext` holding the
 * (scenario, stage[, block]) coordinates.  `lp_census` walks the labels
 * and counts the entries of one element class (and uid) in one stage.
 * Used by the active-schedule / lp_reduction tests to assert that an
 * element inactive in a stage owns NO column and NO row there.
 */

#pragma once

#include <cctype>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#include <gtopt/json/json_system.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt::test
{

/// Lower-case with the underscores removed: "ReserveProvision" and
/// "reserve_provision" compare equal.
[[nodiscard]] inline std::string census_key(std::string_view name)
{
  std::string out;
  out.reserve(name.size());
  for (const char c : name) {
    if (c != '_') {
      out.push_back(
          static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
  }
  return out;
}

/// The stage uid of a per-(scenario, stage) / per-block context.
[[nodiscard]] inline std::optional<Uid> census_stage(const LpContext& ctx)
{
  return std::visit(
      []<typename T>(const T& t) -> std::optional<Uid>
      {
        if constexpr (std::is_same_v<T, StageContext>
                      || std::is_same_v<T, BlockContext>
                      || std::is_same_v<T, BlockExContext>)
        {
          return std::get<1>(t).value();
        } else {
          return std::nullopt;
        }
      },
      ctx);
}

struct LpCensus
{
  std::size_t cols {0};
  std::size_t rows {0};

  [[nodiscard]] constexpr std::size_t total() const noexcept
  {
    return cols + rows;
  }
};

/// Columns + rows of class @p cname (any spelling: "Generator",
/// "generator") in stage @p stage_uid.  @p uid restricts to one element;
/// nullopt counts every element of the class.
[[nodiscard]] inline LpCensus lp_census(const LinearInterface& li,
                                        std::string_view cname,
                                        Uid stage_uid,
                                        std::optional<Uid> uid = std::nullopt)
{
  const auto key = census_key(cname);
  LpCensus out;
  const auto matches =
      [&](std::string_view lbl_class, Uid lbl_uid, const LpContext& ctx)
  {
    if (census_key(lbl_class) != key) {
      return false;
    }
    if (uid.has_value() && lbl_uid != *uid) {
      return false;
    }
    const auto st = census_stage(ctx);
    return st.has_value() && *st == stage_uid;
  };
  const bool dump = std::getenv("GTOPT_AUDIT_DUMP") != nullptr;
  for (Index i = 0; i < li.get_numcols(); ++i) {
    const auto* lbl = li.col_label_at(ColIndex {i});
    if (dump) {
      const auto st =
          lbl != nullptr ? census_stage(lbl->context) : std::nullopt;
      std::println(stderr,
                   "col {} {} uid={} stage={}",
                   i,
                   lbl != nullptr ? std::string_view {lbl->class_name}
                                  : std::string_view {"<null>"},
                   lbl != nullptr ? static_cast<long>(lbl->variable_uid) : -1L,
                   st ? static_cast<long>(*st) : -1L);
    }
    if (lbl != nullptr
        && matches(lbl->class_name, lbl->variable_uid, lbl->context))
    {
      ++out.cols;
    }
  }
  for (Index i = 0; i < li.get_numrows(); ++i) {
    const auto* lbl = li.row_label_at(RowIndex {i});
    if (lbl != nullptr
        && matches(lbl->class_name, lbl->variable_uid, lbl->context))
    {
      ++out.rows;
    }
  }
  return out;
}

/// @p nstages one-hour stages of one block each, one scenario.
[[nodiscard]] inline Simulation audit_stages(int nstages)
{
  Simulation sim;
  for (int t = 0; t < nstages; ++t) {
    sim.block_array.push_back({
        .uid = Uid {t + 1},
        .duration = 1.0,
    });
    sim.stage_array.push_back({
        .uid = Uid {t + 1},
        .first_block = static_cast<Size>(t),
        .count_block = 1,
    });
  }
  sim.scenario_array = {
      {.uid = Uid {1}},
  };
  return sim;
}

/// demand_fail_cost 1000, scale_objective 1, HiGHS when available,
/// optional single bus and lp_reduction.
[[nodiscard]] inline PlanningOptions audit_options(bool lp_reduction = false,
                                                   bool single_bus = true)
{
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 1000.0;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.use_single_bus = single_bus;
  popts.model_options.lp_reduction = lp_reduction;
  return popts;
}

/// Owns the simulation / options / SimulationLP the SystemLP refers to.
struct AuditRun
{
  System system;
  Simulation simulation;
  PlanningOptionsLP options;
  SimulationLP simulation_lp;
  SystemLP system_lp;

  AuditRun(System sys, int nstages, const PlanningOptions& popts)
      : system(std::move(sys))
      , simulation(audit_stages(nstages))
      , options(popts)
      , simulation_lp(simulation, options)
      , system_lp(with_ampl(simulation_lp, system),
                  simulation_lp,
                  highs_matrix_options())
  {
  }

  /// Enable the per-cell AMPL registry (as PlanningLP does when the system
  /// has user constraints / models) before the SystemLP builds.
  [[nodiscard]] static const System& with_ampl(SimulationLP& sim,
                                               const System& sys)
  {
    sim.set_need_ampl_variables(/*v=*/true);
    return sys;
  }

  [[nodiscard]] static LpMatrixOptions highs_matrix_options()
  {
    LpMatrixOptions opts;
    // The census reads the column / row labels: keep them with names off.
    opts.label_meta_without_names = true;
    if (SolverRegistry::instance().has_solver("highs")) {
      opts.solver_name = "highs";
    }
    return opts;
  }

  [[nodiscard]] LinearInterface& li() { return system_lp.linear_interface(); }

  /// Physical objective; NaN when the LP is not optimal.
  [[nodiscard]] double solve()
  {
    const auto result = li().resolve();
    if (!result.has_value() || result.value() != 0) {
      return std::numeric_limits<double>::quiet_NaN();
    }
    return li().get_obj_value();
  }

  [[nodiscard]] LpCensus census(std::string_view cname,
                                Uid stage_uid,
                                std::optional<Uid> uid = std::nullopt)
  {
    return lp_census(li(), cname, stage_uid, uid);
  }
};

/// Parse a System JSON body and build an AuditRun.
[[nodiscard]] inline std::unique_ptr<AuditRun> audit_run(
    std::string_view json, int nstages, const PlanningOptions& popts)
{
  auto sys = daw::json::from_json<System>(json);
  sys.fold_legacy_simple_commitments();
  return std::make_unique<AuditRun>(std::move(sys), nstages, popts);
}

}  // namespace gtopt::test
