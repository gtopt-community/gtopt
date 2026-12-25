/**
 * @file      fuel_oil_generator_link_lp.hpp
 * @brief     LP wrapper for the ``FuelOilGeneratorLink`` element
 * @date      Sun Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Fuel-oil instantiation of ``CarrierGeneratorLinkLP``.
 */

#pragma once

#include <gtopt/carrier_generator_link_lp.hpp>
#include <gtopt/fuel_oil_generator_link.hpp>

namespace gtopt
{
class FuelOilNodeLP;
using FuelOilGeneratorLinkLPId = ObjectId<class FuelOilGeneratorLinkLP>;
using FuelOilGeneratorLinkLPSId = ObjectSingleId<class FuelOilGeneratorLinkLP>;

class FuelOilGeneratorLinkLP
    : public CarrierGeneratorLinkLP<FuelOilGeneratorLink,
                                    FuelOilNodeLP,
                                    &FuelOilGeneratorLink::fuel_oil_node>
{
public:
  using CarrierBase =
      CarrierGeneratorLinkLP<FuelOilGeneratorLink,
                             FuelOilNodeLP,
                             &FuelOilGeneratorLink::fuel_oil_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& fuel_oil_generator_link(
      this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(FuelOilGeneratorLinkLP::Element::class_name
                  == LPClassName {"FuelOilGeneratorLink"},
              "FuelOilGeneratorLink::class_name must remain "
              "\"FuelOilGeneratorLink\"");

}  // namespace gtopt
