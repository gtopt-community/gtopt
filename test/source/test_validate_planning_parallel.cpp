// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Parallel validation invariants: `validate_planning` and
// `check_bound_consistency` give the same findings, in the same order and
// with the same text (and family stamps), for every thread count, on every
// canonical case of cases/ and on synthetic cases with injected errors.
// Helpers carry a `vpp_` prefix so unity builds do not collide.

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <format>
#include <set>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/validate_planning.hpp>
#include <spdlog/spdlog.h>

#include "test_paths.hpp"

using namespace gtopt;

namespace
{

constexpr std::array vpp_threads {1, 2, 4, 8, 0};

/// `validate_planning` on a copy (it may rescale probabilities).
[[nodiscard]] ValidationResult vpp_validate(const Planning& p, int threads)
{
  auto copy = p;
  return validate_planning(copy, threads, nullptr, /*min_parallel_size=*/0);
}

[[nodiscard]] std::pair<ValidationResult, std::size_t> vpp_bounds(
    const Planning& p, int threads)
{
  ValidationResult r;
  const auto n =
      check_bound_consistency(r, p, threads, /*min_parallel_size=*/0);
  return {r, n};
}

/// Serial vs every thread count, validate_planning and the bound check.
void vpp_check_invariant(const Planning& p, int repeats = 1)
{
  const auto ref = vpp_validate(p, 1);
  const auto [bref, bn] = vpp_bounds(p, 1);
  for (const int t : vpp_threads) {
    CAPTURE(t);
    for (int rep = 0; rep < repeats; ++rep) {
      const auto r = vpp_validate(p, t);
      CHECK(r.errors == ref.errors);
      CHECK(r.warnings == ref.warnings);
      CHECK(r == ref);  // metadata (family stamps) too
      const auto [b, n] = vpp_bounds(p, t);
      CHECK(n == bn);
      CHECK(b.errors == bref.errors);
      CHECK(b.warnings == bref.warnings);
    }
  }
}

/// Families with at least one finding.
[[nodiscard]] std::set<std::string> vpp_families(const ValidationResult& r)
{
  std::set<std::string> out;
  for (const auto& d : r.diagnostics()) {
    out.insert(d.meta.family);
  }
  return out;
}

[[nodiscard]] TBRealFieldSched vpp_tb(std::size_t stages,
                                      std::size_t blocks,
                                      double v,
                                      double bump)
{
  std::vector<std::vector<double>> g(stages, std::vector<double>(blocks, v));
  if (stages > 0 && blocks > 0) {
    g[stages / 2][blocks / 2] += bump;
  }
  return TBRealFieldSched {std::move(g)};
}

/**
 * A system of @p n generators (and n/2 demands, lines, ...) on @p stages
 * chronological stages of 24 blocks, with defects of many families
 * injected on a regular pattern.
 */
[[nodiscard]] Planning vpp_synthetic(std::size_t n, std::size_t stages)
{
  Planning p;
  const std::size_t nblocks = 24;
  for (std::size_t b = 0; b < stages * nblocks; ++b) {
    p.simulation.block_array.push_back({
        .uid = Uid {static_cast<int>(b) + 1},
        .duration = (b == 5) ? 0.0 : 1.0,  // range error
    });
  }
  for (std::size_t s = 0; s < stages; ++s) {
    p.simulation.stage_array.push_back({
        .uid = Uid {static_cast<int>(s) + 1},
        .first_block = s * nblocks,
        .count_block = nblocks,
        .chronological = true,
    });
  }
  // probabilities that do not sum to 1 (rescaled in place, warning)
  p.simulation.scenario_array = {
      {.uid = Uid {1}, .probability_factor = 0.7},
      {.uid = Uid {2}, .probability_factor = 0.6},
  };
  const auto nbus = std::max<std::size_t>(n / 5, 2);
  for (std::size_t i = 0; i < nbus; ++i) {
    p.system.bus_array.push_back({
        .uid = Uid {static_cast<int>(i) + 1},
        .name = std::format("b{}", i),
    });
  }
  for (std::size_t i = 0; i < n; ++i) {
    Generator g;
    g.uid = Uid {static_cast<int>(i) + 1};
    g.name = std::format("g{}", i);
    // dangling bus reference every 97th
    g.bus = (i % 97 == 3) ? SingleId {Name {"nowhere"}}
                          : SingleId {Uid {static_cast<int>(i % nbus) + 1}};
    g.gcost = 20.0 + static_cast<double>(i % 13);
    g.capacity = (i % 89 == 7) ? -5.0 : 120.0;  // positivity error
    // pmin above pmax on one block every 13th (bound inversion), pmax
    // above capacity every 17th (bound warning)
    g.pmin = vpp_tb(stages, nblocks, 10.0, (i % 13 == 1) ? 200.0 : 0.0);
    g.pmax = vpp_tb(stages, nblocks, 100.0, (i % 17 == 2) ? 50.0 : 0.0);
    p.system.generator_array.push_back(std::move(g));
  }
  for (std::size_t i = 0; i < n / 2; ++i) {
    Demand d;
    d.uid = Uid {static_cast<int>(i) + 1};
    d.name = std::format("d{}", i);
    d.bus = (i % 101 == 5) ? SingleId {Uid {999999}}
                           : SingleId {Uid {static_cast<int>(i % nbus) + 1}};
    d.lmax = vpp_tb(stages, nblocks, 50.0, 0.0);
    // lmin above lmax on one block every 23rd
    d.lmin = vpp_tb(stages, nblocks, 0.0, (i % 23 == 4) ? 80.0 : 0.0);
    p.system.demand_array.push_back(std::move(d));
  }
  for (std::size_t i = 0; i < n / 2; ++i) {
    Line l;
    l.uid = Uid {static_cast<int>(i) + 1};
    l.name = std::format("l{}", i);
    l.bus_a = Uid {static_cast<int>(i % nbus) + 1};
    l.bus_b = (i % 211 == 9)
        ? SingleId {Name {"ghost"}}
        : SingleId {Uid {static_cast<int>((i + 1) % nbus) + 1}};
    l.voltage = 220.0;
    l.resistance = (i % 41 == 0) ? 0.001 : 1.0;  // X/R sanity outliers
    l.reactance = 10.0 + static_cast<double>(i % 5);
    l.tmax_ab = (i % 157 == 13) ? -10.0 : 200.0;  // positivity error
    l.tmax_ba = 200.0;
    if (i % 173 == 11) {
      l.kvl_big_m = -1.0;  // range error in referential pass
    }
    p.system.line_array.push_back(std::move(l));
  }
  // profiles outside [0, 1] (sanity)
  for (std::size_t i = 0; i < n / 10; ++i) {
    p.system.generator_profile_array.push_back({
        .uid = Uid {static_cast<int>(i) + 1},
        .name = std::format("gp{}", i),
        .generator = Uid {static_cast<int>(i) + 1},
        .profile = (i % 7 == 0) ? 1.5 : 0.5,
    });
  }
  // commitment option errors
  for (std::size_t i = 0; i < std::min<std::size_t>(n / 50, 40); ++i) {
    Commitment c;
    c.uid = Uid {static_cast<int>(i) + 1};
    c.name = std::format("c{}", i);
    c.generator = Uid {static_cast<int>(i) + 1};
    if (i % 3 == 0) {
      c.commitment_grid = "weekly";  // invalid grid
    }
    if (i % 4 == 1) {
      c.cycle = "month";  // invalid cycle
    }
    p.system.commitment_array.push_back(std::move(c));
  }
  // deprecated option
  p.options.sddp_options.aperture_drop_fcuts = true;
  return p;
}

}  // namespace

TEST_CASE("parallel validation - registry covers the serial order")  // NOLINT
{
  const auto& reg = planning_check_registry();
  CHECK(reg.size() >= 45);
  const auto fams = reg.families();
  // the only mutating family is a sequence point
  CHECK(std::ranges::count_if(fams, [](const auto& f) { return f.exclusive(); })
        == 1);
  const auto* probs = reg.find("scenario_probabilities");
  REQUIRE(probs != nullptr);
  CHECK(probs->exclusive());
  CHECK(reg.find("referential_integrity") != nullptr);
  CHECK(reg.find("referential_integrity")->partitioned());
  CHECK(reg.find("model_sanity")->partitioned());
  // all cheap (the costly class stays opt-in)
  CHECK(std::ranges::all_of(
      fams, [](const auto& f) { return f.cost == CheckCost::cheap; }));
}

TEST_CASE(
    "parallel validation - injected errors, every thread count")  // NOLINT
{
  const auto level = spdlog::get_level();
  spdlog::set_level(spdlog::level::off);
  const auto p = vpp_synthetic(600, 3);
  const auto ref = vpp_validate(p, 1);
  CHECK_FALSE(ref.ok());
  const auto fams = vpp_families(ref);
  CAPTURE(fams.size());
  // many families fire: referential, ranges, positivity, sanity, ...
  CHECK(fams.contains("referential_integrity"));
  CHECK(fams.contains("ranges"));
  CHECK(fams.contains("positivity"));
  CHECK(fams.contains("model_sanity"));
  CHECK(fams.contains("scenario_probabilities"));
  CHECK(fams.contains("commitment_options"));
  CHECK(fams.contains("deprecated_options"));
  CHECK(fams.size() >= 7);
  const auto [b, n] = vpp_bounds(p, 1);
  CHECK(n > 0);
  CHECK_FALSE(b.ok());
  vpp_check_invariant(p, /*repeats=*/3);
  spdlog::set_level(level);
}

TEST_CASE("parallel validation - partitions equal the whole passes")  // NOLINT
{
  const auto level = spdlog::get_level();
  spdlog::set_level(spdlog::level::off);
  const auto p = vpp_synthetic(400, 2);
  ValidationResult whole;
  check_model_sanity(whole, p);
  ValidationResult parts;
  for (std::size_t k = 0; k < kModelSanityParts; ++k) {
    check_model_sanity_part(parts, p, k);
  }
  CHECK(whole == parts);
  CHECK_FALSE(whole.warnings.empty());
  spdlog::set_level(level);
}

TEST_CASE(  // NOLINT
    "parallel validation - stress, many elements"
    * doctest::test_suite("heavy"))
{
  const auto level = spdlog::get_level();
  spdlog::set_level(spdlog::level::off);
  const auto p = vpp_synthetic(20000, 4);
  CHECK(planning_work_size(p) >= kValidateMinParallelSize);
  CheckRunReport report;
  auto copy = p;
  const auto r = validate_planning(copy, 0, &report);
  CHECK(report.threads >= 1);
  CHECK_FALSE(r.ok());
  vpp_check_invariant(p, /*repeats=*/2);
  spdlog::set_level(level);
}

TEST_CASE("parallel validation - canonical cases")  // NOLINT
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
    vpp_check_invariant(p);
    ++checked;
  }
  spdlog::set_level(level);
  CHECK(checked >= 50);
}
