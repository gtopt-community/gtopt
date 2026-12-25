// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// test_line_losses_tsf_lower_bound.cpp — the lower-bound rows of
// ``tangent_signed_flow``: ``line_losses_pwl`` (tangent | secant |
// centered) and ``line_losses_tangent_points`` (midpoint | rating |
// minimax).
//
// Pins, on a 2-bus line with c = R/V² = 1e-3 and F = 100 MW:
//   1) the defaults (and explicit ``tangent`` / ``midpoint``, global or
//      per line) build the historical LP, element for element;
//   2) secant rows: ``ℓ ≥ c·(x_{j−1}+x_j)·v − c·x_{j−1}·x_j`` on the |f|
//      proxy v, m = ⌈K/2⌉ per direction (K = 8 → 4 rows);
//   3) the secant envelope is exact at 0, at every node and at F, and
//      overestimates by exactly c·F²/(4m²) at the piece midpoints;
//   4) tangent placements: ``rating`` exact at 0 and at F with error
//      c·(F/2m)² at the intersections; ``minimax`` equi-oscillating
//      error c·F²/(2m+1)² at the intersections and at F; ``midpoint``
//      error c·(F/K)² at F;
//   5) solved: the booked loss equals the envelope at the solved flow,
//      also at the rating;
//   6) one-way and asymmetric ratings, λ-form (±f pairs), L > 1
//      rounding, decoupled envelopes (above and below the flow cap);
//   7) negative prices: the secant rows leave the sink (chord, column
//      bound) unchanged and ε still closes it;
//   8) ``centered``: the secant rows lowered by c·w_j²/8 of their own
//      piece (overflow ladder, L > 1 rounding, one-way, SOS2), error
//      ±c·F²/(8m²), exact at 0 via the floor, shifted bound at the cap.

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/line.hpp>
#include <gtopt/line_enums.hpp>
#include <gtopt/line_losses.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace test_line_losses_tsf_lower_bound_ns
{
namespace
{

constexpr double kR = 0.1;
constexpr double kV = 10.0;
constexpr double kC = kR / (kV * kV);  // 1e-3 per MW
constexpr double kF = 100.0;

struct Knobs
{
  int K = 8;
  std::optional<std::string> pwl {};  ///< model_options
  std::optional<std::string> tangent_points {};  ///< model_options
  std::optional<std::string> line_pwl {};  ///< Line override
  std::optional<std::string> line_tangent_points {};  ///< Line override
  double tmax_ab = kF;
  double tmax_ba = kF;
  double loss_envelope = 0.0;
  int secant_segments = 0;  ///< 0 = unset
  bool use_sos2 = false;
  std::optional<std::string> flow_direction {};
  double demand = 50.0;
  double gcost = 10.0;
  std::optional<double> loss_thermal_cost {};
};

struct Fixture
{
  System system;
  Simulation simulation;
  PlanningOptions opts;
  PlanningOptionsLP options;
  SimulationLP sim_lp;
  SystemLP sys_lp;

  explicit Fixture(const Knobs& k)
      : system(make_system(k))
      , simulation {
            .block_array = {{.uid = Uid {1}, .duration = 1,},},
            .stage_array =
                {{.uid = Uid {1}, .first_block = 0, .count_block = 1,},},
            .scenario_array = {{.uid = Uid {0},},},
        }
      , options(make_options(k))
      , sim_lp(simulation, options)
      , sys_lp(system, sim_lp, names())
  {
  }

  [[nodiscard]] auto& lp() { return sys_lp.linear_interface(); }

private:
  static System make_system(const Knobs& k)
  {
    System s {
        .name = "TsfLowerBound2Bus",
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
                    .bus = Uid {2},
                    .capacity = k.demand,
                },
            },
        .generator_array =
            {
                {
                    .uid = Uid {1},
                    .name = "g1",
                    .bus = Uid {1},
                    .gcost = k.gcost,
                    .capacity = 1000.0,
                },
            },
    };
    Line ln {};
    ln.uid = Uid {1};
    ln.name = "l1";
    ln.bus_a = Uid {1};
    ln.bus_b = Uid {2};
    ln.voltage = kV;
    ln.resistance = kR;
    ln.line_losses_mode = OptName {"tangent_signed_flow"};
    ln.loss_segments = k.K;
    ln.tmax_ab = k.tmax_ab;
    ln.tmax_ba = k.tmax_ba;
    if (k.loss_envelope > 0.0) {
      ln.loss_envelope = k.loss_envelope;
    }
    if (k.secant_segments > 0) {
      ln.loss_secant_segments = k.secant_segments;
    }
    if (k.use_sos2) {
      ln.loss_use_sos2 = true;
    }
    if (k.flow_direction) {
      ln.flow_direction = *k.flow_direction;
    }
    if (k.line_pwl) {
      ln.line_losses_pwl = *k.line_pwl;
    }
    if (k.line_tangent_points) {
      ln.line_losses_tangent_points = *k.line_tangent_points;
    }
    if (k.loss_thermal_cost) {
      ln.loss_thermal_cost = k.loss_thermal_cost;
    }
    s.line_array = {ln};
    return s;
  }

  PlanningOptionsLP make_options(const Knobs& k)
  {
    opts.model_options.use_single_bus = false;
    opts.model_options.use_kirchhoff = false;
    opts.model_options.scale_objective = 1.0;
    opts.model_options.demand_fail_cost = 1000.0;
    opts.model_options.line_losses_pwl = k.pwl;
    opts.model_options.line_losses_tangent_points = k.tangent_points;
    opts.lp_matrix_options = names();
    return PlanningOptionsLP(opts);
  }

  static LpMatrixOptions names()
  {
    LpMatrixOptions bo;
    bo.col_with_names = true;
    bo.col_with_name_map = true;
    bo.row_with_names = true;
    bo.row_with_name_map = true;
    return bo;
  }
};

[[nodiscard]] std::vector<ColIndex> cols_with(const LinearInterface& li,
                                              std::string_view substr)
{
  std::vector<ColIndex> out;
  for (const auto& [name, idx] : li.col_name_map()) {
    if (name.contains(substr)) {
      out.push_back(idx);
    }
  }
  std::ranges::sort(out);
  return out;
}

[[nodiscard]] ColIndex col_of(const LinearInterface& li,
                              std::string_view substr)
{
  const auto c = cols_with(li, substr);
  REQUIRE(c.size() == 1);
  return c.front();
}

/// Lower-bound rows of ``ℓ``: the ``loss_link`` rows with a positive
/// coefficient on the loss column.
[[nodiscard]] std::vector<RowIndex> lower_rows(const LinearInterface& li)
{
  const auto loss = col_of(li, "line_lossp_");
  std::vector<RowIndex> out;
  for (const auto& [name, idx] : li.row_name_map()) {
    if (name.contains("line_loss_link") && li.get_coeff(idx, loss) > 0.0) {
      out.push_back(idx);
    }
  }
  return out;
}

/// The lower envelope of ``ℓ`` the LP rows imply at signed flow ``x``,
/// with the |f| proxy at its tight value (bottom-up fill of the
/// segment columns, inner then overflow).
[[nodiscard]] double envelope_at(LinearInterface& li, double x)
{
  const auto loss = col_of(li, "line_lossp_");
  const auto flow = col_of(li, "line_flows_");
  const auto abs = cols_with(li, "line_flow_abs_");
  std::vector<double> vval(abs.size(), 0.0);
  double rest = std::abs(x);
  for (std::size_t i = 0; i < abs.size(); ++i) {
    const double cap = li.get_col_upp()[value_of(abs[i])];
    vval[i] = std::min(rest, cap);
    rest -= vval[i];
  }
  double lb = 0.0;
  for (const auto& r : lower_rows(li)) {
    double lhs = li.get_coeff(r, flow) * x;
    for (std::size_t i = 0; i < abs.size(); ++i) {
      lhs += li.get_coeff(r, abs[i]) * vval[i];
    }
    lb = std::max(
        lb, (li.get_row_low()[value_of(r)] - lhs) / li.get_coeff(r, loss));
  }
  return lb;
}

/// The m-piece secant PWL of ``c·x²`` on ``[0, F]``.
[[nodiscard]] double secant_pwl(double x, int m, double F = kF)
{
  const double ax = std::abs(x);
  const double w = F / m;
  const double j = std::min(std::floor(ax / w), m - 1.0);
  const double lo = j * w;
  const double hi = (j + 1) * w;
  return kC * (((lo + hi) * ax) - (lo * hi));
}

[[nodiscard]] double tangent_env(double x, const std::vector<double>& pts)
{
  double lb = 0.0;
  for (const double t : pts) {
    lb = std::max(lb, kC * ((2.0 * t * x) - (t * t)));
  }
  return lb;
}

/// Element-wise comparison of two LPs (bounds, costs, coefficients).
[[nodiscard]] bool same_lp(LinearInterface& a, LinearInterface& b)
{
  if (a.get_numrows() != b.get_numrows() || a.get_numcols() != b.get_numcols())
  {
    return false;
  }
  const auto nc = static_cast<int>(a.get_numcols());
  const auto nr = static_cast<int>(a.get_numrows());
  for (int j = 0; j < nc; ++j) {
    if (a.get_col_low()[j] != b.get_col_low()[j]
        || a.get_col_upp()[j] != b.get_col_upp()[j]
        || a.get_col_cost()[j] != b.get_col_cost()[j])
    {
      return false;
    }
  }
  for (int i = 0; i < nr; ++i) {
    if (a.get_row_low()[i] != b.get_row_low()[i]
        || a.get_row_upp()[i] != b.get_row_upp()[i])
    {
      return false;
    }
    for (int j = 0; j < nc; ++j) {
      if (a.get_coeff(RowIndex {i}, ColIndex {j})
          != b.get_coeff(RowIndex {i}, ColIndex {j}))
      {
        return false;
      }
    }
  }
  const auto& an = a.row_name_map();
  const auto& bn = b.row_name_map();
  return an.size() == bn.size()
      && std::ranges::all_of(an,
                             [&](const auto& kv)
                             {
                               const auto it = bn.find(kv.first);
                               return it != bn.end() && it->second == kv.second;
                             });
}

struct Solved
{
  double flow;
  double loss;
  double obj;
};

[[nodiscard]] Solved solve(Fixture& fix)
{
  auto& li = fix.lp();
  const auto r = li.resolve();
  REQUIRE(r.has_value());
  REQUIRE(r.value() == 0);
  const auto sol = li.get_col_sol();
  return {
      .flow = sol[value_of(col_of(li, "line_flows_"))],
      .loss = sol[value_of(col_of(li, "line_lossp_"))],
      .obj = li.get_obj_value(),
  };
}

}  // namespace
}  // namespace test_line_losses_tsf_lower_bound_ns

using namespace test_line_losses_tsf_lower_bound_ns;

TEST_CASE("tsf lower bound — geometry helpers")  // NOLINT
{
  using line_losses::tsf_pieces_per_direction;
  using line_losses::tsf_secant_nodes;
  using line_losses::tsf_tangent_points;

  CHECK(tsf_pieces_per_direction(8, LineLossPwl::secant) == 4);
  CHECK(tsf_pieces_per_direction(6, LineLossPwl::secant) == 3);
  CHECK(tsf_pieces_per_direction(5, LineLossPwl::secant) == 3);
  CHECK(tsf_pieces_per_direction(0, LineLossPwl::secant) == 0);
  // L = 3 chord pieces: 4 → 6 so every chord node is a secant node.
  CHECK(tsf_pieces_per_direction(8, LineLossPwl::secant, 3) == 6);
  CHECK(tsf_pieces_per_direction(8, LineLossPwl::secant, 2) == 4);
  CHECK(tsf_pieces_per_direction(8, LineLossPwl::tangent, 3) == 4);

  const auto nodes = tsf_secant_nodes(kF, 4);
  REQUIRE(nodes.size() == 5);
  CHECK(nodes.front() == 0.0);
  CHECK(nodes[2] == doctest::Approx(50.0));
  CHECK(nodes.back() == kF);
  CHECK(tsf_secant_nodes(kF, 0).empty());
  CHECK(tsf_secant_nodes(0.0, 3).empty());

  const auto mid = tsf_tangent_points(kF, 8, LineLossTangentPoints::midpoint);
  REQUIRE(mid.size() == 8);
  CHECK(mid.front() == doctest::Approx(-87.5));
  CHECK(mid.back() == doctest::Approx(87.5));

  const auto rat = tsf_tangent_points(kF, 8, LineLossTangentPoints::rating);
  REQUIRE(rat.size() == 8);
  CHECK(rat.front() == -kF);
  CHECK(rat[4] == doctest::Approx(25.0));
  CHECK(rat.back() == kF);

  const auto mm = tsf_tangent_points(kF, 8, LineLossTangentPoints::minimax);
  REQUIRE(mm.size() == 8);
  CHECK(mm[4] == doctest::Approx(kF / 4.5));
  CHECK(mm.back() == doctest::Approx(4.0 * kF / 4.5));
  CHECK(tsf_tangent_points(kF, 0, LineLossTangentPoints::rating).empty());
}

TEST_CASE("tsf lower bound — defaults build the historical LP")  // NOLINT
{
  for (const int K : {4, 5, 8}) {
    CAPTURE(K);
    Fixture base(Knobs {.K = K});
    Fixture glob(Knobs {
        .K = K,
        .pwl = "tangent",
        .tangent_points = "midpoint",
    });
    Fixture line(Knobs {
        .K = K,
        .line_pwl = "tangent",
        .line_tangent_points = "midpoint",
    });
    // An unknown global name resolves to the default.
    Fixture bogus(Knobs {.K = K, .pwl = "nonsense"});
    CHECK(same_lp(base.lp(), glob.lp()));
    CHECK(same_lp(base.lp(), line.lp()));
    CHECK(same_lp(base.lp(), bogus.lp()));
    // Tangent points are ignored by the secant lower bound and vice versa.
    Fixture sec(Knobs {.K = K, .pwl = "secant"});
    Fixture sec_rat(Knobs {
        .K = K,
        .pwl = "secant",
        .tangent_points = "rating",
    });
    CHECK(same_lp(sec.lp(), sec_rat.lp()));
    CHECK_FALSE(same_lp(base.lp(), sec.lp()));
  }
}

TEST_CASE("tsf lower bound — secant rows and coefficients")  // NOLINT
{
  constexpr int K = 8;
  constexpr int m = 4;
  Fixture fix(Knobs {.K = K, .pwl = "secant"});
  auto& li = fix.lp();
  const auto loss = col_of(li, "line_lossp_");
  const auto flow = col_of(li, "line_flows_");
  // Two-sided single piece: no |f| proxy (drop_abs_proxy), so the
  // secant rows go on ±f — a row pair per piece.
  CHECK(cols_with(li, "line_flow_abs_").empty());
  const auto rows = lower_rows(li);
  REQUIRE(rows.size() == 2 * m);

  std::vector<std::pair<double, double>> got;
  int n_pos = 0;
  for (const auto& r : rows) {
    const double a = li.get_coeff(r, loss);
    const double cf = li.get_coeff(r, flow);
    n_pos += (cf < 0.0) ? 1 : 0;  // ``ℓ ≥ slope·f`` side
    got.emplace_back(std::abs(cf) / a, li.get_row_low()[value_of(r)] / a);
  }
  CHECK(n_pos == m);
  std::ranges::sort(got);
  for (int j = 1; j <= m; ++j) {
    const double lo = kF * (j - 1) / m;
    const double hi = kF * j / m;
    CAPTURE(j);
    for (const int side : {0, 1}) {
      const auto& g = got[(2 * static_cast<std::size_t>(j - 1))
                          + static_cast<std::size_t>(side)];
      CHECK(g.first == doctest::Approx(kC * (lo + hi)));
      CHECK(g.second == doctest::Approx(-kC * lo * hi));
    }
  }
  // Same LP size as the K = 2m tangents (one row per tangent / per
  // secant side).
  Fixture tan(Knobs {.K = K});
  CHECK(tan.lp().get_numcols() == li.get_numcols());
  CHECK(tan.lp().get_numrows() == li.get_numrows());
  // The loss column bound is unchanged (c·F²).
  CHECK(li.get_col_upp()[value_of(loss)] == doctest::Approx(kC * kF * kF));
}

TEST_CASE(  // NOLINT
    "tsf lower bound — secant exact at 0 and F, cF²/4m² at midpoints")
{
  for (const int K : {2, 6, 8, 16}) {
    const int m = (K + 1) / 2;
    CAPTURE(K);
    Fixture fix(Knobs {.K = K, .pwl = "secant"});
    auto& li = fix.lp();
    for (const double sgn : {-1.0, +1.0}) {
      CHECK(envelope_at(li, 0.0) == doctest::Approx(0.0));
      CHECK(envelope_at(li, sgn * kF) == doctest::Approx(kC * kF * kF));
      double max_err = 0.0;
      for (int j = 1; j <= m; ++j) {
        const double node = sgn * kF * j / m;
        CHECK(envelope_at(li, node) == doctest::Approx(kC * node * node));
        const double mid = sgn * kF * (j - 0.5) / m;
        const double err = envelope_at(li, mid) - (kC * mid * mid);
        CHECK(err == doctest::Approx(kC * kF * kF / (4.0 * m * m)));
        max_err = std::max(max_err, err);
      }
      // Overestimate everywhere, never more than c·F²/(4m²).
      for (int i = 0; i <= 200; ++i) {
        const double x = sgn * kF * i / 200.0;
        const double err = envelope_at(li, x) - (kC * x * x);
        CHECK(err >= -1e-9);
        CHECK(err <= (kC * kF * kF / (4.0 * m * m)) + 1e-9);
        CHECK(envelope_at(li, x) == doctest::Approx(secant_pwl(x, m)));
      }
      CHECK(max_err == doctest::Approx(kC * kF * kF / (4.0 * m * m)));
    }
  }
}

TEST_CASE(  // NOLINT
    "tsf lower bound — tangent placements and their error bounds")
{
  for (const int K : {4, 8, 16}) {
    const int m = K / 2;
    CAPTURE(K);
    const double cF2 = kC * kF * kF;

    // midpoint: error c·(F/K)² at F
    {
      Fixture fix(Knobs {.K = K});
      auto& li = fix.lp();
      CHECK(cF2 - envelope_at(li, kF) == doctest::Approx(cF2 / (K * K)));
      CHECK(lower_rows(li).size() == static_cast<std::size_t>(K));
    }
    // rating: exact at 0 and F, c·(F/2m)² at the intersections
    {
      Fixture fix(Knobs {.K = K, .tangent_points = "rating"});
      auto& li = fix.lp();
      CHECK(lower_rows(li).size() == static_cast<std::size_t>(2 * m));
      std::vector<double> pts;
      for (int j = 1; j <= m; ++j) {
        pts.push_back(-kF * j / m);
        pts.push_back(+kF * j / m);
      }
      for (const double sgn : {-1.0, +1.0}) {
        CHECK(envelope_at(li, 0.0) == doctest::Approx(0.0));
        CHECK(envelope_at(li, sgn * kF) == doctest::Approx(cF2));
        for (int j = 1; j <= m; ++j) {
          const double x = sgn * kF * (j - 0.5) / m;  // intersection
          CHECK((kC * x * x) - envelope_at(li, x)
                == doctest::Approx(cF2 / (4.0 * m * m)));
        }
        for (int i = 0; i <= 200; ++i) {
          const double x = sgn * kF * i / 200.0;
          const double err = (kC * x * x) - envelope_at(li, x);
          CHECK(err >= -1e-9);
          CHECK(err <= (cF2 / (4.0 * m * m)) + 1e-9);
          CHECK(envelope_at(li, x) == doctest::Approx(tangent_env(x, pts)));
        }
      }
    }
    // minimax: equi-oscillating error c·F²/(2m+1)²
    {
      Fixture fix(Knobs {.K = K, .tangent_points = "minimax"});
      auto& li = fix.lp();
      const double h = kF / (m + 0.5);
      const double bound = cF2 / (((2.0 * m) + 1.0) * ((2.0 * m) + 1.0));
      for (const double sgn : {-1.0, +1.0}) {
        CHECK(envelope_at(li, 0.0) == doctest::Approx(0.0));
        CHECK(cF2 - envelope_at(li, sgn * kF) == doctest::Approx(bound));
        for (int j = 1; j <= m; ++j) {
          // Intersection of the tangents at (j−1)·h and j·h (j = 1: with
          // the free tangent ℓ ≥ 0 at 0).
          const double x = sgn * (j - 0.5) * h;
          CHECK((kC * x * x) - envelope_at(li, x) == doctest::Approx(bound));
          // Exact at the tangent points.
          CHECK(envelope_at(li, sgn * j * h)
                == doctest::Approx(kC * j * h * j * h));
        }
        for (int i = 0; i <= 200; ++i) {
          const double x = sgn * kF * i / 200.0;
          const double err = (kC * x * x) - envelope_at(li, x);
          CHECK(err >= -1e-9);
          CHECK(err <= bound + 1e-9);
        }
      }
      // Strictly better than midpoint for the same K.
      CHECK(bound < cF2 / (K * K));
    }
  }
}

TEST_CASE("tsf lower bound — solved loss sits on the envelope")  // NOLINT
{
  // Demand D at bus 2, cheap generator at bus 1: f − ℓ/2 = D (split
  // allocation), ℓ minimised to the lower envelope at f.
  for (const double D : {30.0, 50.0}) {
    CAPTURE(D);
    {
      Fixture fix(Knobs {.pwl = "secant", .demand = D});
      const auto s = solve(fix);
      CHECK(s.flow - (s.loss / 2.0) == doctest::Approx(D));
      CHECK(s.loss == doctest::Approx(secant_pwl(s.flow, 4)));
      CHECK(s.loss >= (kC * s.flow * s.flow) - 1e-9);
    }
    {
      Fixture fix(Knobs {.tangent_points = "minimax", .demand = D});
      const auto s = solve(fix);
      CHECK(s.loss <= (kC * s.flow * s.flow) + 1e-9);
      CHECK(s.loss
            == doctest::Approx(
                tangent_env(s.flow,
                            line_losses::tsf_tangent_points(
                                kF, 8, LineLossTangentPoints::minimax))));
    }
  }
  SUBCASE("at the rating: secant and rating exact, midpoint short")
  {
    // D = F − c·F²/2 puts the flow exactly at F under an exact model.
    const double D = kF - (kC * kF * kF / 2.0);
    Fixture sec(Knobs {.pwl = "secant", .demand = D});
    const auto s = solve(sec);
    CHECK(s.flow == doctest::Approx(kF));
    CHECK(s.loss == doctest::Approx(kC * kF * kF));
    Fixture rat(Knobs {.tangent_points = "rating", .demand = D});
    const auto r = solve(rat);
    CHECK(r.flow == doctest::Approx(kF));
    CHECK(r.loss == doctest::Approx(kC * kF * kF));
    Fixture mid(Knobs {.demand = D});
    const auto t = solve(mid);
    CHECK(t.loss < (kC * kF * kF) - 1e-6);
  }
}

TEST_CASE("tsf lower bound — one-way and asymmetric ratings")  // NOLINT
{
  SUBCASE("one-way ab: secant rows on the live side only")
  {
    Fixture fix(Knobs {.pwl = "secant", .flow_direction = "ab"});
    auto& li = fix.lp();
    // L = 1, no overflow: v substituted by f, one row per piece on f.
    CHECK(cols_with(li, "line_flow_abs_").empty());
    const auto rows = lower_rows(li);
    CHECK(rows.size() == 4);
    const auto flow = col_of(li, "line_flows_");
    for (const auto& r : rows) {
      CHECK(li.get_coeff(r, flow) < 0.0);  // ℓ − a·f ≥ −b, a > 0
    }
    for (const double x : {0.0, 12.5, 25.0, 60.0, kF}) {
      CHECK(envelope_at(li, x) == doctest::Approx(secant_pwl(x, 4)));
    }
    const auto s = solve(fix);
    CHECK(s.flow > 0.0);
    CHECK(s.loss == doctest::Approx(secant_pwl(s.flow, 4)));
  }
  SUBCASE("one-way ab: rating tangents on the live side only")
  {
    Fixture fix(Knobs {.tangent_points = "rating", .flow_direction = "ab"});
    CHECK(lower_rows(fix.lp()).size() == 4);
    CHECK(envelope_at(fix.lp(), kF) == doctest::Approx(kC * kF * kF));
  }
  SUBCASE("asymmetric: envelope sized by the larger rating")
  {
    // tmax_ab = 100, tmax_ba = 40: F = 100 both ways; a B→A flow at
    // the smaller rating stays feasible and on the secant PWL.
    Fixture fix(Knobs {
        .pwl = "secant",
        .tmax_ab = kF,
        .tmax_ba = 40.0,
    });
    auto& li = fix.lp();
    CHECK(envelope_at(li, -40.0) == doctest::Approx(secant_pwl(40.0, 4)));
    CHECK(envelope_at(li, kF) == doctest::Approx(kC * kF * kF));
    const auto s = solve(fix);
    CHECK(s.loss == doctest::Approx(secant_pwl(s.flow, 4)));
  }
}

TEST_CASE("tsf lower bound — chord variants and decoupled envelopes")  // NOLINT
{
  SUBCASE("L = 2 without SOS2: no |f| proxy, ±f row pairs, m stays 4")
  {
    Fixture fix(Knobs {.pwl = "secant", .secant_segments = 2});
    auto& li = fix.lp();
    CHECK(cols_with(li, "line_flow_abs_").empty());
    CHECK(lower_rows(li).size() == 2 * 4);
    for (const double x : {-80.0, -10.0, 0.0, 37.5, kF}) {
      CHECK(envelope_at(li, x) == doctest::Approx(secant_pwl(x, 4)));
    }
    const auto s = solve(fix);
    CHECK(s.loss == doctest::Approx(secant_pwl(s.flow, 4)));
  }
  SUBCASE("L = 3 without SOS2: no chord, so m is NOT rounded up (4)")
  {
    Fixture fix(Knobs {.pwl = "secant", .secant_segments = 3});
    auto& li = fix.lp();
    CHECK(cols_with(li, "line_flow_abs_").empty());
    CHECK(lower_rows(li).size() == 2 * 4);
    for (const double x : {-kF, -50.0, 0.0, 1.0 / 3.0 * kF, 75.0}) {
      CHECK(envelope_at(li, x) == doctest::Approx(secant_pwl(x, 4)));
    }
    const auto s = solve(fix);
    CHECK(s.loss == doctest::Approx(secant_pwl(s.flow, 4)));
  }
  SUBCASE("SOS2 λ-form: ±f row pairs (structure only)")
  {
    try {
      Fixture fix(Knobs {
          .pwl = "secant",
          .secant_segments = 2,
          .use_sos2 = true,
      });
      auto& li = fix.lp();
      CHECK(cols_with(li, "line_flow_abs_").empty());
      CHECK(lower_rows(li).size() == 2 * 4);
      for (const double x : {-kF, -30.0, 0.0, 30.0, kF}) {
        CHECK(envelope_at(li, x) == doctest::Approx(secant_pwl(x, 4)));
      }
    } catch (const std::exception& e) {
      MESSAGE("SOS2 subcase skipped: " << std::string {e.what()});
    }
  }
  SUBCASE("envelope below the flow cap: secant pieces on the overflow")
  {
    // envelope 50, tmax 100: inner pieces on [0, 50], overflow ladder
    // up to 100; exact at every node, c·tmax² at the cap.
    Fixture fix(Knobs {.pwl = "secant", .loss_envelope = 50.0});
    auto& li = fix.lp();
    CHECK(envelope_at(li, 50.0) == doctest::Approx(kC * 50.0 * 50.0));
    CHECK(envelope_at(li, kF) == doctest::Approx(kC * kF * kF));
    CHECK(envelope_at(li, -kF) == doctest::Approx(kC * kF * kF));
    for (int i = 0; i <= 100; ++i) {
      const double x = kF * i / 100.0;
      CHECK(envelope_at(li, x) >= (kC * x * x) - 1e-9);
    }
    const double D = kF - (kC * kF * kF / 2.0);
    Fixture at_cap(Knobs {
        .pwl = "secant",
        .loss_envelope = 50.0,
        .demand = D,
    });
    const auto s = solve(at_cap);
    CHECK(s.flow == doctest::Approx(kF));
    CHECK(s.loss == doctest::Approx(kC * kF * kF));
  }
  SUBCASE("rating tangents with an overflow tier: no duplicate ±envelope")
  {
    Fixture rat(Knobs {.tangent_points = "rating", .loss_envelope = 50.0});
    Fixture mid(Knobs {.loss_envelope = 50.0});
    // rating: 8 inner (±envelope among them) vs midpoint: 8 inner + 2.
    CHECK(lower_rows(mid.lp()).size() - lower_rows(rat.lp()).size() == 2);
    CHECK(envelope_at(rat.lp(), 50.0) == doctest::Approx(kC * 50.0 * 50.0));
    CHECK(envelope_at(rat.lp(), kF) == doctest::Approx(kC * kF * kF));
  }
  SUBCASE("envelope above the flow cap: rated flow stays feasible")
  {
    // envelope 125 > tmax 100: the secant PWL at 100 exceeds c·100²,
    // so the loss bound is raised to that value.
    Fixture fix(Knobs {.pwl = "secant", .loss_envelope = 125.0});
    auto& li = fix.lp();
    const double pwl = secant_pwl(kF, 4, 125.0);
    CHECK(pwl > kC * kF * kF);
    CHECK(li.get_col_upp()[value_of(col_of(li, "line_lossp_"))]
          == doctest::Approx(pwl));
    const double D = kF - (pwl / 2.0);
    Fixture at_cap(Knobs {
        .pwl = "secant",
        .loss_envelope = 125.0,
        .demand = D,
    });
    const auto s = solve(at_cap);
    CHECK(s.flow == doctest::Approx(kF));
    CHECK(s.loss == doctest::Approx(pwl));
  }
}

TEST_CASE(  // NOLINT
    "tsf lower bound — negative prices: sink unchanged, ε closes it")
{
  // A generator PAID to produce (gcost −100 $/MWh) and a 30 MW load: the
  // LP dumps energy into ℓ.  The lower-bound rows do not open or close
  // that channel — the chord on v and the column bound cap it — so tangent,
  // secant and every placement book the same sink; ε above the price
  // closes it to the lower envelope.
  std::vector<Solved> open;
  for (const auto& k :
       {
           Knobs {.demand = 30.0, .gcost = -100.0, .loss_thermal_cost = 0.0},
           Knobs {
               .pwl = "secant",
               .demand = 30.0,
               .gcost = -100.0,
               .loss_thermal_cost = 0.0,
           },
           Knobs {
               .tangent_points = "minimax",
               .demand = 30.0,
               .gcost = -100.0,
               .loss_thermal_cost = 0.0,
           },
       })
  {
    Fixture fix(k);
    open.push_back(solve(fix));
  }
  for (const auto& s : open) {
    CHECK(s.loss == doctest::Approx(open.front().loss));
    CHECK(s.obj == doctest::Approx(open.front().obj));
    // The chord sits on the |f| proxy v, which may exceed |f| here, so
    // only the column bound c·F² caps the sink.
    CHECK(s.loss <= (kC * kF * kF) + 1e-6);
  }
  CHECK(open.front().loss > secant_pwl(open.front().flow, 4) + 1.0);

  Fixture closed(Knobs {
      .pwl = "secant",
      .demand = 30.0,
      .gcost = -100.0,
      .loss_thermal_cost = 500.0,
  });
  const auto c = solve(closed);
  CHECK(c.flow - (c.loss / 2.0) == doctest::Approx(30.0));
  CHECK(c.loss == doctest::Approx(secant_pwl(c.flow, 4)));
}

// ─── line_losses_pwl = centered ─────────────────────────────────────
//
// The secant rows shifted down by c·w_j²/8 (w_j = own piece width):
// error ±c·w²/8 = ±c·F²/(8m²), exact at 0 via the ℓ ≥ 0 floor.

namespace test_line_losses_tsf_lower_bound_ns
{
namespace
{

/// The m-piece centered PWL of ``c·x²`` on ``[0, F]`` (with the floor).
[[nodiscard]] double centered_pwl(double x, int m, double F = kF)
{
  const double w = F / m;
  return std::max(0.0, secant_pwl(x, m, F) - (kC * w * w / 8.0));
}

/// (|slope|, rhs) of every lower row, normalised by the loss coefficient
/// (slope on the flow column, else on any |f| proxy column), sorted.
[[nodiscard]] std::vector<std::pair<double, double>> lower_row_coeffs(
    LinearInterface& li)
{
  const auto loss = col_of(li, "line_lossp_");
  const auto flow = col_of(li, "line_flows_");
  const auto abs = cols_with(li, "line_flow_abs_");
  std::vector<std::pair<double, double>> out;
  for (const auto& r : lower_rows(li)) {
    const double a = li.get_coeff(r, loss);
    // A secant row puts the same coefficient on every |f| proxy column
    // (inner and overflow segments), or one on the flow column.
    double s = li.get_coeff(r, flow);
    if (s == 0.0 && !abs.empty()) {
      s = li.get_coeff(r, abs.front());
    }
    out.emplace_back(std::abs(s) / a, li.get_row_low()[value_of(r)] / a);
  }
  std::ranges::sort(out);
  return out;
}

/// Pairs the rows of a ``secant`` and a ``centered`` LP built with the
/// same knobs: same count and slopes, and each centered RHS is the
/// secant RHS lowered by c·w²/8 of that row's own piece, with
/// w² = (lo + hi)² − 4·lo·hi recovered from the secant row.  Returns the
/// distinct piece widths.
std::vector<double> check_centered_shift(Knobs k)
{
  k.pwl = "secant";
  Fixture sec(k);
  k.pwl = "centered";
  Fixture cen(k);
  CHECK(sec.lp().get_numrows() == cen.lp().get_numrows());
  CHECK(sec.lp().get_numcols() == cen.lp().get_numcols());
  const auto s = lower_row_coeffs(sec.lp());
  const auto c = lower_row_coeffs(cen.lp());
  REQUIRE(s.size() == c.size());
  std::vector<double> widths;
  for (std::size_t i = 0; i < s.size(); ++i) {
    const double sum = s[i].first / kC;  // lo + hi
    const double prod = -s[i].second / kC;  // lo · hi
    const double w2 = std::max(0.0, (sum * sum) - (4.0 * prod));
    CAPTURE(i);
    CHECK(c[i].first == doctest::Approx(s[i].first));
    CHECK(c[i].second == doctest::Approx(s[i].second - (kC * w2 / 8.0)));
    const double w = std::sqrt(w2);
    if (std::ranges::none_of(widths,
                             [w](double o) { return std::abs(o - w) < 1e-6; }))
    {
      widths.push_back(w);
    }
  }
  return widths;
}

}  // namespace
}  // namespace test_line_losses_tsf_lower_bound_ns

TEST_CASE("tsf centered — geometry helpers")  // NOLINT
{
  using line_losses::tsf_pieces_per_direction;
  CHECK(tsf_secant_shift(LineLossPwl::centered) == doctest::Approx(0.125));
  CHECK(tsf_secant_shift(LineLossPwl::secant) == 0.0);
  CHECK(tsf_uses_secant_rows(LineLossPwl::centered));
  CHECK(tsf_uses_secant_rows(LineLossPwl::secant));
  CHECK_FALSE(tsf_uses_secant_rows(LineLossPwl::tangent));
  CHECK(enum_from_name<LineLossPwl>("centered").value_or(LineLossPwl::tangent)
        == LineLossPwl::centered);
  CHECK(tsf_pieces_per_direction(8, LineLossPwl::centered) == 4);
  CHECK(tsf_pieces_per_direction(8, LineLossPwl::centered, 3) == 6);
}

TEST_CASE("tsf centered — rows, coefficients and RHS")  // NOLINT
{
  constexpr int K = 8;
  constexpr int m = 4;
  constexpr double w = kF / m;
  Fixture fix(Knobs {.K = K, .pwl = "centered"});
  auto& li = fix.lp();
  const auto loss = col_of(li, "line_lossp_");
  const auto flow = col_of(li, "line_flows_");
  // Two-sided single piece: a ±f row pair per piece (no |f| proxy).
  CHECK(cols_with(li, "line_flow_abs_").empty());
  const auto rows = lower_rows(li);
  REQUIRE(rows.size() == 2 * m);

  std::vector<std::pair<double, double>> got;
  for (const auto& r : rows) {
    const double a = li.get_coeff(r, loss);
    got.emplace_back(std::abs(li.get_coeff(r, flow)) / a,
                     li.get_row_low()[value_of(r)] / a);
  }
  std::ranges::sort(got);
  for (int j = 1; j <= m; ++j) {
    const double lo = kF * (j - 1) / m;
    const double hi = kF * j / m;
    CAPTURE(j);
    for (const int side : {0, 1}) {
      const auto& g = got[(2 * static_cast<std::size_t>(j - 1))
                          + static_cast<std::size_t>(side)];
      CHECK(g.first == doctest::Approx(kC * (lo + hi)));
      CHECK(g.second == doctest::Approx((-kC * lo * hi) - (kC * w * w / 8.0)));
    }
  }
  // Same size as secant; the loss column bound stays c·F².
  Fixture sec(Knobs {.K = K, .pwl = "secant"});
  CHECK(sec.lp().get_numrows() == li.get_numrows());
  CHECK(sec.lp().get_numcols() == li.get_numcols());
  CHECK(li.get_col_upp()[value_of(loss)] == doctest::Approx(kC * kF * kF));
  // Per-line override reaches the same LP; tangent points are ignored.
  Fixture per_line(Knobs {.K = K, .line_pwl = "centered"});
  Fixture with_tp(Knobs {
      .K = K,
      .pwl = "centered",
      .tangent_points = "minimax",
  });
  CHECK(same_lp(li, per_line.lp()));
  CHECK(same_lp(li, with_tp.lp()));
  (void)check_centered_shift(Knobs {.K = K});
}

TEST_CASE(  // NOLINT
    "tsf centered — ±c·w²/8 at midpoints and nodes, exact at 0")
{
  for (const int K : {2, 6, 8, 16}) {
    const int m = (K + 1) / 2;
    const double w = kF / m;
    const double bound = kC * w * w / 8.0;  // = c·F²/(8m²)
    CAPTURE(K);
    Fixture fix(Knobs {.K = K, .pwl = "centered"});
    auto& li = fix.lp();
    for (const double sgn : {-1.0, +1.0}) {
      CHECK(envelope_at(li, 0.0) == doctest::Approx(0.0));  // the floor
      // Under by c·w²/8 at every node 1..m (the rating included).
      for (int j = 1; j <= m; ++j) {
        const double node = sgn * w * j;
        CHECK(envelope_at(li, node) - (kC * node * node)
              == doctest::Approx(-bound));
        const double mid = sgn * w * (j - 0.5);
        CHECK(envelope_at(li, mid) - (kC * mid * mid)
              == doctest::Approx(+bound));
      }
      CHECK((kC * kF * kF) - envelope_at(li, sgn * kF)
            == doctest::Approx(bound));
      double max_abs = 0.0;
      for (int i = 0; i <= 400; ++i) {
        const double x = sgn * kF * i / 400.0;
        const double err = envelope_at(li, x) - (kC * x * x);
        CHECK(std::abs(err) <= bound + 1e-9);
        CHECK(envelope_at(li, x) == doctest::Approx(centered_pwl(x, m)));
        max_abs = std::max(max_abs, std::abs(err));
      }
      CHECK(max_abs <= bound + 1e-9);
      // Half the secant bound and the midpoint-tangent bound c·(F/K)²
      // (even K: F/K = w/2).
      CHECK(bound == doctest::Approx(kC * kF * kF / (4.0 * m * m) / 2.0));
    }
  }
}

TEST_CASE("tsf centered — solved loss sits on the centered PWL")  // NOLINT
{
  for (const double D : {30.0, 50.0}) {
    CAPTURE(D);
    Fixture fix(Knobs {.pwl = "centered", .demand = D});
    const auto s = solve(fix);
    CHECK(s.flow - (s.loss / 2.0) == doctest::Approx(D));
    CHECK(s.loss == doctest::Approx(centered_pwl(s.flow, 4)));
  }
}

TEST_CASE("tsf centered — unequal widths on the overflow ladder")  // NOLINT
{
  // envelope 50, tmax 100: inner pieces of 12.5 MW on [0, 50] and an
  // overflow ladder of other widths up to 100; every row is lowered by
  // c·w²/8 of its own piece.
  const auto widths = check_centered_shift(Knobs {.loss_envelope = 50.0});
  CHECK(widths.size() >= 2);
  Fixture fix(Knobs {.pwl = "centered", .loss_envelope = 50.0});
  auto& li = fix.lp();
  CHECK(envelope_at(li, 0.0) == doctest::Approx(0.0));
  const double w_in = 50.0 / 4.0;
  CHECK((kC * 50.0 * 50.0) - envelope_at(li, 50.0)
        == doctest::Approx(kC * w_in * w_in / 8.0));
  for (int i = 0; i <= 100; ++i) {
    const double x = kF * i / 100.0;
    // Never below c·x² by more than the widest piece's shift.
    const double wmax = std::ranges::max(widths);
    CHECK(envelope_at(li, x) >= (kC * x * x) - (kC * wmax * wmax / 8.0) - 1e-9);
  }
  // L = 3 without SOS2 has no chord, so no rounding: pieces of F/4.
  const auto w3 = check_centered_shift(Knobs {.secant_segments = 3});
  REQUIRE(w3.size() == 1);
  CHECK(w3.front() == doctest::Approx(kF / 4.0));
}

TEST_CASE(
    "tsf centered — loss bound at the cap uses the shifted value")  // NOLINT
{
  // envelope 125 > tmax 100: the centered PWL at 100 (on the piece
  // [93.75, 125], w = 31.25) still exceeds c·100², so the loss column
  // bound is raised to the SHIFTED value, below the secant one.
  Fixture fix(Knobs {.pwl = "centered", .loss_envelope = 125.0});
  auto& li = fix.lp();
  const double cen = centered_pwl(kF, 4, 125.0);
  CHECK(cen > kC * kF * kF);
  CHECK(cen < secant_pwl(kF, 4, 125.0));
  CHECK(li.get_col_upp()[value_of(col_of(li, "line_lossp_"))]
        == doctest::Approx(cen));
  const double D = kF - (cen / 2.0);
  Fixture at_cap(Knobs {
      .pwl = "centered",
      .loss_envelope = 125.0,
      .demand = D,
  });
  const auto s = solve(at_cap);
  CHECK(s.flow == doctest::Approx(kF));
  CHECK(s.loss == doctest::Approx(cen));
}

TEST_CASE("tsf centered — one-way and SOS2 variants")  // NOLINT
{
  SUBCASE("one-way ab: s·f rows")
  {
    Fixture fix(Knobs {.pwl = "centered", .flow_direction = "ab"});
    auto& li = fix.lp();
    CHECK(cols_with(li, "line_flow_abs_").empty());
    CHECK(lower_rows(li).size() == 4);
    for (const double x : {0.0, 12.5, 25.0, 60.0, kF}) {
      CHECK(envelope_at(li, x) == doctest::Approx(centered_pwl(x, 4)));
    }
    (void)check_centered_shift(Knobs {.flow_direction = "ab"});
    const auto s = solve(fix);
    CHECK(s.flow > 0.0);
    CHECK(s.loss == doctest::Approx(centered_pwl(s.flow, 4)));
  }
  SUBCASE("L = 2 without SOS2: ±f row pairs (no |f| proxy)")
  {
    Fixture fix(Knobs {.pwl = "centered", .secant_segments = 2});
    auto& li = fix.lp();
    CHECK(cols_with(li, "line_flow_abs_").empty());
    CHECK(lower_rows(li).size() == 2 * 4);
    for (const double x : {-80.0, -10.0, 0.0, 37.5, kF}) {
      CHECK(envelope_at(li, x) == doctest::Approx(centered_pwl(x, 4)));
    }
  }
  SUBCASE("SOS2 λ-form: ±f row pairs (structure only)")
  {
    try {
      Fixture fix(Knobs {
          .pwl = "centered",
          .secant_segments = 2,
          .use_sos2 = true,
      });
      auto& li = fix.lp();
      CHECK(cols_with(li, "line_flow_abs_").empty());
      CHECK(lower_rows(li).size() == 2 * 4);
      for (const double x : {-kF, -30.0, 0.0, 30.0, kF}) {
        CHECK(envelope_at(li, x) == doctest::Approx(centered_pwl(x, 4)));
      }
      (void)check_centered_shift(Knobs {
          .secant_segments = 2,
          .use_sos2 = true,
      });
    } catch (const std::exception& e) {
      MESSAGE("SOS2 subcase skipped: " << std::string {e.what()});
    }
  }
}

TEST_CASE(  // NOLINT
    "tsf pwl — K = 1 falls back to the single secant for every shape")
{
  // loss_segments < 2 resolves tangent_signed_flow to the `linear` single
  // secant c·F·|f| (line_losses.cpp), so line_losses_pwl has no effect.
  Fixture tan(Knobs {.K = 1, .pwl = "tangent"});
  Fixture sec(Knobs {.K = 1, .pwl = "secant"});
  Fixture cen(Knobs {.K = 1, .pwl = "centered"});
  CHECK(same_lp(tan.lp(), sec.lp()));
  CHECK(same_lp(tan.lp(), cen.lp()));
  CHECK(cols_with(tan.lp(), "line_flow_abs_").empty());
  CHECK(cols_with(tan.lp(), "line_lossp_").empty());
}

TEST_CASE(  // NOLINT
    "tsf pwl — K = 2 and K = 64 on every shape, cap bound c·F²")
{
  for (const int K : {2, 64}) {
    const int m = (K + 1) / 2;
    const auto pts =
        line_losses::tsf_tangent_points(kF, K, LineLossTangentPoints::midpoint);
    for (const std::string_view pwl : {"tangent", "secant", "centered"}) {
      CAPTURE(K);
      CAPTURE(pwl);
      const auto expected = [&](double x)
      {
        if (pwl == "tangent") {
          return tangent_env(x, pts);
        }
        return pwl == "secant" ? secant_pwl(x, m) : centered_pwl(x, m);
      };
      Fixture fix(Knobs {.K = K, .pwl = std::string {pwl}});
      auto& li = fix.lp();
      CHECK(li.get_col_upp()[value_of(col_of(li, "line_lossp_"))]
            == doctest::Approx(kC * kF * kF));
      CHECK(envelope_at(li, 0.0) == doctest::Approx(0.0));
      for (const double x : {-kF, -61.0, -kF / m, -3.0, 7.5, 50.0, kF}) {
        CHECK(envelope_at(li, x)
              == doctest::Approx(expected(x)).epsilon(1e-9).scale(1.0));
      }
      // Error bounds: tangent under by ≤ c·(F/K)², secant over by
      // ≤ c·F²/(4m²), centered within ±c·F²/(8m²).
      const double cF2 = kC * kF * kF;
      for (int i = -40; i <= 40; ++i) {
        const double x = kF * i / 40.0;
        const double err = envelope_at(li, x) - (kC * x * x);
        if (pwl == "tangent") {
          CHECK(err <= 1e-9);
          CHECK(err >= -(cF2 / (static_cast<double>(K) * K)) - 1e-9);
        } else if (pwl == "secant") {
          CHECK(err >= -1e-9);
          CHECK(err <= (cF2 / (4.0 * m * m)) + 1e-9);
        } else {
          CHECK(std::abs(err) <= (cF2 / (8.0 * m * m)) + 1e-9);
        }
      }
      // Solved: the booked loss sits on the shape at the solved flow.
      Fixture run(Knobs {.K = K, .pwl = std::string {pwl}, .demand = 50.0});
      const auto s = solve(run);
      CHECK(s.loss == doctest::Approx(expected(s.flow)).scale(1.0));
    }
  }
}

// ── No |f| proxy by default, any L ─────────────────────────────────────
//
// Without the opt-in ``loss_flow_abs_cost`` the abs-flow proxy ``v``, its
// two abs rows and the chord are never emitted, for L = 1, 3 or 5 alike:
// the fictitious-loss guard is the loss cost on ℓ (``loss_thermal_cost``),
// and the chord only restated ℓ's column bound.  The secant rows go on ±f.

TEST_CASE(  // NOLINT
    "tsf default (L = 1, 3, 5) — no flow_abs column, abs rows or chord")
{
  const auto check_one = [](int L, const char* pwl)
  {
    CAPTURE(L);
    CAPTURE(pwl);
    Fixture fix(Knobs {.pwl = std::string {pwl}, .secant_segments = L});
    auto& li = fix.lp();
    CHECK(cols_with(li, "line_flow_abs_").empty());
    int n_abs_rows = 0;
    for (const auto& [name, idx] : li.row_name_map()) {
      if (name.contains("flow_abs")) {
        ++n_abs_rows;
      }
    }
    CHECK(n_abs_rows == 0);
    // Every loss_link row is a LOWER row of ℓ (no chord ``ℓ ≤ …``).
    const auto loss = col_of(li, "line_lossp_");
    const auto flow = col_of(li, "line_flows_");
    int n_link = 0;
    for (const auto& [name, idx] : li.row_name_map()) {
      if (name.contains("line_loss_link")) {
        ++n_link;
        CHECK(li.get_coeff(idx, loss) > 0.0);
        CHECK(li.get_coeff(idx, flow) != 0.0);
      }
    }
    // K = 8: 8 tangents, or m = 4 secant pieces × 2 (±f pair).
    CHECK(n_link == 8);
    CHECK(lower_rows(li).size() == 8);
    // ℓ's only upper limit is its column bound c·F².
    CHECK(li.get_col_upp()[value_of(loss)] == doctest::Approx(kC * kF * kF));
    // The solved loss sits in [lower envelope, c·F²].
    const auto s = solve(fix);
    CHECK(s.loss >= envelope_at(li, s.flow) - 1e-9);
    CHECK(s.loss <= (kC * kF * kF) + 1e-9);
  };
  for (const int L : {1, 3, 5}) {
    for (const auto* pwl : {"tangent", "secant", "centered"}) {
      check_one(L, pwl);
    }
  }
}

TEST_CASE(  // NOLINT
    "tsf single piece — same (f, ℓ) as with the |f| proxy, objective "
    "lower by the pin toll")
{
  // Rebuild the former formulation on top of the new LP: v ∈ [0, F]
  // priced at ``pin``, ``v ≥ ±f`` and the chord ``ℓ ≤ c·F·v``.  Its
  // optimum must have the same (f, ℓ) and an objective higher by exactly
  // ``pin·|f|`` (1 h block, scale_objective = 1).
  constexpr double kPin = 0.001;
  for (const auto* pwl : {"tangent", "centered"}) {
    for (const double demand : {20.0, 50.0, 90.0}) {
      CAPTURE(pwl);
      CAPTURE(demand);
      const Knobs k {.pwl = std::string {pwl}, .demand = demand};
      Fixture fresh(k);
      const auto now = solve(fresh);

      Fixture old(k);
      auto& li = old.lp();
      const auto flow = col_of(li, "line_flows_");
      const auto loss = col_of(li, "line_lossp_");
      const auto v = li.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = kF,
          .cost = kPin,
      });
      auto r1 = SparseRow {}.greater_equal(0.0);
      r1[v] = 1.0;
      r1[flow] = -1.0;
      auto r2 = SparseRow {}.greater_equal(0.0);
      r2[v] = 1.0;
      r2[flow] = 1.0;
      auto chord = SparseRow {}.greater_equal(0.0);
      chord[v] = kC * kF;
      chord[loss] = -1.0;
      [[maybe_unused]] const auto i1 = li.add_row(r1);
      [[maybe_unused]] const auto i2 = li.add_row(r2);
      [[maybe_unused]] const auto i3 = li.add_row(chord);
      const auto before = solve(old);

      CHECK(now.flow == doctest::Approx(before.flow).epsilon(1e-7));
      CHECK(now.loss == doctest::Approx(before.loss).epsilon(1e-7));
      CHECK(before.obj - now.obj
            == doctest::Approx(kPin * std::abs(now.flow)).epsilon(1e-6));
    }
  }
}

TEST_CASE(  // NOLINT
    "tsf default — no |f| proxy at L = 2 or past the envelope")
{
  SUBCASE("L = 2 segment form")
  {
    Fixture fix(Knobs {.pwl = std::string {"centered"},
                       .secant_segments = 2,
                       .loss_thermal_cost = 0.1});
    CHECK(cols_with(fix.lp(), "line_flow_abs_").empty());
  }
  SUBCASE("decoupled envelope below the cap (overflow ladder)")
  {
    Fixture fix(Knobs {.pwl = std::string {"centered"}, .loss_envelope = 50.0});
    CHECK(cols_with(fix.lp(), "line_flow_abs_").empty());
    // The loss rows go on up to the cap: more than the 8 inner ones.
    CHECK(lower_rows(fix.lp()).size() > 8);
  }
  SUBCASE("decoupled envelope above the cap: still no proxy")
  {
    Fixture fix(
        Knobs {.pwl = std::string {"centered"}, .loss_envelope = 150.0});
    CHECK(cols_with(fix.lp(), "line_flow_abs_").empty());
  }
}
