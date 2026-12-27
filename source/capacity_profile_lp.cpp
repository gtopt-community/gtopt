/**
 * @file      capacity_profile_lp.cpp
 * @brief     Unified `CapacityProfileLP` implementation (kind-dispatched)
 * @date      2026-05-17
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <format>
#include <stdexcept>
#include <type_traits>

#include <gtopt/capacity_profile_lp.hpp>
#include <gtopt/capacity_profile_traits.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>  // sc.elements<> needs the full definition

namespace gtopt
{

namespace
{

/// Pick the legacy per-owner class-name string at construction time.
/// Used as the `cname` of the inherited `ProfileObjectLP` so the
/// schedule resolver looks for input files under the same directory
/// the legacy `DemandProfile` / `GeneratorProfile` types used
/// (`input_directory/GeneratorProfile/...`, etc.).
[[nodiscard]] LPClassName legacy_class_name_for(ProfileOwnerKind kind) noexcept
{
  return dispatch_profile_owner(
      kind,
      []<typename OwnerLP>(std::type_identity<OwnerLP>)
      { return CapacityProfileTraits<OwnerLP>::output_class_name; });
}

}  // namespace

CapacityProfileLP::CapacityProfileLP(const CapacityProfile& pprofile,
                                     InputContext& ic)
    : ProfileObjectLP(pprofile, ic, legacy_class_name_for(pprofile.owner_kind))
{
}

bool CapacityProfileLP::add_to_lp(const SystemContext& sc,
                                  const ScenarioLP& scenario,
                                  const StageLP& stage,
                                  LinearProblem& lp)
{
  const auto& p = profile_element();
  return dispatch_profile_owner(
      p.owner_kind,
      [&]<typename OwnerLP>(std::type_identity<OwnerLP>)
      {
        using Traits = CapacityProfileTraits<OwnerLP>;

        auto&& owner = sc.element<OwnerLP>(Traits::sid(p));
        if (!owner.is_active(stage)) {
          return true;
        }

        if constexpr (std::is_same_v<OwnerLP, DemandLP>) {
          if (owner.has_fail_segments()) {
            throw std::runtime_error(std::format(
                "CapacityProfile uid={}: demand uid={} uses a stepwise "
                "failure curve (fail_segments), not supported together "
                "with a capacity profile",
                uid(),
                owner.uid()));
          }
        }
        auto&& element_cols = Traits::cols_at(owner, scenario, stage);
        // When the owner element has no columns for this (scenario, stage)
        // — e.g. a generator whose pmax is zero for every block because of
        // maintenance or because it enters service later — there is nothing
        // for the capacity profile to constrain.  Skip quietly instead of
        // failing with a flat_map::at lookup in add_profile_to_lp.
        if (element_cols.empty()) {
          return true;
        }

        const auto [opt_capacity, capacity_col] =
            owner.capacity_and_col(stage, lp);
        const double stage_capacity =
            opt_capacity.value_or(LinearProblem::DblMax);

        if (!capacity_col && !Traits::has_capacity(owner)) {
          fail_lp(*this,
                  scenario,
                  stage,
                  {
                      .field = "owner.capacity",
                      .value = "unset",
                      .expected = "a capacity or an expansion on the owner",
                      .detail = std::format("{} (owner uid={})",
                                            Traits::capacity_warning,
                                            owner.uid()),
                  });
        }

        // A generator that offers UP reserve keeps the spillover column:
        // its up reserve is bounded by the unused resource, `r_up ≤ s`
        // (ReserveProvisionLP::UprofileName; see GeneratorProfileLP).
        const auto mode = [&] -> ProfileLPMode
        {
          if constexpr (std::is_same_v<OwnerLP, GeneratorLP>) {
            const auto gen_index = sc.element_index(Traits::sid(p));
            const bool offers_up =
                std::ranges::any_of(sc.elements<ReserveProvisionLP>(),
                                    [&](const ReserveProvisionLP& rp)
                                    { return rp.offers_up_from(gen_index); });
            auto gen_mode = Traits::lp_mode;
            gen_mode.allow_slack_free = !offers_up && gen_mode.allow_slack_free;
            return gen_mode;
          } else {
            return Traits::lp_mode;
          }
        }();

        const BIndexHolder<ColIndex>* fail_cols = nullptr;
        if constexpr (std::is_same_v<OwnerLP, DemandLP>) {
          if (owner.load_profile(sc, scenario, stage).profile == this) {
            fail_cols = &owner.lookup_fail_cols(scenario, stage);
          }
        }

        // `lp_reduction`: the row `g ≤ A` becomes a bound of the
        // generation column (`GeneratorLP::fold_upper_bound`).
        const auto fold_bound = [&] -> FoldBound
        {
          if constexpr (std::is_same_v<OwnerLP, GeneratorLP>) {
            if (sc.options().lp_reduction_of_scenario_data()) {
              return [&](BlockUid buid, double value)
              {
                return owner.fold_upper_bound(
                    sc, scenario, stage, buid, value, lp);
              };
            }
          }
          return {};
        }();

        return add_profile_to_lp(Traits::output_class_name.full_name(),
                                 scenario,
                                 stage,
                                 lp,
                                 Traits::slack_name,
                                 element_cols,
                                 capacity_col,
                                 stage_capacity,
                                 mode,
                                 fail_cols,
                                 fold_bound);
      });
}

bool CapacityProfileLP::add_to_output(OutputContext& out) const
{
  const auto kind = profile_element().owner_kind;
  return dispatch_profile_owner(
      kind,
      [&]<typename OwnerLP>(std::type_identity<OwnerLP>)
      {
        using Traits = CapacityProfileTraits<OwnerLP>;
        return add_profile_to_output(
            Traits::output_class_name.full_name(), out, Traits::slack_name);
      });
}

}  // namespace gtopt
