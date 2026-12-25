/**
 * @file      diesel_generator_link_lp.hpp
 * @brief     LP wrapper for the ``DieselGeneratorLink`` element
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Diesel instantiation of ``CarrierGeneratorLinkLP``.
 */

#pragma once

#include <gtopt/carrier_generator_link_lp.hpp>
#include <gtopt/diesel_generator_link.hpp>

namespace gtopt
{
class DieselNodeLP;
using DieselGeneratorLinkLPId = ObjectId<class DieselGeneratorLinkLP>;
using DieselGeneratorLinkLPSId = ObjectSingleId<class DieselGeneratorLinkLP>;

class DieselGeneratorLinkLP
    : public CarrierGeneratorLinkLP<DieselGeneratorLink,
                                    DieselNodeLP,
                                    &DieselGeneratorLink::diesel_node>
{
public:
  using CarrierBase = CarrierGeneratorLinkLP<DieselGeneratorLink,
                                             DieselNodeLP,
                                             &DieselGeneratorLink::diesel_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& diesel_generator_link(
      this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(DieselGeneratorLinkLP::Element::class_name
                  == LPClassName {"DieselGeneratorLink"},
              "DieselGeneratorLink::class_name must remain "
              "\"DieselGeneratorLink\"");

}  // namespace gtopt
