/**
 * @file      kerosene_node_lp.hpp
 * @brief     LP wrapper for ``KeroseneNode``
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Carrier node LP of the kerosene (parafina) carrier.
 */

#pragma once

#include <gtopt/carrier_node_lp.hpp>
#include <gtopt/kerosene_node.hpp>
#include <gtopt/single_id.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

class KeroseneNodeLP : public CarrierNodeLP<KeroseneNode>
{
public:
  /// PAMPL metadata key naming the node of a supply / demand.
  static constexpr std::string_view NodeKey {"kerosene_node"};
  /// PAMPL metadata key of the ``type`` tag.
  static constexpr std::string_view TypeKey {"type"};

  using CarrierNodeLP<KeroseneNode>::CarrierNodeLP;

  [[nodiscard]] constexpr auto&& kerosene_node(this auto&& self) noexcept
  {
    return self.object();
  }
};

using KeroseneNodeLPId = ObjectId<class KeroseneNodeLP>;
using KeroseneNodeLPSId = ObjectSingleId<class KeroseneNodeLP>;

static_assert(KeroseneNodeLP::Element::carrier == Carrier::Kerosene);
static_assert(KeroseneNodeLP::Element::class_name
                  == LPClassName {"KeroseneNode"},
              "KeroseneNode::class_name must remain \"KeroseneNode\"");

}  // namespace gtopt
