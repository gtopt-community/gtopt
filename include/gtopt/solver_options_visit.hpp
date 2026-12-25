/**
 * @file      solver_options_visit.hpp
 * @brief     Visit every SolverOptions block of a PlanningOptions
 * @date      2026-12-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The solver options live in several optional blocks: the global one, the
 * monolithic, MIP-start relaxation and SDDP pass blocks, and those of the
 * cascade (cascade-wide and per level).  A pass that must reach all of
 * them (thread clamp, deterministic mode, `param_file` resolution, ...)
 * goes through this visitor: a hand-written list missed the cascade
 * levels in three of them.  A new block is added here only.
 */

#pragma once

#include <concepts>
#include <cstddef>
#include <format>
#include <string_view>
#include <type_traits>

#include <gtopt/planning_options.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

/**
 * @brief Call @p visit(block, path) for each SolverOptions block that
 *        @p options sets.
 *
 * @param options a PlanningOptions; the blocks are const when it is.
 * @param visit   called with the block and its option path, e.g.
 *                `cascade_options.level_array.1.sddp_options.`
 *                `forward_solver_options`.  The path is only valid during
 *                the call.  The global `solver_options` comes first.
 */
template<typename Options, typename Visit>
  requires std::same_as<std::remove_const_t<Options>, PlanningOptions>
void for_each_solver_options(Options& options, const Visit& visit)
{
  const auto visit_opt = [&visit](auto& block, std::string_view path)
  {
    if (block.has_value()) {
      visit(*block, path);
    }
  };

  visit(options.solver_options, std::string_view {"solver_options"});

  auto& mono = options.monolithic_options;
  visit_opt(mono.solver_options, "monolithic_options.solver_options");
  if (mono.mip_start.has_value()) {
    visit_opt(mono.mip_start->relax.solver_options,
              "monolithic_options.mip_start.relax.solver_options");
  }

  visit_opt(options.sddp_options.forward_solver_options,
            "sddp_options.forward_solver_options");
  visit_opt(options.sddp_options.backward_solver_options,
            "sddp_options.backward_solver_options");

  auto& cascade = options.cascade_options;
  visit_opt(cascade.sddp_options.forward_solver_options,
            "cascade_options.sddp_options.forward_solver_options");
  visit_opt(cascade.sddp_options.backward_solver_options,
            "cascade_options.sddp_options.backward_solver_options");
  for (std::size_t i = 0; i < cascade.level_array.size(); ++i) {
    auto& method = cascade.level_array[i].sddp_options;
    if (!method.has_value()) {
      continue;
    }
    visit_opt(method->forward_solver_options,
              std::format("cascade_options.level_array.{}.sddp_options."
                          "forward_solver_options",
                          i));
    visit_opt(method->backward_solver_options,
              std::format("cascade_options.level_array.{}.sddp_options."
                          "backward_solver_options",
                          i));
  }
}

}  // namespace gtopt
