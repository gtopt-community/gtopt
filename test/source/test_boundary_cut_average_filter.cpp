// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// FutureCost `mode = average` (the NEWAVE / DECOMP average cut) and
// `cut_filter = dominated` (drop the cuts dominated over the terminal state
// box).  Both live in the ONE boundary-cut loader (`load_boundary_cuts_csv`)
// that SDDPMethod and MonolithicMethod share, so the last test loads the
// same file under both methods and checks the same installed cut set.
//
// Cut files hold optimality cuts at UNIT probability: a cut
// `f(x) = rhs + coeff·x` is installed as `α − p_s·coeff·x ≥ p_s·rhs`.

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/boundary_cut_reduce.hpp>
#include <gtopt/future_cost.hpp>
#include <gtopt/future_cost_lp.hpp>
#include <gtopt/json/json_future_cost.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/solver_options.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

void bcaf_write(const std::filesystem::path& path, std::string_view body)
{
  std::ofstream ofs(path);
  ofs << body;
}

/// One installed optimality cut: physical row lower bound and the state
/// coefficient (the row's non-α entry; `−p_s·coeff`).
struct BcafCut
{
  double lowb {0.0};
  double coeff {0.0};
};

/// The boundary cuts installed on the single α of (@p si, last phase),
/// sorted by (lowb, coeff).
[[nodiscard]] std::vector<BcafCut> bcaf_installed(const PlanningLP& planning_lp,
                                                  SceneIndex si)
{
  const auto& sim = planning_lp.simulation();
  const auto last = sim.last_phase_index();
  const auto* asv = find_alpha_state_var(sim, si, last);
  REQUIRE(asv != nullptr);
  const auto alpha_col = asv->col();
  const auto& li = planning_lp.system(si, last).linear_interface();
  std::vector<BcafCut> out;
  for (const auto& row : li.active_cuts()) {
    if (!row.cmap.contains(alpha_col)) {
      continue;
    }
    double coeff = 0.0;
    for (const auto& [col, v] : row.cmap) {
      if (col != alpha_col) {
        coeff += v;
      }
    }
    out.push_back(BcafCut {
        .lowb = row.lowb,
        .coeff = coeff,
    });
  }
  std::ranges::sort(
      out,
      [](const BcafCut& a, const BcafCut& b)
      { return a.lowb != b.lowb ? a.lowb < b.lowb : a.coeff < b.coeff; });
  return out;
}

void bcaf_check_same(const std::vector<BcafCut>& a,
                     const std::vector<BcafCut>& b)
{
  REQUIRE(a.size() == b.size());
  for (std::size_t i = 0; i < a.size(); ++i) {
    CAPTURE(i);
    CHECK(a[i].lowb == doctest::Approx(b[i].lowb).epsilon(1e-9));
    CHECK(a[i].coeff == doctest::Approx(b[i].coeff).epsilon(1e-9));
  }
}

[[nodiscard]] FutureCost bcaf_future_cost(const std::filesystem::path& path,
                                          BoundaryCutsMode mode,
                                          BoundaryCutFilter filter)
{
  return FutureCost {
      .uid = Uid {1},
      .name = "fcf",
      .cuts_file = path.string(),
      .mean_shift = false,
      .mode = mode,
      .cut_filter = filter,
  };
}

struct BcafMono
{
  double obj {0.0};
  std::size_t num_cuts {0};
  std::vector<BcafCut> cuts;
};

/// Monolithic solve of @p planning with an optional FutureCost element.
[[nodiscard]] BcafMono bcaf_mono(Planning planning,
                                 const std::optional<FutureCost>& fc,
                                 bool read_single_alpha = true)
{
  if (fc.has_value()) {
    planning.system.future_cost_array = {
        *fc,
    };
  }
  PlanningLP planning_lp(std::move(planning));
  MonolithicMethod solver;
  auto result = solver.solve(planning_lp, {});
  REQUIRE(result.has_value());
  const auto last = planning_lp.simulation().last_phase_index();
  const auto& li =
      planning_lp.system(first_scene_index(), last).linear_interface();
  BcafMono out {
      .obj = li.get_obj_value(),
      .num_cuts = li.active_cuts().size(),
      .cuts = {},
  };
  if (fc.has_value() && read_single_alpha) {
    out.cuts = bcaf_installed(planning_lp, first_scene_index());
  }
  return out;
}

/// 3 planes (5, 7, 9) × 3 iterations with slopes on rsv1 ∈ [0, 500]:
/// plane 5 it2 is parallel-below it1, plane 7 it2 copies it1.
constexpr std::string_view bcaf_slope_file =
    "iteration,scene,rhs,rsv1\n"
    "1,5,5000,-10\n"
    "2,5,4000,-10\n"
    "3,5,6000,-14\n"
    "1,7,3000,-5\n"
    "2,7,3000,-5\n"
    "3,7,4500,-9\n"
    "1,9,7000,-12\n"
    "2,9,2000,-1\n"
    "3,9,6500,-11\n";

}  // namespace

// ─── average_boundary_cuts (pure) ──────────────────────────────────────────

TEST_CASE("average_boundary_cuts — equal-weight cut per complete iteration")
{
  // Rows deliberately out of order; iteration 3 misses plane 9 and
  // iteration 4 holds plane 5 twice — both are skipped.
  const std::vector<BoundaryCutRow> rows = {
      {
          .iteration = 2,
          .plane = 9,
          .rhs = 1200.0,
          .coeffs =
              {
                  -5.0,
                  0.0,
              },
      },
      {
          .iteration = 1,
          .plane = 5,
          .rhs = 600.0,
          .coeffs =
              {
                  -1.0,
                  2.0,
              },
      },
      {
          .iteration = 3,
          .plane = 5,
          .rhs = 9000.0,
          .coeffs =
              {
                  0.0,
                  0.0,
              },
      },
      {
          .iteration = 1,
          .plane = 7,
          .rhs = 900.0,
          .coeffs =
              {
                  -4.0,
                  0.0,
              },
      },
      {
          .iteration = 2,
          .plane = 5,
          .rhs = 1800.0,
          .coeffs =
              {
                  -2.0,
                  0.0,
              },
      },
      {
          .iteration = 1,
          .plane = 9,
          .rhs = 2400.0,
          .coeffs =
              {
                  -7.0,
                  1.0,
              },
      },
      {
          .iteration = 4,
          .plane = 5,
          .rhs = 1.0,
          .coeffs =
              {
                  0.0,
                  0.0,
              },
      },
      {
          .iteration = 3,
          .plane = 7,
          .rhs = 9000.0,
          .coeffs =
              {
                  0.0,
                  0.0,
              },
      },
      {
          .iteration = 2,
          .plane = 7,
          .rhs = 300.0,
          .coeffs =
              {
                  -2.0,
                  3.0,
              },
      },
      {
          .iteration = 4,
          .plane = 5,
          .rhs = 2.0,
          .coeffs =
              {
                  0.0,
                  0.0,
              },
      },
      {
          .iteration = 4,
          .plane = 7,
          .rhs = 3.0,
          .coeffs =
              {
                  0.0,
                  0.0,
              },
      },
  };
  const auto avg = average_boundary_cuts(rows);
  CHECK(avg.num_planes == 3);
  REQUIRE(avg.cuts.size() == 2);
  CHECK(avg.skipped_iterations
        == std::vector<int> {
            3,
            4,
        });

  CHECK(avg.cuts[0].iteration == 1);
  CHECK(avg.cuts[0].rhs == doctest::Approx(1300.0));
  REQUIRE(avg.cuts[0].coeffs.size() == 2);
  CHECK(avg.cuts[0].coeffs[0] == doctest::Approx(-4.0));
  CHECK(avg.cuts[0].coeffs[1] == doctest::Approx(1.0));

  CHECK(avg.cuts[1].iteration == 2);
  CHECK(avg.cuts[1].rhs == doctest::Approx(1100.0));
  REQUIRE(avg.cuts[1].coeffs.size() == 2);
  CHECK(avg.cuts[1].coeffs[0] == doctest::Approx(-3.0));
  CHECK(avg.cuts[1].coeffs[1] == doctest::Approx(1.0));
}

TEST_CASE("average_boundary_cuts — no complete iteration gives no cut")
{
  const std::vector<BoundaryCutRow> rows = {
      {
          .iteration = 1,
          .plane = 1,
          .rhs = 1.0,
          .coeffs =
              {
                  0.0,
              },
      },
      {
          .iteration = 2,
          .plane = 2,
          .rhs = 2.0,
          .coeffs =
              {
                  0.0,
              },
      },
  };
  const auto avg = average_boundary_cuts(rows);
  CHECK(avg.num_planes == 2);
  CHECK(avg.cuts.empty());
  CHECK(avg.skipped_iterations
        == std::vector<int> {
            1,
            2,
        });
}

// ─── filter_dominated_cuts (pure) ──────────────────────────────────────────

TEST_CASE("filter_dominated_cuts — exact dominance over the state box")
{
  const SolverOptions opts {};
  constexpr double inf = std::numeric_limits<double>::infinity();
  const StateBox box01 {
      .low =
          {
              0.0,
          },
      .upp =
          {
              10.0,
          },
  };

  SUBCASE("dominated by the max of two cuts, not by either one")
  {
    // max(x, 10 − x) ≥ 5 on [0, 10] while f3 = 4.5: below the envelope
    // everywhere, yet above x near 0 and above 10 − x near 10.
    const std::vector<BoundaryCutRow> cuts = {
        {
            .rhs = 0.0,
            .coeffs =
                {
                    1.0,
                },
        },
        {
            .rhs = 10.0,
            .coeffs =
                {
                    -1.0,
                },
        },
        {
            .rhs = 4.5,
            .coeffs =
                {
                    0.0,
                },
        },
    };
    const auto res = filter_dominated_cuts(cuts, box01, "", opts);
    CHECK(res.keep
          == std::vector<std::size_t> {
              0,
              1,
          });
    CHECK(res.stats.dominated == 1);
    CHECK(res.stats.duplicates == 0);
    CHECK(res.stats.kept == 2);
    CHECK(res.stats.lp_solves == 1);  // neither screen settles it
  }

  SUBCASE("a cut above the envelope somewhere is kept")
  {
    // f3 = 10.5 − 1.2x: below the envelope at the midpoint (4.5 < 5) but
    // above it at x = 0 (10.5 > 10) — the LP finds t* = 0.5 > 0.
    const std::vector<BoundaryCutRow> cuts = {
        {
            .rhs = 0.0,
            .coeffs =
                {
                    1.0,
                },
        },
        {
            .rhs = 10.0,
            .coeffs =
                {
                    -1.0,
                },
        },
        {
            .rhs = 10.5,
            .coeffs =
                {
                    -1.2,
                },
        },
    };
    const auto res = filter_dominated_cuts(cuts, box01, "", opts);
    CHECK(res.keep
          == std::vector<std::size_t> {
              0,
              1,
              2,
          });
    CHECK(res.stats.dominated == 0);
    CHECK(res.stats.lp_solves == 1);
  }

  SUBCASE("a cut dominated by a single cut is removed without an LP")
  {
    const std::vector<BoundaryCutRow> cuts = {
        {
            .rhs = 10.0,
            .coeffs =
                {
                    -1.0,
                },
        },
        {
            .rhs = 8.0,
            .coeffs =
                {
                    -1.0,
                },
        },
    };
    const auto res = filter_dominated_cuts(cuts, box01, "", opts);
    CHECK(res.keep
          == std::vector<std::size_t> {
              0,
          });
    CHECK(res.stats.dominated == 1);
    CHECK(res.stats.lp_solves == 0);
  }

  SUBCASE("exact and roundoff copies keep one representative")
  {
    const std::vector<BoundaryCutRow> cuts = {
        {
            .rhs = 0.0,
            .coeffs =
                {
                    1.0,
                },
        },
        {
            .rhs = 0.0,
            .coeffs =
                {
                    1.0,
                },
        },
        {
            .rhs = 1e-14,
            .coeffs =
                {
                    1.0,
                },
        },
        {
            .rhs = 10.0,
            .coeffs =
                {
                    -1.0,
                },
        },
    };
    const auto res = filter_dominated_cuts(cuts, box01, "", opts);
    CHECK(res.keep
          == std::vector<std::size_t> {
              0,
              3,
          });
    CHECK(res.stats.duplicates == 2);
    CHECK(res.stats.dominated == 0);
    CHECK(res.stats.kept == 2);
  }

  SUBCASE("an unbounded LP on an infinite bound keeps the cut")
  {
    // On [0, ∞) f3 = 2x rises above both others: the LP is unbounded.
    const StateBox half {
        .low =
            {
                0.0,
            },
        .upp =
            {
                inf,
            },
    };
    const std::vector<BoundaryCutRow> cuts = {
        {
            .rhs = 0.0,
            .coeffs =
                {
                    1.0,
                },
        },
        {
            .rhs = 10.0,
            .coeffs =
                {
                    -1.0,
                },
        },
        {
            .rhs = 0.0,
            .coeffs =
                {
                    2.0,
                },
        },
    };
    const auto res = filter_dominated_cuts(cuts, half, "", opts);
    CHECK(std::ranges::contains(res.keep, std::size_t {2}));
    // f0 = x is still dominated by f2 = 2x on [0, ∞) (a bounded LP).
    CHECK(res.keep
          == std::vector<std::size_t> {
              1,
              2,
          });
    CHECK(res.stats.dominated == 1);
  }

  SUBCASE("an infinite bound still removes a cut the LP proves dominated")
  {
    const StateBox half {
        .low =
            {
                0.0,
            },
        .upp =
            {
                inf,
            },
    };
    const std::vector<BoundaryCutRow> cuts = {
        {
            .rhs = 0.0,
            .coeffs =
                {
                    1.0,
                },
        },
        {
            .rhs = 10.0,
            .coeffs =
                {
                    -1.0,
                },
        },
        {
            .rhs = 4.5,
            .coeffs =
                {
                    0.0,
                },
        },
    };
    const auto res = filter_dominated_cuts(cuts, half, "", opts);
    CHECK(res.keep
          == std::vector<std::size_t> {
              0,
              1,
          });
    CHECK(res.stats.dominated == 1);
  }

  SUBCASE("a single cut and an empty set are kept as they are")
  {
    const std::vector<BoundaryCutRow> one = {
        {
            .rhs = 1.0,
            .coeffs =
                {
                    1.0,
                },
        },
    };
    CHECK(filter_dominated_cuts(one, box01, "", opts).keep
          == std::vector<std::size_t> {
              0,
          });
    CHECK(filter_dominated_cuts({}, box01, "", opts).keep.empty());
  }
}

// ─── Options plumbing ──────────────────────────────────────────────────────

TEST_CASE("FutureCost mode=average / cut_filter JSON and layout check")
{
  constexpr std::string_view js = R"({
    "uid": 1,
    "name": "fcf",
    "cuts_file": "cuts.csv",
    "mode": "average",
    "cut_filter": "dominated"
  })";
  const auto fc = daw::json::from_json<FutureCost>(js);
  CHECK(fc.mode.value_or(BoundaryCutsMode::noload)
        == BoundaryCutsMode::average);
  CHECK(fc.cut_filter.value_or(BoundaryCutFilter::none)
        == BoundaryCutFilter::dominated);
  const auto round = daw::json::from_json<FutureCost>(daw::json::to_json(fc));
  CHECK(round.cut_filter.value_or(BoundaryCutFilter::none)
        == BoundaryCutFilter::dominated);

  // `average` defaults to the shared (single α) layout, like `combined`.
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  apply_future_cost_config(fc, opts);
  CHECK(opts.boundary_cuts_mode == BoundaryCutsMode::average);
  CHECK(opts.boundary_cut_sharing == BoundaryCutSharingMode::shared);
  CHECK(opts.boundary_cut_filter == BoundaryCutFilter::dominated);

  CHECK(check_boundary_cut_layout(BoundaryCutsMode::average,
                                  BoundaryCutSharingMode::shared)
            .has_value());
  CHECK_FALSE(check_boundary_cut_layout(BoundaryCutsMode::average,
                                        BoundaryCutSharingMode::multicut)
                  .has_value());
  CHECK_FALSE(check_boundary_cut_layout(BoundaryCutsMode::phi_expectation,
                                        BoundaryCutSharingMode::multicut)
                  .has_value());
  CHECK(check_boundary_cut_layout(BoundaryCutsMode::combined,
                                  BoundaryCutSharingMode::multicut)
            .has_value());
}

// ─── Loader: average ───────────────────────────────────────────────────────

TEST_CASE("boundary_cuts_mode=average — loader installs p_s-weighted averages")
{
  // 3 planes × 2 complete iterations + iteration 3 without plane 9.
  //   it1: rhs (600 + 900 + 2400)/3 = 1300, coeff (−1 − 4 − 7)/3 = −4
  //   it2: rhs (1800 + 300 + 1200)/3 = 1100, coeff (−2 − 2 − 5)/3 = −3
  const auto raw = gtopt::test::unique_test_path("bc_avg_raw.csv");
  bcaf_write(raw,
             "iteration,scene,rhs,rsv1\n"
             "1,5,600,-1\n"
             "1,7,900,-4\n"
             "1,9,2400,-7\n"
             "2,5,1800,-2\n"
             "2,7,300,-2\n"
             "2,9,1200,-5\n"
             "3,5,5000,-1\n"
             "3,7,5000,-1\n");
  const auto pre = gtopt::test::unique_test_path("bc_avg_pre.csv");
  bcaf_write(pre,
             "iteration,scene,rhs,rsv1\n"
             "1,1,1300,-4\n"
             "2,1,1100,-3\n");

  const auto load = [](const std::filesystem::path& file, BoundaryCutsMode mode)
  {
    auto planning = make_2scene_3phase_hydro_planning(/*prob1=*/0.7,
                                                      /*prob2=*/0.3);
    planning.options.sddp_options.low_memory_mode = LowMemoryMode::off;
    auto planning_lp = std::make_unique<PlanningLP>(std::move(planning));
    for (const auto si : iota_range<SceneIndex>(0, 2)) {
      register_alpha_variables(*planning_lp,
                               si,
                               1.0,
                               CutSharingMode::none,
                               BoundaryCutSharingMode::shared);
    }
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.boundary_cuts_mode = mode;
    opts.boundary_cut_sharing = BoundaryCutSharingMode::shared;
    opts.boundary_cuts_mean_shift = false;
    const LabelMaker label_maker {LpNamesLevel::none};
    auto states = make_default_scene_phase_states(*planning_lp);
    const auto result = load_boundary_cuts_csv(
        *planning_lp, file.string(), opts, label_maker, states);
    REQUIRE(result.has_value());
    CHECK(result->count == 2);
    return planning_lp;
  };

  const auto avg_lp = load(raw, BoundaryCutsMode::average);
  const auto comb_lp = load(pre, BoundaryCutsMode::combined);

  const std::vector<double> probs = {
      0.7,
      0.3,
  };
  for (const auto si : iota_range<SceneIndex>(0, 2)) {
    const auto scene_pos = to_size(si);
    CAPTURE(scene_pos);
    const double p = probs[scene_pos];
    const auto cuts = bcaf_installed(*avg_lp, si);
    REQUIRE(cuts.size() == 2);
    // Sorted by lowb: it2 (1100) first.
    CHECK(cuts[0].lowb == doctest::Approx(p * 1100.0));
    CHECK(cuts[0].coeff == doctest::Approx(p * 3.0));
    CHECK(cuts[1].lowb == doctest::Approx(p * 1300.0));
    CHECK(cuts[1].coeff == doctest::Approx(p * 4.0));
    // Same rows as `combined` over the pre-averaged file.
    bcaf_check_same(cuts, bcaf_installed(*comb_lp, si));
  }

  gtopt::test::remove_test_path(raw);
  gtopt::test::remove_test_path(pre);
}

TEST_CASE("boundary_cuts_mode=average — monolithic objective is max of means")
{
  // State-independent cuts: the averaged cuts are 1300 (it1) and 1100
  // (it2); iteration 3 misses plane 9 and is skipped (its 2-plane mean,
  // 3000, would dominate otherwise).  FCF = max(1300, 1100) = 1300,
  // against E_j[max_j] = (3000 + 3000 + 2400)/3 = 2800 for phi_expectation
  // (each plane keeps every one of its cuts, iteration 3's included).
  const auto file = gtopt::test::unique_test_path("bc_avg_obj.csv");
  bcaf_write(file,
             "iteration,scene,rhs,rsv1\n"
             "1,5,600,0\n"
             "1,7,900,0\n"
             "1,9,2400,0\n"
             "2,5,1800,0\n"
             "2,7,300,0\n"
             "2,9,1200,0\n"
             "3,5,3000,0\n"
             "3,7,3000,0\n");
  const auto base = bcaf_mono(make_3phase_hydro_planning(), std::nullopt);
  const auto avg =
      bcaf_mono(make_3phase_hydro_planning(),
                bcaf_future_cost(
                    file, BoundaryCutsMode::average, BoundaryCutFilter::none));
  CHECK(avg.obj - base.obj == doctest::Approx(1300.0).epsilon(1e-6));
  const auto phi = bcaf_mono(
      make_3phase_hydro_planning(),
      bcaf_future_cost(
          file, BoundaryCutsMode::phi_expectation, BoundaryCutFilter::none),
      /*read_single_alpha=*/false);
  CHECK(phi.obj - base.obj == doctest::Approx(2800.0).epsilon(1e-6));
  gtopt::test::remove_test_path(file);
}

// ─── Loader: cut_filter = dominated ────────────────────────────────────────

TEST_CASE("cut_filter=dominated — same objective, fewer cuts, every mode")
{
  const auto file = gtopt::test::unique_test_path("bc_filter_obj.csv");
  bcaf_write(file, bcaf_slope_file);

  for (const auto mode :
       {
           BoundaryCutsMode::phi_expectation,
           BoundaryCutsMode::average,
           BoundaryCutsMode::combined,
       })
  {
    const auto mode_name = enum_name(mode);
    CAPTURE(mode_name);
    const bool single_alpha = mode != BoundaryCutsMode::phi_expectation;
    const auto plain =
        bcaf_mono(make_3phase_hydro_planning(),
                  bcaf_future_cost(file, mode, BoundaryCutFilter::none),
                  single_alpha);
    const auto filtered =
        bcaf_mono(make_3phase_hydro_planning(),
                  bcaf_future_cost(file, mode, BoundaryCutFilter::dominated),
                  single_alpha);
    CHECK(filtered.obj == doctest::Approx(plain.obj).epsilon(1e-9));
    CHECK(filtered.num_cuts < plain.num_cuts);
    CHECK(filtered.num_cuts >= 1);
  }
  gtopt::test::remove_test_path(file);
}

// ─── One loader for SDDP and monolithic ────────────────────────────────────

TEST_CASE(
    "average + dominated — SDDP terminal phase and monolithic install the "
    "same cuts")
{
  // rsv1 ∈ [0, 100].  Averaged cuts (iteration 4 lacks planes 7 and 9):
  //   it1: rhs 280/3, coeff −1       → kept
  //   it2: rhs  90/3, coeff −0.5     → below it1 on [0, 100]: dominated
  //   it3: rhs 370/3, coeff −4.6/3   → kept
  const auto file = gtopt::test::unique_test_path("bc_avg_sddp_mono.csv");
  bcaf_write(file,
             "iteration,scene,rhs,rsv1\n"
             "1,5,100,-1\n"
             "2,5,80,-1\n"
             "3,5,150,-2\n"
             "1,7,60,-0.5\n"
             "2,7,60,-0.5\n"
             "3,7,90,-1\n"
             "1,9,120,-1.5\n"
             "2,9,-50,0\n"
             "3,9,130,-1.6\n"
             "4,5,500,0\n");
  const auto fc = bcaf_future_cost(
      file, BoundaryCutsMode::average, BoundaryCutFilter::dominated);

  std::vector<BcafCut> sddp_cuts;
  {
    auto planning = make_2phase_linear_planning();
    planning.options.method = MethodType::sddp;
    planning.options.sddp_options.low_memory_mode = LowMemoryMode::off;
    planning.system.future_cost_array = {
        fc,
    };
    PlanningLP planning_lp(std::move(planning));
    SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
    sddp_opts.max_iterations = 1;
    sddp_opts.enable_api = false;
    SDDPMethod sddp(planning_lp, sddp_opts);
    REQUIRE(sddp.ensure_initialized().has_value());
    sddp_cuts = bcaf_installed(planning_lp, first_scene_index());
  }
  const auto mono = bcaf_mono(make_2phase_linear_planning(), fc);

  REQUIRE(sddp_cuts.size() == 2);
  CHECK(sddp_cuts[0].lowb == doctest::Approx(280.0 / 3.0));
  CHECK(sddp_cuts[0].coeff == doctest::Approx(1.0));
  CHECK(sddp_cuts[1].lowb == doctest::Approx(370.0 / 3.0));
  CHECK(sddp_cuts[1].coeff == doctest::Approx(4.6 / 3.0));
  bcaf_check_same(sddp_cuts, mono.cuts);
  gtopt::test::remove_test_path(file);
}
