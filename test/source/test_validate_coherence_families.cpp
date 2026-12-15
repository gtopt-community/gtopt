// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_validate_coherence_families.cpp
 * @brief     The four coherence checks the tanda-15 merge moved into the
 *            validation registry: seepage_exact_mip, phase_shifters,
 *            demand_emin_mode, allowance_pool_capacity
 * @date      2026-12-08
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Each family is registered, fires (stamped with its own name) on the
 * defect it guards, and stays silent on every canonical case of cases/:
 * the checks only report, so they change no LP and no solution there.
 * Helpers carry a `vcf_` prefix so unity builds do not collide.
 */

#include <algorithm>
#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/validate_planning.hpp>
#include <spdlog/spdlog.h>

#include "test_paths.hpp"

using namespace gtopt;

namespace
{

constexpr std::array<std::string_view, 4> vcf_families {
    "seepage_exact_mip",
    "phase_shifters",
    "demand_emin_mode",
    "allowance_pool_capacity",
};

/// Messages of @p r stamped with @p family (errors and warnings).
[[nodiscard]] std::vector<std::string> vcf_findings(const ValidationResult& r,
                                                    std::string_view family)
{
  std::vector<std::string> out;
  for (const auto& d : r.diagnostics()) {
    if (d.meta.family == family) {
      out.push_back(d.message);
    }
  }
  return out;
}

/// A 1-bus, 1-block case with @p options and @p extra system arrays.
[[nodiscard]] std::string vcf_case(std::string_view options,
                                   std::string_view extra)
{
  std::string json = R"js({ "options": {)js";
  json += options;
  json += R"js(},
  "simulation": {
    "block_array": [ { "uid": 1, "duration": 1 } ],
    "stage_array": [ { "uid": 1, "first_block": 0, "count_block": 1 } ],
    "scenario_array": [ { "uid": 1 } ]
  },
  "system": {
    "name": "vcf",
    "bus_array": [ { "uid": 1, "name": "b1" }, { "uid": 2, "name": "b2" } ],
    "generator_array": [ { "uid": 1, "name": "g1", "bus": 1, "gcost": 10,
                           "capacity": 100 } ],
    "demand_array": [ { "uid": 1, "name": "d1", "bus": 2, "lmax": 50 } ])js";
  json += extra;
  json += "\n  }\n}";
  return json;
}

}  // namespace

TEST_CASE(
    "coherence families - registered in the validation registry")  // NOLINT
{
  const auto& reg = planning_check_registry();
  for (const auto name : vcf_families) {
    CAPTURE(name);
    const auto* fam = reg.find(name);
    REQUIRE(fam != nullptr);
    CHECK_FALSE(fam->exclusive());  // report only, never mutate
  }
}

TEST_CASE("coherence families - each fires on its defect")  // NOLINT
{
  SUBCASE("phase_shifters: controllable PST without its angle range")
  {
    const auto r = validate_planning_bytes(vcf_case("", R"js(,
    "line_array": [ { "uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2,
                      "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100,
                      "phase_shift_mode": "controllable" } ])js"));
    const auto f = vcf_findings(r, "phase_shifters");
    REQUIRE(f.size() == 1);
    CHECK(f.front().find("phase_shift_min_deg and phase_shift_max_deg")
          != std::string::npos);
  }

  SUBCASE("demand_emin_mode: unknown global mode name")
  {
    const auto r = validate_planning_bytes(vcf_case(
        R"js("model_options": { "demand_emin_mode": "bogus" })js", ""));
    const auto f = vcf_findings(r, "demand_emin_mode");
    REQUIRE_FALSE(f.empty());
    CHECK(f.front().find("bogus") != std::string::npos);
  }

  SUBCASE("allowance_pool_capacity: a pool with a capacity")
  {
    const auto r = validate_planning_bytes(vcf_case("", R"js(,
    "allowance_pool_array": [ { "uid": 1, "name": "ap", "capacity": 10 } ])js"));
    const auto f = vcf_findings(r, "allowance_pool_capacity");
    REQUIRE(f.size() == 1);
    CHECK(f.front().find("'capacity' is not supported") != std::string::npos);
  }

  SUBCASE("seepage_exact_mip: exact_mip under SDDP")
  {
    constexpr std::string_view hydro = R"js(,
    "junction_array": [ { "uid": 1, "name": "j1" },
                        { "uid": 2, "name": "j2", "drain": true } ],
    "waterway_array": [ { "uid": 1, "name": "w1", "junction_a": 1,
                          "junction_b": 2, "fmax": 100 } ],
    "reservoir_array": [ { "uid": 1, "name": "r1", "junction": 1,
                           "emin": 0, "emax": 100, "eini": 50 } ],
    "reservoir_seepage_array": [ { "uid": 1, "name": "s1", "waterway": 1,
        "reservoir": 1,
        "segments": [ { "volume": 0, "slope": 0.1, "constant": 1 },
                      { "volume": 50, "slope": 0.2, "constant": -4 } ] } ])js";
    const auto sddp = validate_planning_bytes(vcf_case(
        R"js("method": "sddp",
             "model_options": { "seepage_mode": "exact_mip" })js",
        hydro));
    const auto f = vcf_findings(sddp, "seepage_exact_mip");
    REQUIRE(f.size() == 1);
    CHECK(f.front().find("exact_mip") != std::string::npos);

    // Monolithic: binaries are fine, the family stays silent.
    const auto mono = validate_planning_bytes(vcf_case(
        R"js("model_options": { "seepage_mode": "exact_mip" })js", hydro));
    CHECK(vcf_findings(mono, "seepage_exact_mip").empty());
  }
}

TEST_CASE("coherence families - silent on every canonical case")  // NOLINT
{
  namespace fs = std::filesystem;
  const auto level = spdlog::get_level();
  spdlog::set_level(spdlog::level::off);
  const fs::path root {GTOPT_TEST_CASES_DIR};
  std::vector<fs::path> dirs;
  for (const auto& e : fs::directory_iterator(root)) {
    if (e.is_directory()) {
      dirs.push_back(e.path());
    }
  }
  std::ranges::sort(dirs);
  std::size_t checked = 0;
  for (const auto& dir : dirs) {
    const auto stem = dir.filename().string();
    fs::path json = dir / (stem + ".json");
    if (!fs::exists(json)) {
      json = dir / (stem + ".json.zst");
    }
    if (!fs::exists(json)) {
      continue;
    }
    auto parsed = parse_planning_files({json.string()});
    if (!parsed) {
      continue;
    }
    auto& p = *parsed;
    const auto in = p.options.input_directory.value_or("input");
    if (fs::path(in).is_relative()) {
      p.options.input_directory = (dir / in).string();
    }
    CAPTURE(stem);
    const auto r = validate_planning(p, 1);
    for (const auto name : vcf_families) {
      CAPTURE(name);
      CHECK(vcf_findings(r, name).empty());
    }
    ++checked;
  }
  spdlog::set_level(level);
  CHECK(checked >= 50);
}
