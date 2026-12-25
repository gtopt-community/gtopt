/**
 * @file      lpg_node_lp.hpp
 * @brief     LP wrapper for ``LpgNode``
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Carrier node LP of the LPG (GLP) carrier.
 */

#pragma once

#include <gtopt/carrier_node_lp.hpp>
#include <gtopt/lpg_node.hpp>
#include <gtopt/single_id.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

class LpgNodeLP : public CarrierNodeLP<LpgNode>
{
public:
  /// PAMPL metadata key naming the node of a supply / demand.
  static constexpr std::string_view NodeKey {"lpg_node"};
  /// PAMPL metadata key of the ``type`` tag.
  static constexpr std::string_view TypeKey {"type"};

  using CarrierNodeLP<LpgNode>::CarrierNodeLP;

  [[nodiscard]] constexpr auto&& lpg_node(this auto&& self) noexcept
  {
    return self.object();
  }
};

using LpgNodeLPId = ObjectId<class LpgNodeLP>;
using LpgNodeLPSId = ObjectSingleId<class LpgNodeLP>;

static_assert(LpgNodeLP::Element::carrier == Carrier::Lpg);
static_assert(LpgNodeLP::Element::class_name == LPClassName {"LpgNode"},
              "LpgNode::class_name must remain \"LpgNode\"");

}  // namespace gtopt
