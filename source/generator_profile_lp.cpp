/**
 * @file      generator_profile_lp.cpp
 * @brief     Implementation of generator profile LP operations
 * @date      Tue Apr  1 22:03:50 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements the core LP operations for generator profiles including:
 * - Construction from input context
 * - Adding profile constraints to LP problem
 * - Managing spillover variables and constraints
 * - Output solution processing
 */

#include <gtopt/aperture_data_cache.hpp>
#include <gtopt/generator_profile_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/system_context.hpp>

namespace gtopt
{
GeneratorProfileLP::GeneratorProfileLP(
    const GeneratorProfile& pgenerator_profile, InputContext& ic)
    : ProfileObjectLP(pgenerator_profile, ic, Element::class_name)
{
}

bool GeneratorProfileLP::add_to_lp(const SystemContext& sc,
                                   const ScenarioLP& scenario,
                                   const StageLP& stage,
                                   LinearProblem& lp)
{
  auto&& generator = sc.element<GeneratorLP>(generator_sid());
  if (!generator.is_active(stage)) {
    return true;
  }

  // Tolerant lookup (see active_ref.hpp): a generator whose every block
  // was elided (pmax = 0, e.g. maintenance or not yet commissioned) has no
  // generation columns in this cell — nothing for the profile to bound.
  auto&& generation_cols = generator.lookup_generation_cols(scenario, stage);
  if (generation_cols.empty()) {
    return true;
  }

  const auto [opt_capacity, capacity_col] =
      generator.capacity_and_col(stage, lp);
  const double stage_capacity = opt_capacity.value_or(LinearProblem::DblMax);

  if (!capacity_col && !generator.generator().capacity) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "generator.capacity",
                .value = "unset",
                .expected = "a capacity or an expansion on the generator",
                .detail = std::format(
                    "GeneratorProfile needs the capacity of generator "
                    "uid={} to scale the profile",
                    generator.uid()),
            });
  }

  return add_profile_to_lp(Element::class_name.full_name(),
                           scenario,
                           stage,
                           lp,
                           SpilloverName,
                           generation_cols,
                           capacity_col,
                           stage_capacity,
                           generator_profile_lp_mode);
}

bool GeneratorProfileLP::add_to_output(OutputContext& out) const
{
  return add_profile_to_output(
      Element::class_name.full_name(), out, SpilloverName);
}

}  // namespace gtopt
