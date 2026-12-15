// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Seepage-line check: an ill-defined slope / constant /
// segment set of a ReservoirSeepage imposes a hidden vmin (or vmax) on
// the reservoir through the row  q_filt = constant + slope · efin  and
// the flow bounds of q_filt.  Pure checks, validate_planning structure
// check, LP-build band check and the `sanity_options.seepage_check`
// modes (off / warn / strict).

#include <algorithm>
#include <atomic>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/reservoir_seepage_check.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"
#include "log_capture.hpp"

using namespace gtopt;

namespace
{

constexpr Real seep_inf = std::numeric_limits<Real>::infinity();

bool has_issue(const std::vector<SeepageFinding>& fs, SeepageIssue issue)
{
  return std::ranges::any_of(
      fs, [issue](const auto& f) { return f.issue == issue; });
}

const SeepageFinding* find_issue(const std::vector<SeepageFinding>& fs,
                                 SeepageIssue issue)
{
  const auto it = std::ranges::find_if(
      fs, [issue](const auto& f) { return f.issue == issue; });
  return it == fs.end() ? nullptr : &*it;
}

bool any_contains(const std::vector<std::string>& v, std::string_view needle)
{
  return std::ranges::any_of(
      v, [needle](const auto& s) { return s.contains(needle); });
}

/// Unique element names: the LP-build warnings are logged once per
/// (uid, name, finding, segment) for the whole process.
std::string unique_name(std::string_view base)
{
  static std::atomic<int> counter {0};
  return std::format("{}_{}", base, counter.fetch_add(1));
}

/// One reservoir draining through a turbine waterway that a cheap hydro
/// generator wants to use fully (720 h block, demand above what the
/// water can serve), plus a separate seepage waterway to a drain.
/// `q_filt = constant + slope · efin`, efin ∈ [0, 1000] hm³.
System drain_system(const std::string& seep_name,
                    Real slope,
                    Real constant,
                    std::vector<ReservoirSeepageSegment> segments = {},
                    OptTBRealFieldSched seep_fmax = {})
{
  return System {
      .name = "seepage_check",
      .bus_array = {{.uid = Uid {1}, .name = "b1"}},
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .capacity = 400.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "hydro",
                  .bus = Uid {1},
                  .gcost = 0.0,
                  .capacity = 1000.0,
              },
              {
                  .uid = Uid {2},
                  .name = "thermal",
                  .bus = Uid {1},
                  .gcost = 100.0,
                  .capacity = 1000.0,
              },
          },
      .junction_array =
          {
              {.uid = Uid {1}, .name = "j_rsv"},
              {.uid = Uid {2}, .name = "j_drain", .drain = true},
          },
      .waterway_array =
          {
              {
                  .uid = Uid {1},
                  .name = "ww_turb",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .fmin = 0.0,
                  .fmax = 1000.0,
              },
              {
                  .uid = Uid {2},
                  .name = "ww_filt",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .fmin = 0.0,
                  .fmax = std::move(seep_fmax),
              },
          },
      .reservoir_array =
          {
              {
                  .uid = Uid {1},
                  .name = "rsv",
                  .junction = Uid {1},
                  .capacity = 1000.0,
                  .emin = 0.0,
                  .emax = 1000.0,
                  .eini = 500.0,
              },
          },
      .reservoir_seepage_array =
          {
              {
                  .uid = Uid {1},
                  .name = seep_name,
                  .waterway = Uid {2},
                  .reservoir = Uid {1},
                  .slope = slope,
                  .constant = constant,
                  .segments = std::move(segments),
              },
          },
      .turbine_array =
          {
              {
                  .uid = Uid {1},
                  .name = "tur",
                  .waterway = Uid {1},
                  .generator = Uid {1},
                  .production_factor = 1.0,
              },
          },
  };
}

Simulation month_simulation()
{
  return {
      .block_array = {{.uid = Uid {1}, .duration = 720}},
      .stage_array = {{.uid = Uid {1}, .first_block = 0, .count_block = 1}},
      .scenario_array = {{.uid = Uid {0}}},
  };
}

PlanningOptionsLP options_with(std::optional<SeepageCheckMode> mode,
                               OptName seepage_mode = {})
{
  PlanningOptions po;
  po.sanity_options.seepage_check = mode;
  po.model_options.seepage_mode = std::move(seepage_mode);
  return PlanningOptionsLP {std::move(po)};
}

/// Solve and return the end-of-stage volume [hm³].
Real solve_efin(const System& system, const PlanningOptionsLP& options)
{
  const auto simulation = month_simulation();
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  const auto result = lp.resolve();
  REQUIRE(result.has_value());
  REQUIRE(lp.is_optimal());
  const auto& rsv = system_lp.elements<ReservoirLP>().front();
  const auto col = rsv.efin_col_at(simulation_lp.scenarios().front(),
                                   simulation_lp.stages().front());
  return lp.get_col_sol()[static_cast<std::size_t>(col)];
}

/// Build the LP; return the LpBuildError text, or "" when it builds.
std::string build_error_text(const System& system,
                             const PlanningOptionsLP& options)
{
  const auto simulation = month_simulation();
  SimulationLP simulation_lp(simulation, options);
  try {
    const SystemLP system_lp(system, simulation_lp);
  } catch (const LpBuildError& err) {
    return err.what();
  }
  return {};
}

}  // namespace

TEST_CASE("implied_seepage_band")  // NOLINT
{
  SUBCASE("negative constant gives a floor")
  {
    const auto b = implied_seepage_band(0.01, -2.0, 0.0, 1e30);
    CHECK(b.vmin == doctest::Approx(200.0));
    CHECK(b.vmax == seep_inf);
    CHECK_FALSE(b.empty());
  }
  SUBCASE("finite qmax gives a ceiling")
  {
    const auto b = implied_seepage_band(0.01, 1.0, 0.0, 6.0);
    CHECK(b.vmin == doctest::Approx(-100.0));
    CHECK(b.vmax == doctest::Approx(500.0));
  }
  SUBCASE("negative slope swaps the ends")
  {
    const auto b = implied_seepage_band(-0.01, 5.0, 0.0, 1e30);
    CHECK(b.vmin == -seep_inf);
    CHECK(b.vmax == doctest::Approx(500.0));
  }
  SUBCASE("zero slope: free or empty")
  {
    CHECK(implied_seepage_band(0.0, 3.0, 0.0, 1e30).vmin == -seep_inf);
    CHECK(implied_seepage_band(0.0, -3.0, 0.0, 1e30).empty());
    CHECK(implied_seepage_band(0.0, 7.0, 0.0, 5.0).empty());
  }
  SUBCASE("unbounded lower flow bound")
  {
    const auto b = implied_seepage_band(0.01, -2.0, -1e30, 1e30);
    CHECK(b.vmin == -seep_inf);
    CHECK(b.vmax == seep_inf);
  }
}

TEST_CASE("check_seepage_line findings")  // NOLINT
{
  std::vector<SeepageFinding> out;

  SUBCASE("a well-defined line is silent")
  {
    check_seepage_line(out, 0.01, 1.0, 0.0, 1e30, 0.0, 1000.0, 1e-3);
    CHECK(out.empty());
  }
  SUBCASE("floor exactly at emin (within tolerance) is silent")
  {
    // CIPRESES first segment (2-year CEN base): −c/s = emin = 4.71636 hm³.
    check_seepage_line(out,
                       0.2065027092086164,
                       -0.97394111760315,
                       0.0,
                       1e30,
                       4.71636,
                       151.8,
                       1e-3);
    CHECK(out.empty());
  }
  SUBCASE("negative constant: hidden vmin")
  {
    check_seepage_line(out, 0.01, -2.0, 0.0, 1e30, 0.0, 1000.0, 1e-3);
    REQUIRE(out.size() == 1);
    CHECK(out[0].issue == SeepageIssue::hidden_vmin);
    CHECK(out[0].value == doctest::Approx(200.0));
    CHECK(out[0].limit == doctest::Approx(0.0));
    CHECK(out[0].segment == SeepageFinding::npos);
    CHECK_FALSE(out[0].always_error());
    CHECK(describe_seepage_finding(out[0]).contains("efin ≥ 200 hm³"));
  }
  SUBCASE("finite qmax: hidden vmax")
  {
    check_seepage_line(out, 0.01, 1.0, 0.0, 6.0, 0.0, 1000.0, 1e-3);
    REQUIRE(out.size() == 1);
    CHECK(out[0].issue == SeepageIssue::hidden_vmax);
    CHECK(out[0].value == doctest::Approx(500.0));
    CHECK(describe_seepage_finding(out[0]).contains("ceiling"));
  }
  SUBCASE("band above emax: infeasible (always an error)")
  {
    check_seepage_line(out, 0.01, -20.0, 0.0, 1e30, 0.0, 1000.0, 1e-3);
    REQUIRE(out.size() == 1);
    CHECK(out[0].issue == SeepageIssue::infeasible);
    CHECK(out[0].always_error());
    CHECK(out[0].value == doctest::Approx(2000.0));
    CHECK(describe_seepage_finding(out[0]).contains("no feasible volume"));
  }
  SUBCASE("band below emin: infeasible")
  {
    check_seepage_line(out, 0.01, 1.0, 0.0, 2.0, 500.0, 1000.0, 1e-3);
    CHECK(has_issue(out, SeepageIssue::infeasible));
  }
  SUBCASE("negative slope")
  {
    check_seepage_line(out, -0.01, 20.0, 0.0, 1e30, 0.0, 1000.0, 1e-3);
    CHECK(has_issue(out, SeepageIssue::negative_slope));
    // q = 20 − 0.01 V ≥ 0 → V ≤ 2000 > emax: no hidden vmax.
    CHECK_FALSE(has_issue(out, SeepageIssue::hidden_vmax));
    const auto* f = find_issue(out, SeepageIssue::negative_slope);
    REQUIRE(f != nullptr);
    CHECK(describe_seepage_finding(*f).contains("negative slope"));
  }
  SUBCASE("slope check can be skipped")
  {
    check_seepage_line(out,
                       -0.01,
                       20.0,
                       0.0,
                       1e30,
                       0.0,
                       1000.0,
                       1e-3,
                       2,
                       /*check_slope=*/false);
    CHECK(out.empty());
  }
}

TEST_CASE("check_seepage_segments_structure")  // NOLINT
{
  SUBCASE("continuous monotone curve is silent")
  {
    // CEN 2026-10 CIPRESES (plpfilemb.dat): continuous to ~1e-6.
    const std::vector<ReservoirSeepageSegment> segs {
        {.volume = 0.0, .slope = 0.16131527, .constant = 2.189179627},
        {.volume = 70.0, .slope = 0.019689188, .constant = 12.10300518},
        {.volume = 98.0, .slope = 0.077987072, .constant = 6.389812555},
    };
    CHECK(check_seepage_segments_structure(segs, 1e-3).empty());
  }
  SUBCASE("jump at a break-point is detected")
  {
    // CEN 2026-10 COLBUN: 0 → 0.8147 m³/s at 660.6 hm³.
    const std::vector<ReservoirSeepageSegment> segs {
        {.volume = 0.0, .slope = 0.0, .constant = 0.0},
        {.volume = 660.6, .slope = 0.004061368, .constant = -1.868229129},
        {.volume = 750.0, .slope = 0.011517246, .constant = -7.605085852},
        {.volume = 979.5, .slope = 0.011894884, .constant = -7.924137075},
    };
    const auto fs = check_seepage_segments_structure(segs, 1e-3);
    REQUIRE(fs.size() == 3);
    CHECK(fs[0].issue == SeepageIssue::discontinuous);
    CHECK(fs[0].segment == 1);
    CHECK(fs[0].value == doctest::Approx(0.81475).epsilon(1e-3));
    CHECK(fs[0].limit == doctest::Approx(660.6));
    CHECK(fs[1].segment == 2);
    CHECK(fs[1].value == doctest::Approx(-0.14529).epsilon(1e-3));
    CHECK(fs[2].segment == 3);
    CHECK(describe_seepage_finding(fs[0]).contains("jumps by"));
    // A loose tolerance accepts the small jumps only.
    CHECK(check_seepage_segments_structure(segs, 0.2).size() == 1);
  }
  SUBCASE("max_of_lines: jumps are not checked, convexity is")
  {
    // COLBUN: jumps but non-decreasing slopes (convex enough): silent.
    const std::vector<ReservoirSeepageSegment> colbun {
        {.volume = 0.0, .slope = 0.0, .constant = 0.0},
        {.volume = 660.6, .slope = 0.004061368, .constant = -1.868229129},
        {.volume = 750.0, .slope = 0.011517246, .constant = -7.605085852},
        {.volume = 979.5, .slope = 0.011894884, .constant = -7.924137075},
    };
    CHECK(check_seepage_segments_structure(
              colbun, 1e-3, SeepageMode::max_of_lines)
              .empty());
    // CIPRESES: slope drops at segment 1; the envelope forces
    // q >= 12.103 m³/s at 0 hm³ where the curve gives 2.189 m³/s and
    // exceeds it by up to 9.914 m³/s there.
    const std::vector<ReservoirSeepageSegment> cipreses {
        {.volume = 0.0, .slope = 0.16131527, .constant = 2.189179627},
        {.volume = 70.0, .slope = 0.019689188, .constant = 12.10300518},
        {.volume = 98.0, .slope = 0.077987072, .constant = 6.389812555},
    };
    const auto fs = check_seepage_segments_structure(
        cipreses, 1e-3, SeepageMode::max_of_lines);
    REQUIRE(fs.size() == 1);
    CHECK(fs[0].issue == SeepageIssue::non_convex);
    CHECK(fs[0].segment == 1);
    CHECK(fs[0].value == doctest::Approx(12.10300518));
    CHECK(fs[0].limit == doctest::Approx(0.0));
    CHECK(fs[0].excess == doctest::Approx(12.10300518 - 2.189179627));
    CHECK(fs[0].excess_volume == doctest::Approx(0.0));
    CHECK(describe_seepage_finding(fs[0]).contains("not convex"));
    // Below the tolerance: silent.
    CHECK(check_seepage_segments_structure(
              cipreses, 50.0, SeepageMode::max_of_lines)
              .empty());
    // segment_at_start keeps the jump check only (CIPRESES continuous).
    CHECK(check_seepage_segments_structure(cipreses, 1e-3).empty());
  }
  SUBCASE("seepage_lines_envelope")
  {
    const std::vector<ReservoirSeepageSegment> segs {
        {.volume = 0.0, .slope = 0.1, .constant = 0.0},
        {.volume = 10.0, .slope = 0.0, .constant = 2.0},
    };
    CHECK(seepage_lines_envelope(segs, 0.0) == doctest::Approx(2.0));
    CHECK(seepage_lines_envelope(segs, 30.0) == doctest::Approx(3.0));
    CHECK(seepage_lines_envelope({}, 30.0) == doctest::Approx(0.0));
  }
  SUBCASE("non-monotone break-points are detected")
  {
    const std::vector<ReservoirSeepageSegment> segs {
        {.volume = 0.0, .slope = 0.01, .constant = 0.0},
        {.volume = 500.0, .slope = 0.02, .constant = -5.0},
        {.volume = 400.0, .slope = 0.03, .constant = -10.0},
    };
    const auto fs = check_seepage_segments_structure(segs, 1e-3);
    const auto* f = find_issue(fs, SeepageIssue::non_monotone);
    REQUIRE(f != nullptr);
    CHECK(f->segment == 2);
    CHECK(f->value == doctest::Approx(400.0));
    CHECK(f->limit == doctest::Approx(500.0));
    CHECK(describe_seepage_finding(*f).contains("not above"));
  }
  SUBCASE("negative segment slope is detected")
  {
    const std::vector<ReservoirSeepageSegment> segs {
        {.volume = 0.0, .slope = -0.01, .constant = 10.0},
    };
    const auto fs = check_seepage_segments_structure(segs, 1e-3);
    REQUIRE(fs.size() == 1);
    CHECK(fs[0].issue == SeepageIssue::negative_slope);
    CHECK(fs[0].segment == 0);
  }
}

TEST_CASE("check_seepage_segments_band")  // NOLINT
{
  SUBCASE("convex curve: drawdown floor of the upper segment")
  {
    // Segment 1 line crosses zero at 250 hm³: a stage starting above
    // 500 hm³ cannot end below 250 hm³.
    const std::vector<ReservoirSeepageSegment> segs {
        {.volume = 0.0, .slope = 0.01, .constant = 0.0},
        {.volume = 500.0, .slope = 0.02, .constant = -5.0},
    };
    const auto fs =
        check_seepage_segments_band(segs, 0.0, 1e30, 0.0, 1000.0, 1e-3);
    REQUIRE(fs.size() == 1);
    CHECK(fs[0].issue == SeepageIssue::hidden_vmin);
    CHECK(fs[0].segment == 1);
    CHECK(fs[0].value == doctest::Approx(250.0));
  }
  SUBCASE("segment never selected inside [emin, emax] is skipped")
  {
    const std::vector<ReservoirSeepageSegment> segs {
        {.volume = 0.0, .slope = 0.01, .constant = 0.0},
        {.volume = 2000.0, .slope = 0.02, .constant = -50.0},
    };
    CHECK(check_seepage_segments_band(segs, 0.0, 1e30, 0.0, 1000.0, 1e-3)
              .empty());
  }
  SUBCASE("first break-point above emin is uncovered")
  {
    const std::vector<ReservoirSeepageSegment> segs {
        {.volume = 100.0, .slope = 0.01, .constant = 0.0},
    };
    const auto fs =
        check_seepage_segments_band(segs, 0.0, 1e30, 0.0, 1000.0, 1e-3);
    const auto* f = find_issue(fs, SeepageIssue::uncovered);
    REQUIRE(f != nullptr);
    CHECK(f->value == doctest::Approx(100.0));
    CHECK(describe_seepage_finding(*f).contains("first break-point"));
  }
  SUBCASE("empty segments")
  {
    CHECK(
        check_seepage_segments_band({}, 0.0, 1e30, 0.0, 1000.0, 1e-3).empty());
  }
  SUBCASE("segment band above emax is infeasible")
  {
    const std::vector<ReservoirSeepageSegment> segs {
        {.volume = 0.0, .slope = 0.01, .constant = -50.0},
    };
    const auto fs =
        check_seepage_segments_band(segs, 0.0, 1e30, 0.0, 1000.0, 1e-3);
    CHECK(has_issue(fs, SeepageIssue::infeasible));
  }
}

TEST_CASE("SanityOptions seepage_check option")  // NOLINT
{
  SUBCASE("defaults")
  {
    const SanityOptions o;
    CHECK(o.effective_seepage_check() == SeepageCheckMode::warn);
    CHECK(o.effective_seepage_tolerance() == doctest::Approx(1e-3));
    const PlanningOptionsLP plp;
    CHECK(plp.seepage_check_mode() == SeepageCheckMode::warn);
    CHECK(plp.seepage_tolerance() == doctest::Approx(1e-3));
  }
  SUBCASE("merge")
  {
    SanityOptions a;
    const SanityOptions b {
        .seepage_check = SeepageCheckMode::strict,
        .seepage_tolerance = 0.5,
    };
    a.merge(b);
    CHECK(a.effective_seepage_check() == SeepageCheckMode::strict);
    CHECK(a.effective_seepage_tolerance() == doctest::Approx(0.5));
  }
  SUBCASE("JSON round trip")
  {
    const auto planning = gtopt::test_json::planning_from_json(R"({
      "options": {"sanity_options": {"seepage_check": "strict",
                                     "seepage_tolerance": 0.01}}
    })");
    const auto& so = planning.options.sanity_options;
    CHECK(so.effective_seepage_check() == SeepageCheckMode::strict);
    CHECK(so.effective_seepage_tolerance() == doctest::Approx(0.01));
    const auto text = daw::json::to_json(so);
    CHECK(text.contains(R"("seepage_check":"strict")"));
    const auto off = gtopt::test_json::planning_from_json(
        R"({"options": {"sanity_options": {"seepage_check": "off"}}})");
    CHECK(off.options.sanity_options.effective_seepage_check()
          == SeepageCheckMode::off);
  }
  SUBCASE("invalid value is rejected")
  {
    CHECK_THROWS(
        std::ignore = gtopt::test_json::planning_from_json(
            R"({"options": {"sanity_options": {"seepage_check": "loud"}}})"));
  }
}

TEST_CASE("validate_planning seepage structure check")  // NOLINT
{
  Planning planning;
  planning.system = drain_system("filt_jump",
                                 0.0,
                                 0.0,
                                 {
                                     {.volume = 0.0, .slope = 0.0},
                                     {
                                         .volume = 600.0,
                                         .slope = 0.01,
                                         .constant = -1.0,
                                     },
                                 });
  planning.simulation = month_simulation();

  SUBCASE("max_of_lines (default): a jump of a convex curve is silent")
  {
    const auto r = validate_planning(planning);
    CHECK_FALSE(any_contains(r.warnings, "jumps by"));
    CHECK_FALSE(any_contains(r.warnings, "not convex"));
  }

  // The jump matters only for the line selected at the start of stage.
  planning.options.model_options.seepage_mode = "segment_at_start";

  SUBCASE("warn (default): a warning naming the element")
  {
    const auto r = validate_planning(planning);
    CHECK(any_contains(r.warnings, "ReservoirSeepage 'filt_jump'"));
    CHECK(any_contains(r.warnings, "jumps by 5 m³/s"));
    CHECK_FALSE(any_contains(r.errors, "filt_jump"));
  }
  SUBCASE("strict: an error")
  {
    planning.options.sanity_options.seepage_check = SeepageCheckMode::strict;
    const auto r = validate_planning(planning);
    CHECK(any_contains(r.errors, "jumps by 5 m³/s"));
    CHECK_FALSE(r.ok());
  }
  SUBCASE("off: silent")
  {
    planning.options.sanity_options.seepage_check = SeepageCheckMode::off;
    const auto r = validate_planning(planning);
    CHECK_FALSE(any_contains(r.warnings, "jumps by"));
    CHECK_FALSE(any_contains(r.errors, "jumps by"));
  }
}

TEST_CASE("validate_planning seepage convexity under max_of_lines")  // NOLINT
{
  // CEN 2026-10 ELTORO (plpfilemb.dat): concave.  The max of its lines
  // forces q >= 15.088 m³/s at an empty reservoir (PLP: 0 m³/s).
  Planning planning;
  planning.system = drain_system(
      "filt_concave",
      0.0,
      0.0,
      {
          {.volume = 0.0, .slope = 0.043150359, .constant = 0.0},
          {.volume = 400.0, .slope = 0.005429197, .constant = 15.08846449},
          {.volume = 2700.0, .slope = 0.007149312, .constant = 10.44415451},
      });
  planning.simulation = month_simulation();

  SUBCASE("max_of_lines: forced seepage warned")
  {
    planning.options.model_options.seepage_mode = "max_of_lines";
    const auto r = validate_planning(planning);
    CHECK(any_contains(r.warnings, "ReservoirSeepage 'filt_concave'"));
    CHECK(any_contains(r.warnings, "not convex"));
    CHECK(any_contains(r.warnings, "q ≥ 15.0885 m³/s already at 0 hm³"));
    CHECK_FALSE(any_contains(r.warnings, "jumps by"));
  }
  SUBCASE("default (convex_hull): no forced seepage, no warning")
  {
    const auto r = validate_planning(planning);
    CHECK_FALSE(any_contains(r.warnings, "not convex"));
  }
  SUBCASE("scoped to segment_at_start: no convexity warning")
  {
    planning.options.model_options.seepage_mode = "segment_at_start";
    planning.options.model_options.seepage_mode_reservoirs =
        std::vector<SingleId> {
            Name {"rsv"},
        };
    const auto r = validate_planning(planning);
    CHECK_FALSE(any_contains(r.warnings, "not convex"));
  }
}

TEST_CASE("ReservoirSeepageLP hidden vmin from a negative constant")  // NOLINT
{
  // q_filt = −2 + 0.01·efin ≥ 0  →  efin ≥ 200 hm³ although emin = 0.
  // The hydro unit wants every drop of water (free vs 100 $/MWh), so the
  // only thing that keeps efin up is the seepage row.

  SUBCASE("a well-defined line lets the reservoir drain")
  {
    const auto name = unique_name("filt_ok");
    // Warnings only: the live DEBUG lines name every element.
    const gtopt::test::LogCapture logs {std::size_t {1} << 16U,
                                        spdlog::level::warn};
    const auto efin =
        solve_efin(drain_system(name, 0.01, 0.0), options_with({}));
    CHECK(efin == doctest::Approx(0.0).epsilon(1e-6));
    CHECK_FALSE(logs.contains(name));
  }

  SUBCASE("check off: the floor is there, silently")
  {
    const auto name = unique_name("filt_off");
    // Warnings only: the live DEBUG lines name every element.
    const gtopt::test::LogCapture logs {std::size_t {1} << 16U,
                                        spdlog::level::warn};
    const auto efin = solve_efin(drain_system(name, 0.01, -2.0),
                                 options_with(SeepageCheckMode::off));
    CHECK(efin == doctest::Approx(200.0));
    CHECK_FALSE(logs.contains(name));
  }

  SUBCASE("check warn (default): same LP plus a warning")
  {
    const auto name = unique_name("filt_warn");
    const gtopt::test::LogCapture logs;
    const auto efin =
        solve_efin(drain_system(name, 0.01, -2.0), options_with({}));
    CHECK(efin == doctest::Approx(200.0));
    CHECK(logs.contains(name));
    CHECK(logs.contains("hidden volume floor"));
    CHECK(logs.contains("efin ≥ 200 hm³"));
  }

  SUBCASE("check strict: an LP build error")
  {
    const auto name = unique_name("filt_strict");
    const auto err = build_error_text(drain_system(name, 0.01, -2.0),
                                      options_with(SeepageCheckMode::strict));
    CHECK(err.contains("Invalid seepage line"));
    CHECK(err.contains("hidden volume floor"));
  }

  SUBCASE("empty band: an error even under warn")
  {
    const auto name = unique_name("filt_empty");
    const auto err =
        build_error_text(drain_system(name, 0.01, -20.0), options_with({}));
    CHECK(err.contains("Invalid seepage line"));
    CHECK(err.contains("no feasible volume"));
    // ... but `off` keeps the old behaviour (builds; LP infeasible).
    CHECK(build_error_text(drain_system(name, 0.01, -20.0),
                           options_with(SeepageCheckMode::off))
              .empty());
  }

  SUBCASE("finite seepage fmax: hidden vmax warning")
  {
    const auto name = unique_name("filt_vmax");
    const gtopt::test::LogCapture logs;
    // q = 1 + 0.01·efin ≤ 6  →  efin ≤ 500 hm³ although emax = 1000.
    std::ignore = build_error_text(
        drain_system(name, 0.01, 1.0, {}, OptTBRealFieldSched {6.0}),
        options_with({}));
    CHECK(logs.contains(name));
    CHECK(logs.contains("hidden volume ceiling"));
  }

  SUBCASE("negative slope warning")
  {
    const auto name = unique_name("filt_negslope");
    const gtopt::test::LogCapture logs;
    CHECK(build_error_text(drain_system(name, -0.001, 5.0), options_with({}))
              .empty());
    CHECK(logs.contains("negative slope"));
  }

  SUBCASE("segments: drawdown floor of the selected segment")
  {
    // seepage_mode = segment_at_start (PLP form): eini = 500 selects
    // segment 1: q = −4 + 0.02·V → efin ≥ 200.
    const auto name = unique_name("filt_seg");
    const gtopt::test::LogCapture logs;
    const auto efin =
        solve_efin(drain_system(name,
                                0.0,
                                0.0,
                                {
                                    {
                                        .volume = 0.0,
                                        .slope = 0.0,
                                        .constant = 0.0,
                                    },
                                    {
                                        .volume = 200.0,
                                        .slope = 0.02,
                                        .constant = -4.0,
                                    },
                                }),
                   options_with({}, OptName {"segment_at_start"}));
    CHECK(efin == doctest::Approx(200.0));
    CHECK(logs.contains(name));
    CHECK(logs.contains("segment 1"));
    CHECK(logs.contains("efin ≥ 200 hm³"));
  }

  SUBCASE("segments under max_of_lines (default): no floor, no warning")
  {
    const auto name = unique_name("filt_seg_max");
    const gtopt::test::LogCapture logs;
    const auto efin = solve_efin(drain_system(name,
                                              0.0,
                                              0.0,
                                              {
                                                  {
                                                      .volume = 0.0,
                                                      .slope = 0.0,
                                                      .constant = 0.0,
                                                  },
                                                  {
                                                      .volume = 200.0,
                                                      .slope = 0.02,
                                                      .constant = -4.0,
                                                  },
                                              }),
                                 options_with({}));
    CHECK(efin == doctest::Approx(0.0).epsilon(1e-6));
    CHECK_FALSE(logs.contains("hidden volume floor"));
  }

  SUBCASE("segments under max_of_lines: finite fmax caps every line")
  {
    // q >= 0.02·V − 4 and q <= 6  →  efin <= 500 hm³ < emax = 1000.
    const auto name = unique_name("filt_seg_max_vmax");
    const gtopt::test::LogCapture logs;
    std::ignore = build_error_text(
        drain_system(name,
                     0.0,
                     0.0,
                     {
                         {.volume = 0.0, .slope = 0.0, .constant = 0.0},
                         {.volume = 200.0, .slope = 0.02, .constant = -4.0},
                     },
                     OptTBRealFieldSched {6.0}),
        options_with({}));
    CHECK(logs.contains(name));
    CHECK(logs.contains("hidden volume ceiling"));
  }
}
