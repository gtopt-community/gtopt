// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/// @file test_commitment_guard.cpp
/// @brief No synthesized Commitment in a decomposition LP (commitment_guard).
///
/// Under SDDP / cascade the System expansion must not add a Commitment
/// the input did not ask for: it would put u columns and gen_upper /
/// gen_lower rows into every phase LP.  The guard throws; monolithic runs
/// are not checked (the legacy `battery_commitment_synthetic` path).

#include <stdexcept>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/battery.hpp>
#include <gtopt/commitment.hpp>
#include <gtopt/commitment_guard.hpp>
#include <gtopt/planning_enums.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simple_commitment.hpp>
#include <gtopt/system.hpp>

using namespace gtopt;

namespace commitment_guard_test
{
namespace
{

System make_battery_system()
{
  return System {
      .name = "CommitmentGuard",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost = 10.0,
                  .capacity = 100.0,
              },
          },
      .battery_array =
          {
              {
                  .uid = Uid {1},
                  .name = "bess",
                  .bus = Uid {1},
                  .input_efficiency = 0.9,
                  .output_efficiency = 0.9,
                  .emin = 0.0,
                  .emax = 20.0,
                  .pmax_charge = 10.0,
                  .pmax_discharge = 10.0,
                  .capacity = 20.0,
              },
          },
  };
}

/// Expand @p system as `PlanningLP::create_systems` does for batteries.
void expand(System& system, bool synthetic)
{
  PlanningOptions opts;
  if (synthetic) {
    opts.model_options.battery_commitment_synthetic = true;
  }
  const PlanningOptionsLP options {opts};
  system.expand_batteries(options.battery_commitment_uniform(),
                          options.model_options().battery_flow_mode,
                          options.battery_commitment_synthetic());
}

}  // namespace
}  // namespace commitment_guard_test

using namespace commitment_guard_test;

TEST_CASE("Commitment guard - declared names")  // NOLINT
{
  System system = make_battery_system();
  system.commitment_array = {
      {
          .uid = Uid {1},
          .name = "c_g1",
          .generator = Uid {1},
      },
  };
  system.simple_commitment_array = {
      {
          .uid = Uid {2},
          .name = "sc_g1",
          .generator = Uid {1},
      },
  };

  SUBCASE("plain battery: only the input commitments")
  {
    const auto names = declared_commitment_names(system);
    CHECK(names.size() == 2);
    CHECK(names.contains("c_g1"));
    CHECK(names.contains("sc_g1"));
    CHECK_FALSE(names.contains("uc_bess_gen"));
  }
  SUBCASE("Battery.commitment = true declares its mode commitments")
  {
    system.battery_array.front().commitment = true;
    const auto names = declared_commitment_names(system);
    CHECK(names.contains("uc_bess_gen"));
    CHECK(names.contains("uc_bess_dem"));
  }
  SUBCASE("an explicit battery-mode Commitment declares them too")
  {
    system.commitment_array.push_back(Commitment {
        .uid = Uid {3},
        .name = "bess_charge",
        .battery = Name {"bess"},
        .mode = Name {"charge"},
    });
    const auto names = declared_commitment_names(system);
    CHECK(names.contains("bess_charge"));
    CHECK(names.contains("uc_bess_gen"));
  }
}

TEST_CASE("Commitment guard - synthesized commitment is an error")  // NOLINT
{
  SUBCASE("default battery under sddp / cascade: nothing synthesized")
  {
    System system = make_battery_system();
    const auto declared = declared_commitment_names(system);
    expand(system, /*synthetic=*/false);
    CHECK(system.commitment_array.empty());
    for (const auto method : {MethodType::sddp, MethodType::cascade}) {
      CHECK_NOTHROW(check_no_synthesized_commitment(system, declared, method));
    }
  }
  SUBCASE("a synthesized uc_<bat>_gen throws under sddp / cascade")
  {
    // The legacy always-on relaxed u (the pre-#934 SDDP behaviour),
    // reproduced by expanding with the option and checking as SDDP.
    System system = make_battery_system();
    const auto declared = declared_commitment_names(system);
    expand(system, /*synthetic=*/true);
    REQUIRE(system.commitment_array.size() == 1);
    CHECK(system.commitment_array.front().name == "uc_bess_gen");
    for (const auto method : {MethodType::sddp, MethodType::cascade}) {
      CHECK_THROWS_AS(check_no_synthesized_commitment(system, declared, method),
                      std::runtime_error);
    }
    // Monolithic keeps the legacy path.
    CHECK_NOTHROW(check_no_synthesized_commitment(
        system, declared, MethodType::monolithic));
  }
  SUBCASE("Battery.commitment = true is declared, not synthesized")
  {
    System system = make_battery_system();
    system.battery_array.front().commitment = true;
    const auto declared = declared_commitment_names(system);
    expand(system, /*synthetic=*/false);
    REQUIRE_FALSE(system.commitment_array.empty());
    CHECK_NOTHROW(
        check_no_synthesized_commitment(system, declared, MethodType::sddp));
  }
}
