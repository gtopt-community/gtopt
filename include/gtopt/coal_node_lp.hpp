/**
 * @file      coal_node_lp.hpp
 * @brief     LP wrapper for ``CoalNode`` — coal balance row
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Coal instantiation of ``CarrierNodeLP``: one balance row per block
 * [t/h]; its dual is the value of coal at the node [$ / t].
 */

#pragma once

#include <gtopt/carrier_node_lp.hpp>
#include <gtopt/coal_node.hpp>
#include <gtopt/single_id.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

class CoalNodeLP : public CarrierNodeLP<CoalNode>
{
public:
  /// PAMPL metadata key naming the node of a coal supply / demand.
  static constexpr std::string_view NodeKey {"coal_node"};
  /// PAMPL metadata key of the ``type`` tag.
  static constexpr std::string_view TypeKey {"type"};

  using CarrierNodeLP<CoalNode>::CarrierNodeLP;

  [[nodiscard]] constexpr auto&& coal_node(this auto&& self) noexcept
  {
    return self.object();
  }
};

using CoalNodeLPId = ObjectId<class CoalNodeLP>;
using CoalNodeLPSId = ObjectSingleId<class CoalNodeLP>;

static_assert(CoalNodeLP::Element::carrier == Carrier::Coal);
static_assert(CoalNodeLP::Element::class_name == LPClassName {"CoalNode"},
              "CoalNode::class_name must remain \"CoalNode\"");

}  // namespace gtopt
