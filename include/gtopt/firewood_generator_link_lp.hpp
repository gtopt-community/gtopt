/**
 * @file      firewood_generator_link_lp.hpp
 * @brief     LP wrapper for the ``FirewoodGeneratorLink`` element
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Firewood instantiation of ``CarrierGeneratorLinkLP``.
 */

#pragma once

#include <gtopt/carrier_generator_link_lp.hpp>
#include <gtopt/firewood_generator_link.hpp>

namespace gtopt
{
class FirewoodNodeLP;
using FirewoodGeneratorLinkLPId = ObjectId<class FirewoodGeneratorLinkLP>;
using FirewoodGeneratorLinkLPSId =
    ObjectSingleId<class FirewoodGeneratorLinkLP>;

class FirewoodGeneratorLinkLP
    : public CarrierGeneratorLinkLP<FirewoodGeneratorLink,
                                    FirewoodNodeLP,
                                    &FirewoodGeneratorLink::firewood_node>
{
public:
  using CarrierBase =
      CarrierGeneratorLinkLP<FirewoodGeneratorLink,
                             FirewoodNodeLP,
                             &FirewoodGeneratorLink::firewood_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& firewood_generator_link(
      this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(FirewoodGeneratorLinkLP::Element::class_name
                  == LPClassName {"FirewoodGeneratorLink"},
              "FirewoodGeneratorLink::class_name must remain "
              "\"FirewoodGeneratorLink\"");

}  // namespace gtopt
