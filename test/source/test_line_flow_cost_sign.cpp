// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_line_flow_cost_sign.cpp
 * @brief     Line/flow_cost sign and magnitude at the A→B and B→A limits
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression: with a single SIGNED flow column (`none` loss
 * mode, `add_none`: `flowp` with `lowb = -tmax_ba`, no `flown`) a line
 * binding at its B→A limit reported `flow_cost = 0`.
 *
 * Hand-computed oracle (lossless, transport model, 1 block of 1 h):
 * cheap unit (10 $/MWh) on the sending bus, expensive unit (50 $/MWh)
 * and a 100 MW load on the receiving bus, line rated 60 MW.  The line
 * binds, so π_send = 10, π_recv = 50 and the reduced cost of the signed
 * flow is  rc = 0 − (π_b − π_a) = π_a − π_b:
 *   A→B binding (b1 sends): flow = +60, flow_cost = 10 − 50 = −40;
 *   B→A binding (b2 sends): flow = −60, flow_cost = 50 − 10 = +40.
 * With a 200 MW rating the line does not bind: flow_cost = 0.
 * Helpers are prefixed `lfcs_` for unity builds.
 */

#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/line.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{

/// `value` of the row with `uid == @p uid` in the long-format CSV shard
/// (`scenario,stage,block,uid,value`) of @p dir whose name starts with
/// @p stem (one block, one scenario).
[[nodiscard]] auto lfcs_read(const std::filesystem::path& dir,
                             const std::string& stem,
                             int uid = 1) -> std::optional<double>
{
  if (!std::filesystem::exists(dir)) {
    return std::nullopt;
  }
  auto split = [](const std::string& s)
  {
    std::vector<std::string> out;
    std::stringstream ss(s);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
      out.push_back(tok);
    }
    return out;
  };
  auto strip = [](std::string s)
  {
    std::erase(s, '"');
    return s;
  };
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    const auto name = entry.path().filename().string();
    if (!name.starts_with(stem + "_") && name != stem + ".csv") {
      continue;
    }
    std::ifstream in(entry.path());
    std::string header;
    if (!std::getline(in, header)) {
      return std::nullopt;
    }
    const auto hcols = split(header);
    std::optional<std::size_t> uid_idx;
    std::optional<std::size_t> val_idx;
    for (std::size_t i = 0; i < hcols.size(); ++i) {
      const auto h = strip(hcols[i]);
      if (h == "uid") {
        uid_idx = i;
      } else if (h == "value") {
        val_idx = i;
      }
    }
    if (!uid_idx || !val_idx) {
      return std::nullopt;
    }
    std::string row;
    while (std::getline(in, row)) {
      const auto rcols = split(row);
      if (rcols.size() != hcols.size()) {
        continue;
      }
      if (std::stoi(strip(rcols[*uid_idx])) == uid) {
        return std::stod(strip(rcols[*val_idx]));
      }
    }
    return std::nullopt;
  }
  return std::nullopt;
}

struct LfcsResult
{
  std::optional<double> flow;
  std::optional<double> flow_cost;
  std::optional<double> pi_a;
  std::optional<double> pi_b;
  bool has_flown_extras {false};
};

/// Two buses, one lossless line of rating @p tmax in loss mode @p mode;
/// the cheap unit sits on @p send_bus, load + expensive unit on the other.
[[nodiscard]] auto lfcs_run(const std::string& mode,
                            int send_bus,
                            double tmax,
                            double lossfactor = 0.0) -> LfcsResult
{
  const int recv_bus = (send_bus == 1) ? 2 : 1;
  const System system = {
      .name = "lfcs",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
              {
                  .uid = Uid {2},
                  .name = "b2",
              },
          },
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {recv_bus},
                  .capacity = 100.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g_cheap",
                  .bus = Uid {send_bus},
                  .gcost = 10.0,
                  .capacity = 500.0,
              },
              {
                  .uid = Uid {2},
                  .name = "g_dear",
                  .bus = Uid {recv_bus},
                  .gcost = 50.0,
                  .capacity = 500.0,
              },
          },
      .line_array =
          {
              {
                  .uid = Uid {1},
                  .name = "l1",
                  .bus_a = Uid {1},
                  .bus_b = Uid {2},
                  .lossfactor = lossfactor,
                  .line_losses_mode = mode,
                  .tmax_ba = tmax,
                  .tmax_ab = tmax,
              },
          },
  };
  const Simulation simulation = {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 1,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {0},
              },
          },
  };

  const auto tmpdir = std::filesystem::temp_directory_path()
      / std::format("gtopt_lfcs_{}_{}_{}_{}",
                    mode,
                    send_bus,
                    static_cast<int>(tmax),
                    std::random_device {}());
  std::filesystem::create_directories(tmpdir);

  PlanningOptions opts;
  opts.output_directory = tmpdir.string();
  opts.output_format = DataFormat::csv;
  opts.output_compression = CompressionCodec::uncompressed;
  opts.model_options.use_single_bus = false;
  opts.model_options.use_kirchhoff = false;
  opts.model_options.demand_fail_cost = 1000.0;
  opts.write_out = OutputSelection {OutputFlags::all};

  const PlanningOptionsLP options(opts);
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  const auto status = system_lp.linear_interface().resolve();
  REQUIRE(status.has_value());
  REQUIRE(status.value() == 0);
  system_lp.write_out();

  LfcsResult res {
      .flow = lfcs_read(tmpdir / "Line", "flow_sol"),
      .flow_cost = lfcs_read(tmpdir / "Line", "flow_cost"),
      .pi_a = lfcs_read(tmpdir / "Bus", "balance_dual", 1),
      .pi_b = lfcs_read(tmpdir / "Bus", "balance_dual", 2),
      .has_flown_extras = lfcs_read(tmpdir / "Line", "flown_sol").has_value(),
  };
  std::error_code ec;
  std::filesystem::remove_all(tmpdir, ec);
  return res;
}

/// flow, flow_cost and the bus-dual difference against the oracle.
void lfcs_check(const LfcsResult& r, double expected_flow, double expected_cost)
{
  REQUIRE(r.flow.has_value());
  // An all-zero cost stream may be skipped by the writer: a missing
  // file reads as 0 (only acceptable when 0 is expected).
  if (expected_cost != 0.0) {
    REQUIRE(r.flow_cost.has_value());
  }
  REQUIRE(r.pi_a.has_value());
  REQUIRE(r.pi_b.has_value());
  CHECK(r.flow.value_or(0.0) == doctest::Approx(expected_flow));
  CHECK(r.flow_cost.value_or(0.0) == doctest::Approx(expected_cost));
  // rc of the signed flow = π_a − π_b (lossless, no transfer cost).
  CHECK(r.flow_cost.value_or(0.0)
        == doctest::Approx(r.pi_a.value_or(0.0) - r.pi_b.value_or(0.0)));
}

}  // namespace

TEST_CASE("Line flow_cost - single signed column (none mode)")  // NOLINT
{
  SUBCASE("binding A->B")
  {
    const auto r = lfcs_run("none", 1, 60.0);
    CHECK_FALSE(r.has_flown_extras);
    lfcs_check(r, +60.0, -40.0);
    CHECK(r.pi_a.value_or(0.0) == doctest::Approx(10.0));
    CHECK(r.pi_b.value_or(0.0) == doctest::Approx(50.0));
  }
  SUBCASE("binding B->A")
  {
    const auto r = lfcs_run("none", 2, 60.0);
    CHECK_FALSE(r.has_flown_extras);
    lfcs_check(r, -60.0, +40.0);
    CHECK(r.pi_a.value_or(0.0) == doctest::Approx(50.0));
    CHECK(r.pi_b.value_or(0.0) == doctest::Approx(10.0));
  }
  SUBCASE("not binding A->B")
  {
    lfcs_check(lfcs_run("none", 1, 200.0), +100.0, 0.0);
  }
  SUBCASE("not binding B->A")
  {
    lfcs_check(lfcs_run("none", 2, 200.0), -100.0, 0.0);
  }
}

TEST_CASE("Line flow_cost - split flowp/flown columns (linear)")  // NOLINT
{
  // `linear` with lossfactor 0 collapses to `none`; a 1e-6 loss factor
  // keeps the two direction columns and moves the duals by < 1e-4.
  constexpr double kLfcsTinyLoss = 1e-6;
  SUBCASE("binding A->B")
  {
    const auto r = lfcs_run("linear", 1, 60.0, kLfcsTinyLoss);
    lfcs_check(r, +60.0, -40.0);
  }
  SUBCASE("binding B->A")
  {
    const auto r = lfcs_run("linear", 2, 60.0, kLfcsTinyLoss);
    CHECK(r.has_flown_extras);  // a real flown column carries the flow
    lfcs_check(r, -60.0, +40.0);
  }
  SUBCASE("not binding")
  {
    lfcs_check(lfcs_run("linear", 2, 200.0, kLfcsTinyLoss), -100.0, 0.0);
  }
}
