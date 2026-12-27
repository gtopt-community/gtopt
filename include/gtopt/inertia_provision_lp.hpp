/**
 * @file      inertia_provision_lp.hpp
 * @brief     LP formulation for inertia provisions
 * @date      2026-04-13
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the InertiaProvisionLP class, which builds LP
 * variables and constraints for generator inertia provision.
 *
 * For each block, creates r_inertia variable in [0, provision_max]:
 * - Coupling: p - r_inertia >= 0 (generator must produce at least r_inertia)
 * - Injects provision_factor * r_inertia into zone requirement row
 */

#pragma once

#include <gtopt/generator_lp.hpp>
#include <gtopt/inertia_provision.hpp>
#include <gtopt/inertia_zone_lp.hpp>
#include <gtopt/schedule.hpp>

namespace gtopt
{

class InertiaProvisionLP : public ObjectLP<InertiaProvision>
{
public:
  static constexpr std::string_view ProvisionName {"provision"};
  static constexpr std::string_view CouplingName {"coupling"};
  /// PAMPL-visible alias for the provision columns.
  static constexpr std::string_view ProvName {"prov"};

  using Base = ObjectLP<InertiaProvision>;

  explicit InertiaProvisionLP(const InertiaProvision& ip,
                              const InputContext& ic);

  [[nodiscard]] constexpr auto&& inertia_provision(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]] constexpr auto generator_sid() const noexcept
  {
    return GeneratorLPSId {inertia_provision().generator};
  }

  [[nodiscard]] bool add_to_lp(const SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// True when the provision was built at (scenario, stage) and no block
  /// lost its column only because the zones have no row there.  A block
  /// without a column then provides 0 (no generation column, or a maximum
  /// or factor of 0).
  [[nodiscard]] bool built_at(const ScenarioLP& scenario,
                              const StageLP& stage) const noexcept
  {
    return provision_cols_.contains({scenario.uid(), stage.uid()});
  }

  /// Look up the provision column for (scenario, stage, block).
  /// Delegates to the shared `lookup_inner` helper (`index_holder.hpp`).
  [[nodiscard]] std::optional<ColIndex> lookup_provision_col(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    return lookup_inner(provision_cols_, scenario, stage, buid);
  }

private:
  ElementIndex<GeneratorLP> generator_index_;
  std::vector<ElementIndex<InertiaZoneLP>> inertia_zone_indexes_;

  OptTBRealSched provision_max_;
  OptTBRealSched provision_factor_;
  OptTBRealSched cost_;

  STBIndexHolder<ColIndex> provision_cols_;
  /// Blocks where the unit gives no inertia, no column (`lp_reduction`).
  ZeroCells zero_cells_;
  STBIndexHolder<RowIndex> coupling_rows_;
};

// Pin the data-struct constant value so an accidental rename of the
// `InertiaProvision::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"InertiaProvision"`).
static_assert(InertiaProvisionLP::Element::class_name
                  == LPClassName {"InertiaProvision"},
              "InertiaProvision::class_name must remain \"InertiaProvision\"");

}  // namespace gtopt
