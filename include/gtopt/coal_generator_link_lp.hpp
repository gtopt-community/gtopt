/**
 * @file      coal_generator_link_lp.hpp
 * @brief     LP wrapper for the ``CoalGeneratorLink`` element (grade blend)
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Per (scenario, stage, block) where the link draws (always, or where
 * the unit's ``fuel_schedule`` declares coal):
 *
 *   draw_n[b] ≥ 0                       [t/h], one per node n of the link
 *   node n balance row b:   … − draw_n[b]
 *   heat row b:   Σ_n w_n draw_n[b] − Σ_legs coef · col = 0
 *   share rows:   draw_n − s_min Σ draw ≥ 0,  draw_n − s_max Σ draw ≤ 0
 *   sulfur row:   Σ_n (S_n − S̄) draw_n ≤ 0
 *   HV row:       Σ_n (HV_n − H̲) draw_n ≥ 0
 *
 * w_n = the grade heating value [GJ/t] on graded nodes (heat rate in
 * GJ/MWh), 1 on one ungraded node (heat rate in t/MWh).  The heat-row
 * dual is the value of heat at the burner [$/GJ] (graded) or of coal
 * [$/t] (ungraded).  Outputs: ``fuel_sol`` (Σ draw), ``draw1_sol`` …
 * per blend position, ``heat_dual``, ``fuel_active_sol`` with a fuel
 * schedule.
 */

#pragma once

#include <array>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/carrier_generator_link_lp.hpp>
#include <gtopt/coal_generator_link.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/object_lp.hpp>

namespace gtopt
{

class InputContext;
class LinearProblem;
class OutputContext;
class SystemContext;

using CoalGeneratorLinkLPId = ObjectId<class CoalGeneratorLinkLP>;
using CoalGeneratorLinkLPSId = ObjectSingleId<class CoalGeneratorLinkLP>;

class CoalGeneratorLinkLP : public ObjectLP<CoalGeneratorLink>
{
public:
  using Base = ObjectLP<CoalGeneratorLink>;
  using typename Base::Element;

  static constexpr std::string_view FuelName {"fuel"};
  static constexpr std::string_view FuelActiveName {"fuel_active"};
  static constexpr std::string_view HeatName {"heat"};
  static constexpr std::string_view MinShareName {"min_share"};
  static constexpr std::string_view MaxShareName {"max_share"};
  static constexpr std::string_view SulfurName {"sulfur"};
  static constexpr std::string_view HeatingValueName {"heating_value"};
  static constexpr std::string_view TypeKey {"type"};

  /// Output names of the per-position draw columns (blend ≤ 8 nodes).
  static constexpr std::array<std::string_view, 8> DrawNames {
      "draw1",
      "draw2",
      "draw3",
      "draw4",
      "draw5",
      "draw6",
      "draw7",
      "draw8",
  };
  static constexpr std::size_t max_blend = DrawNames.size();

  explicit CoalGeneratorLinkLP(const CoalGeneratorLink& link,
                               const InputContext& ic);

  [[nodiscard]] constexpr auto&& coal_generator_link(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]] bool add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// The coal nodes of the link: the ``blend`` nodes, or ``coal_node``.
  [[nodiscard]] std::vector<SingleId> nodes() const;

  /// Draw legs (one per node column) with their emission factors.
  [[nodiscard]] const auto& emission_legs_at(const ScenarioLP& scenario,
                                             const StageLP& stage) const
  {
    return find_or_empty_inner(emission_legs_, scenario, stage);
  }

  [[nodiscard]] auto param_heat_rate() const noexcept
  {
    return this->object().heat_rate;
  }
  [[nodiscard]] auto param_max_sulfur() const noexcept
  {
    return this->object().max_sulfur;
  }
  [[nodiscard]] auto param_min_heating_value() const noexcept
  {
    return this->object().min_heating_value;
  }
  [[nodiscard]] std::optional<double> param_fuel_active(StageUid s,
                                                        BlockUid b) const
  {
    if (const auto it = fuel_active_param_.find({s, b});
        it != fuel_active_param_.end())
    {
      return it->second;
    }
    return std::nullopt;
  }

private:
  /// Draw columns per block, one per node (in ``nodes()`` order).
  STBIndexHolder<std::vector<ColIndex>> draw_cols_;
  /// Σ draw as (col, 1) legs — PAMPL ``fuel``.
  STBIndexHolder<std::vector<std::pair<ColIndex, double>>> fuel_legs_;
  STBIndexHolder<std::vector<FuelDrawLeg>> emission_legs_;
  STBIndexHolder<RowIndex> heat_rows_;
  STBIndexHolder<double> fuel_active_;
  FuelActiveMap fuel_active_param_;
  bool pin_warned_ {false};
};

static_assert(CoalGeneratorLinkLP::Element::class_name
                  == LPClassName {"CoalGeneratorLink"},
              "CoalGeneratorLink::class_name must remain "
              "\"CoalGeneratorLink\"");

}  // namespace gtopt
