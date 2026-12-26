// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_storage_auto_scale.cpp
 * @brief     Storage energy auto-scale: the rule, the options and the
 *            physical invariance of solutions, duals, outputs and SDDP
 *            bounds / cuts
 * @date      2026-11-29
 *
 * `PlanningLP::storage_energy_scale` is the one rule shared by every
 * StorageLP-based element; `auto_scale_storage` applies it to batteries
 * (`model_options.auto_scale_batteries`) and to ThermalStorage /
 * HydrogenStorage / AmmoniaStorage / AllowancePool
 * (`model_options.auto_scale_storage`).  Reservoirs and LNG terminals
 * keep the upper-only branch (`auto_scale_reservoirs`,
 * `auto_scale_lng_terminals`).
 */

#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/allowance_pool_lp.hpp>
#include <gtopt/ammonia_storage_lp.hpp>
#include <gtopt/battery_lp.hpp>
#include <gtopt/hydrogen_storage_lp.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/lng_terminal_lp.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/thermal_storage_lp.hpp>
#include <gtopt/variable_scale.hpp>

#include "json_parse_helpers.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double kInf = 1.0e30;
using Band = PlanningLP::StorageScaleBand;

/// The scale `variable_scales` holds for (class, energy, uid), if any.
[[nodiscard]] std::optional<double> energy_scale_of(const PlanningOptions& opts,
                                                    std::string_view class_name,
                                                    Uid uid)
{
  for (const auto& vs : opts.variable_scales) {
    if (vs.class_name == class_name && vs.variable == "energy" && vs.uid == uid)
    {
      return vs.scale;
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::size_t count_class(const PlanningOptions& opts,
                                      std::string_view class_name)
{
  return static_cast<std::size_t>(std::ranges::count_if(
      opts.variable_scales,
      [&](const VariableScale& vs) { return vs.class_name == class_name; }));
}

[[nodiscard]] Battery make_battery(Uid uid, double emax)
{
  return Battery {
      .uid = uid,
      .name = std::format("bat{}", static_cast<int>(uid)),
      .emax = emax,
  };
}

// ── Physical snapshot of a solved StorageLP element ─────────────────────

/// Per-block energy (physical), per-block energy-balance dual (physical)
/// and the energy column scale actually used in the LP.
struct StorageSnapshot
{
  std::vector<double> energy;
  std::vector<double> dual;
  double col_scale {1.0};  ///< energy scale of the element
};

template<typename ElementLP>
[[nodiscard]] std::vector<StorageSnapshot> snapshot(SystemLP& sys)
{
  std::vector<StorageSnapshot> out;
  auto& li = sys.linear_interface();
  const auto sol = li.get_col_sol();
  const auto duals = li.get_row_dual();
  const auto& scenario = sys.scene().scenarios().front();
  for (const auto& el : sys.elements<ElementLP>()) {
    StorageSnapshot snap;
    // The element's energy scale (`StorageOptions::energy_scale`).  The LP
    // column scale equals it under row_max equilibration but also folds
    // the Ruiz column factor on multi-bus cases.
    snap.col_scale = el.energy_scale();
    for (const auto& stage : sys.phase().stages()) {
      for (const auto& [buid, col] : el.energy_cols_at(scenario, stage)) {
        snap.energy.push_back(sol[col]);
      }
      for (const auto& [buid, row] : el.energy_rows_at(scenario, stage)) {
        snap.dual.push_back(duals[row]);
      }
    }
    out.push_back(std::move(snap));
  }
  return out;
}

void check_same_physics(const std::vector<StorageSnapshot>& a,
                        const std::vector<StorageSnapshot>& b,
                        double tol = 1e-6)
{
  REQUIRE(a.size() == b.size());
  for (std::size_t e = 0; e < a.size(); ++e) {
    REQUIRE(a[e].energy.size() == b[e].energy.size());
    REQUIRE(a[e].dual.size() == b[e].dual.size());
    for (std::size_t i = 0; i < a[e].energy.size(); ++i) {
      CHECK(a[e].energy[i]
            == doctest::Approx(b[e].energy[i]).epsilon(tol).scale(1.0));
    }
    for (std::size_t i = 0; i < a[e].dual.size(); ++i) {
      CHECK(a[e].dual[i]
            == doctest::Approx(b[e].dual[i]).epsilon(tol).scale(1.0));
    }
  }
}

// ── Mixed battery + big reservoir case ──────────────────────────────────
//
// One bus, one 24 h stage of hourly blocks.  Off-peak (blocks 1-8) is
// served by a cheap unit; peak (9-24) needs a peak unit whose price
// rises by block, so charge/discharge hours are unique.  The peak load
// (700 MW) exceeds the cheap unit, the batteries and the hydro together
// (575.25 MW): the peak unit is marginal in EVERY peak hour and two hours
// differ by 1 $/MWh.  With 400 MW the storages covered hours 11-24 alone,
// those prices differed by the standing loss only (about 0.003 $/MWh, a few
// 1e-6 of the scaled objective) and the solver tolerance decided which
// storage served which hour.  Three batteries:
// 5000 MWh (auto scale 10), 100 MWh (inside the band, scale 1) and
// 0.5 MWh (scale 0.1).  A 10 TWh-class reservoir (emax 1e7 hm³ with a
// unit flow conversion, auto scale 1e4) must end where it started, so
// its water value is the peak price it displaces.
/// Each battery has its own standing loss: with one common value the two
/// larger ones are interchangeable and the optimal SoC is not unique.
[[nodiscard]] std::string mixed_case_json(bool batteries_on,
                                          bool with_reservoir = true)
{
  std::string blocks;
  std::string lmax;
  std::string peak_cost;
  for (int b = 1; b <= 24; ++b) {
    const bool peak = b > 8;
    blocks += std::format(R"({{"uid": {}, "duration": 1}})", b);
    lmax += peak ? "700" : "100";
    peak_cost += std::format("{}", peak ? 100.0 + b : 200.0 + b);
    // Off-peak: the cheap unit gets a tie-breaking slope too.
    if (b != 24) {
      blocks += ", ";
      lmax += ", ";
      peak_cost += ", ";
    }
  }
  std::string cheap_cost;
  for (int b = 1; b <= 24; ++b) {
    cheap_cost += std::format("{}", 10.0 + (0.1 * b));
    if (b != 24) {
      cheap_cost += ", ";
    }
  }
  const std::string hydro = with_reservoir ? R"(,
      "junction_array": [
        {"uid": 1, "name": "j_up"},
        {"uid": 2, "name": "j_dn", "drain": true}
      ],
      "waterway_array": [
        {"uid": 1, "name": "ww1", "junction_a": 1, "junction_b": 2,
         "fmin": 0, "fmax": 100}
      ],
      "reservoir_array": [
        {"uid": 1, "name": "big_rsv", "junction": 1, "capacity": 1e7,
         "emin": 0, "emax": 1e7, "eini": 5e6, "efin": 5e6,
         "flow_conversion_rate": 1.0, "fmin": -1000, "fmax": 1000}
      ],
      "flow_array": [
        {"uid": 1, "name": "inflow", "direction": 1, "junction": 1,
         "discharge": 20}
      ],
      "turbine_array": [
        {"uid": 1, "name": "tur1", "waterway": 1, "generator": 3,
         "production_factor": 1.0}
      ])"
                                           : "";
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "output_format": "csv",
    "output_compression": "uncompressed",
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 5000,
      "energy_scale_mode": "magnitude",
      "auto_scale_batteries": {}
    }}
  }},
  "simulation": {{
    "block_array": [{}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 24}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "mixed_storage_scale",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [
      {{"uid": 1, "name": "cheap", "bus": 1, "gcost": [[{}]],
        "capacity": 300}},
      {{"uid": 2, "name": "peak", "bus": 1, "gcost": [[{}]],
        "capacity": 2000}}{}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": 1, "lmax": [[{}]]}}
    ],
    "battery_array": [
      {{"uid": 1, "name": "bess_big", "bus": 1,
        "input_efficiency": 0.9, "output_efficiency": 0.9,
        "emin": 0, "emax": 5000, "eini": 2500, "capacity": 5000,
        "annual_standing_loss": 0.24,
        "pmax_charge": 150, "pmax_discharge": 150,
        "use_state_variable": false, "daily_cycle": false}},
      {{"uid": 2, "name": "bess_mid", "bus": 1,
        "input_efficiency": 0.9, "output_efficiency": 0.9,
        "emin": 0, "emax": 100, "eini": 50, "capacity": 100,
        "annual_standing_loss": 0.12,
        "pmax_charge": 25, "pmax_discharge": 25,
        "use_state_variable": false, "daily_cycle": false}},
      {{"uid": 3, "name": "bess_tiny", "bus": 1,
        "input_efficiency": 0.9, "output_efficiency": 0.9,
        "emin": 0, "emax": 0.5, "eini": 0.25, "capacity": 0.5,
        "annual_standing_loss": 0.06,
        "pmax_charge": 0.25, "pmax_discharge": 0.25,
        "use_state_variable": false, "daily_cycle": false}}
    ]{}
  }}
}})",
      batteries_on ? "true" : "false",
      blocks,
      cheap_cost,
      peak_cost,
      with_reservoir ? R"(,
      {"uid": 3, "name": "hydro", "bus": 1, "gcost": 0, "capacity": 100})"
                     : "",
      lmax,
      hydro);
}

struct MonoRun
{
  double obj {};
  std::vector<StorageSnapshot> batteries;
  std::vector<StorageSnapshot> reservoirs;
  Array<VariableScale> scales;
};

[[nodiscard]] MonoRun solve_mono(Planning planning,
                                 const std::filesystem::path& out_dir = {})
{
  if (!out_dir.empty()) {
    planning.options.output_directory = out_dir.string();
  }
  PlanningLP planning_lp(std::move(planning));
  const auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  auto& sys = planning_lp.systems().front().front();
  REQUIRE(sys.linear_interface().is_optimal());
  if (!out_dir.empty()) {
    planning_lp.write_out();
  }
  return MonoRun {
      .obj = sys.linear_interface().get_obj_value(),
      .batteries = snapshot<BatteryLP>(sys),
      .reservoirs = snapshot<ReservoirLP>(sys),
      .scales = planning_lp.planning().options.variable_scales,
  };
}

/// Every number of every CSV file under @p dir, keyed by
/// (relative path, line, column).  Long output layouts drop exact zeros,
/// so a missing key compares as 0.
using CsvNumbers = std::map<std::tuple<std::string, std::string>, double>;

[[nodiscard]] CsvNumbers read_csv_numbers(const std::filesystem::path& dir)
{
  CsvNumbers out;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(dir)) {
    if (!entry.is_regular_file() || entry.path().extension() != ".csv") {
      continue;
    }
    // solution.csv is a run summary (kappa, timings, revision), not physics:
    // its leading fields vary between runs and would break the line keys.
    if (entry.path().filename() == "solution.csv") {
      continue;
    }
    const auto rel = std::filesystem::relative(entry.path(), dir).string();
    std::ifstream in(entry.path());
    std::string header;
    std::getline(in, header);
    std::string line;
    while (std::getline(in, line)) {
      // key = all leading integer fields (scenario, stage, block, uid, ...),
      // value = last field.
      const auto last = line.rfind(',');
      if (last == std::string::npos) {
        continue;
      }
      const auto key = line.substr(0, last);
      try {
        out[{rel, key}] = std::stod(line.substr(last + 1));
      } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
        // non-numeric value column: ignore
      }
    }
  }
  return out;
}

[[nodiscard]] std::size_t count_mismatches(const CsvNumbers& a,
                                           const CsvNumbers& b,
                                           double rel_tol,
                                           double abs_tol,
                                           std::string& first)
{
  std::size_t bad = 0;
  auto cmp = [&](const auto& key, double va, double vb)
  {
    if (std::abs(va - vb)
        > abs_tol + (rel_tol * std::max(std::abs(va), std::abs(vb))))
    {
      if (bad == 0) {
        first = std::format(
            "{} [{}]: {} vs {}", std::get<0>(key), std::get<1>(key), va, vb);
      }
      ++bad;
    }
  };
  for (const auto& [key, va] : a) {
    const auto it = b.find(key);
    cmp(key, va, it == b.end() ? 0.0 : it->second);
  }
  for (const auto& [key, vb] : b) {
    if (!a.contains(key)) {
      cmp(key, 0.0, vb);
    }
  }
  return bad;
}

}  // namespace

// ══ 1. The rule ═══════════════════════════════════════════════════════════

TEST_CASE("storage_energy_scale - upper-only band (reservoir / LNG)")  // NOLINT
{
  CHECK(PlanningLP::storage_energy_scale(0.5, kInf, Band::upper_only) == 1.0);
  CHECK(PlanningLP::storage_energy_scale(500.0, kInf, Band::upper_only) == 1.0);
  CHECK(PlanningLP::storage_energy_scale(1000.0, kInf, Band::upper_only)
        == 1.0);
  CHECK(PlanningLP::storage_energy_scale(1001.0, kInf, Band::upper_only)
        == doctest::Approx(10.0));
  CHECK(PlanningLP::storage_energy_scale(1453.0, kInf, Band::upper_only)
        == doctest::Approx(10.0));
  CHECK(PlanningLP::storage_energy_scale(1.0e4, kInf, Band::upper_only)
        == doctest::Approx(10.0));
  CHECK(PlanningLP::storage_energy_scale(50'000.0, kInf, Band::upper_only)
        == doctest::Approx(100.0));
  CHECK(PlanningLP::storage_energy_scale(1.0e7, kInf, Band::upper_only)
        == doctest::Approx(1.0e4));
  // No upper clamp on the historical rule.
  CHECK(PlanningLP::storage_energy_scale(1.0e13, kInf, Band::upper_only)
        == doctest::Approx(1.0e10));
}

TEST_CASE(
    "storage_energy_scale - symmetric band (batteries, storages)")  // NOLINT
{
  SUBCASE("inside the band [1, 1000] -> 1")
  {
    for (const double e : {1.0, 2.0, 100.0, 500.0, 1000.0}) {
      CHECK(PlanningLP::storage_energy_scale(e, kInf, Band::symmetric) == 1.0);
    }
  }
  SUBCASE("large storage scales down like a reservoir")
  {
    CHECK(PlanningLP::storage_energy_scale(5000.0, kInf, Band::symmetric)
          == doctest::Approx(10.0));
    CHECK(PlanningLP::storage_energy_scale(1.0e7, kInf, Band::symmetric)
          == doctest::Approx(1.0e4));
  }
  SUBCASE("small storage scales up: LP energy in [1, 10)")
  {
    CHECK(PlanningLP::storage_energy_scale(0.5, kInf, Band::symmetric)
          == doctest::Approx(0.1));
    CHECK(PlanningLP::storage_energy_scale(0.05, kInf, Band::symmetric)
          == doctest::Approx(0.01));
    CHECK(PlanningLP::storage_energy_scale(0.002, kInf, Band::symmetric)
          == doctest::Approx(1.0e-3));
    for (const double e : {0.9, 0.5, 0.25, 0.05, 0.0123, 0.002}) {
      const double s =
          PlanningLP::storage_energy_scale(e, kInf, Band::symmetric);
      CHECK(e / s >= 1.0 - 1e-12);
      CHECK(e / s < 10.0);
    }
  }
  SUBCASE("clamped to [1e-3, 1e6]")
  {
    CHECK(PlanningLP::storage_energy_scale(1.0e-6, kInf, Band::symmetric)
          == doctest::Approx(PlanningLP::storage_scale_min));
    CHECK(PlanningLP::storage_energy_scale(1.0e13, kInf, Band::symmetric)
          == doctest::Approx(PlanningLP::storage_scale_max));
  }
  SUBCASE("LP energy of a large storage lies in (100, 1000]")
  {
    for (const double e : {1001.0, 2000.0, 5000.0, 1.0e5, 3.3e6}) {
      const double s =
          PlanningLP::storage_energy_scale(e, kInf, Band::symmetric);
      CHECK(e / s > 100.0);
      CHECK(e / s <= 1000.0 + 1e-9);
    }
  }
}

TEST_CASE("storage_energy_scale - invalid magnitudes give 1")  // NOLINT
{
  for (const auto band : {Band::upper_only, Band::symmetric}) {
    CHECK(PlanningLP::storage_energy_scale(0.0, kInf, band) == 1.0);
    CHECK(PlanningLP::storage_energy_scale(-5.0, kInf, band) == 1.0);
    CHECK(PlanningLP::storage_energy_scale(
              std::numeric_limits<double>::infinity(), kInf, band)
          == 1.0);
    CHECK(PlanningLP::storage_energy_scale(
              std::numeric_limits<double>::quiet_NaN(), kInf, band)
          == 1.0);
    // Sentinel "no bound" sizes are not scales.
    CHECK(PlanningLP::storage_energy_scale(1.0e30, kInf, band) == 1.0);
    CHECK(PlanningLP::storage_energy_scale(1.0e20, 1.0e20, band) == 1.0);
    CHECK(PlanningLP::storage_energy_scale(
              std::numeric_limits<double>::max(), kInf, band)
          == 1.0);
  }
}

// ══ 2. auto_scale_storage on the data model ═══════════════════════════════

TEST_CASE("auto_scale_storage - batteries large / mid / small")  // NOLINT
{
  Planning planning;
  planning.system.battery_array = {
      make_battery(Uid {1}, 5000.0),
      make_battery(Uid {2}, 100.0),
      make_battery(Uid {3}, 0.5),
      make_battery(Uid {4}, 2.0e7),
  };
  PlanningLP::auto_scale_storage(planning, kInf);

  const auto& o = planning.options;
  CHECK(energy_scale_of(o, "Battery", Uid {1}).value_or(-1.0)
        == doctest::Approx(10.0));
  CHECK_FALSE(energy_scale_of(o, "Battery", Uid {2}).has_value());
  CHECK(energy_scale_of(o, "Battery", Uid {3}).value_or(-1.0)
        == doctest::Approx(0.1));
  CHECK(energy_scale_of(o, "Battery", Uid {4}).value_or(-1.0)
        == doctest::Approx(1.0e5));
  CHECK(count_class(o, "Battery") == 3);
  // energy only: no flow entries are invented
  CHECK(std::ranges::none_of(o.variable_scales,
                             [](const VariableScale& vs)
                             { return vs.variable != "energy"; }));
}

TEST_CASE(
    "auto_scale_storage - size fallback emax, capacity, capmax")  // NOLINT
{
  Planning planning;
  planning.system.battery_array = {
      Battery {
          .uid = Uid {1},
          .name = "cap_only",
          .capacity = 20'000.0,
      },
      Battery {
          .uid = Uid {2},
          .name = "capmax_only",
          .capacity = 0.0,
          .capmax = 3000.0,
      },
      Battery {
          .uid = Uid {3},
          .name = "emax_wins",
          .emax = 0.5,
          .capacity = 20'000.0,
      },
      Battery {
          .uid = Uid {4},
          .name = "nothing",
      },
      Battery {
          .uid = Uid {5},
          .name = "file_emax",
          .emax = FileSched {"emax_file"},
      },
  };
  PlanningLP::auto_scale_storage(planning, kInf);
  const auto& o = planning.options;
  CHECK(energy_scale_of(o, "Battery", Uid {1}).value_or(-1.0)
        == doctest::Approx(100.0));
  CHECK(energy_scale_of(o, "Battery", Uid {2}).value_or(-1.0)
        == doctest::Approx(10.0));
  CHECK(energy_scale_of(o, "Battery", Uid {3}).value_or(-1.0)
        == doctest::Approx(0.1));
  CHECK_FALSE(energy_scale_of(o, "Battery", Uid {4}).has_value());
  // A file-backed emax cannot be read before the LP: falls through to the
  // (unset) capacity -> no scale.
  CHECK_FALSE(energy_scale_of(o, "Battery", Uid {5}).has_value());
}

TEST_CASE(
    "auto_scale_storage - per-stage and per-block emax use the max")  // NOLINT
{
  Planning planning;
  planning.system.battery_array = {
      Battery {
          .uid = Uid {1},
          .name = "matrix",
          .emax = std::vector<std::vector<Real>> {{100.0, 4000.0}, {50.0}},
      },
      Battery {
          .uid = Uid {2},
          .name = "per_stage_capacity",
          .capacity = std::vector<Real> {10.0, 0.0, 30'000.0},
      },
  };
  PlanningLP::auto_scale_storage(planning, kInf);
  const auto& o = planning.options;
  CHECK(energy_scale_of(o, "Battery", Uid {1}).value_or(-1.0)
        == doctest::Approx(10.0));
  CHECK(energy_scale_of(o, "Battery", Uid {2}).value_or(-1.0)
        == doctest::Approx(100.0));
}

TEST_CASE("auto_scale_storage - explicit variable_scales always win")  // NOLINT
{
  SUBCASE("per-element entry")
  {
    Planning planning;
    planning.system.battery_array = {
        make_battery(Uid {1}, 5000.0),
        make_battery(Uid {2}, 5000.0),
    };
    planning.options.variable_scales = {
        VariableScale {
            .class_name = "Battery",
            .variable = "energy",
            .uid = Uid {1},
            .scale = 3.0,
        },
    };
    PlanningLP::auto_scale_storage(planning, kInf);
    const auto& o = planning.options;
    CHECK(energy_scale_of(o, "Battery", Uid {1}).value_or(-1.0)
          == doctest::Approx(3.0));
    CHECK(energy_scale_of(o, "Battery", Uid {2}).value_or(-1.0)
          == doctest::Approx(10.0));
    CHECK(count_class(o, "Battery") == 2);
  }
  SUBCASE("class-wide entry")
  {
    Planning planning;
    planning.system.battery_array = {
        make_battery(Uid {1}, 5000.0),
        make_battery(Uid {2}, 0.5),
    };
    planning.options.variable_scales = {
        VariableScale {
            .class_name = "Battery",
            .variable = "energy",
            .scale = 0.01,
        },
    };
    PlanningLP::auto_scale_storage(planning, kInf);
    CHECK(count_class(planning.options, "Battery") == 1);
    const VariableScaleMap map(planning.options.variable_scales);
    CHECK(map.lookup("Battery", "energy", Uid {1}) == doctest::Approx(0.01));
    CHECK(map.lookup("Battery", "energy", Uid {2}) == doctest::Approx(0.01));
  }
  SUBCASE("a flow entry does not block the energy rule")
  {
    Planning planning;
    planning.system.battery_array = {make_battery(Uid {1}, 5000.0)};
    planning.options.variable_scales = {
        VariableScale {
            .class_name = "Battery",
            .variable = "flow",
            .uid = Uid {1},
            .scale = 2.0,
        },
    };
    PlanningLP::auto_scale_storage(planning, kInf);
    CHECK(energy_scale_of(planning.options, "Battery", Uid {1}).value_or(-1.0)
          == doctest::Approx(10.0));
  }
  SUBCASE("another class's entry does not block")
  {
    Planning planning;
    planning.system.battery_array = {make_battery(Uid {1}, 5000.0)};
    planning.options.variable_scales = {
        VariableScale {
            .class_name = "ThermalStorage",
            .variable = "energy",
            .scale = 2.0,
        },
    };
    PlanningLP::auto_scale_storage(planning, kInf);
    CHECK(energy_scale_of(planning.options, "Battery", Uid {1}).value_or(-1.0)
          == doctest::Approx(10.0));
  }
}

TEST_CASE("auto_scale_storage - options gate each class")  // NOLINT
{
  const auto make = []
  {
    Planning planning;
    planning.system.battery_array = {make_battery(Uid {1}, 5000.0)};
    planning.system.thermal_storage_array = {
        ThermalStorage {
            .uid = Uid {1},
            .name = "tes",
            .emax = 30'000.0,
        },
    };
    planning.system.hydrogen_storage_array = {
        HydrogenStorage {
            .uid = Uid {1},
            .name = "h2",
            .emax = 0.5,
        },
    };
    planning.system.ammonia_storage_array = {
        AmmoniaStorage {
            .uid = Uid {1},
            .name = "nh3",
            .capacity = 4.0e6,
        },
    };
    planning.system.allowance_pool_array = {
        AllowancePool {
            .uid = Uid {1},
            .name = "co2",
            .emax = 1.0e6,
        },
    };
    return planning;
  };

  SUBCASE("defaults: everything on")
  {
    auto planning = make();
    PlanningLP::auto_scale_storage(planning, kInf);
    const auto& o = planning.options;
    CHECK(energy_scale_of(o, "Battery", Uid {1}).value_or(-1.0)
          == doctest::Approx(10.0));
    CHECK(energy_scale_of(o, "ThermalStorage", Uid {1}).value_or(-1.0)
          == doctest::Approx(100.0));
    CHECK(energy_scale_of(o, "HydrogenStorage", Uid {1}).value_or(-1.0)
          == doctest::Approx(0.1));
    CHECK(energy_scale_of(o, "AmmoniaStorage", Uid {1}).value_or(-1.0)
          == doctest::Approx(1.0e4));
    CHECK(energy_scale_of(o, "AllowancePool", Uid {1}).value_or(-1.0)
          == doctest::Approx(1000.0));
  }
  SUBCASE("explicit true is the default")
  {
    auto planning = make();
    planning.options.model_options.auto_scale_batteries = true;
    planning.options.model_options.auto_scale_storage = true;
    PlanningLP::auto_scale_storage(planning, kInf);
    CHECK(planning.options.variable_scales.size() == 5);
  }
  SUBCASE("auto_scale_batteries = false keeps the other storages")
  {
    auto planning = make();
    planning.options.model_options.auto_scale_batteries = false;
    PlanningLP::auto_scale_storage(planning, kInf);
    CHECK(count_class(planning.options, "Battery") == 0);
    CHECK(planning.options.variable_scales.size() == 4);
  }
  SUBCASE("auto_scale_storage = false keeps the batteries")
  {
    auto planning = make();
    planning.options.model_options.auto_scale_storage = false;
    PlanningLP::auto_scale_storage(planning, kInf);
    CHECK(count_class(planning.options, "Battery") == 1);
    CHECK(planning.options.variable_scales.size() == 1);
  }
  SUBCASE("auto_scale = false is the master switch")
  {
    auto planning = make();
    planning.options.model_options.auto_scale = false;
    planning.options.model_options.auto_scale_batteries = true;
    planning.options.model_options.auto_scale_storage = true;
    PlanningLP::auto_scale_storage(planning, kInf);
    CHECK(planning.options.variable_scales.empty());
  }
  SUBCASE("sentinel infinity sizes are skipped")
  {
    Planning planning;
    planning.system.battery_array = {make_battery(Uid {1}, 1.0e30)};
    PlanningLP::auto_scale_storage(planning, kInf);
    CHECK(planning.options.variable_scales.empty());
  }
  SUBCASE("idempotent: a second pass adds nothing")
  {
    auto planning = make();
    PlanningLP::auto_scale_storage(planning, kInf);
    const auto n = planning.options.variable_scales.size();
    PlanningLP::auto_scale_storage(planning, kInf);
    CHECK(planning.options.variable_scales.size() == n);
  }
}

TEST_CASE("auto_scale_storage - JSON options round trip")  // NOLINT
{
  const auto planning = gtopt::test_json::planning_from_json(R"({
    "options": {"model_options": {"auto_scale_batteries": false,
                                  "auto_scale_storage": true}}
  })");
  const auto& mo = planning.options.model_options;
  CHECK(mo.auto_scale_batteries.value_or(true) == false);
  CHECK(mo.auto_scale_storage.value_or(false) == true);

  const auto json = daw::json::to_json(planning.options.model_options);
  CHECK(json.find(R"("auto_scale_batteries":false)") != std::string::npos);
  CHECK(json.find(R"("auto_scale_storage":true)") != std::string::npos);

  ModelOptions merged;
  merged.merge(ModelOptions {
      .auto_scale_batteries = false,
  });
  CHECK(merged.auto_scale_batteries.value_or(true) == false);
  CHECK_FALSE(merged.auto_scale_storage.has_value());
}

TEST_CASE("auto_scale_reservoirs - class-wide entry and sentinel")  // NOLINT
{
  SUBCASE("class-wide Reservoir energy entry wins over the auto rule")
  {
    Planning planning;
    planning.system.reservoir_array = {
        Reservoir {
            .uid = Uid {1},
            .name = "r1",
            .emax = 1.0e7,
        },
    };
    planning.options.variable_scales = {
        VariableScale {
            .class_name = "Reservoir",
            .variable = "energy",
            .scale = 7.0,
        },
    };
    PlanningLP::auto_scale_reservoirs(planning, kInf);
    const VariableScaleMap map(planning.options.variable_scales);
    CHECK(map.lookup("Reservoir", "energy", Uid {1}) == doctest::Approx(7.0));
  }
  SUBCASE("historical rule unchanged; small reservoirs not scaled up")
  {
    Planning planning;
    planning.system.reservoir_array = {
        Reservoir {
            .uid = Uid {1},
            .name = "big",
            .emax = 1453.0,
        },
        Reservoir {
            .uid = Uid {2},
            .name = "small",
            .emax = 0.5,
        },
        Reservoir {
            .uid = Uid {3},
            .name = "sentinel",
            .emax = 1.0e30,
        },
    };
    PlanningLP::auto_scale_reservoirs(planning, kInf);
    const auto& o = planning.options;
    CHECK(energy_scale_of(o, "Reservoir", Uid {1}).value_or(-1.0)
          == doctest::Approx(10.0));
    CHECK_FALSE(energy_scale_of(o, "Reservoir", Uid {2}).has_value());
    // emax = 1e30 is a "no bound" sentinel (the old rule checked
    // emax / 1000 against the solver infinity and produced 1e27).
    CHECK_FALSE(energy_scale_of(o, "Reservoir", Uid {3}).has_value());
  }
  SUBCASE("batteries are not touched by the reservoir pass")
  {
    Planning planning;
    planning.system.battery_array = {make_battery(Uid {1}, 5000.0)};
    PlanningLP::auto_scale_reservoirs(planning, kInf);
    PlanningLP::auto_scale_lng_terminals(planning, kInf);
    CHECK(planning.options.variable_scales.empty());
  }
}

// ══ 3. Physical invariance: monolithic LPs ════════════════════════════════

TEST_CASE("Storage auto-scale - battery-only LP is invariant")  // NOLINT
{
  const auto on = solve_mono(gtopt::test_json::planning_from_json(
      mixed_case_json(/*batteries_on=*/true, /*with_reservoir=*/false)));
  const auto off = solve_mono(gtopt::test_json::planning_from_json(
      mixed_case_json(/*batteries_on=*/false, /*with_reservoir=*/false)));

  REQUIRE(on.batteries.size() == 3);
  // The scales actually reached the LP columns.
  CHECK(on.batteries[0].col_scale == doctest::Approx(10.0));
  CHECK(on.batteries[1].col_scale == doctest::Approx(1.0));
  CHECK(on.batteries[2].col_scale == doctest::Approx(0.1));
  for (const auto& b : off.batteries) {
    CHECK(b.col_scale == doctest::Approx(1.0));
  }

  CHECK(on.obj == doctest::Approx(off.obj).epsilon(1e-9));
  check_same_physics(on.batteries, off.batteries);

  // The batteries really cycle and their SoC is valued: the comparison
  // is not between two all-zero vectors.
  const auto& big = on.batteries[0];
  CHECK(*std::ranges::max_element(big.energy)
        > *std::ranges::min_element(big.energy) + 100.0);
  CHECK(std::ranges::any_of(big.dual,
                            [](double d) { return std::abs(d) > 1.0; }));
  const auto& tiny = on.batteries[2];
  CHECK(*std::ranges::max_element(tiny.energy) <= 0.5 + 1e-9);
  CHECK(*std::ranges::max_element(tiny.energy)
        > *std::ranges::min_element(tiny.energy) + 0.1);
}

TEST_CASE(
    "Storage auto-scale - battery + 10 TWh reservoir LP is invariant")  // NOLINT
{
  const auto on = solve_mono(gtopt::test_json::planning_from_json(
      mixed_case_json(/*batteries_on=*/true)));
  const auto off = solve_mono(gtopt::test_json::planning_from_json(
      mixed_case_json(/*batteries_on=*/false)));

  REQUIRE(on.reservoirs.size() == 1);
  // The reservoir keeps its historical scale in both runs.
  CHECK(on.reservoirs[0].col_scale == doctest::Approx(1.0e4));
  CHECK(off.reservoirs[0].col_scale == doctest::Approx(1.0e4));
  CHECK(on.batteries[0].col_scale == doctest::Approx(10.0));
  CHECK(on.batteries[2].col_scale == doctest::Approx(0.1));

  CHECK(on.obj == doctest::Approx(off.obj).epsilon(1e-9));
  check_same_physics(on.batteries, off.batteries);
  check_same_physics(on.reservoirs, off.reservoirs);
  // The water value is the displaced peak price, not zero.
  CHECK(std::ranges::any_of(on.reservoirs[0].dual,
                            [](double d) { return std::abs(d) > 50.0; }));

  // auto-scale off for every class reproduces the off run as well.
  auto all_off = gtopt::test_json::planning_from_json(
      mixed_case_json(/*batteries_on=*/true));
  all_off.options.model_options.auto_scale_batteries = false;
  all_off.options.model_options.auto_scale_storage = false;
  const auto legacy = solve_mono(std::move(all_off));
  // 1e-9: a parallel-solver run under load can differ in the last bits.
  CHECK(legacy.obj == doctest::Approx(off.obj).epsilon(1e-9));
  CHECK(std::ranges::none_of(legacy.scales,
                             [](const VariableScale& vs)
                             { return vs.class_name == "Battery"; }));
}

TEST_CASE("Storage auto-scale - written outputs are identical")  // NOLINT
{
  const auto dir_on = gtopt::test::unique_test_dir("storscale_out_on");
  const auto dir_off = gtopt::test::unique_test_dir("storscale_out_off");
  std::ignore = solve_mono(gtopt::test_json::planning_from_json(
                               mixed_case_json(/*batteries_on=*/true)),
                           dir_on);
  std::ignore = solve_mono(gtopt::test_json::planning_from_json(
                               mixed_case_json(/*batteries_on=*/false)),
                           dir_off);

  const auto a = read_csv_numbers(dir_on);
  const auto b = read_csv_numbers(dir_off);
  // SoC (energy_sol), its dual (energy_dual), flows, costs, bus prices…
  CHECK(std::ranges::any_of(
      a,
      [](const auto& kv)
      { return std::get<0>(kv.first).find("Battery") != std::string::npos; }));
  CHECK(a.size() > 50);
  std::string first;
  const auto bad = count_mismatches(a, b, 1e-6, 1e-7, first);
  INFO("first mismatch: " << first);
  CHECK(bad == 0);

  std::filesystem::remove_all(dir_on);
  std::filesystem::remove_all(dir_off);
}

// ══ 4. Other StorageLP classes ════════════════════════════════════════════

namespace
{

[[nodiscard]] Simulation two_block_simulation()
{
  return Simulation {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1.0,
              },
              {
                  .uid = Uid {2},
                  .duration = 1.0,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 2,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {1},
              },
          },
  };
}

[[nodiscard]] System electric_base()
{
  return System {
      .name = "carrier_scale",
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
                  .gcost = std::vector<std::vector<Real>> {{10.0, 30.0}},
                  .capacity = 200.0,
              },
          },
  };
}

template<typename ElementLP>
struct ClassRun
{
  double obj {};
  std::vector<StorageSnapshot> storages;
};

template<typename ElementLP>
[[nodiscard]] ClassRun<ElementLP> solve_class(System sys, bool storage_on)
{
  Planning planning {
      .simulation = two_block_simulation(),
      .system = std::move(sys),
  };
  planning.options.model_options.demand_fail_cost = 1000.0;
  planning.options.model_options.auto_scale_storage = storage_on;
  // This file tests the size rule (energy_scale_mode = magnitude);
  // the energy-factor modes are covered by
  // test_energy_equivalent_factor.cpp.
  planning.options.model_options.energy_scale_mode = "magnitude";
  PlanningLP planning_lp(std::move(planning));
  const auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  auto& s = planning_lp.systems().front().front();
  REQUIRE(s.linear_interface().is_optimal());
  return ClassRun<ElementLP> {
      .obj = s.linear_interface().get_obj_value(),
      .storages = snapshot<ElementLP>(s),
  };
}

}  // namespace

TEST_CASE("Storage auto-scale - ThermalStorage is invariant")  // NOLINT
{
  // Boiler (η 0.9, 100 MW_e) fills a 30 GWh_th TES (scale 100) that must
  // end 90 MWh_th above its start; the cheap block is used first.
  auto sys = electric_base();
  sys.thermal_node_array = {
      {
          {
              .uid = Uid {21},
              .name = "heat",
          },
      },
  };
  sys.thermal_storage_array = {
      {
          .uid = Uid {1},
          .name = "tes",
          .thermal_node = SingleId {Uid {21}},
          .emin = 0.0,
          .emax = 30'000.0,
          .eini = 10'000.0,
          .efin = 10'090.0,
          .capacity = 30'000.0,
      },
  };
  sys.carrier_converter_array = {
      {
          .uid = Uid {1},
          .name = "boiler",
          .from_carrier = Carrier::Electric,
          .to_carrier = Carrier::Thermal,
          .from_node = SingleId {Uid {1}},
          .to_node = SingleId {Uid {21}},
          .efficiency = 0.9,
          .capacity = 60.0,
      },
  };
  const auto on = solve_class<ThermalStorageLP>(sys, /*storage_on=*/true);
  const auto off = solve_class<ThermalStorageLP>(sys, /*storage_on=*/false);
  REQUIRE(on.storages.size() == 1);
  CHECK(on.storages[0].col_scale == doctest::Approx(100.0));
  CHECK(off.storages[0].col_scale == doctest::Approx(1.0));
  CHECK(on.obj == doctest::Approx(off.obj).epsilon(1e-9));
  CHECK(on.obj > 0.0);
  check_same_physics(on.storages, off.storages);
}

TEST_CASE("Storage auto-scale - small HydrogenStorage is invariant")  // NOLINT
{
  // 0.5 MWh_LHV tank (scale 0.1) must end at 0.4.
  auto sys = electric_base();
  sys.hydrogen_node_array = {
      {
          {
              .uid = Uid {11},
              .name = "h2n",
          },
      },
  };
  sys.hydrogen_storage_array = {
      {
          .uid = Uid {1},
          .name = "st",
          .hydrogen_node = SingleId {Uid {11}},
          .emin = 0.0,
          .emax = 0.5,
          .eini = 0.0,
          .efin = 0.4,
          .capacity = 0.5,
      },
  };
  sys.carrier_converter_array = {
      {
          .uid = Uid {1},
          .name = "ely",
          .from_carrier = Carrier::Electric,
          .to_carrier = Carrier::Hydrogen,
          .from_node = SingleId {Uid {1}},
          .to_node = SingleId {Uid {11}},
          .efficiency = 0.5,
          .capacity = 0.6,
      },
  };
  const auto on = solve_class<HydrogenStorageLP>(sys, /*storage_on=*/true);
  const auto off = solve_class<HydrogenStorageLP>(sys, /*storage_on=*/false);
  REQUIRE(on.storages.size() == 1);
  CHECK(on.storages[0].col_scale == doctest::Approx(0.1));
  CHECK(on.obj == doctest::Approx(off.obj).epsilon(1e-9));
  CHECK(on.obj > 0.0);
  check_same_physics(on.storages, off.storages);
}

TEST_CASE("Storage auto-scale - AmmoniaStorage is invariant")  // NOLINT
{
  auto sys = electric_base();
  sys.hydrogen_node_array = {
      {
          {
              .uid = Uid {11},
              .name = "h2n",
          },
      },
  };
  sys.ammonia_node_array = {
      {
          {
              .uid = Uid {31},
              .name = "nh3n",
          },
      },
  };
  sys.ammonia_storage_array = {
      {
          .uid = Uid {1},
          .name = "tank",
          .ammonia_node = SingleId {Uid {31}},
          .emax = 4.0e6,
          .eini = 1.0e6,
          .efin = 1.0e6 + 40.0,
          .capacity = 4.0e6,
      },
  };
  sys.carrier_converter_array = {
      {
          .uid = Uid {1},
          .name = "ely",
          .from_carrier = Carrier::Electric,
          .to_carrier = Carrier::Hydrogen,
          .from_node = SingleId {Uid {1}},
          .to_node = SingleId {Uid {11}},
          .efficiency = 0.5,
          .capacity = 100.0,
      },
      {
          .uid = Uid {2},
          .name = "haber_bosch",
          .from_carrier = Carrier::Hydrogen,
          .to_carrier = Carrier::Ammonia,
          .from_node = SingleId {Uid {11}},
          .to_node = SingleId {Uid {31}},
          .efficiency = 0.8,
          .capacity = 100.0,
      },
  };
  const auto on = solve_class<AmmoniaStorageLP>(sys, /*storage_on=*/true);
  const auto off = solve_class<AmmoniaStorageLP>(sys, /*storage_on=*/false);
  REQUIRE(on.storages.size() == 1);
  CHECK(on.storages[0].col_scale == doctest::Approx(1.0e4));
  CHECK(on.obj == doctest::Approx(off.obj).epsilon(1e-9));
  CHECK(on.obj > 0.0);
  check_same_physics(on.storages, off.storages);
}

TEST_CASE("Storage auto-scale - AllowancePool is invariant")  // NOLINT
{
  auto sys = electric_base();
  sys.demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 10.0,
      },
  };
  sys.allowance_pool_array = {
      {
          .uid = Uid {1},
          .name = "co2_pool",
          .emin = 0.0,
          .emax = 1.0e6,
          .eini = 5.0e5,
          .delivery = 50.0,
          .capacity = 1.0e6,
          .use_state_variable = true,
          .daily_cycle = false,
      },
  };
  const auto on = solve_class<AllowancePoolLP>(sys, /*storage_on=*/true);
  const auto off = solve_class<AllowancePoolLP>(sys, /*storage_on=*/false);
  REQUIRE(on.storages.size() == 1);
  CHECK(on.storages[0].col_scale == doctest::Approx(1000.0));
  CHECK(on.obj == doctest::Approx(off.obj).epsilon(1e-9));
  check_same_physics(on.storages, off.storages);
  CHECK(on.storages[0].energy.back() == doctest::Approx(5.0e5 + 50.0));
}

TEST_CASE("Storage auto-scale - LNG terminal keeps its rule")  // NOLINT
{
  // 100 000 m³ tank: 10^ceil(log10(100)) = 100 under either option.
  System sys {
      .name = "lng_scale",
      .bus_array = {{
          .uid = Uid {1},
          .name = "b1",
      }},
      .demand_array = {{
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .lmax = 50.0,
      }},
      .generator_array = {{
          .uid = Uid {1},
          .name = "g1",
          .bus = Uid {1},
          .gcost = 10.0,
          .capacity = 100.0,
      }},
      .lng_terminal_array = {{
          .uid = Uid {1},
          .name = "gnl1",
          .emin = 0.0,
          .emax = 100'000.0,
          .eini = 50'000.0,
          .sendout_max = 10'000.0,
          .delivery = 20'000.0,
          .use_state_variable = true,
          .generators = {{
              .generator = Uid {1},
              .heat_rate = 0.2,
          }},
      }},
  };
  for (const bool storage_on : {true, false}) {
    const auto run = solve_class<LngTerminalLP>(sys, storage_on);
    REQUIRE(run.storages.size() == 1);
    CHECK(run.storages[0].col_scale == doctest::Approx(100.0));
  }
  // and the master switch still turns it off (old behaviour reachable)
  Planning planning {
      .simulation = two_block_simulation(),
      .system = sys,
  };
  planning.options.model_options.auto_scale = false;
  PlanningLP planning_lp(std::move(planning));
  REQUIRE(planning_lp.resolve().has_value());
  const auto snap =
      snapshot<LngTerminalLP>(planning_lp.systems().front().front());
  CHECK(snap.front().col_scale == doctest::Approx(1.0));
}

// ══ 5. SDDP: battery state cuts ═══════════════════════════════════════════

namespace
{

/// The 3-phase hydro fixture plus two state-carrying batteries — a
/// 5000 MWh one (scale 10) and a 0.5 MWh one (scale 0.1) — whose stored
/// energy is worth the thermal price in every later phase, so their
/// states carry non-zero cut coefficients.
[[nodiscard]] Planning make_sddp_battery_planning(bool batteries_on)
{
  auto planning = make_3phase_hydro_planning();
  planning.system.battery_array = {
      Battery {
          .uid = Uid {1},
          .name = "bess_big",
          .bus = Uid {1},
          .input_efficiency = 0.9,
          .output_efficiency = 0.9,
          .emin = 0.0,
          .emax = 5000.0,
          .eini = 1200.0,
          .pmax_charge = 30.0,
          .pmax_discharge = 30.0,
          .capacity = 5000.0,
          .use_state_variable = true,
          .daily_cycle = false,
      },
      Battery {
          .uid = Uid {2},
          .name = "bess_tiny",
          .bus = Uid {1},
          .input_efficiency = 0.9,
          .output_efficiency = 0.9,
          .emin = 0.0,
          .emax = 0.5,
          .eini = 0.5,
          .pmax_charge = 0.02,
          .pmax_discharge = 0.02,
          .capacity = 0.5,
          .use_state_variable = true,
          .daily_cycle = false,
      },
  };
  planning.options.model_options.auto_scale_batteries = batteries_on;
  planning.options.model_options.energy_scale_mode = "magnitude";
  return planning;
}

struct StorageAutoScaleSddpRun
{
  double ub {};
  double lb {};
  std::vector<double> state_scales;
};

[[nodiscard]] StorageAutoScaleSddpRun run_storage_sddp(
    Planning planning,
    const std::string& cuts_out = {},
    const std::string& cuts_in = {})
{
  PlanningLP planning_lp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = cuts_in.empty() ? 30 : 1;
  opts.convergence_tol = 1e-6;
  opts.enable_api = false;
  if (!cuts_out.empty()) {
    opts.cuts_output_file = cuts_out;
  }
  if (!cuts_in.empty()) {
    opts.cuts_input_file = cuts_in;
    opts.cut_recovery_mode = HotStartMode::replace;
    opts.recovery_mode = RecoveryMode::cuts;
  }
  SDDPMethod sddp(planning_lp, opts);
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  StorageAutoScaleSddpRun out {
      .ub = results->back().upper_bound,
      .lb = results->back().lower_bound,
      .state_scales = {},
  };
  // Battery state columns: their LP scale in phase 1.
  auto& sys = planning_lp.systems().front().front();
  const auto& scenario = sys.scene().scenarios().front();
  for (const auto& bat : sys.elements<BatteryLP>()) {
    const auto& stage = sys.phase().stages().back();
    out.state_scales.push_back(
        sys.linear_interface().get_col_scale(bat.efin_col_at(scenario, stage)));
  }
  return out;
}

}  // namespace

TEST_CASE("Storage auto-scale - SDDP battery state cuts: same LB/UB")  // NOLINT
{
  const auto on =
      run_storage_sddp(make_sddp_battery_planning(/*batteries_on=*/true));
  const auto off =
      run_storage_sddp(make_sddp_battery_planning(/*batteries_on=*/false));

  REQUIRE(on.state_scales.size() == 2);
  CHECK(on.state_scales[0] == doctest::Approx(10.0));
  CHECK(on.state_scales[1] == doctest::Approx(0.1));
  CHECK(off.state_scales[0] == doctest::Approx(1.0));
  CHECK(off.state_scales[1] == doctest::Approx(1.0));

  CHECK(on.ub == doctest::Approx(off.ub).epsilon(1e-6));
  CHECK(on.lb == doctest::Approx(off.lb).epsilon(1e-6));
  CHECK(on.lb == doctest::Approx(on.ub).epsilon(1e-4));
}

TEST_CASE(
    "Storage auto-scale - SDDP cuts saved scaled load unscaled")  // NOLINT
{
  // Cut files hold physical coefficients: cuts produced with battery
  // scales 10 / 0.1 hot-start a run without them (and vice versa) at the
  // converged lower bound.
  const auto dir = gtopt::test::unique_test_dir("storscale_cuts");
  const auto cuts_on = (dir / "cuts_on.parquet").string();
  const auto cuts_off = (dir / "cuts_off.parquet").string();

  const auto ref_on = run_storage_sddp(
      make_sddp_battery_planning(/*batteries_on=*/true), cuts_on);
  const auto ref_off = run_storage_sddp(
      make_sddp_battery_planning(/*batteries_on=*/false), cuts_off);
  REQUIRE(std::filesystem::exists(cuts_on));
  REQUIRE(std::filesystem::exists(cuts_off));

  const auto warm_off = run_storage_sddp(
      make_sddp_battery_planning(/*batteries_on=*/false), {}, cuts_on);
  const auto warm_on = run_storage_sddp(
      make_sddp_battery_planning(/*batteries_on=*/true), {}, cuts_off);

  CHECK(warm_off.lb == doctest::Approx(ref_on.lb).epsilon(1e-5));
  CHECK(warm_on.lb == doctest::Approx(ref_off.lb).epsilon(1e-5));
  CHECK(warm_off.ub == doctest::Approx(ref_on.ub).epsilon(1e-5));
  CHECK(warm_on.ub == doctest::Approx(ref_off.ub).epsilon(1e-5));

  std::filesystem::remove_all(dir);
}
