/**
 * @file      fuel_oil_node_lp.hpp
 * @brief     LP wrapper for ``FuelOilNode`` — fuel-oil balance row
 * @date      Sun Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Fuel-oil instantiation of ``CarrierNodeLP``: one balance row per
 * block [m³/h]; its dual is the value of fuel oil at the node [$ / m³].
 */

#pragma once

#include <gtopt/carrier_node_lp.hpp>
#include <gtopt/fuel_oil_node.hpp>
#include <gtopt/single_id.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

class FuelOilNodeLP : public CarrierNodeLP<FuelOilNode>
{
public:
  /// PAMPL metadata key naming the node of a fuel-oil supply / demand.
  static constexpr std::string_view NodeKey {"fuel_oil_node"};
  /// PAMPL metadata key of the ``type`` tag.
  static constexpr std::string_view TypeKey {"type"};

  using CarrierNodeLP<FuelOilNode>::CarrierNodeLP;

  [[nodiscard]] constexpr auto&& fuel_oil_node(this auto&& self) noexcept
  {
    return self.object();
  }
};

using FuelOilNodeLPId = ObjectId<class FuelOilNodeLP>;
using FuelOilNodeLPSId = ObjectSingleId<class FuelOilNodeLP>;

static_assert(FuelOilNodeLP::Element::carrier == Carrier::FuelOil);
static_assert(FuelOilNodeLP::Element::class_name == LPClassName {"FuelOilNode"},
              "FuelOilNode::class_name must remain \"FuelOilNode\"");

}  // namespace gtopt
