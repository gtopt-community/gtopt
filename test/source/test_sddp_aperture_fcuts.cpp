// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_fcuts.cpp
 * @brief     Aperture feasibility cuts (`aperture_infeasibility`)
 * @date      2026-11-28
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * instead of only dropping a proven-infeasible backward
 * aperture (and renormalising the expected cut), build a Benders
 * feasibility cut from an elastic clone of the aperture LP at phase s and
 * install it on phase s-1 at the iteration boundary.
 *
 * Coverage:
 *  1. Option plumbing: enum names/aliases, JSON, merge, PlanningOptionsLP
 *     accessors, runtime defaults, cascade per-level overrides.
 *  2. Cut validity of `build_aperture_feasibility_cut` on small aperture
 *     LPs with a known feasible state set: the cut removes the trial, keeps
 *     EVERY state the aperture LP accepts (brute-force grid), is invariant
 *     to the slack penalty (no cost / cost_factor folding), and is not
 *     produced when the trial is feasible or the infeasibility is not
 *     rooted in the state.
 *  3. SDDP on the hard-efin 4-aperture fixture: `drop` keeps the
 *     1.2.0 behaviour; `feasibility_cut` converges with no aperture
 *     dropped in the last iteration (sync and async); cuts staged in
 *     iteration k are absent from iteration k's backward pass and present
 *     at the start of iteration k+1; sharing installs each cut on every
 *     scene and the shared run converges to the same bounds.
 */

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/cascade_method.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/state_variable.hpp>

#include "log_capture.hpp"
#include "require_value.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

// ─── 1. Option plumbing ─────────────────────────────────────────────────────

TEST_CASE("ApertureInfeasibilityMode - names, aliases, default")  // NOLINT
{
  CHECK(enum_name(ApertureInfeasibilityMode::drop) == "drop");
  CHECK(enum_name(ApertureInfeasibilityMode::feasibility_cut)
        == "feasibility_cut");
  CHECK(enum_from_name<ApertureInfeasibilityMode>("drop")
        == ApertureInfeasibilityMode::drop);
  CHECK(enum_from_name<ApertureInfeasibilityMode>("feasibility_cut")
        == ApertureInfeasibilityMode::feasibility_cut);
  CHECK(enum_from_name<ApertureInfeasibilityMode>("fcut")
        == ApertureInfeasibilityMode::feasibility_cut);
  CHECK_FALSE(enum_from_name<ApertureInfeasibilityMode>("rescale").has_value());
  CHECK(default_aperture_infeasibility_mode
        == ApertureInfeasibilityMode::feasibility_cut);

  // Feasibility cuts are the runtime default; `drop` stays selectable.
  const SDDPOptions runtime {};
  CHECK(runtime.aperture_infeasibility
        == ApertureInfeasibilityMode::feasibility_cut);
  // L-shaped rule from the first infeasibility (was 2 before 2026-12:
  // the soft window installed renormalised, possibly invalid cuts).
  CHECK(default_aperture_fcut_after_drops == 0);
  CHECK(runtime.aperture_fcut_after_drops == 0);
  CHECK(default_aperture_drop_weighting == ApertureDropWeighting::lower_bound);
  CHECK(runtime.aperture_drop_weighting == ApertureDropWeighting::lower_bound);
  CHECK_FALSE(runtime.aperture_fcut_sharing);
}

TEST_CASE("SddpOptions - aperture_infeasibility JSON and merge")  // NOLINT
{
  SUBCASE("parse")
  {
    const auto opts = daw::json::from_json<SddpOptions>(std::string_view {
        R"({"aperture_infeasibility": "fcut", "aperture_fcut_sharing": true})",
    });
    CHECK(opts.aperture_infeasibility
          == ApertureInfeasibilityMode::feasibility_cut);
    CHECK(opts.aperture_fcut_sharing.value_or(false));
  }
  SUBCASE("absent stays unset")
  {
    const auto opts =
        daw::json::from_json<SddpOptions>(std::string_view {"{}"});
    CHECK_FALSE(opts.aperture_infeasibility.has_value());
    CHECK_FALSE(opts.aperture_fcut_sharing.has_value());
  }
  SUBCASE("unknown name is rejected")
  {
    CHECK_THROWS((void)daw::json::from_json<SddpOptions>(
        std::string_view {R"({"aperture_infeasibility": "rescale"})"}));
  }
  SUBCASE("merge: overlay wins, unset keeps the base")
  {
    SddpOptions base {};
    SddpOptions overlay {};
    overlay.aperture_infeasibility = ApertureInfeasibilityMode::feasibility_cut;
    overlay.aperture_fcut_sharing = true;
    base.merge(std::move(overlay));
    CHECK(base.aperture_infeasibility
          == ApertureInfeasibilityMode::feasibility_cut);
    CHECK(base.aperture_fcut_sharing.value_or(false));

    base.merge(SddpOptions {});
    CHECK(base.aperture_infeasibility
          == ApertureInfeasibilityMode::feasibility_cut);
    CHECK(base.aperture_fcut_sharing.value_or(false));
  }
}

TEST_CASE(  // NOLINT
    "PlanningOptionsLP - aperture_infeasibility accessors")
{
  SUBCASE("defaults")
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    const PlanningLP plp(std::move(planning));
    CHECK(plp.options().sddp_aperture_infeasibility()
          == ApertureInfeasibilityMode::feasibility_cut);
    CHECK_FALSE(plp.options().sddp_aperture_fcut_sharing());
  }
  SUBCASE("explicit drop")
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.options.sddp_options.aperture_infeasibility =
        ApertureInfeasibilityMode::drop;
    const PlanningLP plp(std::move(planning));
    CHECK(plp.options().sddp_aperture_infeasibility()
          == ApertureInfeasibilityMode::drop);
  }
  SUBCASE("explicit")
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.options.sddp_options.aperture_infeasibility =
        ApertureInfeasibilityMode::feasibility_cut;
    planning.options.sddp_options.aperture_fcut_sharing = true;
    const PlanningLP plp(std::move(planning));
    CHECK(plp.options().sddp_aperture_infeasibility()
          == ApertureInfeasibilityMode::feasibility_cut);
    CHECK(plp.options().sddp_aperture_fcut_sharing());
  }
}

namespace
{

class FcutTestableCascade : public CascadePlanningMethod
{
public:
  using CascadePlanningMethod::CascadePlanningMethod;

  [[nodiscard]] auto level_opts(
      const std::optional<CascadeLevelMethod>& level) const -> SDDPOptions
  {
    return build_level_sddp_opts(level, -1);
  }
};

}  // namespace

TEST_CASE(  // NOLINT
    "Cascade - per-level aperture_infeasibility / aperture_fcut_sharing")
{
  SDDPOptions base = gtopt::test::engine_sddp_options();
  base.aperture_infeasibility = ApertureInfeasibilityMode::drop;
  base.aperture_fcut_sharing = false;
  const FcutTestableCascade cascade(std::move(base), CascadeOptions {});

  SUBCASE("level override wins")
  {
    CascadeLevelMethod level;
    level.aperture_infeasibility = OptName {"feasibility_cut"};
    level.aperture_fcut_sharing = OptBool {true};
    const auto opts = cascade.level_opts(level);
    CHECK(opts.aperture_infeasibility
          == ApertureInfeasibilityMode::feasibility_cut);
    CHECK(opts.aperture_fcut_sharing);
  }
  SUBCASE("alias accepted")
  {
    CascadeLevelMethod level;
    level.aperture_infeasibility = OptName {"fcut"};
    CHECK(cascade.level_opts(level).aperture_infeasibility
          == ApertureInfeasibilityMode::feasibility_cut);
  }
  SUBCASE("unset level inherits the base")
  {
    const auto opts = cascade.level_opts(CascadeLevelMethod {});
    CHECK(opts.aperture_infeasibility == ApertureInfeasibilityMode::drop);
    CHECK_FALSE(opts.aperture_fcut_sharing);
    CHECK(cascade.level_opts(std::nullopt).aperture_infeasibility
          == ApertureInfeasibilityMode::drop);
  }
  SUBCASE("CascadeLevelMethod::merge propagates the new fields")
  {
    CascadeLevelMethod a;
    CascadeLevelMethod b;
    b.aperture_infeasibility = OptName {"feasibility_cut"};
    b.aperture_fcut_sharing = OptBool {true};
    a.merge(b);
    CHECK(a.aperture_infeasibility.value_or("") == "feasibility_cut");
    CHECK(a.aperture_fcut_sharing.value_or(false));
  }
  SUBCASE("cascade JSON parses the per-level fields")
  {
    const auto level = daw::json::from_json<CascadeLevelMethod>(
        std::string_view {R"({"aperture_infeasibility": "feasibility_cut",
                              "aperture_fcut_sharing": true})"});
    CHECK(level.aperture_infeasibility.value_or("") == "feasibility_cut");
    CHECK(level.aperture_fcut_sharing.value_or(false));
  }
}

// ─── 2. Cut validity ────────────────────────────────────────────────────────

namespace
{

constexpr double kCutCoeffEps = 1e-8;

using Point = std::vector<std::pair<ColIndex, double>>;

[[nodiscard]] double cut_lhs(const SparseRow& cut, const Point& point)
{
  double lhs = 0.0;
  for (const auto& [col, val] : point) {
    if (const auto it = cut.cmap.find(col); it != cut.cmap.end()) {
      lhs += it->second * val;
    }
  }
  return lhs;
}

[[nodiscard]] bool cuts_off(const SparseRow& cut, const Point& point)
{
  return cut_lhs(cut, point) < cut.lowb - 1e-6;
}

[[nodiscard]] bool keeps(const SparseRow& cut, const Point& point)
{
  return cut_lhs(cut, point) >= cut.lowb - 1e-6;
}

[[nodiscard]] StateVariable make_state_var(ColIndex source_col)
{
  return StateVariable {
      StateVariable::LPKey {
          .scene_index = first_scene_index(),
          .phase_index = PhaseIndex {0},
      },
      source_col,
      /*var_scale=*/1.0,
      LpContext {},
  };
}

/// One-reservoir aperture LP of phase s:
///   vfin = y + f − g,  g ≥ demand,  vfin ≥ efin,  y pinned at the trial.
/// `f` (the aperture inflow) is a fixed column, as `update_aperture` pins
/// it.  Feasible iff y ≥ efin + demand − f.
struct OneReservoirAperture
{
  static constexpr double demand = 30.0;
  static constexpr double efin = 50.0;
  static constexpr ColIndex source {99};  ///< y's column on phase s-1

  LinearInterface li {};
  ColIndex y {unknown_index};
  StateVariable svar {make_state_var(source)};
  std::vector<StateVarLink> links {};

  OneReservoirAperture(double inflow, double trial)
  {
    y = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 200.0,
    });
    const auto f = li.add_col(SparseCol {
        .lowb = inflow,
        .uppb = inflow,
    });
    const auto g = li.add_col(SparseCol {
        .lowb = demand,
        .uppb = 1000.0,
        .cost = 1.0,
    });
    const auto vfin = li.add_col(SparseCol {
        .lowb = efin,
        .uppb = 1000.0,
    });
    SparseRow balance;  // vfin − y − f + g = 0
    balance[vfin] = 1.0;
    balance[y] = -1.0;
    balance[f] = -1.0;
    balance[g] = 1.0;
    balance.lowb = 0.0;
    balance.uppb = 0.0;
    (void)li.add_row(balance);  // NOLINT

    li.set_col(y, 150.0);
    REQUIRE(li.initial_solve().has_value());
    REQUIRE(li.is_optimal());
    li.set_col(y, trial);
    svar.set_col_sol(trial);

    links = {
        {
            .source_col = source,
            .dependent_col = y,
            .target_phase_index = PhaseIndex {1},
            .trial_value = trial,
            .source_low = 0.0,
            .source_upp = 200.0,
            .state_var = &svar,
        },
    };
  }

  /// Whether the aperture LP accepts the incoming state @p value.
  [[nodiscard]] bool feasible_at(double value)
  {
    li.set_col(y, value);
    const auto r = li.resolve(SolverOptions {});
    return r.has_value() && li.is_optimal();
  }
};

/// Two reservoirs sharing one demand:
///   vfin_i = y_i + f_i − g_i,  g1 + g2 ≥ demand,  vfin_i ≥ efin.
/// Feasible iff y_i ≥ efin − f_i (g_i ≥ 0) and
/// y1 + y2 ≥ 2·efin + demand − f1 − f2.
struct TwoReservoirAperture
{
  static constexpr double demand = 60.0;
  static constexpr double efin = 50.0;
  static constexpr ColIndex source1 {99};
  static constexpr ColIndex source2 {100};

  LinearInterface li {};
  ColIndex y1 {unknown_index};
  ColIndex y2 {unknown_index};
  StateVariable sv1 {make_state_var(source1)};
  StateVariable sv2 {make_state_var(source2)};
  std::vector<StateVarLink> links {};

  TwoReservoirAperture(double f1, double f2, double trial1, double trial2)
  {
    y1 = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 200.0,
    });
    y2 = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 200.0,
    });
    std::vector<ColIndex> gs;
    for (const auto& [yc, fv] : {std::pair {y1, f1}, std::pair {y2, f2}}) {
      const auto f = li.add_col(SparseCol {
          .lowb = fv,
          .uppb = fv,
      });
      const auto g = li.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = 1000.0,
          .cost = 1.0,
      });
      const auto vfin = li.add_col(SparseCol {
          .lowb = efin,
          .uppb = 1000.0,
      });
      SparseRow balance;
      balance[vfin] = 1.0;
      balance[yc] = -1.0;
      balance[f] = -1.0;
      balance[g] = 1.0;
      balance.lowb = 0.0;
      balance.uppb = 0.0;
      (void)li.add_row(balance);  // NOLINT
      gs.push_back(g);
    }
    SparseRow dem;  // g1 + g2 ≥ demand
    dem[gs[0]] = 1.0;
    dem[gs[1]] = 1.0;
    dem.lowb = demand;
    dem.uppb = LinearProblem::DblMax;
    (void)li.add_row(dem);  // NOLINT

    li.set_col(y1, 150.0);
    li.set_col(y2, 150.0);
    REQUIRE(li.initial_solve().has_value());
    REQUIRE(li.is_optimal());
    li.set_col(y1, trial1);
    li.set_col(y2, trial2);
    sv1.set_col_sol(trial1);
    sv2.set_col_sol(trial2);

    links = {
        {
            .source_col = source1,
            .dependent_col = y1,
            .target_phase_index = PhaseIndex {1},
            .trial_value = trial1,
            .source_low = 0.0,
            .source_upp = 200.0,
            .state_var = &sv1,
        },
        {
            .source_col = source2,
            .dependent_col = y2,
            .target_phase_index = PhaseIndex {1},
            .trial_value = trial2,
            .source_low = 0.0,
            .source_upp = 200.0,
            .state_var = &sv2,
        },
    };
  }

  [[nodiscard]] bool feasible_at(double v1, double v2)
  {
    li.set_col(y1, v1);
    li.set_col(y2, v2);
    const auto r = li.resolve(SolverOptions {});
    return r.has_value() && li.is_optimal();
  }
};

}  // namespace

TEST_CASE(  // NOLINT
    "build_aperture_feasibility_cut - 1 reservoir: dry aperture cut y >= 70")
{
  // Dry aperture f = 10 at trial y = 40: feasible iff y ≥ 50 + 30 − 10.
  OneReservoirAperture fx {/*inflow=*/10.0, /*trial=*/40.0};
  const auto cut = build_aperture_feasibility_cut(
      fx.li, fx.links, /*elastic_penalty=*/1.0, SolverOptions {}, kCutCoeffEps);
  REQUIRE(cut.has_value());
  const auto& row = test_support::require_value(cut);

  // α-free and on the SOURCE column of phase s-1 (not the dependent one).
  REQUIRE(row.cmap.size() == 1);
  REQUIRE(row.cmap.contains(OneReservoirAperture::source));
  CHECK_FALSE(row.cmap.contains(fx.y));
  const double pi = row.cmap.at(OneReservoirAperture::source);
  CHECK(pi > 0.0);
  CHECK(row.lowb / pi == doctest::Approx(70.0));
  CHECK(row.uppb >= LinearProblem::DblMax);
  CHECK(row.constraint_name == sddp_afcut_constraint_name);
  CHECK(row.class_name == sddp_alpha_class_name);

  CHECK(cuts_off(row, {{OneReservoirAperture::source, 40.0}}));
  CHECK(keeps(row, {{OneReservoirAperture::source, 70.0}}));
  CHECK(keeps(row, {{OneReservoirAperture::source, 200.0}}));

  // The aperture LP itself is not modified by the elastic clone.
  CHECK_FALSE(fx.feasible_at(40.0));
}

TEST_CASE(  // NOLINT
    "build_aperture_feasibility_cut - 1 reservoir: never removes a feasible "
    "state (grid)")
{
  for (const double inflow : {0.0, 10.0, 25.0}) {
    for (const double trial : {0.0, 20.0, 40.0}) {
      CAPTURE(inflow);
      CAPTURE(trial);
      OneReservoirAperture fx {inflow, trial};
      if (fx.feasible_at(trial)) {
        continue;
      }
      fx.li.set_col(fx.y, trial);
      const auto cut = build_aperture_feasibility_cut(
          fx.li, fx.links, 1.0, SolverOptions {}, kCutCoeffEps);
      REQUIRE(cut.has_value());
      const auto& row = test_support::require_value(cut);
      CHECK(cuts_off(row, {{OneReservoirAperture::source, trial}}));
      for (int k = 0; k <= 40; ++k) {
        const double v = 5.0 * k;
        CAPTURE(v);
        if (fx.feasible_at(v)) {
          CHECK(keeps(row, {{OneReservoirAperture::source, v}}));
        }
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "build_aperture_feasibility_cut - 2 reservoirs: valid on the whole grid")
{
  // f1 = f2 = 10: feasible iff y_i ≥ 40 and y1 + y2 ≥ 140.
  for (const auto& [t1, t2] : {std::pair {40.0, 40.0},
                               std::pair {10.0, 150.0},
                               std::pair {150.0, 10.0},
                               std::pair {0.0, 0.0}})
  {
    CAPTURE(t1);
    CAPTURE(t2);
    TwoReservoirAperture fx {10.0, 10.0, t1, t2};
    REQUIRE_FALSE(fx.feasible_at(t1, t2));
    fx.li.set_col(fx.y1, t1);
    fx.li.set_col(fx.y2, t2);
    const auto cut = build_aperture_feasibility_cut(
        fx.li, fx.links, 1.0, SolverOptions {}, kCutCoeffEps);
    REQUIRE(cut.has_value());
    const auto& row = test_support::require_value(cut);
    CHECK(cuts_off(row,
                   {{TwoReservoirAperture::source1, t1},
                    {TwoReservoirAperture::source2, t2}}));
    int n_feasible = 0;
    for (int k1 = 0; k1 <= 20; ++k1) {
      for (int k2 = 0; k2 <= 20; ++k2) {
        const double v1 = 10.0 * k1;
        const double v2 = 10.0 * k2;
        if (!fx.feasible_at(v1, v2)) {
          continue;
        }
        ++n_feasible;
        CAPTURE(v1);
        CAPTURE(v2);
        CHECK(keeps(row,
                    {{TwoReservoirAperture::source1, v1},
                     {TwoReservoirAperture::source2, v2}}));
      }
    }
    CHECK(n_feasible > 0);
  }
}

TEST_CASE(  // NOLINT
    "build_aperture_feasibility_cut - penalty scale invariance (no cost "
    "folding)")
{
  // The cut is a pure feasibility statement: scaling every slack price by
  // a constant (elastic_penalty × discount, any cost_factor folding)
  // must not move the normalised hyperplane.
  std::vector<std::pair<double, double>> normalised;
  for (const double penalty : {1.0, 1e3, 1e-2}) {
    TwoReservoirAperture fx {10.0, 10.0, 40.0, 40.0};
    const auto cut = build_aperture_feasibility_cut(
        fx.li, fx.links, penalty, SolverOptions {}, kCutCoeffEps);
    REQUIRE(cut.has_value());
    const auto& row = test_support::require_value(cut);
    const double c1 = row.cmap.contains(TwoReservoirAperture::source1)
        ? row.cmap.at(TwoReservoirAperture::source1)
        : 0.0;
    const double c2 = row.cmap.contains(TwoReservoirAperture::source2)
        ? row.cmap.at(TwoReservoirAperture::source2)
        : 0.0;
    const double norm = std::max(std::abs(c1), std::abs(c2));
    REQUIRE(norm > 0.0);
    normalised.emplace_back(c1 / norm, row.lowb / norm);
  }
  for (const auto& [c, rhs] : normalised) {
    CHECK(c == doctest::Approx(normalised.front().first));
    CHECK(rhs == doctest::Approx(normalised.front().second));
  }
}

TEST_CASE(  // NOLINT
    "build_aperture_feasibility_cut - no cut when none is valid or needed")
{
  SUBCASE("feasible trial: nothing to cut")
  {
    OneReservoirAperture fx {10.0, 120.0};
    CHECK_FALSE(build_aperture_feasibility_cut(
                    fx.li, fx.links, 1.0, SolverOptions {}, kCutCoeffEps)
                    .has_value());
  }
  SUBCASE("infeasibility not rooted in the state")
  {
    // demand > generation cap: no incoming state repairs it — the elastic
    // clone stays infeasible and no (poisoned) cut is returned.
    OneReservoirAperture fx {10.0, 40.0};
    const auto cap = fx.li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 0.0,
    });
    SparseRow impossible;  // cap ≥ 1 with cap ∈ [0, 0]
    impossible[cap] = 1.0;
    impossible.lowb = 1.0;
    impossible.uppb = LinearProblem::DblMax;
    (void)fx.li.add_row(impossible);  // NOLINT
    CHECK_FALSE(build_aperture_feasibility_cut(
                    fx.li, fx.links, 1.0, SolverOptions {}, kCutCoeffEps)
                    .has_value());
    const auto why = try_build_aperture_feasibility_cut(
        fx.li, fx.links, 1.0, SolverOptions {}, kCutCoeffEps);
    REQUIRE_FALSE(why.has_value());
    CHECK(why.error() == ApertureFcutFailure::elastic_not_optimal);
    CHECK(to_string(why.error()).contains("not optimal"));
  }
  SUBCASE("no links: nothing to relax")
  {
    OneReservoirAperture fx {10.0, 40.0};
    CHECK_FALSE(build_aperture_feasibility_cut(
                    fx.li, {}, 1.0, SolverOptions {}, kCutCoeffEps)
                    .has_value());
    const auto why = try_build_aperture_feasibility_cut(
        fx.li, {}, 1.0, SolverOptions {}, kCutCoeffEps);
    REQUIRE_FALSE(why.has_value());
    CHECK(why.error() == ApertureFcutFailure::no_state_link);
  }
  SUBCASE("feasible trial: zero duals or non-separating row")
  {
    OneReservoirAperture fx {10.0, 120.0};
    const auto why = try_build_aperture_feasibility_cut(
        fx.li, fx.links, 1.0, SolverOptions {}, kCutCoeffEps);
    REQUIRE_FALSE(why.has_value());
    CHECK((why.error() == ApertureFcutFailure::no_link_duals
           || why.error() == ApertureFcutFailure::degenerate));
  }
}

// ─── 3. SDDP on the hard-efin 4-aperture fixture ───────────────────────────

namespace
{

struct FcutRun
{
  std::vector<SDDPIterationResult> results;
  int built {};
  int committed {};
  std::size_t pending_at_end {};
  std::vector<StoredCut> afcuts {};  ///< stored aperture feasibility cuts
  int total_drops {};
  ApertureSummary summary {};  ///< end-of-run aperture statistics
  /// Proven-infeasible drops per switched (scene, phase, aperture).
  std::vector<int> drops_of_switched {};
};

/// @p mode nullopt leaves `SDDPOptions::aperture_infeasibility` at its
/// default.  @p edit_planning (optional) mutates the fixture first.
auto run_fixture(const std::string& solver,
                 std::optional<ApertureInfeasibilityMode> mode,
                 bool sharing,
                 int max_iterations,
                 int max_async_spread = 0,
                 const std::function<void(SDDPMethod&)>& setup = {},
                 const std::function<void(Planning&)>& edit_planning = {},
                 std::optional<int> after_drops = std::nullopt,
                 const std::function<void(SDDPOptions&)>& edit_options = {})
    -> FcutRun
{
  auto planning = make_4aperture_10phase_two_reservoir_planning(
      /*soft_efin=*/false);
  planning.options.lp_matrix_options.solver_name = solver;
  if (edit_planning) {
    edit_planning(planning);
  }
  PlanningLP plp(std::move(planning));
  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = max_iterations;
  // Vertex forward trial states, as these fixtures were designed under
  // (made the training forward interior by default).
  sddp_opts.forward_crossover_with_simulation = true;
  sddp_opts.convergence_tol = 1e-4;
  sddp_opts.enable_api = false;
  sddp_opts.apertures = std::nullopt;
  sddp_opts.aperture_solve_mode = ApertureSolveMode::warm;
  // Pin the basis reuse these fixtures were designed under (the
  // pre-1.3 default full_cross): with basis_cross_mode off the forward
  // trial states, and so whether apertures turn infeasible, depend on
  // the forward crossover policy, and the fixture reaches no infeasible
  // aperture at all.
  sddp_opts.basis_cross_mode = BasisCrossMode::full_cross;
  // ... and the seeded forward re-solved warm (dual simplex off the
  // seed), the previous behaviour of a seeded forward.
  sddp_opts.forward_param_profile = ForwardParamProfile::warm;
  if (mode.has_value()) {
    sddp_opts.aperture_infeasibility = *mode;
  }
  if (after_drops.has_value()) {
    sddp_opts.aperture_fcut_after_drops = *after_drops;
  }
  sddp_opts.aperture_fcut_sharing = sharing;
  // Pinned to the pre-1.4 `aperture_failure_value` (the default is now
  // `wettest`): these fixtures assert the drop accounting.
  sddp_opts.aperture_failure_value = ApertureFailureValue::drop_weighting;
  if (max_async_spread > 0) {
    sddp_opts.cut_sharing = CutSharingMode::none;
    sddp_opts.max_async_spread = max_async_spread;
  }
  if (edit_options) {
    edit_options(sddp_opts);
  }
  SDDPMethod sddp(plp, sddp_opts);
  if (setup) {
    setup(sddp);
  }
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  FcutRun run {
      .results = std::move(*results),
      .built = sddp.built_aperture_fcut_count(),
      .committed = sddp.committed_aperture_fcut_count(),
      .pending_at_end = sddp.pending_aperture_fcut_count(),
      .total_drops = sddp.aperture_drop_tracker().total_drops(),
      .summary = sddp.aperture_drop_tracker().summary(),
  };
  {
    const auto& tracker = sddp.aperture_drop_tracker();
    for (const auto& sc : plp.simulation().scenes()) {
      for (const auto& ph : plp.simulation().phases()) {
        for (const auto ap : tracker.hard_apertures(sc.uid(), ph.uid())) {
          run.drops_of_switched.push_back(
              tracker.infeasible_drops(sc.uid(), ph.uid(), ap));
        }
      }
    }
  }
  for (const auto& sc : sddp.stored_cuts()) {
    if (sc.type == CutType::Feasibility && sc.extra >= sddp_afcut_extra_base) {
      run.afcuts.push_back(sc);
    }
  }
  return run;
}

void log_run(const char* tag, const FcutRun& r)
{
  MESSAGE(tag,
          ": iters=",
          r.results.size(),
          " built=",
          r.built,
          " committed=",
          r.committed,
          " drops=",
          r.total_drops,
          " fcuts=",
          r.summary.fcuts,
          " fallbacks=",
          r.summary.fcut_fallbacks,
          " switched=",
          r.summary.switched_to_hard,
          " lb=",
          r.results.back().lower_bound,
          " ub=",
          r.results.back().upper_bound,
          " converged=",
          r.results.back().converged);
}

/// LB never decreases (feasibility cuts and optimality cuts only add
/// constraints to the master), up to solver noise.
void check_lb_monotone(const FcutRun& r)
{
  for (std::size_t i = 1; i < r.results.size(); ++i) {
    CAPTURE(i);
    const double prev = r.results[i - 1].lower_bound;
    const double cur = r.results[i].lower_bound;
    CHECK(cur >= prev - (1e-6 * std::max(1.0, std::abs(prev))));
  }
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_infeasibility=drop keeps the 1.2.0 behaviour")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto drop = run_fixture(solver,
                                ApertureInfeasibilityMode::drop,
                                /*sharing=*/false,
                                /*max_iterations=*/8);
  log_run("drop", drop);
  CHECK(drop.built == 0);
  CHECK(drop.committed == 0);
  CHECK(drop.afcuts.empty());
  CHECK(drop.total_drops > 0);
  CHECK(drop.summary.fcuts == 0);
  CHECK(drop.summary.fcut_fallbacks == 0);
  CHECK(drop.results.back().aperture_fcuts == 0);
  CHECK_FALSE(drop.results.back().converged);
}

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture feasibility cuts: hard efin converges (sync)")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto fc = run_fixture(solver,
                              ApertureInfeasibilityMode::feasibility_cut,
                              /*sharing=*/false,
                              /*max_iterations=*/60);
  log_run("feasibility_cut", fc);

  CHECK(fc.built > 0);
  CHECK(fc.committed == fc.built);  // scene-local: one row per cut
  CHECK(fc.pending_at_end == 0);
  REQUIRE_FALSE(fc.afcuts.empty());

  // Converged with every aperture feasible in the last backward pass: the
  // LB is over the TRUE (unrescaled) aperture distribution.
  const auto& last = fc.results.back();
  CHECK(last.converged);
  CHECK(last.apertures_dropped == 0);
  CHECK(last.lower_bound == doctest::Approx(last.upper_bound).epsilon(1e-3));
  check_lb_monotone(fc);

  // Every aperture fcut is α-free (no pivot column) and non-empty.
  for (const auto& sc : fc.afcuts) {
    CHECK(sc.pivot_col == ColIndex {unknown_index});
    CHECK_FALSE(sc.coefficients.empty());
  }
}

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture feasibility cuts: hard efin converges (async)")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  // Sharing requested on the async path is ignored (scene-local commit).
  const auto fc = run_fixture(solver,
                              ApertureInfeasibilityMode::feasibility_cut,
                              /*sharing=*/true,
                              /*max_iterations=*/60,
                              /*max_async_spread=*/2);
  log_run("feasibility_cut async", fc);
  CHECK(fc.built > 0);
  CHECK(fc.committed == fc.built);
  CHECK(fc.pending_at_end == 0);
  CHECK(fc.results.back().apertures_dropped == 0);
  CHECK(fc.results.back().lower_bound > 0.0);
  // An iteration that dropped apertures is not converged; one that built
  // aperture feasibility cuts only by the stationary stop, and then says
  // so.  A gap-converged run has closed its gap (bound
  // stationarity does not test the gap by design).
  for (const auto& r : fc.results) {
    if (r.apertures_dropped > 0) {
      CHECK_FALSE(r.converged);
    }
    if (r.aperture_fcuts > 0) {
      CHECK(r.converged == r.stationary_with_fcuts);
    }
  }
  if (fc.results.back().converged && !fc.results.back().stationary_converged) {
    CHECK(fc.results.back().lower_bound
          == doctest::Approx(fc.results.back().upper_bound).epsilon(1e-3));
  }
}

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture fcut of iteration k: absent from k's backward, "
    "present from k+1's forward")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }

  // committed count at the end of each iteration (index = iteration rank)
  std::vector<int> committed_at_end;
  std::atomic<int> committed_at_iter_start {0};
  std::atomic<int> violations {0};
  std::atomic<int> staged_seen_mid_backward {0};
  std::atomic<int> afcut_rows_present_at_end {0};
  SDDPMethod* method = nullptr;

  const auto setup = [&](SDDPMethod& sddp)
  {
    method = &sddp;
    sddp.set_backward_phase_observer(
        [&](SceneIndex scene, PhaseIndex /*phase*/)
        {
          // Nothing may be committed while a backward pass runs.
          if (method->committed_aperture_fcut_count()
              != committed_at_iter_start.load())
          {
            violations.fetch_add(1);
          }
          if (method->pending_aperture_fcut_count(scene) > 0) {
            staged_seen_mid_backward.fetch_add(1);
          }
        });
    sddp.set_iteration_callback(
        [&](const SDDPIterationResult& /*r*/)
        {
          // Iteration boundary: everything staged is now committed and
          // installed (stored + LP row present) before the next forward.
          if (method->pending_aperture_fcut_count() != 0) {
            violations.fetch_add(1);
          }
          const int committed = method->committed_aperture_fcut_count();
          committed_at_end.push_back(committed);
          committed_at_iter_start.store(committed);
          for (const auto& sc : method->stored_cuts()) {
            if (sc.type == CutType::Feasibility
                && sc.extra >= sddp_afcut_extra_base)
            {
              afcut_rows_present_at_end.fetch_add(1);
            }
          }
          return false;
        });
  };

  const auto fc = run_fixture(solver,
                              ApertureInfeasibilityMode::feasibility_cut,
                              /*sharing=*/false,
                              /*max_iterations=*/6,
                              /*max_async_spread=*/0,
                              setup,
                              /*edit_planning=*/ {},
                              /*after_drops=*/0);
  log_run("timing", fc);

  CHECK(violations.load() == 0);
  // Some cell observed its scene's staged-but-uncommitted cuts during a
  // backward pass (staging precedes commit).
  CHECK(staged_seen_mid_backward.load() > 0);
  REQUIRE_FALSE(committed_at_end.empty());
  // Iteration 1 already stages and commits cuts (dry aperture infeasible
  // at the first trial trajectory).
  CHECK(committed_at_end.front() > 0);
  CHECK(afcut_rows_present_at_end.load() > 0);
}

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture fcut sharing installs each cut on every scene")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto shared = run_fixture(solver,
                                  ApertureInfeasibilityMode::feasibility_cut,
                                  /*sharing=*/true,
                                  /*max_iterations=*/60);
  log_run("feasibility_cut shared", shared);

  constexpr int num_scenes = 2;
  CHECK(shared.built > 0);
  CHECK(shared.committed == num_scenes * shared.built);
  CHECK(std::ssize(shared.afcuts) == shared.committed);

  // Each scene received the same number of aperture fcuts.
  std::map<SceneUid, int> per_scene;
  for (const auto& c : shared.afcuts) {
    ++per_scene[c.scene_uid];
  }
  REQUIRE(std::ssize(per_scene) == num_scenes);
  CHECK(per_scene.begin()->second == per_scene.rbegin()->second);

  // The fixture's scenes differ only in inflows, which the apertures
  // overwrite: a shared cut is valid on every scene, so the shared run
  // converges to the same bounds as the scene-local one.
  const auto& last = shared.results.back();
  CHECK(last.converged);
  CHECK(last.apertures_dropped == 0);
  check_lb_monotone(shared);

  const auto local = run_fixture(solver,
                                 ApertureInfeasibilityMode::feasibility_cut,
                                 /*sharing=*/false,
                                 /*max_iterations=*/60);
  CHECK(last.upper_bound
        == doctest::Approx(local.results.back().upper_bound).epsilon(1e-3));
  CHECK(last.lower_bound
        == doctest::Approx(local.results.back().lower_bound).epsilon(1e-3));
}

namespace
{

/// Options under which the bounds count as stationary while the fixture
/// still builds aperture feasibility cuts (its first iterations).
void loose_stationary(SDDPOptions& o, bool with_fcuts)
{
  o.min_iterations = 1;
  o.stationary_window = 1;
  o.stationary_tol = 0.99;
  o.stationary_lb_tol = 0.99;
  o.stationary_stop_with_fcuts = with_fcuts;
}

/// First converged training iteration (nullptr = none).
auto first_converged_iter(const std::vector<SDDPIterationResult>& rs)
    -> const SDDPIterationResult*
{
  const auto it = std::ranges::find_if(
      rs, [](const SDDPIterationResult& r) { return r.converged; });
  return it == rs.end() ? nullptr : &*it;
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDPMethod - stationary stop on an iteration with aperture fcuts")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  for (const int spread : {0, 2}) {
    CAPTURE(spread);
    const auto run = [&](bool with_fcuts)
    {
      return run_fixture(solver,
                         ApertureInfeasibilityMode::feasibility_cut,
                         /*sharing=*/false,
                         /*max_iterations=*/60,
                         spread,
                         /*setup=*/ {},
                         /*edit_planning=*/ {},
                         /*after_drops=*/std::nullopt,
                         [&](SDDPOptions& o)
                         { loose_stationary(o, with_fcuts); });
    };
    const gtopt::test::LogCapture logs;
    const auto now = run(true);
    log_run("stationary_stop_with_fcuts = true", now);
    const auto* stop = first_converged_iter(now.results);
    REQUIRE(stop != nullptr);
    CHECK(stop->stationary_converged);
    CHECK(stop->stationary_with_fcuts);
    CHECK(stop->aperture_fcuts > 0);
    CHECK(stop->apertures_dropped == 0);
    // The cuts of the stop iteration are installed for the simulation.
    CHECK(now.pending_at_end == 0);
    CHECK(now.committed == now.built);
    CHECK(logs.contains("stationary stop with"));
    CHECK(logs.contains("the cuts do not block it"));
    if (spread == 0) {
      CHECK(now.summary.fcuts_in_last_iteration() == stop->aperture_fcuts);
    }

    const auto old = run(false);
    log_run("stationary_stop_with_fcuts = false", old);
    for (const auto& r : old.results) {
      CHECK_FALSE(r.stationary_with_fcuts);
      if (r.aperture_fcuts > 0) {
        CHECK_FALSE(r.converged);
      }
    }
    CHECK(logs.contains("criterion met but not converged"));
    const auto* old_stop = first_converged_iter(old.results);
    if (old_stop != nullptr) {
      CHECK(old_stop->iteration_index > stop->iteration_index);
    }
  }
}

TEST_CASE(  // NOLINT
    "Cascade - stationary_stop_with_fcuts per level")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  // The rule of the FIRST level (the one that meets the infeasible
  // apertures); the second one keeps the base rule.
  const auto run = [&](OptBool level_rule)
  {
    auto planning = make_4aperture_10phase_two_reservoir_planning(
        /*soft_efin=*/false);
    planning.options.lp_matrix_options.solver_name = solver;
    PlanningLP plp(std::move(planning));
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.max_iterations = 12;
    base.enable_api = false;
    base.apertures = std::nullopt;
    base.forward_crossover_with_simulation = true;
    base.aperture_solve_mode = ApertureSolveMode::warm;
    base.basis_cross_mode = BasisCrossMode::full_cross;
    base.forward_param_profile = ForwardParamProfile::warm;
    base.aperture_infeasibility = ApertureInfeasibilityMode::feasibility_cut;
    base.aperture_failure_value = ApertureFailureValue::drop_weighting;
    loose_stationary(base, /*with_fcuts=*/true);
    CascadeOptions cascade;
    for (const auto* name : {"first", "second"}) {
      cascade.level_array.push_back(CascadeLevel {
          .name = OptName {name},
      });
    }
    cascade.level_array.front().sddp_options = CascadeLevelMethod {
        .max_iterations = 12,
        .num_apertures = 4,  // every aperture, the dry ones included
        .stationary_stop_with_fcuts = level_rule,
    };
    CascadePlanningMethod method(std::move(base), std::move(cascade));
    const auto result = method.solve(plp, SolverOptions {});
    REQUIRE(result.has_value());
    REQUIRE(method.level_stats().size() == 2);
    return std::pair {method.all_results(), method.level_stats()};
  };

  const gtopt::test::LogCapture logs;
  const auto [now, now_stats] = run({});
  const auto* stop = first_converged_iter(now);
  REQUIRE(stop != nullptr);
  CHECK(stop->stationary_with_fcuts);
  CHECK(stop->aperture_fcuts > 0);
  CHECK(now_stats.front().converged);
  CHECK(now_stats.front().apertures.fcuts_in_last_iteration()
        == stop->aperture_fcuts);
  CHECK(logs.contains("aperture fcut(s) in the last backward pass)"));

  const auto [old, old_stats] = run(false);
  const auto n_first = static_cast<std::size_t>(old_stats.front().iterations);
  CHECK(old_stats.front().iterations > now_stats.front().iterations);
  for (std::size_t i = 0; i < std::min(n_first, old.size()); ++i) {
    CHECK_FALSE(old[i].stationary_with_fcuts);
  }
}

// ─── 4. Default mode, drop fallback, explicit drop ─────────────────────────

TEST_CASE(  // NOLINT
    "ApertureDropTracker - feasibility cuts are not drops, fallbacks are")
{
  ApertureDropTracker tracker {/*warn_after=*/2};
  const std::vector<ApertureDrop> cell {
      {
          .aperture_uid = Uid {3},
          .infeasible = true,
          .feasibility_cut = true,
      },
      {
          .aperture_uid = Uid {5},
          .infeasible = true,
          .fcut_fallback = true,
      },
      {
          .aperture_uid = Uid {6},
          .infeasible = false,
      },
  };
  for (const int it : {0, 1}) {
    const auto rec = tracker.record(make_uid<Scene>(1),
                                    make_uid<Phase>(2),
                                    IterationIndex {it},
                                    /*n_solves=*/4,
                                    cell);
    // Only the fallback (a5) and the failed solve (a6) build streaks.
    if (it == 1) {
      CHECK(rec.newly_persistent.size() == 2);
    }
  }
  CHECK(tracker.drops_in_iteration(IterationIndex {0}) == 2);
  CHECK(tracker.fcuts_in_iteration(IterationIndex {0}) == 1);
  CHECK(tracker.fcuts_in_iteration(IterationIndex {7}) == 0);
  const auto sum = tracker.summary();
  CHECK(sum.fcuts == 2);
  CHECK(sum.fcut_fallbacks == 2);
  CHECK(sum.infeasible == 2);  // the fallbacks; the cut apertures are not
  CHECK(sum.failed == 2);
  CHECK(sum.dropped() == 4);
  CHECK(sum.distinct_dropped == 2);

  ApertureSummary total {};
  total.accumulate(sum);
  total.accumulate(sum);
  CHECK(total.fcuts == 4);
  CHECK(total.fcut_fallbacks == 4);

  tracker.reset();
  CHECK(tracker.summary().fcuts == 0);
}

TEST_CASE(  // NOLINT
    "SDDPMethod - feasibility cuts are the default (no option set)")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const auto fc = run_fixture(solver,
                              /*mode=*/std::nullopt,
                              /*sharing=*/false,
                              /*max_iterations=*/60);
  log_run("default", fc);

  CHECK(fc.built > 0);
  CHECK(fc.committed == fc.built);
  CHECK(fc.summary.fcuts == fc.built);
  CHECK(fc.summary.fcut_fallbacks == 0);
  CHECK(fc.summary.failed == 0);
  // Default aperture_fcut_after_drops = 0: the L-shaped rule from the
  // first infeasibility — the first iteration already cuts, nothing is
  // dropped (so no renormalised cut can exist), and every switched
  // (scene, phase, aperture) took 0 drops.
  CHECK(fc.summary.switched_to_hard > 0);
  REQUIRE_FALSE(fc.results.empty());
  CHECK(fc.results.front().aperture_fcuts > 0);
  CHECK(fc.results.front().apertures_dropped == 0);
  CHECK(fc.total_drops == 0);
  CHECK(fc.summary.renormalised_cuts == 0);
  REQUIRE_FALSE(fc.drops_of_switched.empty());
  for (const int d : fc.drops_of_switched) {
    CHECK(d == 0);
  }

  const auto& last = fc.results.back();
  CHECK(last.converged);
  CHECK(last.aperture_fcuts == 0);
  CHECK(last.lower_bound == doctest::Approx(last.upper_bound).epsilon(1e-3));
  // An iteration that built cuts converges only by the stationary stop.
  for (const auto& r : fc.results) {
    if (r.aperture_fcuts > 0) {
      CHECK(r.converged == r.stationary_with_fcuts);
    }
  }
  check_lb_monotone(fc);
}

namespace
{

/// Adds aperture 5, sourced from a scenario whose inflow (1000 per phase
/// on every inflow) no reservoir can absorb: the fixture has no spillway
/// and generation is capped by the demand, so the aperture LP is
/// infeasible for EVERY incoming state — the elastic clone cannot repair
/// it and the feasibility cut cannot be built.
void add_flood_aperture(Planning& planning)
{
  constexpr int num_phases = 10;
  planning.simulation.scenario_array.push_back(Scenario {
      .uid = Uid {5},
      .probability_factor = 0.2,
  });
  using Vec3D = std::vector<std::vector<std::vector<double>>>;
  for (auto& flow : planning.system.flow_array) {
    if (!flow.discharge.has_value()) {
      continue;
    }
    auto* vec3d = std::get_if<Vec3D>(&*flow.discharge);
    if (vec3d == nullptr) {
      continue;
    }
    vec3d->emplace_back(num_phases, std::vector<double> {1000.0});
  }
  planning.simulation.aperture_array.push_back(Aperture {
      .uid = Uid {5},
      .source_scenario = Uid {5},
      .probability_factor = 0.2,
  });
  for (auto& phase : planning.simulation.phase_array) {
    phase.apertures.push_back(Uid {5});
  }
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture fcut fallback: WARNING and drop when no cut")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const gtopt::test::LogCapture logs {1U << 18U};
  const auto fc = run_fixture(solver,
                              /*mode=*/std::nullopt,
                              /*sharing=*/false,
                              /*max_iterations=*/3,
                              /*max_async_spread=*/0,
                              /*setup=*/ {},
                              add_flood_aperture,
                              /*after_drops=*/0);
  log_run("fallback", fc);

  // The flood aperture falls back to drop in every cell it is solved in.
  CHECK(fc.summary.fcut_fallbacks > 0);
  CHECK(fc.summary.infeasible >= fc.summary.fcut_fallbacks);
  CHECK(fc.total_drops >= fc.summary.fcut_fallbacks);
  REQUIRE_FALSE(fc.summary.top_apertures.empty());
  CHECK(fc.summary.top_apertures.front().uid == Uid {5});
  // The dry aperture still gets real cuts next to the fallbacks.
  CHECK(fc.summary.fcuts == fc.built);
  // Dropped apertures keep blocking convergence (every training
  // iteration drops the flood aperture; the last result is the final
  // simulation pass, which has no backward pass).
  CHECK(std::ranges::any_of(fc.results,
                            [](const SDDPIterationResult& r)
                            { return r.apertures_dropped > 0; }));
  for (const auto& r : fc.results) {
    if (r.apertures_dropped > 0) {
      CHECK_FALSE(r.converged);
    }
  }
  CHECK_FALSE(fc.results.back().converged);

  // One WARNING per fallback naming scene, phase, aperture and reason.
  CHECK(
      logs.contains("no feasibility cut could be built (elastic Phase-1 "
                    "clone not optimal); falling back to "
                    "drop for this aperture"));
  CHECK(logs.contains("aperture 5)"));
  CHECK(logs.contains("fell back to drop (cut could not be built)"));
}

TEST_CASE(  // NOLINT
    "SDDPMethod - explicit aperture_infeasibility=drop never builds cuts")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  const gtopt::test::LogCapture logs {1U << 18U};
  const auto drop = run_fixture(solver,
                                ApertureInfeasibilityMode::drop,
                                /*sharing=*/false,
                                /*max_iterations=*/3,
                                /*max_async_spread=*/0,
                                /*setup=*/ {},
                                add_flood_aperture,
                                /*after_drops=*/0);
  log_run("explicit drop", drop);
  CHECK(drop.built == 0);
  CHECK(drop.afcuts.empty());
  CHECK(drop.summary.fcuts == 0);
  CHECK(drop.summary.fcut_fallbacks == 0);  // no cut attempted: no fallback
  CHECK(drop.total_drops > 0);
  CHECK_FALSE(logs.contains("no feasibility cut could be built"));
}

// ─── 5. aperture_fcut_after_drops (per-aperture soft → hard switch) ───────

TEST_CASE(  // NOLINT
    "aperture_fcut_after_drops - JSON, merge, accessor, cascade")
{
  SUBCASE("JSON parse and absent")
  {
    const auto opts = daw::json::from_json<SddpOptions>(
        std::string_view {R"({"aperture_fcut_after_drops": 5})"});
    CHECK(opts.aperture_fcut_after_drops.value_or(-1) == 5);
    const auto none =
        daw::json::from_json<SddpOptions>(std::string_view {"{}"});
    CHECK_FALSE(none.aperture_fcut_after_drops.has_value());
  }
  SUBCASE("merge: overlay wins, unset keeps the base")
  {
    SddpOptions base {};
    base.aperture_fcut_after_drops = 1;
    SddpOptions overlay {};
    overlay.aperture_fcut_after_drops = 0;
    base.merge(std::move(overlay));
    CHECK(base.aperture_fcut_after_drops.value_or(-1) == 0);
    base.merge(SddpOptions {});
    CHECK(base.aperture_fcut_after_drops.value_or(-1) == 0);
  }
  SUBCASE("PlanningOptionsLP accessor")
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    {
      const PlanningLP plp(Planning {planning});
      CHECK(plp.options().sddp_aperture_fcut_after_drops() == 0);
    }
    planning.options.sddp_options.aperture_fcut_after_drops = 0;
    const PlanningLP plp(std::move(planning));
    CHECK(plp.options().sddp_aperture_fcut_after_drops() == 0);
  }
  SUBCASE("cascade per-level override")
  {
    SDDPOptions base = gtopt::test::engine_sddp_options();
    base.aperture_fcut_after_drops = 3;
    const FcutTestableCascade cascade(std::move(base), CascadeOptions {});
    CascadeLevelMethod level;
    level.aperture_fcut_after_drops = OptInt {0};
    CHECK(cascade.level_opts(level).aperture_fcut_after_drops == 0);
    CHECK(cascade.level_opts(CascadeLevelMethod {}).aperture_fcut_after_drops
          == 3);

    CascadeLevelMethod merged;
    CascadeLevelMethod overlay;
    overlay.aperture_fcut_after_drops = OptInt {2};
    merged.merge(overlay);
    CHECK(merged.aperture_fcut_after_drops.value_or(-1) == 2);

    const auto parsed = daw::json::from_json<CascadeLevelMethod>(
        std::string_view {R"({"aperture_fcut_after_drops": 4})"});
    CHECK(parsed.aperture_fcut_after_drops.value_or(-1) == 4);
  }
}

TEST_CASE(  // NOLINT
    "ApertureDropTracker - soft drops switch an aperture to hard after N")
{
  const auto soft = [](Uid ap)
  {
    return std::vector<ApertureDrop> {
        {
            .aperture_uid = ap,
            .infeasible = true,
        },
    };
  };
  const auto cut = [](Uid ap)
  {
    return std::vector<ApertureDrop> {
        {
            .aperture_uid = ap,
            .infeasible = true,
            .feasibility_cut = true,
        },
    };
  };
  const auto s1 = make_uid<Scene>(1);
  const auto p2 = make_uid<Phase>(2);

  SUBCASE("infeasible once or twice: never hard (N = 3)")
  {
    ApertureDropTracker tracker;
    tracker.set_hard_after_drops(3);
    for (const int it : {0, 4}) {  // two isolated infeasibilities
      const auto rec =
          tracker.record(s1, p2, IterationIndex {it}, 4, soft(Uid {3}));
      CHECK(rec.newly_hard.empty());
    }
    CHECK(tracker.infeasible_drops(s1, p2, Uid {3}) == 2);
    CHECK(tracker.hard_apertures(s1, p2).empty());
    CHECK(tracker.summary().switched_to_hard == 0);
  }
  SUBCASE("persistent: hard after the N-th drop, reported once")
  {
    ApertureDropTracker tracker;
    tracker.set_hard_after_drops(3);
    for (const int it : {0, 1}) {
      CHECK(tracker.record(s1, p2, IterationIndex {it}, 4, soft(Uid {3}))
                .newly_hard.empty());
    }
    const auto rec =
        tracker.record(s1, p2, IterationIndex {2}, 4, soft(Uid {3}));
    REQUIRE(rec.newly_hard.size() == 1);
    CHECK(rec.newly_hard.front().aperture_uid == Uid {3});
    CHECK(rec.newly_hard.front().drops == 3);
    CHECK(tracker.hard_apertures(s1, p2) == std::vector<Uid> {Uid {3}});
    // Other cells are independent.
    CHECK(tracker.hard_apertures(s1, make_uid<Phase>(3)).empty());
    CHECK(tracker.hard_apertures(make_uid<Scene>(2), p2).empty());
    // Later cuts do not re-report the switch nor count as drops.
    CHECK(tracker.record(s1, p2, IterationIndex {3}, 4, cut(Uid {3}))
              .newly_hard.empty());
    CHECK(tracker.infeasible_drops(s1, p2, Uid {3}) == 3);
    CHECK(tracker.summary().switched_to_hard == 1);
  }
  SUBCASE("N = 0: an attempted cut marks the aperture hard at once")
  {
    ApertureDropTracker tracker;
    tracker.set_hard_after_drops(0);
    const auto rec =
        tracker.record(s1, p2, IterationIndex {0}, 4, cut(Uid {4}));
    REQUIRE(rec.newly_hard.size() == 1);
    CHECK(rec.newly_hard.front().drops == 0);
  }
  SUBCASE("drop mode (nullopt): never hard")
  {
    ApertureDropTracker tracker;
    tracker.set_hard_after_drops(std::nullopt);
    for (int it = 0; it < 10; ++it) {
      CHECK(tracker.record(s1, p2, IterationIndex {it}, 4, soft(Uid {3}))
                .newly_hard.empty());
    }
    CHECK(tracker.hard_apertures(s1, p2).empty());
  }
  SUBCASE("reset clears counters, keeps the threshold")
  {
    ApertureDropTracker tracker;
    tracker.set_hard_after_drops(1);
    (void)tracker.record(s1, p2, IterationIndex {0}, 4, soft(Uid {3}));
    CHECK_FALSE(tracker.hard_apertures(s1, p2).empty());
    tracker.reset();
    CHECK(tracker.hard_apertures(s1, p2).empty());
    CHECK(tracker.infeasible_drops(s1, p2, Uid {3}) == 0);
    CHECK(tracker.hard_after_drops().value_or(-1) == 1);
  }
}

TEST_CASE(  // NOLINT
    "ApertureFeasibilityCuts::is_hard - threshold and switched set")
{
  ApertureFeasibilityCuts fc {};
  CHECK(fc.is_hard(Uid {7}));  // after_drops = 0: every aperture
  fc.after_drops = 3;
  CHECK_FALSE(fc.is_hard(Uid {7}));
  fc.hard_apertures = {Uid {7}};
  CHECK(fc.is_hard(Uid {7}));
  CHECK_FALSE(fc.is_hard(Uid {8}));
}

TEST_CASE(  // NOLINT
    "SDDPMethod - aperture_fcut_after_drops: soft first, hard after N")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  SUBCASE("N = 3 (non-default): cut only after three drops")
  {
    const gtopt::test::LogCapture logs {1U << 18U};
    const auto fc = run_fixture(solver,
                                /*mode=*/std::nullopt,
                                /*sharing=*/false,
                                /*max_iterations=*/10,
                                /*max_async_spread=*/0,
                                /*setup=*/ {},
                                /*edit_planning=*/ {},
                                /*after_drops=*/3);
    log_run("after_drops=3", fc);
    REQUIRE(fc.results.size() >= 4);
    // A triple needs three drops first: no cut in the first three
    // iterations.
    for (std::size_t i = 0; i < 3; ++i) {
      CAPTURE(i);
      CHECK(fc.results[i].aperture_fcuts == 0);
    }
    CHECK(fc.results[0].apertures_dropped > 0);
    CHECK(fc.built > 0);
    CHECK(fc.summary.switched_to_hard > 0);
    REQUIRE_FALSE(fc.drops_of_switched.empty());
    for (const int d : fc.drops_of_switched) {
      CHECK(d == 3);
    }
    CHECK(
        logs.contains("switches to feasibility cuts after 3 infeasible "
                      "drop(s)"));
  }
  SUBCASE("N = 2 (the pre-2026-12 default): switch logged after two drops")
  {
    const gtopt::test::LogCapture logs {1U << 18U};
    const auto fc = run_fixture(solver,
                                /*mode=*/std::nullopt,
                                /*sharing=*/false,
                                /*max_iterations=*/10,
                                /*max_async_spread=*/0,
                                /*setup=*/ {},
                                /*edit_planning=*/ {},
                                /*after_drops=*/2);
    log_run("default after_drops", fc);
    // Each switched triple was dropped at its 1st and 2nd infeasibility
    // and is cut from its 3rd on.
    CHECK(fc.built > 0);
    CHECK(fc.summary.switched_to_hard > 0);
    REQUIRE_FALSE(fc.drops_of_switched.empty());
    for (const int d : fc.drops_of_switched) {
      CHECK(d == 2);
    }
    CHECK(
        logs.contains("switches to feasibility cuts after 2 infeasible "
                      "drop(s)"));
  }
  SUBCASE("N = 0: cut from the first infeasibility, nothing dropped")
  {
    const auto fc = run_fixture(solver,
                                /*mode=*/std::nullopt,
                                /*sharing=*/false,
                                /*max_iterations=*/2,
                                /*max_async_spread=*/0,
                                /*setup=*/ {},
                                /*edit_planning=*/ {},
                                /*after_drops=*/0);
    log_run("after_drops=0", fc);
    REQUIRE_FALSE(fc.results.empty());
    CHECK(fc.results.front().aperture_fcuts > 0);
    CHECK(fc.results.front().apertures_dropped == 0);
    CHECK(fc.total_drops == 0);
    for (const int d : fc.drops_of_switched) {
      CHECK(d == 0);
    }
  }
  SUBCASE("N above the number of infeasibilities: never cut")
  {
    const auto fc = run_fixture(solver,
                                /*mode=*/std::nullopt,
                                /*sharing=*/false,
                                /*max_iterations=*/4,
                                /*max_async_spread=*/0,
                                /*setup=*/ {},
                                /*edit_planning=*/ {},
                                /*after_drops=*/100);
    log_run("after_drops=100", fc);
    CHECK(fc.built == 0);
    CHECK(fc.summary.switched_to_hard == 0);
    CHECK(fc.total_drops > 0);
  }
}
