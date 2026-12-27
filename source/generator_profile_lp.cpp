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

#include <algorithm>

#include <gtopt/aperture_data_cache.hpp>
#include <gtopt/generator_profile_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>  // sc.elements<> needs the full definition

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

  // A generator that offers UP reserve keeps the spillover column (slack
  // form, `g + s = p·C`) even without a spillover cost: its up reserve is
  // held from the resource it does not use, `r_up ≤ s`
  // (`ReserveProvisionLP::UprofileName`).  Without it the reserve
  // headroom row `g + r_up ≤ pmax` (or `≤ capainst`) ignored the profile,
  // and a PV plant at night (p = 0) sold its whole capacity as up
  // reserve.  The slack column is aperture-safe: `update_aperture` moves
  // the profile row and the slack bound, so the reserve bound follows.
  auto mode = generator_profile_lp_mode;
  const auto gen_index = sc.element_index(generator_sid());
  if (std::ranges::any_of(sc.elements<ReserveProvisionLP>(),
                          [&](const ReserveProvisionLP& rp)
                          { return rp.offers_up_from(gen_index); }))
  {
    mode.allow_slack_free = false;
  }

  // `lp_reduction`: the row `g ≤ A` becomes a bound of the generation
  // column (`GeneratorLP::fold_upper_bound`).
  FoldBound fold_bound;
  if (sc.options().lp_reduction_of_scenario_data()) {
    fold_bound = [&](BlockUid buid, double value)
    {
      return generator.fold_upper_bound(sc, scenario, stage, buid, value, lp);
    };
  }

  return add_profile_to_lp(Element::class_name.full_name(),
                           scenario,
                           stage,
                           lp,
                           SpilloverName,
                           generation_cols,
                           capacity_col,
                           stage_capacity,
                           mode,
                           /*fail_cols=*/nullptr,
                           fold_bound);
}

bool GeneratorProfileLP::add_to_output(OutputContext& out) const
{
  return add_profile_to_output(
      Element::class_name.full_name(), out, SpilloverName);
}

}  // namespace gtopt
