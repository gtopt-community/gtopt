// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// test_line_losses_p2l.cpp — the "P2L" piece layout of
// ``tangent_signed_flow``: ``line_losses_pwl = mean_value`` (secants
// lowered by c·w²/6, the least-squares line of c·f² per piece) with
// ``line_losses_secant_nodes = quadratic`` (breakpoints x_j = F·(j/m)²).
//
// Pins, on a 2-bus line with c = R/V² = 1e-3 and F = 100 MW (K = 16,
// m = 8 pieces per direction, the study's layout):
//   a) the rows: ``ℓ ≥ ±c·F·(a+b)·f − c·F²·(a·b + (b−a)²/6)`` for every
//      piece [a, b] (fractions of F) of a_k = (k/8)², a ±f pair each;
//   b) accuracy: the PWL error aggregated over flow distributions
//      (uniform and concentrated near zero, as in the study) is below
//      0.1 % of Σ c·f², where the centered uniform layout is off by
//      several % (+c·w²/24 bias per piece);
//   c) no dumping: with both bus prices above −loss_thermal_cost the
//      solved loss sits on its own rows; above c·f² only by the layout's
//      own c·w²/12 (mean-value pieces over-state at mid-piece by design);
//      below −loss_thermal_cost the loss column is filled to its bound
//      c·F², the documented channel;
//   d) strict footprint: no |f| proxy, chord, λ ladder or overflow column
//      on any line (L > 1, SOS2, one-way, decoupled envelopes); the loss
//      column bound c·F² is the only upper limit of ℓ and every other
//      row on ℓ is a ``≥`` lower row (bus balances aside);
//   e) unset options rebuild today's LP element for element;
//   f) small JSON e2e: 3-bus meshed case, 24 blocks, the booked loss of
//      every line-block within [−c·w²/6, +c·w²/12] of c·f² and the total
//      within 1 % of Σ c·f².

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <format>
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

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace test_line_losses_p2l_ns
{
namespace
{

constexpr double kR = 0.1;
constexpr double kV = 10.0;
constexpr double kC = kR / (kV * kV);  // 1e-3 per MW
constexpr double kF = 100.0;
constexpr int kK = 16;  // m = 8 pieces per direction
constexpr int kM = 8;

struct Knobs
{
  int K = kK;
  std::optional<std::string> pwl {"mean_value"};  ///< model_options
  std::optional<std::string> nodes {"quadratic"};  ///< model_options
  std::optional<std::string> line_pwl {};  ///< Line override
  std::optional<std::string> line_nodes {};  ///< Line override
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

  static LpMatrixOptions names()
  {
    LpMatrixOptions bo;
    bo.col_with_names = true;
    bo.col_with_name_map = true;
    bo.row_with_names = true;
    bo.row_with_name_map = true;
    return bo;
  }

private:
  static System make_system(const Knobs& k)
  {
    System s {
        .name = "P2L2Bus",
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
    if (k.line_nodes) {
      ln.line_losses_secant_nodes = *k.line_nodes;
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
    opts.model_options.line_losses_secant_nodes = k.nodes;
    opts.lp_matrix_options = names();
    return PlanningOptionsLP(opts);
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

/// Lower envelope of ``ℓ`` implied by the LP rows at signed flow ``x``
/// (the P2L rows sit on the flow column only).
[[nodiscard]] double envelope_at(const LinearInterface& li,
                                 const std::vector<RowIndex>& rows,
                                 ColIndex loss,
                                 ColIndex flow,
                                 double x)
{
  double lb = 0.0;
  for (const auto& r : rows) {
    const double lhs = li.get_coeff(r, flow) * x;
    lb = std::max(
        lb, (li.get_row_low()[value_of(r)] - lhs) / li.get_coeff(r, loss));
  }
  return lb;
}

/// The study's P2L layout (``lay.py``: ``chords(uni(8)**2, 1/6)``) as
/// ``(sigma, tau)`` pairs: row ``ℓ ≥ c·F·sigma·|f| − c·F²·tau``.
[[nodiscard]] std::vector<std::pair<double, double>> study_p2l()
{
  constexpr std::array<double, kM + 1> bp {
      0.0,
      0.015625,
      0.0625,
      0.140625,
      0.25,
      0.390625,
      0.5625,
      0.765625,
      1.0,
  };
  std::vector<std::pair<double, double>> out;
  for (std::size_t k = 1; k < bp.size(); ++k) {
    const double a = bp[k - 1];
    const double b = bp[k];
    out.emplace_back(a + b, (a * b) + ((b - a) * (b - a) / 6.0));
  }
  return out;
}

/// The P2L PWL of ``c·x²`` evaluated directly from the study layout.
[[nodiscard]] double p2l_pwl(double x, double F = kF)
{
  const double ax = std::abs(x) / F;
  double lb = 0.0;
  for (const auto& [s, t] : study_p2l()) {
    lb = std::max(lb, kC * F * F * ((s * ax) - t));
  }
  return lb;
}

/// Width (fraction of F) of the P2L piece holding ``|x|/F``.
[[nodiscard]] double p2l_width(double x)
{
  const double a = std::min(std::abs(x) / kF, 1.0);
  const double j = std::min(std::ceil(std::sqrt(a) * kM), double {kM});
  const double jj = std::max(j, 1.0);
  return ((2.0 * jj) - 1.0) / (kM * kM);
}

/// Element-wise comparison of two LPs (bounds, costs, coefficients,
/// row names).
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
  };
}

/// The strict footprint: no |f| proxy / λ / overflow column, ``ℓ``
/// bounded by ``expected_ub`` and every non-balance row on ``ℓ`` a
/// ``loss_link`` row of sense ``≥`` with a positive ``ℓ`` coefficient.
void check_strict_footprint(LinearInterface& li, double expected_ub)
{
  CHECK(cols_with(li, "line_flow_abs").empty());
  CHECK(cols_with(li, "line_flow_lambda").empty());
  CHECK(cols_with(li, "line_flow_overflow").empty());
  const auto loss = col_of(li, "line_lossp_");
  CHECK(li.get_col_low()[value_of(loss)] == 0.0);
  CHECK(li.get_col_upp()[value_of(loss)] == doctest::Approx(expected_ub));
  int n_lower = 0;
  for (const auto& [name, idx] : li.row_name_map()) {
    const double a = li.get_coeff(idx, loss);
    if (a == 0.0 || name.contains("bus_balance")) {
      continue;
    }
    CAPTURE(name);
    CHECK(name.contains("line_loss_link"));
    CHECK(a > 0.0);
    CHECK(li.is_pos_inf(li.get_row_upp()[value_of(idx)]));
    ++n_lower;
  }
  CHECK(n_lower > 0);
  CHECK(static_cast<std::size_t>(n_lower) == lower_rows(li).size());
}

}  // namespace

TEST_CASE("P2L — geometry helpers and option names")  // NOLINT
{
  using line_losses::tsf_pieces_per_direction;
  using line_losses::tsf_secant_nodes;
  CHECK(tsf_secant_shift(LineLossPwl::mean_value)
        == doctest::Approx(1.0 / 6.0));
  CHECK(tsf_secant_shift(LineLossPwl::centered) == 0.125);
  CHECK(tsf_uses_secant_rows(LineLossPwl::mean_value));
  CHECK(tsf_signed_flow_only(LineLossPwl::mean_value));
  CHECK_FALSE(tsf_signed_flow_only(LineLossPwl::centered));
  CHECK_FALSE(tsf_signed_flow_only(LineLossPwl::secant));
  CHECK_FALSE(tsf_signed_flow_only(LineLossPwl::tangent));
  CHECK(enum_from_name<LineLossPwl>("mean_value").value_or(LineLossPwl::tangent)
        == LineLossPwl::mean_value);
  CHECK(enum_from_name<LineLossSecantNodes>("quadratic")
            .value_or(LineLossSecantNodes::uniform)
        == LineLossSecantNodes::quadratic);
  CHECK_FALSE(enum_from_name<LineLossSecantNodes>("cubic").has_value());
  CHECK(tsf_pieces_per_direction(kK, LineLossPwl::mean_value) == kM);
  // Unset / unknown global names resolve to the historical defaults.
  PlanningOptions po;
  CHECK(PlanningOptionsLP(po).line_losses_secant_nodes()
        == LineLossSecantNodes::uniform);
  po.model_options.line_losses_secant_nodes = OptName {"nonsense"};
  CHECK(PlanningOptionsLP(po).line_losses_secant_nodes()
        == LineLossSecantNodes::uniform);
  po.model_options.line_losses_secant_nodes = OptName {"quadratic"};
  CHECK(PlanningOptionsLP(po).line_losses_secant_nodes()
        == LineLossSecantNodes::quadratic);

  const auto q = tsf_secant_nodes(kF, kM, LineLossSecantNodes::quadratic);
  const auto study = study_p2l();
  REQUIRE(q.size() == kM + 1);
  CHECK(q.front() == 0.0);
  CHECK(q.back() == kF);
  for (int j = 0; j <= kM; ++j) {
    CHECK(q[static_cast<std::size_t>(j)]
          == doctest::Approx(kF * j * j / (kM * kM)));
  }
  // Uniform nodes: the historical expression, bit for bit.
  const auto u = tsf_secant_nodes(kF, kM, LineLossSecantNodes::uniform);
  const auto u0 = tsf_secant_nodes(kF, kM);
  REQUIRE(u.size() == kM + 1);
  for (int j = 0; j < kM; ++j) {
    CHECK(u[static_cast<std::size_t>(j)] == kF * j / kM);
    CHECK(u0[static_cast<std::size_t>(j)] == u[static_cast<std::size_t>(j)]);
  }
}

TEST_CASE("P2L — rows equal the study layout (K = 16, m = 8)")  // NOLINT
{
  Fixture fix(Knobs {});
  auto& li = fix.lp();
  const auto loss = col_of(li, "line_lossp_");
  const auto flow = col_of(li, "line_flows_");
  const auto rows = lower_rows(li);
  REQUIRE(rows.size() == 2 * kM);  // a ±f pair per piece

  // Normalised (slope on f, rhs) per row: ℓ ≥ slope·f + rhs.
  std::vector<std::pair<double, double>> got;
  int n_pos = 0;
  for (const auto& r : rows) {
    const double a = li.get_coeff(r, loss);
    const double slope = -li.get_coeff(r, flow) / a;
    n_pos += slope > 0.0 ? 1 : 0;
    got.emplace_back(std::abs(slope), li.get_row_low()[value_of(r)] / a);
    // Only ℓ and f in each row (no |f| proxy).
    CHECK(li.is_pos_inf(li.get_row_upp()[value_of(r)]));
  }
  CHECK(n_pos == kM);
  std::ranges::sort(got);
  const auto study = study_p2l();
  for (std::size_t k = 0; k < study.size(); ++k) {
    const auto& [sigma, tau] = study[k];
    CAPTURE(k);
    for (const std::size_t side : {std::size_t {0}, std::size_t {1}}) {
      const auto& g = got[(2 * k) + side];
      CHECK(g.first == doctest::Approx(kC * kF * sigma).epsilon(1e-12));
      CHECK(g.second == doctest::Approx(-kC * kF * kF * tau).epsilon(1e-12));
    }
  }
  // Hand-checked first and last pieces: [0, 1/64] and [49/64, 1].
  CHECK(got.front().first == doctest::Approx(kC * kF / 64.0));
  CHECK(got.front().second
        == doctest::Approx(-kC * kF * kF / (64.0 * 64.0 * 6.0)));
  CHECK(got.back().first == doctest::Approx(kC * kF * (113.0 / 64.0)));
  CHECK(got.back().second
        == doctest::Approx(
            -kC * kF * kF
            * ((49.0 / 64.0) + (15.0 * 15.0 / (64.0 * 64.0 * 6.0)))));
  // Per-line override gives the same LP.
  Fixture per_line(Knobs {
      .pwl = std::nullopt,
      .nodes = std::nullopt,
      .line_pwl = "mean_value",
      .line_nodes = "quadratic",
  });
  CHECK(same_lp(li, per_line.lp()));
}

TEST_CASE(
    "P2L — strict footprint: loss bound c·F² is the only upper "
    "limit")  // NOLINT
{
  SUBCASE("two-sided, single piece")
  {
    Fixture fix(Knobs {});
    check_strict_footprint(fix.lp(), kC * kF * kF);
  }
  SUBCASE("loss_secant_segments = 3 is ignored (no chord, no v_l)")
  {
    Fixture fix(Knobs {.secant_segments = 3, .loss_thermal_cost = 0.5});
    check_strict_footprint(fix.lp(), kC * kF * kF);
    CHECK(lower_rows(fix.lp()).size() == 2 * kM);
    Fixture plain(Knobs {.loss_thermal_cost = 0.5});
    CHECK(same_lp(fix.lp(), plain.lp()));
  }
  SUBCASE("loss_use_sos2 is ignored (no λ ladder, pure LP)")
  {
    Fixture fix(Knobs {.secant_segments = 2, .use_sos2 = true});
    check_strict_footprint(fix.lp(), kC * kF * kF);
    Fixture plain(Knobs {});
    CHECK(same_lp(fix.lp(), plain.lp()));
  }
  SUBCASE("one-way line: rows on s·f, no chord on f")
  {
    Fixture fix(Knobs {.flow_direction = "ab"});
    auto& li = fix.lp();
    check_strict_footprint(li, kC * kF * kF);
    CHECK(lower_rows(li).size() == kM);
    const auto s = solve(fix);
    CHECK(s.flow > 0.0);
    CHECK(s.loss == doctest::Approx(p2l_pwl(s.flow)).scale(1.0));
  }
  SUBCASE("decoupled envelope below the cap: overflow pieces on ±f")
  {
    Fixture fix(Knobs {.loss_envelope = 50.0});
    auto& li = fix.lp();
    check_strict_footprint(li, kC * kF * kF);
    CHECK(lower_rows(li).size() > 2 * kM);
    const auto loss = col_of(li, "line_lossp_");
    const auto flow = col_of(li, "line_flows_");
    const auto rows = lower_rows(li);
    // Inside the envelope: the P2L of F = 50; past it, within the
    // mean-value band of the (≤ 1.4 ratio) overflow pieces.
    for (const double x : {-37.0, -5.0, 0.0, 3.0, 20.0, 50.0}) {
      CHECK(envelope_at(li, rows, loss, flow, x)
            == doctest::Approx(p2l_pwl(x, 50.0)).scale(1.0));
    }
    for (const double x : {60.0, 75.0, -90.0, 100.0}) {
      const double err = envelope_at(li, rows, loss, flow, x) - (kC * x * x);
      CHECK(err <= (kC * 50.0 * 50.0 / 12.0) + 1e-9);
      CHECK(err >= -(kC * 50.0 * 50.0 / 6.0) - 1e-9);
    }
  }
  SUBCASE("decoupled envelope above the cap: bound = PWL at the cap")
  {
    // envelope 150, cap 100: the piece [84.375, 114.84] puts the
    // mean-value PWL at 100 above c·100², so the bound is raised to it
    // (the minimum keeping |f| = 100 feasible).
    Fixture fix(Knobs {.loss_envelope = 150.0});
    const double at_cap = p2l_pwl(kF, 150.0);
    CHECK(at_cap > kC * kF * kF);
    check_strict_footprint(fix.lp(), at_cap);
  }
}

TEST_CASE("P2L — aggregated PWL error below 0.1 % of c·f²")  // NOLINT
{
  // Aggregate relative error  Σ w(x)·(PWL(x) − c·x²) / Σ w(x)·c·x²  over
  // flow densities w on [0, F]: uniform (mean-value pieces are unbiased
  // there by construction) and concentrated near zero flow (exponential
  // with mean 0.1·F, half-normal σ = 0.1·F and the harder mean 0.05·F).
  // The max pointwise error is c·w_8²/6 = 0.92 % of c·F² (last piece,
  // w_8 = 15/64), so the 0.1 % target is on the aggregate.  The PWL is read off
  // the LP rows.
  Fixture fix(Knobs {});
  auto& li = fix.lp();
  const auto loss = col_of(li, "line_lossp_");
  const auto flow = col_of(li, "line_flows_");
  const auto rows = lower_rows(li);
  Fixture cen(Knobs {.pwl = "centered", .nodes = "uniform"});
  auto& lc = cen.lp();
  const auto loss_c = col_of(lc, "line_lossp_");
  const auto flow_c = col_of(lc, "line_flows_");
  const auto rows_c = lower_rows(lc);

  constexpr int kN = 20000;
  std::vector<double> xs;
  std::vector<double> e_p2l;
  std::vector<double> e_cen;
  for (int i = 0; i <= kN; ++i) {
    const double x = kF * i / kN;
    xs.push_back(x);
    e_p2l.push_back(envelope_at(li, rows, loss, flow, x) - (kC * x * x));
    e_cen.push_back(envelope_at(lc, rows_c, loss_c, flow_c, x) - (kC * x * x));
  }
  struct Density
  {
    std::string_view name;
    double (*w)(double);
  };
  const std::array<Density, 5> dens {
      Density {.name = "uniform", .w = [](double) { return 1.0; }},
      Density {.name = "exp 0.1F",
               .w = [](double x) { return std::exp(-x / (0.1 * kF)); }},
      Density {.name = "half-normal 0.1F",
               .w = [](double x)
               { return std::exp(-x * x / (2.0 * 0.01 * kF * kF)); }},
      Density {.name = "exp 0.05F",
               .w = [](double x) { return std::exp(-x / (0.05 * kF)); }},
      Density {.name = "half-normal 0.3F",
               .w = [](double x)
               { return std::exp(-x * x / (2.0 * 0.09 * kF * kF)); }},
  };
  for (const auto& d : dens) {
    double num = 0.0;
    double num_c = 0.0;
    double den = 0.0;
    for (std::size_t i = 0; i < xs.size(); ++i) {
      const double w = d.w(xs[i]);
      num += w * e_p2l[i];
      num_c += w * e_cen[i];
      den += w * kC * xs[i] * xs[i];
    }
    CAPTURE(d.name);
    CAPTURE(num / den);
    CAPTURE(num_c / den);
    CHECK(std::abs(num / den) < 1e-3);
    // The centered uniform K = 16 layout keeps the +c·w²/24 bias.
    CHECK(num_c / den > 1e-3);
    CHECK(std::abs(num / den) < num_c / den);
  }
  // Pointwise: within [−c·w²/6, +c·w²/12] of its own piece, exact at 0.
  CHECK(envelope_at(li, rows, loss, flow, 0.0) == 0.0);
  for (std::size_t i = 0; i < xs.size(); i += 7) {
    const double w = p2l_width(xs[i]) * kF;
    CAPTURE(xs[i]);
    CHECK(e_p2l[i] <= (kC * w * w / 12.0) + 1e-12);
    CHECK(e_p2l[i] >= -(kC * w * w / 6.0) - 1e-12);
  }
}

TEST_CASE("P2L — no dumping above the rows while prices > −ε")  // NOLINT
{
  // ε = loss_thermal_cost = 0.5 $/MWh on ℓ; the loss is split half /
  // half to the buses, so one more MWh of ℓ earns −(π_a + π_b)/2 and
  // costs ε.  Generator cost p sets both bus prices ≈ p.
  constexpr double kEps = 0.5;
  for (const double p : {10.0, 0.0, -0.2, -0.45}) {
    for (const double D : {0.5, 3.0, 20.0, 60.0, 95.0}) {
      CAPTURE(p);
      CAPTURE(D);
      Fixture fix(Knobs {
          .demand = D,
          .gcost = p,
          .loss_thermal_cost = kEps,
      });
      const auto s = solve(fix);
      // The loss sits on its own rows (no dumping) ...
      CHECK(s.loss
            == doctest::Approx(p2l_pwl(s.flow)).epsilon(1e-7).scale(1.0));
      CHECK(s.flow - (s.loss / 2.0) == doctest::Approx(D));
      // ... and above c·f² only by the layout's own c·w²/12.
      const double w = p2l_width(s.flow) * kF;
      CHECK(s.loss - (kC * s.flow * s.flow) <= (kC * w * w / 12.0) + 1e-7);
    }
  }
  // Below −ε the channel opens: with no |f| proxy and no chord the loss
  // column fills to its bound c·F² (the only upper limit).  The flow is
  // whatever carries D + ℓ/2.
  Fixture sink(Knobs {
      .demand = 20.0,
      .gcost = -0.6,
      .loss_thermal_cost = kEps,
  });
  const auto s = solve(sink);
  CHECK(s.loss == doctest::Approx(kC * kF * kF));
  CHECK(s.loss > p2l_pwl(s.flow) + 1.0);
}

TEST_CASE("P2L — unset options rebuild today's LP")  // NOLINT
{
  // Unset nodes = uniform; the node option is ignored under tangent.
  for (const auto* pwl : {"tangent", "secant", "centered"}) {
    for (const int K : {8, 16}) {
      CAPTURE(pwl);
      CAPTURE(K);
      Fixture unset(Knobs {.K = K, .pwl = std::string {pwl}, .nodes = {}});
      Fixture uniform(
          Knobs {.K = K, .pwl = std::string {pwl}, .nodes = "uniform"});
      CHECK(same_lp(unset.lp(), uniform.lp()));
      if (std::string_view {pwl} == "tangent") {
        Fixture quad(Knobs {.K = K, .pwl = std::string {pwl}});
        CHECK(same_lp(unset.lp(), quad.lp()));
      }
    }
  }
  // Fully unset (tangent, uniform) = explicit defaults.
  Fixture none(Knobs {.pwl = {}, .nodes = {}});
  Fixture expl(Knobs {.pwl = "tangent", .nodes = "uniform"});
  CHECK(same_lp(none.lp(), expl.lp()));
  // L > 1 without SOS2 has no chord by default (no |f| proxy), so the
  // quadratic nodes apply as they do for L = 1: the same LP as L = 1.
  Fixture cq(Knobs {.pwl = "centered",
                    .nodes = "quadratic",
                    .secant_segments = 2,
                    .loss_thermal_cost = 0.1});
  Fixture cq1(Knobs {
      .pwl = "centered", .nodes = "quadratic", .loss_thermal_cost = 0.1});
  CHECK(same_lp(cq.lp(), cq1.lp()));
  // mean_value with uniform nodes = the centered rows shifted further by
  // c·w²/24 (same rows, same columns, RHS lower).
  Fixture mu(Knobs {.pwl = "mean_value", .nodes = "uniform"});
  Fixture cc(Knobs {.pwl = "centered", .nodes = "uniform"});
  CHECK(mu.lp().get_numrows() == cc.lp().get_numrows());
  CHECK(mu.lp().get_numcols() == cc.lp().get_numcols());
  const double w = kF / kM;
  const auto rm = lower_rows(mu.lp());
  const auto rc = lower_rows(cc.lp());
  REQUIRE(rm.size() == rc.size());
  for (std::size_t i = 0; i < rm.size(); ++i) {
    CHECK(mu.lp().get_row_low()[value_of(rm[i])]
          == doctest::Approx(cc.lp().get_row_low()[value_of(rc[i])]
                             - (kC * w * w / 24.0)));
  }
}

TEST_CASE("P2L — e2e JSON: 3-bus meshed case, 24 blocks")  // NOLINT
{
  // Triangle b1-b2-b3 with Kirchhoff; cheap generation at b1, dearer at
  // b2, a daily load shape at b3.  Every line tangent_signed_flow with
  // P2L (K = 16), loss_thermal_cost 0.5 $/MWh.  The booked loss of every
  // line-block must stay within [−c·w²/6, +c·w²/12] of c·f² (w = width
  // of the piece holding |f|) and the total within 1 % of Σ c·f².
  constexpr std::array<double, 24> load {
      60,  55,  52,  50,  52,  60,  75,  95,  110, 120, 125, 128,
      130, 128, 125, 120, 118, 125, 140, 150, 140, 120, 95,  75,
  };
  std::string blocks;
  std::string dem;
  for (std::size_t b = 0; b < load.size(); ++b) {
    blocks += std::format(
        R"({}{{"uid": {}, "duration": 1}})", b == 0 ? "" : ",", b + 1);
    dem += std::format("{}{}", b == 0 ? "" : ",", load[b]);
  }
  const auto json = std::format(
      R"({{
  "options": {{
    "method": "monolithic",
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false,
      "use_kirchhoff": true,
      "demand_fail_cost": 1000.0,
      "scale_objective": 1.0,
      "line_losses_mode": "tangent_signed_flow",
      "loss_segments": 16,
      "loss_thermal_cost": 0.5,
      "line_losses_pwl": "mean_value",
      "line_losses_secant_nodes": "quadratic"
    }}
  }},
  "simulation": {{
    "block_array": [{}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 24}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "p2l_3bus",
    "bus_array": [
      {{"uid": 1, "name": "b1"}},
      {{"uid": 2, "name": "b2"}},
      {{"uid": 3, "name": "b3"}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 20.0, "capacity": 300}},
      {{"uid": 2, "name": "g2", "bus": 2, "gcost": 45.0, "capacity": 300}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d3", "bus": 3, "lmax": [[{}]]}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "voltage": 220,
        "resistance": 9.68, "reactance": 48.4, "tmax_ab": 150, "tmax_ba": 150}},
      {{"uid": 2, "name": "l13", "bus_a": 1, "bus_b": 3, "voltage": 220,
        "resistance": 14.52, "reactance": 72.6, "tmax_ab": 120, "tmax_ba": 120}},
      {{"uid": 3, "name": "l23", "bus_a": 2, "bus_b": 3, "voltage": 220,
        "resistance": 7.26, "reactance": 36.3, "tmax_ab": 150, "tmax_ba": 150}}
    ]
  }}
}})",
      blocks,
      dem);
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  planning.options.lp_matrix_options = Fixture::names();
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp, Fixture::names());
  auto&& li = system_lp.linear_interface();
  const auto r = li.resolve();
  REQUIRE(r.has_value());
  REQUIRE(li.is_optimal());
  const auto sol = li.get_col_sol();

  // c and F per line uid.
  const std::array<double, 3> c {
      9.68 / (220.0 * 220.0),
      14.52 / (220.0 * 220.0),
      7.26 / (220.0 * 220.0),
  };
  const std::array<double, 3> F {150.0, 120.0, 150.0};
  const auto& cmap = li.col_name_map();
  double booked = 0.0;
  double exact = 0.0;
  int n = 0;
  int loaded = 0;
  for (const auto& [name, idx] : cmap) {
    constexpr std::string_view kFlow = "line_flows_";
    if (!name.starts_with(kFlow)) {
      continue;
    }
    const std::string suffix {name.substr(kFlow.size())};
    const auto it = cmap.find("line_lossp_" + suffix);
    REQUIRE(it != cmap.end());
    const auto uid = static_cast<std::size_t>(std::stoi(suffix)) - 1;
    REQUIRE(uid < 3);
    const double f = sol[value_of(idx)];
    const double l = sol[value_of(it->second)];
    const double q = c[uid] * f * f;
    const double a = std::min(std::abs(f) / F[uid], 1.0);
    const double j =
        std::max(std::min(std::ceil(std::sqrt(a) * kM), double {kM}), 1.0);
    const double w = F[uid] * ((2.0 * j) - 1.0) / (kM * kM);
    CAPTURE(name);
    CAPTURE(f);
    CHECK(l - q <= (c[uid] * w * w / 12.0) + 1e-6);
    CHECK(l - q >= -(c[uid] * w * w / 6.0) - 1e-6);
    booked += l;
    exact += q;
    ++n;
    loaded += std::abs(f) > 0.05 * F[uid] ? 1 : 0;
  }
  CHECK(n == 3 * 24);
  CHECK(loaded > 24);
  REQUIRE(exact > 0.0);
  MESSAGE("P2L e2e: booked " << booked << " MWh, exact " << exact
                             << " MWh, rel " << ((booked - exact) / exact));
  CHECK(std::abs(booked - exact) / exact < 0.01);
}

TEST_CASE("P2L — JSON keys land on their own fields")  // NOLINT
{
  // Neighbouring string options with distinct values: a member-order
  // slip between the struct and its JSON contract would swap them.
  const auto planning = gtopt::test_json::planning_from_json_strict(R"({
  "options": {
    "model_options": {
      "line_losses_pwl": "mean_value",
      "line_losses_tangent_points": "minimax",
      "line_losses_secant_nodes": "quadratic",
      "line_direction_mode": "report"
    }
  },
  "system": {
    "name": "keys",
    "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
    "line_array": [
      {"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2,
       "line_losses_pwl": "centered",
       "line_losses_tangent_points": "rating",
       "line_losses_secant_nodes": "uniform",
       "flow_direction": "ab"}
    ]
  }
})");
  const auto& mo = planning.options.model_options;
  CHECK(mo.line_losses_pwl.value_or("") == "mean_value");
  CHECK(mo.line_losses_tangent_points.value_or("") == "minimax");
  CHECK(mo.line_losses_secant_nodes.value_or("") == "quadratic");
  CHECK(mo.line_direction_mode.value_or("") == "report");
  REQUIRE(planning.system.line_array.size() == 1);
  const auto& ln = planning.system.line_array.front();
  CHECK(ln.line_losses_pwl.value_or("") == "centered");
  CHECK(ln.line_losses_tangent_points.value_or("") == "rating");
  CHECK(ln.line_losses_secant_nodes.value_or("") == "uniform");
  CHECK(ln.flow_direction.value_or("") == "ab");
  const PlanningOptionsLP olp(planning.options);
  CHECK(olp.line_losses_secant_nodes() == LineLossSecantNodes::quadratic);
  CHECK(olp.line_losses_tangent_points() == LineLossTangentPoints::minimax);
  CHECK(olp.line_losses_pwl() == LineLossPwl::mean_value);
}

}  // namespace test_line_losses_p2l_ns
