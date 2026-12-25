/**
 * @file      diesel_node_lp.hpp
 * @brief     LP wrapper for ``DieselNode`` — diesel balance row
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Diesel instantiation of ``CarrierNodeLP``: one balance row per block
 * [m³/h]; its dual is the value of diesel at the node [$ / m³].
 */

#pragma once

#include <gtopt/carrier_node_lp.hpp>
#include <gtopt/diesel_node.hpp>
#include <gtopt/single_id.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

class DieselNodeLP : public CarrierNodeLP<DieselNode>
{
public:
  /// PAMPL metadata key naming the node of a diesel supply / demand.
  static constexpr std::string_view NodeKey {"diesel_node"};
  /// PAMPL metadata key of the ``type`` tag.
  static constexpr std::string_view TypeKey {"type"};

  using CarrierNodeLP<DieselNode>::CarrierNodeLP;

  [[nodiscard]] constexpr auto&& diesel_node(this auto&& self) noexcept
  {
    return self.object();
  }
};

using DieselNodeLPId = ObjectId<class DieselNodeLP>;
using DieselNodeLPSId = ObjectSingleId<class DieselNodeLP>;

static_assert(DieselNodeLP::Element::carrier == Carrier::Diesel);
static_assert(DieselNodeLP::Element::class_name == LPClassName {"DieselNode"},
              "DieselNode::class_name must remain \"DieselNode\"");

}  // namespace gtopt
