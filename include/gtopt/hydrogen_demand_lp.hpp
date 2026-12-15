/**
 * @file      hydrogen_demand_lp.hpp
 * @brief     LP wrapper for ``HydrogenDemand`` — hydrogen offtake columns
 * @date      Fri Nov 20 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Per (scenario, stage, block): one ``load`` column in
 * ``[lmin, lmax]`` (MW_LHV) with cost ``−price · dur`` stamped with
 * coefficient ``−1`` into the HydrogenNode balance row.
 * Per (scenario, stage): optional ``min_energy`` (≥, with an optional
 * shortfall slack priced at ``min_energy_cost``) and ``max_energy``
 * (≤) rows on ``Σ_b dur_b · load_b``.  The LP is the shared
 * ``CarrierDemandLP`` template (see ``carrier_demand_lp.hpp``).
 */

#pragma once

#include <gtopt/carrier_demand_lp.hpp>
#include <gtopt/hydrogen_demand.hpp>

namespace gtopt
{

class HydrogenNodeLP;

class HydrogenDemandLP
    : public CarrierDemandLP<HydrogenDemand,
                             HydrogenNodeLP,
                             &HydrogenDemand::hydrogen_node>
{
public:
  using CarrierBase = CarrierDemandLP<HydrogenDemand,
                                      HydrogenNodeLP,
                                      &HydrogenDemand::hydrogen_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& hydrogen_demand(this auto&& self) noexcept
  {
    return self.object();
  }
};

using HydrogenDemandLPId = ObjectId<class HydrogenDemandLP>;
using HydrogenDemandLPSId = ObjectSingleId<class HydrogenDemandLP>;

static_assert(HydrogenDemandLP::Element::class_name
                  == LPClassName {"HydrogenDemand"},
              "HydrogenDemand::class_name must remain \"HydrogenDemand\"");

}  // namespace gtopt
