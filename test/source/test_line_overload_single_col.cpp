// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// test_line_overload_single_col.cpp — signed-flow lines never carry a
// second flow-magnitude variable:
//   1) the overload band (``tmax_normal_*`` + ``overload_penalty``) is ONE
//      column ``o ≥ f − N_ab``, ``o ≥ −f − N_ba``, ``o ≥ 0`` with the
//      overload cost: closed-form cost in both directions, the same
//      optimum as a column per direction, outputs split by flow sign;
//   2) the |f| proxy ``flow_abs`` never exists by default — not with
//      ``loss_secant_segments > 1``, overload, one-way lines, a decoupled
//      envelope or an unlimited line;
//   3) past a decoupled envelope the loss rows go on up to the cap and
//      ``ℓ ≤ c·cap²``;
//   4) no loss dumping while the prices stay above −loss_thermal_cost.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <arrow/csv/api.h>
#include <arrow/io/api.h>
#include <arrow/scalar.h>
#include <arrow/table.h>
#include <doctest/doctest.h>
#include <gtopt/line_losses.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace test_line_overload_single_col_ns
{
namespace
{

constexpr double kR = 0.1;
constexpr double kV = 10.0;
constexpr double kC = kR / (kV * kV);  // 1e-3 per MW
constexpr double kCap = 100.0;
constexpr double kNab = 60.0;
constexpr double kNba = 40.0;  // asymmetric normal rating
constexpr double kPen = 7.0;

struct Layout
{
  std::string mode {"tangent_signed_flow"};
  std::optional<std::string> pwl {};
  std::optional<std::string> nodes {};
};

/// The layouts in use: lossless, tangents, secants, centred, P2L.
[[nodiscard]] std::vector<Layout> layouts()
{
  return {
      {.mode = "none"},
      {},
      {.pwl = "secant"},
      {.pwl = "centered"},
      {.pwl = "mean_value", .nodes = "quadratic"},
  };
}

struct Knobs
{
  Layout layout {};
  double demand = 80.0;  ///< at b2 (> 0: A→B) or, negated, at b1 (B→A)
  double gcost = 10.0;
  std::optional<double> penalty {kPen};
  double cap = kCap;  ///< 0 = no tmax
  std::optional<double> envelope {};
  int secant_segments = 0;
  std::optional<std::string> flow_direction {};
  std::optional<std::string> slack_bound {};
  std::optional<double> slack_ratio {};
  std::optional<std::string> thermal_mode {};
  double loss_thermal_cost = 0.0;
};

struct Fixture
{
  Simulation simulation {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 2.0,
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
  System system;
  std::filesystem::path dir;
  PlanningOptionsLP options;
  SimulationLP sim_lp;
  SystemLP sys_lp;

  explicit Fixture(const Knobs& k)
      : system(make_system(k))
      , dir(gtopt::test::unique_test_dir("overload_single"))
      , options(make_options(k, dir))
      , sim_lp(simulation, options)
      , sys_lp(system, sim_lp, names())
  {
  }

  [[nodiscard]] auto& lp() { return sys_lp.linear_interface(); }

private:
  static LpMatrixOptions names()
  {
    LpMatrixOptions bo;
    bo.col_with_names = true;
    bo.col_with_name_map = true;
    bo.row_with_names = true;
    bo.row_with_name_map = true;
    return bo;
  }

  static System make_system(const Knobs& k)
  {
    const bool forward = k.demand >= 0.0;
    const Uid gen_bus {forward ? 1 : 2};
    const Uid dem_bus {forward ? 2 : 1};
    Line ln {};
    ln.uid = Uid {1};
    ln.name = "l1";
    ln.bus_a = Uid {1};
    ln.bus_b = Uid {2};
    ln.voltage = kV;
    ln.resistance = kR;
    ln.line_losses_mode = OptName {k.layout.mode};
    ln.loss_segments = 16;
    ln.loss_thermal_cost = k.loss_thermal_cost;
    if (k.cap > 0.0) {
      ln.tmax_ab = k.cap;
      ln.tmax_ba = k.cap;
    }
    if (k.penalty) {
      ln.tmax_normal_ab = kNab;
      ln.tmax_normal_ba = kNba;
      ln.overload_penalty = k.penalty;
    }
    if (k.envelope) {
      ln.loss_envelope = k.envelope.value_or(0.0);
    }
    if (k.secant_segments > 0) {
      ln.loss_secant_segments = k.secant_segments;
    }
    if (k.flow_direction) {
      ln.flow_direction = *k.flow_direction;
    }
    if (k.slack_bound) {
      ln.overload_slack_bound = *k.slack_bound;
    }
    if (k.slack_ratio) {
      ln.max_overload_ratio = k.slack_ratio;
    }
    if (k.layout.pwl) {
      ln.line_losses_pwl = *k.layout.pwl;
    }
    if (k.layout.nodes) {
      ln.line_losses_secant_nodes = *k.layout.nodes;
    }
    if (k.thermal_mode) {
      ln.line_thermal_limit_mode = *k.thermal_mode;
    }
    return {
        .name = "OverloadSingleCol",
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
                    .bus = dem_bus,
                    .capacity = std::abs(k.demand),
                },
            },
        .generator_array =
            {
                {
                    .uid = Uid {1},
                    .name = "g1",
                    .bus = gen_bus,
                    .gcost = k.gcost,
                    .capacity = 1000.0,
                },
            },
        .line_array = {ln},
    };
  }

  static PlanningOptionsLP make_options(const Knobs& /*k*/,
                                        const std::filesystem::path& dir)
  {
    PlanningOptions opts;
    opts.output_directory = dir.string();
    opts.output_format = DataFormat::csv;
    opts.output_compression = CompressionCodec::uncompressed;
    opts.write_out = OutputSelection {OutputFlags::all};
    opts.model_options.use_single_bus = false;
    opts.model_options.use_kirchhoff = false;
    opts.model_options.scale_objective = 1.0;
    opts.model_options.demand_fail_cost = 1000.0;
    opts.model_options.unlimited_line_losses = OptName {"keep"};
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
  return out;
}

[[nodiscard]] std::size_t rows_with(const LinearInterface& li,
                                    std::string_view substr)
{
  return static_cast<std::size_t>(std::ranges::count_if(
      li.row_name_map(),
      [&](const auto& kv) { return kv.first.contains(substr); }));
}

[[nodiscard]] ColIndex flow_col(const LinearInterface& li)
{
  auto c = cols_with(li, "line_flows_");
  if (c.empty()) {
    c = cols_with(li, "line_flowp_");
  }
  REQUIRE(c.size() == 1);
  return c.front();
}

struct Solved
{
  double flow {};
  double loss {};
  double over {};
  double obj {};
};

[[nodiscard]] Solved solve(Fixture& fix)
{
  auto& li = fix.lp();
  const auto r = li.resolve();
  REQUIRE(r.has_value());
  REQUIRE(r.value() == 0);
  const auto sol = li.get_col_sol();
  const auto value = [&](std::string_view name)
  {
    double v = 0.0;
    for (const auto c : cols_with(li, name)) {
      v += sol[value_of(c)];
    }
    return v;
  };
  return {
      .flow = sol[value_of(flow_col(li))],
      .loss = value("line_lossp_"),
      .over = value("line_overload_"),
      .obj = li.get_obj_value(),
  };
}

/// First data value of ``Line/<name>.csv``.
[[nodiscard]] std::optional<double> csv_value(const std::filesystem::path& dir,
                                              std::string_view name)
{
  const auto line_dir = dir / "Line";
  if (!std::filesystem::exists(line_dir)) {
    return std::nullopt;
  }
  for (const auto& e : std::filesystem::recursive_directory_iterator(line_dir))
  {
    if (!e.is_regular_file()
        || !e.path().string().contains(std::format("/{}", name)))
    {
      continue;
    }
    const auto input = arrow::io::ReadableFile::Open(e.path().string());
    REQUIRE(input.ok());
    const auto reader =
        arrow::csv::TableReader::Make(arrow::io::default_io_context(),
                                      *input,
                                      arrow::csv::ReadOptions::Defaults(),
                                      arrow::csv::ParseOptions::Defaults(),
                                      arrow::csv::ConvertOptions::Defaults());
    REQUIRE(reader.ok());
    const auto table = (*reader)->Read();
    REQUIRE(table.ok());
    if ((*table)->num_rows() == 0) {
      return std::nullopt;  // all-zero stream
    }
    const auto col = (*table)->column((*table)->num_columns() - 1);
    const auto cell = col->GetScalar(0);
    REQUIRE(cell.ok());
    return std::stod((*cell)->ToString());
  }
  return std::nullopt;
}

}  // namespace

TEST_CASE("signed-flow overload — one column, closed-form cost")  // NOLINT
{
  for (const auto& layout : layouts()) {
    for (const double demand : {80.0, 50.0, -80.0, -30.0}) {
      const std::string pwl = layout.pwl.value_or("-");
      CAPTURE(layout.mode);
      CAPTURE(pwl);
      CAPTURE(demand);
      Fixture fix(Knobs {.layout = layout, .demand = demand});
      auto& li = fix.lp();
      CHECK(cols_with(li, "line_flow_abs").empty());
      CHECK(cols_with(li, "line_overloadp").empty());
      CHECK(cols_with(li, "line_overloadn").empty());
      REQUIRE(cols_with(li, "line_overload_").size() == 1);
      CHECK(rows_with(li, "line_overloadp_") == 1);
      CHECK(rows_with(li, "line_overloadn_") == 1);
      // The larger headroom: 100 − 40.
      CHECK(li.get_col_upp()[value_of(cols_with(li, "line_overload_").front())]
            == doctest::Approx(kCap - kNba));
      if (layout.mode != "none") {
        CHECK(li.get_col_upp()[value_of(cols_with(li, "line_lossp_").front())]
              == doctest::Approx(kC * kCap * kCap));
      }

      const auto s = solve(fix);
      CHECK(s.flow * demand > 0.0);
      const double over = std::max({s.flow - kNab, -s.flow - kNba, 0.0});
      CHECK(s.over == doctest::Approx(over).epsilon(1e-7));
      // 2 h block: energy (demand + loss) and the overload.
      CHECK(s.obj
            == doctest::Approx(
                   2.0 * ((10.0 * (std::abs(demand) + s.loss)) + (kPen * over)))
                   .epsilon(1e-7));

      // Outputs: the overload under the direction of the flow.
      fix.sys_lp.write_out();
      const double p = csv_value(fix.dir, "overloadp_sol").value_or(0.0);
      const double n = csv_value(fix.dir, "overloadn_sol").value_or(0.0);
      CHECK(p == doctest::Approx(demand > 0.0 ? over : 0.0).epsilon(1e-6));
      CHECK(n == doctest::Approx(demand < 0.0 ? over : 0.0).epsilon(1e-6));
    }
  }
}

TEST_CASE(  // NOLINT
    "signed-flow overload — same optimum as a column per direction")
{
  for (const auto& layout : layouts()) {
    for (const double demand : {90.0, 45.0, -90.0, -45.0}) {
      CAPTURE(layout.mode);
      CAPTURE(demand);
      Fixture fresh(Knobs {.layout = layout, .demand = demand});
      const auto now = solve(fresh);

      // The former pair, added by hand to the line without a band.
      Fixture old(Knobs {
          .layout = layout,
          .demand = demand,
          .penalty = std::nullopt,
      });
      auto& li = old.lp();
      const auto flow = flow_col(li);
      for (const auto& [sign, normal] :
           {std::pair {1.0, kNab}, std::pair {-1.0, kNba}})
      {
        const auto o = li.add_col(SparseCol {
            .lowb = 0.0,
            .uppb = kCap - normal,
            .cost = 2.0 * kPen,
        });
        auto row = SparseRow {}.less_equal(normal);
        row[flow] = sign;
        row[o] = -1.0;
        [[maybe_unused]] const auto idx = li.add_row(row);
      }
      const auto before = solve(old);
      CHECK(now.flow == doctest::Approx(before.flow).epsilon(1e-7));
      CHECK(now.loss == doctest::Approx(before.loss).epsilon(1e-7));
      CHECK(now.obj == doctest::Approx(before.obj).epsilon(1e-7));
    }
  }
}

TEST_CASE("signed-flow overload — the hard cap and ratio bounds")  // NOLINT
{
  const Layout p2l {.pwl = "mean_value", .nodes = "quadratic"};
  SUBCASE("hard cap in each direction")
  {
    for (const double demand : {150.0, -150.0}) {
      CAPTURE(demand);
      Fixture fix(Knobs {.layout = {.mode = "none"}, .demand = demand});
      const auto s = solve(fix);
      CHECK(std::abs(s.flow) == doctest::Approx(kCap));
      CHECK(s.over == doctest::Approx(kCap - (demand > 0.0 ? kNab : kNba)));
    }
  }
  SUBCASE("ratio bound: each direction keeps its own cap")
  {
    // 25 % above normal: 75 MW A→B (column bound 15), 50 MW B→A (10, a
    // row because the column carries the larger bound).
    for (const auto& [demand, cap] :
         {std::pair {150.0, 75.0}, std::pair {-150.0, 50.0}})
    {
      CAPTURE(demand);
      Fixture fix(Knobs {
          .layout = p2l,
          .demand = demand,
          .slack_bound = "ratio",
          .slack_ratio = 0.25,
      });
      CHECK(rows_with(fix.lp(), "line_overload_capn_") == 1);
      CHECK(rows_with(fix.lp(), "line_overload_capp_") == 0);
      CHECK(std::abs(solve(fix).flow) == doctest::Approx(cap));
    }
  }
  SUBCASE("sending / full limit: the loss share is in both rows")
  {
    for (const auto& [mode, share] :
         {std::pair {"sending", 0.5}, std::pair {"full", 1.0}})
    {
      for (const double demand : {70.0, -70.0}) {
        CAPTURE(mode);
        CAPTURE(demand);
        Fixture fix(Knobs {
            .layout = p2l,
            .demand = demand,
            .thermal_mode = mode,
        });
        const auto s = solve(fix);
        CHECK(s.loss > 1.0);
        CHECK(s.over
              == doctest::Approx(std::abs(s.flow) + (share * s.loss)
                                 - (demand > 0.0 ? kNab : kNba)));
      }
    }
  }
}

TEST_CASE("signed flow — no flow_abs by default, any L")  // NOLINT
{
  for (const auto& layout : layouts()) {
    const std::string pwl = layout.pwl.value_or("-");
    CAPTURE(layout.mode);
    CAPTURE(pwl);
    for (const bool overload : {false, true}) {
      const std::optional<double> pen =
          overload ? std::optional {kPen} : std::nullopt;
      CAPTURE(overload);
      const auto none = [&](const Knobs& k)
      {
        Fixture fix(k);
        return cols_with(fix.lp(), "line_flow_abs").empty()
            && cols_with(fix.lp(), "line_flow_overflow").empty()
            && rows_with(fix.lp(), "line_flow_abs") == 0;
      };
      CHECK(none({.layout = layout, .penalty = pen}));
      CHECK(none({.layout = layout, .penalty = pen, .envelope = 50.0}));
      CHECK(none({.layout = layout, .penalty = pen, .envelope = 150.0}));
      CHECK(none({.layout = layout, .penalty = pen, .flow_direction = "ab"}));
      CHECK(none({
          .layout = layout,
          .penalty = pen,
          .envelope = 50.0,
          .flow_direction = "ab",
      }));
      CHECK(none({
          .layout = layout,
          .penalty = pen,
          .cap = 0.0,
          .envelope = 50.0,
      }));
    }
  }
  // Not even an L-secant request (no SOS2) builds it: only the opt-in
  // ``loss_flow_abs_cost`` does (test_line_losses_flow_abs_cost.cpp).
  for (const int L : {2, 3, 5}) {
    CAPTURE(L);
    Fixture fix(Knobs {
        .layout = {.pwl = "centered"},
        .secant_segments = L,
        .loss_thermal_cost = 0.1,
    });
    CHECK(cols_with(fix.lp(), "line_flow_abs").empty());
    CHECK(rows_with(fix.lp(), "line_flow_abs") == 0);
  }
}

TEST_CASE(  // NOLINT
    "signed flow — loss rows up to the cap past a decoupled envelope")
{
  for (const auto& layout : layouts()) {
    if (layout.mode == "none") {
      continue;
    }
    for (const double demand : {90.0, -90.0}) {
      const std::string pwl = layout.pwl.value_or("-");
      CAPTURE(pwl);
      CAPTURE(demand);
      Fixture fix(Knobs {.layout = layout, .demand = demand, .envelope = 50.0});
      auto& li = fix.lp();
      CHECK(cols_with(li, "line_loss_overflow").empty());
      CHECK(li.get_col_upp()[value_of(cols_with(li, "line_lossp_").front())]
            == doctest::Approx(kC * kCap * kCap));
      const auto s = solve(fix);
      CHECK(std::abs(s.flow) > 90.0);
      // Ladder ratio ≤ 1.4: within 3 % of the quadratic.
      CHECK(s.loss == doctest::Approx(kC * s.flow * s.flow).epsilon(0.03));
    }
  }
}

TEST_CASE(  // NOLINT
    "signed flow — unlimited line: the loss past the envelope is priced")
{
  // No tmax: ℓ has no finite c·F², so ``loss_overflow_cost`` (default the
  // demand_fail_cost) prices ℓ above c·envelope² on one column.
  for (const auto& layout : layouts()) {
    if (layout.mode == "none") {
      continue;
    }
    const std::string pwl = layout.pwl.value_or("-");
    CAPTURE(pwl);
    const auto at = [&](double demand, double gcost)
    {
      Fixture fix(Knobs {
          .layout = layout,
          .demand = demand,
          .gcost = gcost,
          .penalty = std::nullopt,
          .cap = 0.0,
          .envelope = 50.0,
          .loss_thermal_cost = 0.5,
      });
      CHECK(cols_with(fix.lp(), "line_loss_overflow_").size() == 1);
      CHECK(rows_with(fix.lp(), "line_loss_overflow_") == 1);
      return solve(fix);
    };
    const double loss_env = kC * 50.0 * 50.0;
    const auto s = at(60.0, 10.0);
    CHECK(s.loss > loss_env);
    CHECK(s.obj
          == doctest::Approx(2.0
                             * ((10.0 * (60.0 + s.loss)) + (0.5 * s.loss)
                                + (1000.0 * (s.loss - loss_env))))
                 .epsilon(1e-6));
    // Bus prices far below −loss_thermal_cost: the sink stops at c·env².
    CHECK(at(10.0, -50.0).loss == doctest::Approx(loss_env));
  }
}

TEST_CASE("signed-flow overload — no dumping above −ε")  // NOLINT
{
  constexpr double kEps = 0.5;
  for (const auto& layout : layouts()) {
    if (layout.mode == "none") {
      continue;
    }
    for (const auto& envelope :
         {std::optional<double> {}, std::optional {50.0}})
    {
      for (const double demand : {5.0, 55.0, 85.0, -5.0, -55.0, -85.0}) {
        const std::string pwl = layout.pwl.value_or("-");
        CAPTURE(pwl);
        CAPTURE(demand);
        const auto run = [&](double gcost)
        {
          Fixture fix(Knobs {
              .layout = layout,
              .demand = demand,
              .gcost = gcost,
              .envelope = envelope,
              .loss_thermal_cost = kEps,
          });
          return solve(fix);
        };
        // At a positive price the loss sits on its rows; it must not move
        // at a price just above −ε.
        const auto ref = run(10.0);
        const auto neg = run(-0.45);
        CHECK(neg.loss == doctest::Approx(ref.loss).epsilon(1e-6));
        CHECK(neg.flow == doctest::Approx(ref.flow).epsilon(1e-6));
      }
    }
  }
}

}  // namespace test_line_overload_single_col_ns
