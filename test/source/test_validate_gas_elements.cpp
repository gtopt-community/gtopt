// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_validate_gas_elements.cpp
 * @brief     validate_planning rejects bad gas-element data up front (B7)
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Enum fields, required capacities and the line-pack reference pressure
 * are checked before any LP is built, all errors together, with the
 * element named in the message.
 */

#include <algorithm>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace
{

[[nodiscard]] Planning vge_gas_planning()
{
  Planning p;
  p.simulation.block_array = {
      {
          .uid = Uid {1},
          .duration = 1.0,
      },
  };
  p.simulation.stage_array = {
      {
          .uid = Uid {1},
          .count_block = 1,
      },
  };
  p.system.gas_node_array = {
      {.uid = Uid {1}, .name = "S", .pmin = 30.0, .pmax = 60.0},
      {.uid = Uid {2}, .name = "T", .pmin = 30.0, .pmax = 60.0},
  };
  p.system.gas_pipe_array = {
      {
          .uid = Uid {1},
          .name = "S_T",
          .gas_node_a = Uid {1},
          .gas_node_b = Uid {2},
          .length = 80.0,
          .diameter = 406.0,
          .fmax = 300.0,
      },
  };
  p.system.gas_compressor_array = {
      {
          .uid = Uid {1},
          .name = "C1",
          .gas_node_in = Uid {1},
          .gas_node_out = Uid {2},
          .fmax = 100.0,
          .max_ratio = 1.5,
      },
  };
  return p;
}

[[nodiscard]] bool vge_has_error(const ValidationResult& r,
                                 std::string_view needle)
{
  return std::ranges::any_of(
      r.errors, [needle](const std::string& m) { return m.contains(needle); });
}

}  // namespace

TEST_CASE("validate_planning - gas elements")  // NOLINT
{
  auto p = vge_gas_planning();

  SUBCASE("valid data passes")
  {
    const auto r = validate_planning(p);
    CHECK_FALSE(vge_has_error(r, "GasPipe"));
    CHECK_FALSE(vge_has_error(r, "GasCompressor"));
  }

  SUBCASE("unknown enum values")
  {
    p.system.gas_pipe_array[0].weymouth_mode = Name {"bogus"};
    p.system.gas_compressor_array[0].drive = Name {"steam"};
    const auto r = validate_planning(p);
    CHECK(vge_has_error(r,
                        "GasPipe 'S_T' (uid 1): weymouth_mode: unknown value"));
    CHECK(vge_has_error(r, "GasCompressor 'C1' (uid 1): drive: unknown value"));
  }

  SUBCASE("missing or negative fmax")
  {
    p.system.gas_pipe_array[0].fmax = -1.0;
    p.system.gas_compressor_array[0].fmax = {};
    const auto r = validate_planning(p);
    CHECK(vge_has_error(r, "GasPipe 'S_T' (uid 1): fmax: -1 < 0"));
    CHECK(vge_has_error(r, "GasCompressor 'C1' (uid 1): fmax: is required"));
  }

  SUBCASE("line pack with a non-positive reference pressure")
  {
    p.system.gas_pipe_array[0].linepack = true;
    p.system.gas_pipe_array[0].linepack_pressure_ref = 0.0;
    CHECK(vge_has_error(validate_planning(p),
                        "GasPipe 'S_T' (uid 1): linepack_pressure_ref"));
  }

  SUBCASE("bidirectional compressor needs ratio 1 and no fuel")
  {
    p.system.gas_compressor_array[0].bidirectional = true;
    CHECK(vge_has_error(validate_planning(p),
                        "GasCompressor 'C1' (uid 1): bidirectional"));
  }
}

TEST_CASE("validate_planning - gas physics divisors")  // NOLINT
{
  auto p = vge_gas_planning();

  SUBCASE("pipe without weymouth_k nor diameter")
  {
    // K ∝ L / D^5.33: D unset gave K = inf (and L unset 0/0 = NaN).
    p.system.gas_pipe_array[0].diameter.reset();
    p.system.gas_pipe_array[0].length.reset();
    const auto r = validate_planning(p);
    CHECK(vge_has_error(r, "GasPipe 'S_T' (uid 1): diameter: unset"));
    CHECK(vge_has_error(r, "GasPipe 'S_T' (uid 1): length: unset"));
  }

  SUBCASE("explicit weymouth_k replaces the geometry")
  {
    p.system.gas_pipe_array[0].diameter.reset();
    p.system.gas_pipe_array[0].weymouth_k = 0.01;
    CHECK_FALSE(vge_has_error(validate_planning(p), "GasPipe"));
    p.system.gas_pipe_array[0].weymouth_k = 0.0;
    CHECK(vge_has_error(validate_planning(p),
                        "GasPipe 'S_T' (uid 1): weymouth_k: 0"));
  }

  SUBCASE("capacity-only pipe needs no K")
  {
    p.system.gas_pipe_array[0].diameter.reset();
    p.system.gas_pipe_array[0].weymouth_mode = Name {"none"};
    CHECK_FALSE(vge_has_error(validate_planning(p), "GasPipe"));
  }

  SUBCASE("zero gas constants and too many segments")
  {
    p.system.gas_pipe_array[0].z = 0.0;
    p.system.gas_pipe_array[0].temperature = -1.0;
    p.system.gas_pipe_array[0].segments = GasPipe::max_segments + 1;
    p.options.gas_options.compressibility = 0.0;
    const auto r = validate_planning(p);
    CHECK(vge_has_error(r, "GasPipe 'S_T' (uid 1): z: 0"));
    CHECK(vge_has_error(r, "GasPipe 'S_T' (uid 1): temperature: -1"));
    CHECK(vge_has_error(r, "GasPipe 'S_T' (uid 1): segments: 1001"));
    CHECK(vge_has_error(r, "gas_options.compressibility (0)"));
  }

  SUBCASE("compressor operating point and efficiencies")
  {
    auto& cs = p.system.gas_compressor_array[0];
    cs.op_suction_pressure = 0.0;
    cs.op_ratio = {1.2, 0.0};
    cs.efficiency = 0.0;
    const auto r = validate_planning(p);
    CHECK(vge_has_error(r, "GasCompressor 'C1' (uid 1): op_suction_pressure"));
    CHECK(vge_has_error(r, "GasCompressor 'C1' (uid 1): op_ratio[1]"));
    CHECK(vge_has_error(r, "GasCompressor 'C1' (uid 1): efficiency"));
  }

  SUBCASE("turbine pressure band")
  {
    p.system.generator_array = {
        {.uid = Uid {1}, .name = "G", .capacity = 100.0},
    };
    p.system.gas_turbine_array = {
        {
            .uid = Uid {1},
            .name = "GT",
            .generator = Uid {1},
            .gas_node = Uid {2},
            .min_pressure = 30.0,
            .pressure_band = 0.0,
        },
    };
    CHECK(vge_has_error(validate_planning(p),
                        "GasTurbine 'GT' (uid 1): pressure_band: 0"));
    // band = 2 min_pressure: m² − lo² = 0 in the slope denominator.
    p.system.gas_turbine_array[0].pressure_band = 60.0;
    CHECK(vge_has_error(validate_planning(p), "GasTurbine 'GT'"));
    // the default band 0.5 needs min_pressure > 0.25
    p.system.gas_turbine_array[0].pressure_band.reset();
    p.system.gas_turbine_array[0].min_pressure = 0.2;
    CHECK(vge_has_error(validate_planning(p),
                        "GasTurbine 'GT' (uid 1): pressure_band: 0.5 "
                        "(default)"));
    p.system.gas_turbine_array[0].pressure_band = 2.0;
    p.system.gas_turbine_array[0].min_pressure = 30.0;
    CHECK_FALSE(vge_has_error(validate_planning(p), "GasTurbine"));
  }
}
