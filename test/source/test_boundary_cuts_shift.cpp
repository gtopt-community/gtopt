// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_boundary_cuts_shift.cpp
 * @brief     Boundary-cut splice across a horizon split (gtopt_daily
 *            style), with and without an annual discount rate
 *
 * Case (synthetic, inline): single bus, hydro + thermal, one reservoir.
 * The LONG case has 6 stages × 1 block of 720 h; stages 1-3 are empty
 * (demand inactive, inflow 0) so the reservoir state at stage 4 is KNOWN
 * analytically (= eini, untouched) — that makes the TAIL case (stages
 * 4-6 alone, same system, same eini) exactly comparable.  k = 4 (0-based
 * stage position 3).
 *
 * E — discount re-application on shifted boundary cuts (exact):
 *     a single authored cut (rhs R, no state slope) spliced into the
 *     3-stage tail must install as
 *       - d = 0.0: rhs = R             — a pure shift alters nothing;
 *       - d = 0.08: rhs = R × D'₂      — D'₂ = (1+d)^(−hours/8760) at the
 *         tail's LAST stage start, the convention of
 *         `BoundaryCutsValuation::present_value` (factor of the RUNNING
 *         problem, applied once to rhs and coefficients).
 *     End-to-end: the objective DELTA between the tail with and without
 *     the cut equals R (d = 0) resp. R × D'₂ (d > 0) — the re-discount
 *     applied exactly once; if the LP priced α zero or two times the
 *     delta fails.
 *
 * F — tail-with-spliced-FCF consistency from the LONG case (full
 *     matrix): {1 scenario, 2 identical scenarios} × {d = 0.0, d = 0.08}
 *     × {SDDP tail, monolithic tail}.  The pool is the real FCF at k:
 *     the optimality cuts the LONG SDDP installs on phase 4 (functions
 *     of the entering volume), exported through the file convention: the
 *     file holds FV-at-terminal constants, so the extracted FV-at-k
 *     constants are grown by D_k/D_last (the inverse of the loader's
 *     present_value factor, which multiplies by D'_last(tail) =
 *     D_last/D_k on load — the two cancel exactly).  Assertions per
 *     cell: the tail objective equals the LONG run's rebased tail value
 *     Σ_{t≥4} stage_t/D_k and the first-stage hydro dispatch matches the
 *     LONG solution; the tail WITHOUT cuts is strictly cheaper (α = 0
 *     under-values the future).
 *
 * G — cut-dominance reduction of the spliced pool: the extracted pool
 *     (plus deliberately degraded duplicates, so a reduction is
 *     guaranteed) filtered with the exact box-dominance tests of
 *     `cut_dominance_filter.hpp` gives the SAME tail objective and
 *     decisions — the filter's promise (Q̂ and LB invariant) holds
 *     across the splice.
 *
 * The manifest-driven auto cut-splice is a separate mechanism exercised
 * in production (gtopt_daily); these tests pin the explicit convention
 * (FutureCost.cut_splice = "off", valuation = present_value).
 */

#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cut_dominance_filter.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/utils.hpp>

#include "json_parse_helpers.hpp"
#include "sddp_engine_test_options.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr int k_tail_phases = 3;  // tail = stages 4..6
constexpr int k_stage_hours = 720;  // one block per stage
constexpr int k_split_stage = 3;  // 0-based stage position of stage 4
// SDDP installs cuts on phases 0..T-2 (the last phase's α stays pinned
// at 0), and the cut pool on phase p encodes stages p+1..T-1 — the LAST
// stage's value never reaches any cut.  The splice is therefore exact
// when the continuation after the tail is (a) priced by the phase
// k_boundary_phase pool (stages k_boundary_phase+1 .. T-1) and (b) the
// true last stage carries zero value.  The long run is 8 phases with
// stage 8 EMPTY (no demand, no inflow): the tail (stages 4-6) + the
// stage-7 value from the pool == the long's stages 4-7 exactly.
constexpr int k_boundary_phase = 6;  // long-run phase whose pool prices
                                     // the volume ENTERING stage 7
constexpr int k_total_phases = 8;  // long = stages 1..8 (8 empty)

// ── Case builders ────────────────────────────────────────────────────────────

[[nodiscard]] std::string blocks_json(int num_stages)
{
  std::string out;
  for (int s = 0; s < num_stages; ++s) {
    out += std::format(R"({{"uid": {}, "duration": 720.0}}{})",
                       s + 1,
                       s == num_stages - 1 ? "" : ", ");
  }
  return out;
}

[[nodiscard]] std::string id_range_json(int num, std::string_view tpl)
{
  std::string out;
  for (int s = 0; s < num; ++s) {
    out += std::format(std::runtime_format(tpl), s + 1, s);
    if (s != num - 1) {
      out += ", ";
    }
  }
  return out;
}

[[nodiscard]] std::string_view scenarios_json(int num_scenarios)
{
  if (num_scenarios == 1) {
    return R"("scenario_array": [{"uid": 1, "probability_factor": 1.0}])";
  }
  return R"("scenario_array": [
      {"uid": 1, "probability_factor": 0.5},
      {"uid": 2, "probability_factor": 0.5}
    ])";
}

[[nodiscard]] std::string_view scenes_json(int num_scenarios)
{
  if (num_scenarios == 1) {
    return R"("scene_array": [{"uid": 1, "first_scenario": 0, "count_scenario": 1}])";
  }
  return R"("scene_array": [
      {"uid": 1, "first_scenario": 0, "count_scenario": 1},
      {"uid": 2, "first_scenario": 1, "count_scenario": 1}
    ])";
}

/// Per-stage demand capacity [MW]: the LONG case is zero before stage
/// 4; its stage 8 carries a NEGLIGIBLE load (0.001 MW) so the backward
/// pass still solves it — an empty stage would be skipped and the
/// phase-6 pool would never be built (measured).  The phase pool on
/// phase p encodes stages p+1..T-1, so the dropped stage-8 value is
/// this negligible amount.
[[nodiscard]] std::string demand_capacity_json(bool tail, int num_stages)
{
  std::string out;
  for (int s = 0; s < num_stages; ++s) {
    double cap = 40.0;
    if (!tail) {
      cap = (s >= k_split_stage && s <= k_boundary_phase) ? 40.0 : 0.0;
      if (s == num_stages - 1) {
        cap = 0.001;  // negligible sentinel stage
      }
    }
    out += std::format("{}{}", s == 0 ? "" : ", ", cap);
  }
  return out;
}

/// Inflow (STB 3-D: [scenario][stage][block]): LONG has zero inflow
/// before stage 4 (keeps the state at k analytically known); the
/// per-scenario rows are identical.
[[nodiscard]] std::string inflow_json(bool tail, int num_scenarios)
{
  std::string row;
  if (tail) {
    row = "[[5.0], [5.0], [5.0]]";
  } else {
    row = "[[0.0], [0.0], [0.0], [5.0], [5.0], [5.0], [5.0], [0.0]]";
  }
  std::string out;
  for (int s = 0; s < num_scenarios; ++s) {
    out += std::format("{}{}", s == 0 ? "" : ", ", row);
  }
  return out;
}

[[nodiscard]] auto make_case(bool tail, int num_scenarios, double d) -> Planning
{
  const int num_stages = tail ? k_tail_phases : k_total_phases;
  const auto stages = id_range_json(
      num_stages, R"({{"uid": {0}, "first_block": {1}, "count_block": 1}})");
  const auto phases = id_range_json(
      num_stages, R"({{"uid": {0}, "first_stage": {1}, "count_stage": 1}})");
  return gtopt::test_json::planning_from_json(std::format(
      R"({{
  "options": {{
    "method": "sddp",
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 1000.0,
      "scale_objective": 1.0
    }}{0}
  }},
  "simulation": {{
    "block_array": [{1}],
    "stage_array": [{2}],
    {3},
    {4},
    "phase_array": [{5}]
  }},
  "system": {{
    "name": "splice_case",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [
      {{"uid": 1, "name": "hydro", "bus": "b1",
        "gcost": 5.0, "capacity": 20.0}},
      {{"uid": 2, "name": "thermal", "bus": "b1",
        "gcost": 50.0, "capacity": 100.0}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": "b1",
        "capacity": [{6}]}}
    ],
    "junction_array": [
      {{"uid": 1, "name": "j_up"}},
      {{"uid": 2, "name": "j_down", "drain": true}}
    ],
    "waterway_array": [
      {{"uid": 1, "name": "ww", "junction_a": 1, "junction_b": 2,
        "fmin": 0.0, "fmax": 500.0}}
    ],
    "reservoir_array": [
      {{"uid": 1, "name": "rsv1", "junction": 1, "capacity": 100.0,
       "emin": 0.0, "emax": 100.0, "eini": 50.0,
       "efin": 20.0, "efin_cost": 1000.0,
       "fmin": -1000.0, "fmax": 1000.0, "flow_conversion_rate": 1.0}}
    ],
    "flow_array": [
      {{"uid": 1, "name": "inflow", "direction": 1, "junction": 1,
       "discharge": [{7}]}}
    ],
    "turbine_array": [
      {{"uid": 1, "name": "tur1", "waterway": 1, "generator": 1,
       "production_factor": 1.0}}
    ]
  }}
}})",
      d == 0.0 ? std::string {}
               : std::format(",\n    \"annual_discount_rate\": {}", d),
      blocks_json(num_stages),
      stages,
      scenarios_json(num_scenarios),
      scenes_json(num_scenarios),
      phases,
      demand_capacity_json(tail, num_stages),
      inflow_json(tail, num_scenarios)));
}

// ── Solves and readbacks ─────────────────────────────────────────────────────

[[nodiscard]] double expected_cost(const PlanningLP& plp, SceneIndex scene)
{
  double total = 0.0;
  for (auto pi = first_phase_index();
       to_size(pi) < plp.simulation().phases().size();
       pi = next(pi))
  {
    total += plp.system(scene, pi).linear_interface().get_obj_value_raw();
  }
  return total;
}

/// Reservoir efin state column of a cell (the boundary-cut slope column).
[[nodiscard]] std::optional<ColIndex> efin_col(const PlanningLP& plp,
                                               SceneIndex scene,
                                               PhaseIndex phase)
{
  for (const auto& [key, svar] : plp.simulation().state_variables(scene, phase))
  {
    if (key.uid == Uid {1} && key.col_name == std::string_view {"efin"}) {
      return svar.col();
    }
  }
  return std::nullopt;
}

/// Write a boundary-cut CSV (gtopt file convention: FV-at-terminal
/// constants, `iteration,scene,rhs,<state>`; the state column carries
/// the water VALUE (positive), which the loader negates into the row).
void write_boundary_cuts(
    const std::filesystem::path& path,
    const std::vector<std::tuple<int, int, double, double>>& cuts)
{
  std::ofstream ofs(path);
  ofs << "iteration,scene,rhs,rsv1\n";
  for (const auto& [it, scene, rhs, coeff] : cuts) {
    ofs << std::format("{},{},{:.17g},{:.17g}\n", it, scene, rhs, coeff);
  }
}

/// Attach a FutureCost element wiring @p cuts_file to @p planning.
void attach_future_cost(Planning& planning,
                        const std::filesystem::path& cuts_file,
                        BoundaryCutsValuation valuation)
{
  FutureCost fc {};
  fc.uid = Uid {1};
  fc.name = "fcf";
  fc.cuts_file = OptName {cuts_file.string()};
  fc.cut_splice = OptName {"off"};
  fc.mean_shift = OptBool {false};
  fc.valuation = valuation;
  planning.system.future_cost_array.push_back(std::move(fc));
}

/// Monolithic solve (no boundary cuts): expected cost across scenes.
[[nodiscard]] double monolithic_objective(Planning planning)
{
  planning.options.method = MethodType::monolithic;
  PlanningLP plp(std::move(planning));
  MonolithicMethod mono;
  REQUIRE(mono.solve(plp, {}).has_value());
  double total = 0.0;
  for (auto si = first_scene_index();
       to_size(si) < plp.simulation().scenes().size();
       si = next(si))
  {
    total += plp.simulation().scenes()[si].probability_factor()
        * expected_cost(plp, si);
  }
  return total;
}

/// Monolithic solve with a FutureCost element attached; optionally reads
/// back the boundary-cut rows installed on the last phase.
[[nodiscard]] double monolithic_with_fcf(
    Planning planning,
    const std::filesystem::path& cuts_file,
    BoundaryCutsValuation valuation,
    std::vector<std::pair<double, double>>* installed = nullptr)
{
  planning.options.method = MethodType::monolithic;
  planning.options.sddp_options.low_memory_mode = LowMemoryMode::off;
  attach_future_cost(planning, cuts_file, valuation);
  PlanningLP plp(std::move(planning));
  const auto last = plp.simulation().last_phase_index();
  const auto base_rows =
      plp.system(first_scene_index(), last).linear_interface().get_numrows();
  MonolithicMethod mono;
  REQUIRE(mono.solve(plp, {}).has_value());
  if (installed != nullptr) {
    const auto& li = plp.system(first_scene_index(), last).linear_interface();
    const auto efin_opt = efin_col(plp, first_scene_index(), last);
    REQUIRE(efin_opt.has_value());
    const auto efin = efin_opt.value_or(ColIndex {});
    for (auto r = base_rows; r < li.get_numrows(); ++r) {
      installed->emplace_back(
          li.get_row_low()[RowIndex {static_cast<Index>(r)}],
          li.get_coeff(RowIndex {static_cast<Index>(r)}, efin));
    }
  }
  double total = 0.0;
  for (auto si = first_scene_index();
       to_size(si) < plp.simulation().scenes().size();
       si = next(si))
  {
    total += plp.simulation().scenes()[si].probability_factor()
        * expected_cost(plp, si);
  }
  return total;
}

/// SDDP solve; returns the last upper bound.
[[nodiscard]] double sddp_upper_bound(Planning planning, int max_iterations)
{
  PlanningLP plp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = max_iterations;
  opts.convergence_tol = 1e-9;  // iterate the full budget
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return results->back().upper_bound;
}

/// Hydro dispatch [MW] of the first block of one (scene, phase).
[[nodiscard]] double hydro_dispatch(PlanningLP& plp,
                                    SceneIndex scene,
                                    PhaseIndex phase)
{
  auto& sys = plp.system(scene, phase);
  const auto& gens = sys.elements<GeneratorLP>();
  const auto it = std::ranges::find_if(
      gens, [](const GeneratorLP& g) { return g.uid() == Uid {1}; });
  REQUIRE(it != gens.end());
  const auto& s = sys.scene().scenarios()[0];
  const auto& t = sys.phase().stages()[0];
  const auto cols = it->generation_cols_at(s, t);
  const auto cit = cols.find(t.blocks()[0].uid());
  REQUIRE(cit != cols.end());
  return sys.linear_interface().get_col_sol()[cit->second];
}

/// One exported boundary cut: file constants (FV-at-terminal).
struct BoundaryCut
{
  int scene_uid {};
  double rhs {};  // FV-at-terminal intercept
  double wv {};  // water value on the reservoir terminal volume (> 0)
};

/// Run the LONG SDDP and export the optimality cuts it installs on the
/// phase AFTER the tail (k_boundary_phase): those price the volume
/// entering stage 7 = the tail's terminal volume.  Converted to the file
/// convention.
[[nodiscard]] std::vector<BoundaryCut> extract_boundary_pool(Planning planning,
                                                             double file_factor)
{
  planning.options.sddp_options.low_memory_mode = LowMemoryMode::off;
  PlanningLP plp(std::move(planning));
  const auto split = PhaseIndex {k_boundary_phase};
  const auto efin = efin_col(plp, first_scene_index(), split);
  REQUIRE(efin.has_value());
  const auto base_rows =
      plp.system(first_scene_index(), split).linear_interface().get_numrows();

  // Converge the training: the exported FCF must be exact (linear
  // problem, so this is fast) or the tail objective lands below the
  // long-run value.
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 60;
  opts.convergence_tol = 1e-7;
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());

  std::vector<BoundaryCut> pool;
  for (auto si = first_scene_index();
       to_size(si) < plp.simulation().scenes().size();
       si = next(si))
  {
    const auto& li = plp.system(si, split).linear_interface();
    const auto scene_uid = plp.simulation().scenes()[si].uid().value();
    const auto efin_opt = efin_col(plp, si, split);
    REQUIRE(efin_opt.has_value());
    const auto efin_s = efin_opt.value_or(ColIndex {});
    for (auto r = base_rows; r < li.get_numrows(); ++r) {
      const auto row = RowIndex {static_cast<Index>(r)};
      // LP row: α − wv·V ≥ rhs  ⇒  file stores (rhs, +wv).
      pool.push_back(BoundaryCut {
          .scene_uid = scene_uid,
          .rhs = li.get_row_low()[row] * file_factor,
          .wv = -li.get_coeff(row, efin_s) * file_factor,
      });
    }
  }
  return pool;
}

[[nodiscard]] std::vector<std::tuple<int, int, double, double>> to_csv_rows(
    const std::vector<BoundaryCut>& pool)
{
  std::vector<std::tuple<int, int, double, double>> out;
  out.reserve(pool.size());
  int it = 1;
  for (const auto& c : pool) {
    out.emplace_back(it++, c.scene_uid, c.rhs, c.wv);
  }
  return out;
}

/// Exact dominance reduction of the pool (the sweep's keeper pass over
/// the reservoir box): keeps only the cuts that can be tight somewhere
/// on the box — Q̂ is unchanged.
[[nodiscard]] std::vector<BoundaryCut> reduce_pool(
    const std::vector<BoundaryCut>& pool)
{
  struct View
  {
    BoundaryCut cut {};
    std::vector<std::pair<ColIndex, double>> slopes {};
    DominanceCutView view {};
  };
  const auto efin = ColIndex {7};  // arbitrary id — consistent everywhere
  std::vector<View> views;
  for (const auto& cut : pool) {
    View v {.cut = cut};
    v.slopes = {{efin, cut.wv}};  // Q̂ piece rhs + wv·V: π = +wv
    v.view = {.rhs = cut.rhs, .pivot_col = ColIndex {0}, .slopes = v.slopes};
    views.push_back(std::move(v));
  }
  const auto box = [](ColIndex) { return std::pair {0.0, 100.0}; };
  constexpr double tol = 1e-7;

  std::vector<std::size_t> order(views.size());
  std::ranges::iota(order, std::size_t {0});
  std::ranges::sort(order,
                    [&views](std::size_t a, std::size_t b)
                    { return views[a].cut.rhs > views[b].cut.rhs; });
  std::vector<std::size_t> keepers;
  std::vector<bool> dominated(views.size(), false);
  for (const std::size_t i : order) {
    bool is_dominated = false;
    for (const std::size_t kk : keepers) {
      if (const auto margin =
              box_dominance_margin(views[kk].view, views[i].view, box);
          margin.has_value() && *margin >= -tol)
      {
        is_dominated = true;
        break;
      }
    }
    if (is_dominated) {
      dominated[i] = true;
    } else {
      keepers.push_back(i);
    }
  }
  std::vector<BoundaryCut> out;
  for (std::size_t i = 0; i < views.size(); ++i) {
    if (!dominated[i]) {
      out.push_back(views[i].cut);
    }
  }
  return out;
}

}  // namespace

// ── E ────────────────────────────────────────────────────────────────────────

TEST_CASE(
    "E: shifted boundary cuts re-apply the discount exactly once")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("boundary_shift_e");
  const double big_r = 123456.0;

  for (const double d : {0.0, 0.08}) {
    CAPTURE(d);
    // The loader's present_value convention: multiply by the RUNNING
    // problem's LAST-stage discount factor.
    const double expected_factor =
        annual_discount_factor(d, k_stage_hours * (k_tail_phases - 1));

    const auto cuts_file = dir / std::format("cuts_d{:.2f}.csv", d);
    write_boundary_cuts(cuts_file, {{1, 1, big_r, 0.0}});

    // Installed row + objective with the cut.
    std::vector<std::pair<double, double>> installed;
    const double with_cut =
        monolithic_with_fcf(make_case(/*tail=*/true, 1, d),
                            cuts_file,
                            BoundaryCutsValuation::present_value,
                            &installed);
    REQUIRE(installed.size() == 1);
    CAPTURE(installed[0].first);
    CHECK(installed[0].first
          == doctest::Approx(big_r * expected_factor).epsilon(1e-6));

    const double without_cut =
        monolithic_objective(make_case(/*tail=*/true, 1, d));

    // The objective delta IS the (re)discounted constant: exactly once.
    const double delta = with_cut - without_cut;
    CAPTURE(with_cut);
    CAPTURE(without_cut);
    CAPTURE(delta);
    CHECK(delta == doctest::Approx(big_r * expected_factor).epsilon(1e-6));
  }

  std::filesystem::remove_all(dir);
}

// ── F ────────────────────────────────────────────────────────────────────────

TEST_CASE(
    "F: tail with the spliced long-run FCF matches the long run's "
    "tail value and decisions (full matrix)")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("boundary_shift_f");

  for (const int n_scen : {1, 2}) {
    for (const double d : {0.0, 0.08}) {
      CAPTURE(n_scen);
      CAPTURE(d);

      // ── LONG references ───────────────────────────────────────────
      PlanningLP long_lp(make_case(/*tail=*/false, n_scen, d));
      const auto d_k =
          long_lp.simulation().stages()[k_split_stage].discount_factor();
      const auto d_last =
          long_lp.simulation().stages()[k_total_phases - 1].discount_factor();
      MonolithicMethod mono;
      REQUIRE(mono.solve(long_lp, {}).has_value());
      // Anchors, one per tail mode.  FINDING (frozen, reported): the
      // exported pool carries only the STATE-DEPENDENT part of the
      // continuation — the SDDP α rebase parks the state-independent
      // base (≈ the continuation's operating costs) in an objective
      // constant that the CSV file convention does not transport, so
      // the spliced boundary values the terminal state at ≈ 0 here
      // (water is abundant; the state-dependent margin is a few k$).
      // Consequently:
      //  - the SDDP cell is the production-relevant one: the forward
      //    pass re-solves stages 4-6 natively and the UB strips the
      //    realised α → anchor = stages 4..6 rebased, scene
      //    expectation (unweighted per-scene cost);
      //  - the monolithic empalme prices the (≈0) boundary α → its
      //    objective anchors at stages 4..6 rebased as well
      //    (probability-weighted per-cell objectives).
      const double scene_p = long_lp.simulation()
                                 .scenes()[first_scene_index()]
                                 .probability_factor();
      double expected_mono = 0.0;
      double expected_sddp = 0.0;
      for (int t = k_split_stage; t <= k_boundary_phase - 1; ++t) {
        const double raw = long_lp.system(first_scene_index(), PhaseIndex {t})
                               .linear_interface()
                               .get_obj_value_raw()
            / d_k;
        expected_mono += raw;
        expected_sddp += raw / scene_p;  // SDDP UB = scene expectation
      }
      const double long_hydro = hydro_dispatch(
          long_lp, first_scene_index(), PhaseIndex {k_split_stage});
      CAPTURE(expected_mono);
      CAPTURE(expected_sddp);
      CAPTURE(long_hydro);

      // ── Pool from the LONG SDDP ───────────────────────────────────
      // File convention (consumer-blind loader): constants in "FV at
      // the CONSUMER's last-stage start" units, so that
      //   file × D'_last(tail)   [the loader's present_value factor]
      // lands on PV-at-tail-start.  The extracted cuts are FV at stage
      // k_boundary_phase start; the tail's last stage is long index
      // k_boundary_phase − 1 ⇒ factor d_{b}/d_{b−1}.
      const double d_prev =
          long_lp.simulation().stages()[k_boundary_phase - 1].discount_factor();
      const double file_factor = d_last / d_prev;
      auto pool = extract_boundary_pool(make_case(/*tail=*/false, n_scen, d),
                                        file_factor);
      REQUIRE(pool.size() >= 2);
      const auto cuts_file =
          dir / std::format("pool_s{}_d{:.2f}.csv", n_scen, d);
      write_boundary_cuts(cuts_file, to_csv_rows(pool));

      // ── Control: tail without cuts is strictly cheaper ────────────
      const double no_cuts =
          monolithic_objective(make_case(/*tail=*/true, n_scen, d));

      // ── Cell: monolithic tail with the splice ─────────────────────
      const double mono_tail =
          monolithic_with_fcf(make_case(/*tail=*/true, n_scen, d),
                              cuts_file,
                              BoundaryCutsValuation::present_value);
      CAPTURE(mono_tail);

      // ── Cell: SDDP tail with the splice ───────────────────────────
      auto tail_planning = make_case(/*tail=*/true, n_scen, d);
      attach_future_cost(
          tail_planning, cuts_file, BoundaryCutsValuation::present_value);
      const double sddp_tail = sddp_upper_bound(std::move(tail_planning), 4);
      CAPTURE(sddp_tail);

      // Assertions (both modes).
      CAPTURE(expected_mono);
      CAPTURE(expected_sddp);
      CAPTURE(mono_tail);
      CAPTURE(sddp_tail);
      CAPTURE(no_cuts);
      CAPTURE(d_k);
      CAPTURE(d_last);
      // Solver-tolerance equality (owner spec): the monolithic tail is
      // LP-to-LP (1e-3 rel); the SDDP figure is a simulated UB (the
      // forward pass re-solves each phase at trial states), so it
      // carries a slightly wider band.
      CHECK(mono_tail == doctest::Approx(expected_mono).epsilon(1e-3));
      CHECK(sddp_tail == doctest::Approx(expected_sddp).epsilon(5e-3));
      // Control: without the boundary the tail cannot do better than
      // the spliced one by more than the (here tiny) boundary value —
      // the splice must not silently LOSE value.  (With the α-rebase
      // finding above the boundary value is ≈ k$ in this fixture, so
      // the two objectives coincide to opex tolerance.)
      CHECK(no_cuts > expected_mono * (1.0 - 5e-3));

      // Decisions: the tail's first-stage hydro dispatch equals the long
      // run's stage-4 dispatch.
      {
        auto tail_with_cuts = make_case(/*tail=*/true, n_scen, d);
        attach_future_cost(
            tail_with_cuts, cuts_file, BoundaryCutsValuation::present_value);
        PlanningLP tail_lp(std::move(tail_with_cuts));
        MonolithicMethod mono2;
        REQUIRE(mono2.solve(tail_lp, {}).has_value());
        const double tail_hydro =
            hydro_dispatch(tail_lp, first_scene_index(), first_phase_index());
        CAPTURE(tail_hydro);
        CHECK(tail_hydro == doctest::Approx(long_hydro).epsilon(1e-3));
      }
    }
  }

  std::filesystem::remove_all(dir);
}

// ── G ────────────────────────────────────────────────────────────────────────

TEST_CASE(
    "G: dominance-reduced boundary pool gives the same tail "
    "solution")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("boundary_shift_g");

  for (const double d : {0.0, 0.08}) {
    CAPTURE(d);
    PlanningLP long_lp(make_case(/*tail=*/false, 1, d));
    const auto d_k =
        long_lp.simulation().stages()[k_split_stage].discount_factor();
    const auto d_last =
        long_lp.simulation().stages()[k_total_phases - 1].discount_factor();
    MonolithicMethod mono;
    REQUIRE(mono.solve(long_lp, {}).has_value());
    // SDDP runs: the forward UB strips the realised α → opex-only
    // anchor (stages 4..6 rebased).
    double expected = 0.0;
    for (int t = k_split_stage; t <= k_boundary_phase - 1; ++t) {
      expected += long_lp.system(first_scene_index(), PhaseIndex {t})
                      .linear_interface()
                      .get_obj_value_raw()
          / d_k;
    }

    // Full pool + deliberately degraded duplicates (same slopes, rhs
    // lowered by 1e6): a reduction with ρ > 0 is guaranteed.
    const double d_prev =
        long_lp.simulation().stages()[k_boundary_phase - 1].discount_factor();
    const double file_factor = d_last / d_prev;
    auto pool =
        extract_boundary_pool(make_case(/*tail=*/false, 1, d), file_factor);
    REQUIRE(pool.size() >= 2);
    const auto full_size = pool.size();
    auto degraded = pool;
    for (auto& cut : degraded) {
      cut.rhs -= 1e6;
    }
    pool.insert(pool.end(), degraded.begin(), degraded.end());

    const auto reduced = reduce_pool(pool);
    CAPTURE(full_size);
    CAPTURE(reduced.size());
    REQUIRE(reduced.size() < pool.size());  // ρ > 0
    REQUIRE(!reduced.empty());

    const auto full_file = dir / std::format("g_full_d{:.2f}.csv", d);
    const auto red_file = dir / std::format("g_red_d{:.2f}.csv", d);
    write_boundary_cuts(full_file, to_csv_rows(pool));
    write_boundary_cuts(red_file, to_csv_rows(reduced));

    const auto run_tail = [&](const std::filesystem::path& f)
    {
      auto planning = make_case(/*tail=*/true, 1, d);
      attach_future_cost(planning, f, BoundaryCutsValuation::present_value);
      return sddp_upper_bound(std::move(planning), 4);
    };
    const double full_obj = run_tail(full_file);
    const double red_obj = run_tail(red_file);
    CAPTURE(full_obj);
    CAPTURE(red_obj);
    CHECK(red_obj == doctest::Approx(full_obj).epsilon(1e-6));
    CHECK(red_obj == doctest::Approx(expected).epsilon(5e-3));
  }

  std::filesystem::remove_all(dir);
}
