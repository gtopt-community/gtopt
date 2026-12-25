/**
 * @file      firewood_node_lp.hpp
 * @brief     LP wrapper for ``FirewoodNode``
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Carrier node LP of the firewood (leña) carrier.
 */

#pragma once

#include <gtopt/carrier_node_lp.hpp>
#include <gtopt/firewood_node.hpp>
#include <gtopt/single_id.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

class FirewoodNodeLP : public CarrierNodeLP<FirewoodNode>
{
public:
  /// PAMPL metadata key naming the node of a supply / demand.
  static constexpr std::string_view NodeKey {"firewood_node"};
  /// PAMPL metadata key of the ``type`` tag.
  static constexpr std::string_view TypeKey {"type"};

  using CarrierNodeLP<FirewoodNode>::CarrierNodeLP;

  [[nodiscard]] constexpr auto&& firewood_node(this auto&& self) noexcept
  {
    return self.object();
  }
};

using FirewoodNodeLPId = ObjectId<class FirewoodNodeLP>;
using FirewoodNodeLPSId = ObjectSingleId<class FirewoodNodeLP>;

static_assert(FirewoodNodeLP::Element::carrier == Carrier::Firewood);
static_assert(FirewoodNodeLP::Element::class_name
                  == LPClassName {"FirewoodNode"},
              "FirewoodNode::class_name must remain \"FirewoodNode\"");

}  // namespace gtopt
