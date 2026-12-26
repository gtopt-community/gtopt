// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_transfer.cpp
 * @brief     Inherited-cut transfer: fingerprints, state maps, the Mᵀb
 *            transform, accounting, and one reproducer per cause of an
 *            incompatible cut
 * @date      2026-11-29
 *
 * Causes, each with a reproducer below:
 *  (a) renumbered / aggregated elements (`gtopt-net reduce` gives every
 *      aggregated corridor a fresh uid): by-name matching and a Σ state
 *      map transfer every coefficient;
 *  (b) levels with different element sets: fine → coarse loses keys
 *      (reported, ERROR above the loss limit), coarse → fine loses none;
 *  (c) phases that differ between levels: rows counted as lost;
 *  (d) silent bad cuts: a uid reused by a DIFFERENT element (now an
 *      error), multicut α keyed by scene INDEX (now re-routed by scene
 *      uid), `scale_objective` differences (cuts are physical: exact);
 *  (e) scenes that differ: rows counted as lost.
 */

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_cut_transfer.hpp>
#include <gtopt/sddp_method.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

auto ct_key(std::string cls, std::string var, Uid uid) -> gtopt::StateKey
{
  return gtopt::StateKey {
      .cls = std::move(cls),
      .var = std::move(var),
      .uid = uid,
  };
}

/// Resolver over a fixed table of (key → column) and (cls, uid → name).
struct FakeLp
{
  std::vector<std::pair<gtopt::StateKey, int>> cols {};
  std::vector<std::pair<std::pair<std::string, Uid>, std::string>> names {};

  [[nodiscard]] auto resolver() const -> CutKeyResolver
  {
    return CutKeyResolver {
        .find_col = [this](const gtopt::StateKey& k) -> std::optional<int>
        {
          for (const auto& [kk, col] : cols) {
            if (kk == k) {
              return col;
            }
          }
          return std::nullopt;
        },
        .name_of = [this](std::string_view cls, Uid uid) -> std::string
        {
          for (const auto& [kk, name] : names) {
            if (kk.first == cls && kk.second == uid) {
              return name;
            }
          }
          return {};
        },
        .uid_of = [this](std::string_view cls,
                         std::string_view name) -> std::optional<Uid>
        {
          for (const auto& [kk, nm] : names) {
            if (kk.first == cls && nm == name) {
              return kk.second;
            }
          }
          return std::nullopt;
        },
    };
  }
};

auto col_value(const TransformedCut& t, int col) -> double
{
  for (const auto& [c, v] : t.cols) {
    if (c == col) {
      return v;
    }
  }
  return std::nan("");
}

auto write_text(const std::filesystem::path& path, std::string_view text)
    -> std::filesystem::path
{
  std::ofstream ofs(path);
  ofs << text;
  return path;
}

auto ct_write_system_file(const System& sys, std::string_view tag)
    -> std::filesystem::path
{
  const auto path =
      gtopt::test::unique_test_dir(std::format("cut_transfer_{}", tag))
      / "system.json";
  const Planning holder {
      .system = sys,
  };
  std::ofstream ofs(path);
  ofs << daw::json::to_json(holder);
  return path;
}

auto ct_sddp_opts(int iters) -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = iters;
  opts.convergence_tol = 1e-6;
  opts.apertures = std::vector<Uid> {};
  return opts;
}

auto ct_level_method(int max_iters) -> CascadeLevelMethod
{
  return CascadeLevelMethod {
      .max_iterations = OptInt {max_iters},
      .apertures = Array<Uid> {},
      .convergence_tol = OptReal {1e-6},
  };
}

/// Run SDDP on @p planning and write its cuts to @p cuts_file.
auto solve_and_save(Planning planning,
                    const std::string& cuts_file,
                    SDDPOptions opts) -> int
{
  PlanningLP planning_lp(std::move(planning));
  opts.cuts_output_file = cuts_file;
  SDDPMethod sddp(planning_lp, opts);
  REQUIRE(sddp.solve().has_value());
  return static_cast<int>(sddp.stored_cuts().size());
}

/// Load @p cuts_file into a fresh SDDP over @p planning.
auto load_into(Planning planning,
               const std::string& cuts_file,
               const CutLoadOptions& load_opts,
               const SDDPOptions& opts = ct_sddp_opts(1))
    -> std::expected<CutLoadResult, Error>
{
  PlanningLP planning_lp(std::move(planning));
  SDDPMethod sddp(planning_lp, opts);
  REQUIRE(sddp.ensure_initialized().has_value());
  return sddp.load_cuts(cuts_file, load_opts, "test-transfer");
}

/// 5-phase expansion case with 100 MW installed (cuts carry capainst).
auto expansion_planning() -> Planning
{
  auto planning = make_5phase_expansion_planning();
  planning.system.generator_array[0].capacity = 100.0;
  return planning;
}

/// Two-bus transport case whose b1 → b2 transfer is two parallel
/// expandable lines (uids 1, 2): cheap generation at b1, the load and
/// a 200 $/MWh backup at b2.
auto corridor_planning() -> Planning
{
  auto planning = make_5phase_expansion_planning();
  planning.options.model_options.use_single_bus = OptBool {false};
  planning.options.model_options.use_kirchhoff = OptBool {false};
  planning.options.model_options.line_losses_mode = OptName {"none"};
  auto& sys = planning.system;
  sys.name = "cut_transfer_corridor";
  sys.bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
      {
          .uid = Uid {2},
          .name = "b2",
      },
  };
  sys.generator_array = {
      {
          .uid = Uid {1},
          .name = "cheap_gen",
          .bus = Uid {1},
          .gcost = 10.0,
          .capacity = 300.0,
      },
      {
          .uid = Uid {2},
          .name = "backup_gen",
          .bus = Uid {2},
          .gcost = 200.0,
          .capacity = 300.0,
      },
  };
  sys.demand_array = {
      {
          .uid = Uid {1},
          .name = "load1",
          .bus = Uid {2},
          .capacity = 100.0,
      },
  };
  const auto line = [](int uid, std::string name, double cap, double expcap)
  {
    return Line {
        .uid = Uid {uid},
        .name = std::move(name),
        .bus_a = Uid {1},
        .bus_b = Uid {2},
        .reactance = 0.1,
        .tmax_ba = 1000.0,
        .tmax_ab = 1000.0,
        .capacity = cap,
        .expcap = expcap,
        .expmod = 4.0,
        .annual_capcost = 50000.0,
    };
  };
  sys.line_array = {
      line(1, "l_a", 20.0, 10.0),
      line(2, "l_b", 20.0, 10.0),
  };
  return planning;
}

/// The corridor as `gtopt-net reduce` writes it: one aggregated line
/// (fresh uid 100001, summed capacity and module size).
auto corridor_reduced_system() -> System
{
  auto sys = corridor_planning().system;
  sys.line_array = {
      Line {
          .uid = Uid {100001},
          .name = "agg_1_2",
          .bus_a = Uid {1},
          .bus_b = Uid {2},
          .reactance = 0.05,
          .tmax_ba = 2000.0,
          .tmax_ab = 2000.0,
          .capacity = 40.0,
          .expcap = 20.0,
          .expmod = 4.0,
          .annual_capcost = 50000.0,
      },
  };
  return sys;
}

}  // namespace

// ─── Unit: StateMap ────────────────────────────────────────────────────────

TEST_CASE("StateMap CSV: rows, wildcard var, errors")  // NOLINT
{
  const auto parsed = parse_state_map_csv(
      "# corridor 100001 = lines 1 + 2\n"
      "from_class,from_var,from_uid,to_class,to_var,to_uid,coeff\n"
      "Line,*,100001,Line,*,1,1.0\n"
      "Line,*,100001,Line,*,2,1.0\n"
      "\n"
      "Reservoir,efin,5,Reservoir,efin,9,0.5\n",
      "inline");
  REQUIRE(parsed.has_value());
  CHECK(parsed->size() == 2);

  SUBCASE("wildcard row maps every var onto the same var")
  {
    const auto terms = parsed->find(ct_key("Line", "capainst", 100001));
    REQUIRE(terms.size() == 2);
    CHECK(terms[0].to == ct_key("Line", "capainst", 1));
    CHECK(terms[1].to == ct_key("Line", "capainst", 2));
    CHECK(terms[0].coeff == doctest::Approx(1.0));
  }
  SUBCASE("exact row")
  {
    const auto terms = parsed->find(ct_key("Reservoir", "efin", 5));
    REQUIRE(terms.size() == 1);
    CHECK(terms[0].to == ct_key("Reservoir", "efin", 9));
    CHECK(terms[0].coeff == doctest::Approx(0.5));
  }
  SUBCASE("unmapped key")
  {
    CHECK(parsed->find(ct_key("Line", "capainst", 7)).empty());
    CHECK(parsed->find(ct_key("Reservoir", "vol", 5)).empty());
  }
  SUBCASE("malformed input is an error naming the file")
  {
    const auto no_header =
        parse_state_map_csv("Line,*,1,Line,*,2,1.0\n", "x.csv");
    REQUIRE_FALSE(no_header.has_value());
    CHECK(no_header.error().message.contains("x.csv"));
    const auto bad_fields = parse_state_map_csv(
        "from_class,from_var,from_uid,to_class,to_var,to_uid,coeff\n"
        "Line,*,1,Line\n",
        "y.csv");
    REQUIRE_FALSE(bad_fields.has_value());
    CHECK(bad_fields.error().message.contains("y.csv"));
    const auto bad_number = parse_state_map_csv(
        "from_class,from_var,from_uid,to_class,to_var,to_uid,coeff\n"
        "Line,*,one,Line,*,2,1.0\n",
        "z.csv");
    REQUIRE_FALSE(bad_number.has_value());
    CHECK(bad_number.error().message.contains("data row 1"));
    const auto half_wild = parse_state_map_csv(
        "from_class,from_var,from_uid,to_class,to_var,to_uid,coeff\n"
        "Line,*,1,Line,capainst,2,1.0\n",
        "w.csv");
    CHECK_FALSE(half_wild.has_value());
    CHECK_FALSE(parse_state_map_csv("", "e.csv").has_value());
    CHECK_FALSE(parse_state_map_csv("# only a comment\n", "e.csv").has_value());
    CHECK_FALSE(load_state_map_csv("/nonexistent/state_map.csv").has_value());
  }
}

TEST_CASE("StateMap CSV: ragged rows and empty numbers rejected")  // NOLINT
{
  constexpr std::string_view header =
      "from_class,from_var,from_uid,to_class,to_var,to_uid,coeff\n";
  const auto parse = [&](std::string_view rows)
  {
    return parse_state_map_csv(std::string {header} + std::string {rows}, "m");
  };

  SUBCASE("short row")
  {
    CHECK_FALSE(parse("Line,*,1,Line,*,2\n").has_value());
  }
  SUBCASE("long row")
  {
    CHECK_FALSE(parse("Line,*,1,Line,*,2,1.0,9\n").has_value());
  }
  SUBCASE("empty coeff")
  {
    const auto r = parse("Line,*,1,Line,*,2,\n");
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("coeff"));
  }
  SUBCASE("empty uid")
  {
    CHECK_FALSE(parse("Line,*,,Line,*,2,1.0\n").has_value());
  }
  SUBCASE("empty class")
  {
    CHECK_FALSE(parse(",*,1,Line,*,2,1.0\n").has_value());
  }
}

TEST_CASE("StateMap CSV: quoted names with commas and quotes")  // NOLINT
{
  // Names written by any CSV library (here: Arrow, through CsvRows) are
  // read back field-exact; a comma or quote inside a name stays in it.
  CsvRows rows {{
      {"from_class", CsvRows::Kind::text},
      {"from_var", CsvRows::Kind::text},
      {"from_uid", CsvRows::Kind::integer},
      {"to_class", CsvRows::Kind::text},
      {"to_var", CsvRows::Kind::text},
      {"to_uid", CsvRows::Kind::integer},
      {"coeff", CsvRows::Kind::real},
  }};
  rows.text("Res,ervoir")
      .text("e\"fin\"")
      .integer(5)
      .text("Reservoir")
      .text("a,\"b\"")
      .integer(9)
      .real(0.5);
  const auto text = rows.csv();
  REQUIRE(text.has_value());
  CHECK(text->contains("\"Res,ervoir\""));
  const auto parsed =
      parse_state_map_csv("# comment line\n" + *text, "quoted.csv");
  REQUIRE(parsed.has_value());
  const auto terms = parsed->find(ct_key("Res,ervoir", "e\"fin\"", 5));
  REQUIRE(terms.size() == 1);
  CHECK(terms[0].to == ct_key("Reservoir", "a,\"b\"", 9));
  CHECK(terms[0].coeff == doctest::Approx(0.5));

  SUBCASE("columns in another order")
  {
    const auto reordered = parse_state_map_csv(
        "coeff,to_uid,to_var,to_class,from_uid,from_var,from_class\n"
        "2.0,7,vol,Reservoir,3,vol,Reservoir\n",
        "r.csv");
    REQUIRE(reordered.has_value());
    const auto t = reordered->find(ct_key("Reservoir", "vol", 3));
    REQUIRE(t.size() == 1);
    CHECK(t[0].to == ct_key("Reservoir", "vol", 7));
    CHECK(t[0].coeff == doctest::Approx(2.0));
  }
}

// ─── Unit: CutFingerprint ──────────────────────────────────────────────────

TEST_CASE("CutFingerprint encode / decode round-trip")  // NOLINT
{
  CutFingerprint fp;
  fp.scale_objective = 1000.0;
  fp.sharing_mode = "multicut";
  fp.scene_uids = {3, 1, 2};
  fp.phase_uids = {1, 2, 3, 4};
  fp.names[{"Generator", 1}] = "gen\tone";  // tab sanitised
  fp.names[{"Line", 100001}] = "agg_1_2";

  const auto decoded = CutFingerprint::decode(fp.encode());
  REQUIRE(decoded.has_value());
  CHECK(decoded->cut_space == CutFingerprint::physical_space);
  CHECK(decoded->scale_objective == doctest::Approx(1000.0));
  CHECK(decoded->sharing_mode == "multicut");
  CHECK(decoded->scene_uids == std::vector<Uid> {3, 1, 2});
  CHECK(decoded->phase_uids == std::vector<Uid> {1, 2, 3, 4});
  CHECK(decoded->name_of("Generator", 1) == "gen one");
  CHECK(decoded->name_of("Line", 100001) == "agg_1_2");
  CHECK(decoded->name_of("Line", 1).empty());

  CHECK_FALSE(CutFingerprint::decode("name\tLine\tx\tl1\n").has_value());
  CHECK_FALSE(CutFingerprint::decode("scenes\t1,a\n").has_value());
  CHECK_FALSE(CutFingerprint::decode("scale_objective\tbig\n").has_value());
  // Unknown records are ignored (forward compatibility).
  CHECK(CutFingerprint::decode("future_tag\tvalue\n").has_value());
}

// ─── Unit: transform ───────────────────────────────────────────────────────

TEST_CASE(
    "transform_cut_coefficients: identity, name, map, mismatch")  // NOLINT
{
  FakeLp lp;
  lp.cols = {
      {ct_key("Generator", "capainst", 7), 10},
      {ct_key("Line", "capainst", 1), 21},
      {ct_key("Line", "capainst", 2), 22},
      {ct_key("Reservoir", "efin", 1), 30},
      {ct_key("Sddp", "alpha", sddp_alpha_uid), 40},
      {ct_key("Sddp", "alpha", sddp_alpha_uid + 1), 41},
  };
  lp.names = {
      {{"Generator", 7}, "expandable_gen"},
      {{"Reservoir", 1}, "other_reservoir"},
  };
  CutFingerprint fp;
  fp.names[{"Generator", 1}] = "expandable_gen";
  fp.names[{"Reservoir", 1}] = "rsv1";
  const auto resolver = lp.resolver();

  SUBCASE("renumbered element resolves by name, not by uid-only")
  {
    const std::vector coeffs {
        std::pair {ct_key("Generator", "capainst", 1), -3.0},
    };
    const auto by_name =
        transform_cut_coefficients(coeffs, &fp, CutLoadOptions {}, resolver);
    CHECK(by_name.by_name == 1);
    CHECK(by_name.unmapped == 0);
    CHECK(col_value(by_name, 10) == doctest::Approx(-3.0));

    const auto uid_only =
        transform_cut_coefficients(coeffs,
                                   &fp,
                                   CutLoadOptions {
                                       .key_match = CutKeyMatchMode::uid,
                                   },
                                   resolver);
    CHECK(uid_only.unmapped == 1);
    CHECK(uid_only.cols.empty());
    REQUIRE(uid_only.unmapped_keys.size() == 1);
    CHECK(uid_only.unmapped_keys[0] == "Generator:capainst:1");
  }
  SUBCASE("a reused uid (another element's name) is a mismatch")
  {
    const std::vector coeffs {
        std::pair {ct_key("Reservoir", "efin", 1), 2.0},
    };
    const auto strict =
        transform_cut_coefficients(coeffs, &fp, CutLoadOptions {}, resolver);
    CHECK(strict.mismatched == 1);
    CHECK(strict.cols.empty());  // never installed on the wrong element
    REQUIRE(strict.mismatch_keys.size() == 1);
    CHECK(strict.mismatch_keys[0].contains("rsv1"));
    CHECK(strict.mismatch_keys[0].contains("other_reservoir"));

    // warn: re-resolve by the recorded name — none here → unmapped.
    const auto lax =
        transform_cut_coefficients(coeffs,
                                   &fp,
                                   CutLoadOptions {
                                       .key_mismatch = CutKeyMismatchMode::warn,
                                   },
                                   resolver);
    CHECK(lax.mismatched == 1);
    CHECK(lax.unmapped == 1);
    CHECK(lax.cols.empty());

    // Without a fingerprint nothing can be checked: identity.
    const auto legacy = transform_cut_coefficients(
        coeffs, nullptr, CutLoadOptions {}, resolver);
    CHECK(legacy.identity == 1);
    CHECK(legacy.mismatched == 0);
  }
  SUBCASE("state map: coefficients become Mᵀb, duplicates summed")
  {
    StateMap map;
    map.add(ct_key("Line", "*", 100001), ct_key("Line", "*", 1), 1.0);
    map.add(ct_key("Line", "*", 100001), ct_key("Line", "*", 2), 1.0);
    map.add(
        ct_key("Line", "capainst", 100002), ct_key("Line", "capainst", 2), 0.5);
    const std::vector coeffs {
        std::pair {ct_key("Line", "capainst", 100001), -4.0},
        std::pair {ct_key("Line", "capainst", 100002), -2.0},
    };
    const auto t = transform_cut_coefficients(coeffs,
                                              &fp,
                                              CutLoadOptions {
                                                  .state_map = &map,
                                              },
                                              resolver);
    CHECK(t.mapped == 2);
    CHECK(t.unmapped == 0);
    CHECK(col_value(t, 21) == doctest::Approx(-4.0));
    CHECK(col_value(t, 22) == doctest::Approx(-4.0 + (0.5 * -2.0)));
  }
  SUBCASE("a map row with an unresolved term leaves the coefficient unmapped")
  {
    StateMap map;
    map.add(ct_key("Line", "*", 100001), ct_key("Line", "*", 1), 1.0);
    map.add(ct_key("Line", "*", 100001), ct_key("Line", "*", 99), 1.0);
    const std::vector coeffs {
        std::pair {ct_key("Line", "capainst", 100001), -4.0},
    };
    const auto t = transform_cut_coefficients(coeffs,
                                              &fp,
                                              CutLoadOptions {
                                                  .state_map = &map,
                                              },
                                              resolver);
    CHECK(t.mapped == 0);
    CHECK(t.unmapped == 1);
    CHECK(t.cols.empty());
  }
  SUBCASE("multicut α re-routed by scene uid; zero coefficients skipped")
  {
    auto r = resolver;
    // File scene order {2, 1}; this LP's order {1, 2}.
    r.remap_alpha = [](Uid file_uid) -> std::optional<Uid>
    {
      const auto off = file_uid - sddp_alpha_uid;
      if (off == 0) {
        return sddp_alpha_uid + 1;
      }
      if (off == 1) {
        return sddp_alpha_uid;
      }
      return std::nullopt;
    };
    const std::vector coeffs {
        std::pair {ct_key("Sddp", "alpha", sddp_alpha_uid), 1.0},
        std::pair {ct_key("Sddp", "alpha", sddp_alpha_uid + 5), 1.0},
        std::pair {ct_key("Line", "capainst", 1), 0.0},
    };
    const auto t =
        transform_cut_coefficients(coeffs, &fp, CutLoadOptions {}, r);
    CHECK(t.total == 2);
    CHECK(t.alpha_remapped == 1);
    CHECK(col_value(t, 41) == doctest::Approx(1.0));
    CHECK(t.unmapped == 1);  // scene not in this LP
  }
}

TEST_CASE("inherited_bound_excess")  // NOLINT
{
  CHECK_FALSE(inherited_bound_excess(100.0, 100.0, 1e-4).has_value());
  CHECK_FALSE(inherited_bound_excess(100.005, 100.0, 1e-4).has_value());
  CHECK(inherited_bound_excess(101.0, 100.0, 1e-4).value_or(0.0)
        == doctest::Approx(0.01));
  CHECK_FALSE(inherited_bound_excess(200.0, 100.0, -1.0).has_value());
  // |UB| < 1: absolute scale.
  CHECK(inherited_bound_excess(0.5, 0.0, 1e-4).value_or(0.0)
        == doctest::Approx(0.5));
}

// ─── Reproducers (LP) ──────────────────────────────────────────────────────

TEST_CASE(
    "cut transfer (a): renumbered element keeps its cuts by name")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("transfer_a");
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();
  const int saved =
      solve_and_save(expansion_planning(), cuts_file, ct_sddp_opts(4));
  REQUIRE(saved > 0);

  auto renumbered = expansion_planning();
  renumbered.system.generator_array[0].uid = Uid {7};  // same name

  gtopt::test::LogCapture logs(8192);
  SUBCASE("uid_or_name (default): every coefficient transfers")
  {
    const auto res =
        load_into(renumbered,
                  cuts_file,
                  CutLoadOptions {
                      .missing_key_mode = CutMissingKeyMode::skip_cut,
                  });
    REQUIRE(res.has_value());
    CHECK(res->fingerprinted);
    CHECK(res->count == saved);
    CHECK(res->cuts_lost() == 0);
    CHECK(res->coeffs_unmapped == 0);
    CHECK(res->coeffs_by_name > 0);
    CHECK(logs.contains("by name"));
  }
  SUBCASE("uid (old behaviour): the renumbered keys are lost")
  {
    const auto res =
        load_into(renumbered,
                  cuts_file,
                  CutLoadOptions {
                      .missing_key_mode = CutMissingKeyMode::skip_cut,
                      .key_match = CutKeyMatchMode::uid,
                  });
    REQUIRE(res.has_value());
    CHECK(res->coeffs_unmapped > 0);
    CHECK(res->cuts_skipped > 0);
    // Above the 10 % loss limit: ERROR block.
    CHECK(res->lost_fraction() > 0.10);
    CHECK(logs.contains("OF THE INHERITED CUTS ARE LOST"));
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "cut transfer (a): aggregated corridor -> full lines through a sum map")
{
  // Reference optimum of the full corridor.
  double ref_obj = 0.0;
  {
    PlanningLP ref_lp(corridor_planning());
    CascadeOptions cascade;
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"only"},
            .sddp_options = ct_level_method(40),
        },
    };
    CascadePlanningMethod ref(ct_sddp_opts(60), std::move(cascade));
    const SolverOptions lp_opts;
    REQUIRE(ref.solve(ref_lp, lp_opts).has_value());
    REQUIRE(ref.level_stats().size() == 1);
    REQUIRE(ref.level_stats()[0].converged);
    ref_obj = ref.level_stats()[0].upper_bound;
  }
  REQUIRE(ref_obj > 0.0);

  const auto reduced = ct_write_system_file(corridor_reduced_system(), "corr");
  const auto map_file =
      write_text(reduced.parent_path() / "state_map.csv",
                 "from_class,from_var,from_uid,to_class,to_var,to_uid,coeff\n"
                 "Line,*,100001,Line,*,1,1.0\n"
                 "Line,*,100001,Line,*,2,1.0\n");

  const auto run = [&](bool with_map)
  {
    PlanningLP planning_lp(corridor_planning());
    CascadeOptions cascade;
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"L0_reduced"},
            .system_file = OptName {reduced.string()},
            .sddp_options = ct_level_method(30),
        },
        CascadeLevel {
            .name = OptName {"L1_full"},
            .sddp_options = ct_level_method(1),
            .transition =
                CascadeTransition {
                    .inherit_optimality_cuts = OptInt {-1},
                    .inherit_cuts_state_map_file =
                        with_map ? OptName {map_file.string()} : OptName {},
                },
        },
    };
    CascadePlanningMethod solver(ct_sddp_opts(60), std::move(cascade));
    const SolverOptions lp_opts;
    REQUIRE(solver.solve(planning_lp, lp_opts).has_value());
    REQUIRE(solver.level_stats().size() == 2);
    return solver.level_stats()[1];
  };

  const auto mapped = run(true);
  const auto skipped = run(false);
  MESSAGE("ref=",
          ref_obj,
          " L1 lb(map)=",
          mapped.inherited.first_lower_bound,
          " lb(skip_cut)=",
          skipped.inherited.first_lower_bound);

  // Every coefficient of the aggregated corridor transfers through Σ.
  CHECK(mapped.inherited.loaded);
  CHECK(mapped.inherited.lost == 0);
  CHECK(mapped.inherited.coeffs_unmapped == 0);
  CHECK(mapped.inherited.coeffs_mapped > 0);
  // Without the map those cuts are left out (skip_cut).
  CHECK(skipped.inherited.lost > 0);
  CHECK(skipped.inherited.coeffs_unmapped > 0);
  // The transport corridor of summed capacity is a relaxation of the
  // two lines: the mapped bound stays valid and is at least as tight.
  CHECK(mapped.inherited.first_lower_bound <= (ref_obj * (1.0 + 1e-6)) + 1e-6);
  CHECK(mapped.inherited.first_lower_bound
        >= skipped.inherited.first_lower_bound - 1e-6);
  CHECK_FALSE(mapped.inherited.lb_check_failed);

  std::filesystem::remove_all(reduced.parent_path());
}

TEST_CASE(
    "cut transfer (b): element sets that differ between levels")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("transfer_b");
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();

  SUBCASE("fine -> coarse: a dropped candidate loses its cuts, loudly")
  {
    REQUIRE(solve_and_save(expansion_planning(), cuts_file, ct_sddp_opts(4))
            > 0);
    auto coarse = expansion_planning();
    // The candidate becomes a fixed unit of another name and uid.
    coarse.system.generator_array[0] = Generator {
        .uid = Uid {9},
        .name = "fixed_gen",
        .bus = Uid {1},
        .gcost = 80.0,
        .capacity = 100.0,
    };
    gtopt::test::LogCapture logs(8192);
    const auto res =
        load_into(coarse,
                  cuts_file,
                  CutLoadOptions {
                      .missing_key_mode = CutMissingKeyMode::skip_cut,
                  });
    REQUIRE(res.has_value());
    CHECK(res->cuts_skipped > 0);
    CHECK(res->coeffs_unmapped > 0);
    REQUIRE_FALSE(res->missing_keys.empty());
    CHECK(res->missing_keys.front().starts_with("Generator:"));
    CHECK(logs.contains("OF THE INHERITED CUTS ARE LOST"));
  }
  SUBCASE("coarse -> fine: the new candidate has no coefficient, none lost")
  {
    auto coarse = expansion_planning();
    coarse.system.generator_array[0].expcap = OptTRealFieldSched {};
    coarse.system.generator_array[0].expmod = OptTRealFieldSched {};
    // Without the expansion the coarse level has no state variable: pin
    // the training so it leaves cuts to transfer (`auto` would solve it
    // once and store none).
    auto coarse_opts = ct_sddp_opts(4);
    coarse_opts.stateless_mode = StatelessMode::stationary;
    REQUIRE(solve_and_save(coarse, cuts_file, coarse_opts) > 0);
    const auto res =
        load_into(expansion_planning(),
                  cuts_file,
                  CutLoadOptions {
                      .missing_key_mode = CutMissingKeyMode::skip_cut,
                  });
    REQUIRE(res.has_value());
    CHECK(res->cuts_lost() == 0);
    CHECK(res->coeffs_unmapped == 0);
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE(
    "cut transfer (c): rows on unknown phases are counted lost")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("transfer_c");
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();
  REQUIRE(solve_and_save(expansion_planning(), cuts_file, ct_sddp_opts(4)) > 0);

  auto shifted = expansion_planning();
  for (auto& phase : shifted.simulation.phase_array) {
    phase.uid = phase.uid + 10;
  }
  gtopt::test::LogCapture logs(8192);
  const auto res = load_into(shifted, cuts_file, CutLoadOptions {});
  REQUIRE(res.has_value());
  CHECK(res->rows_read > 0);
  CHECK(res->cuts_phase_lost == res->rows_read);
  CHECK(res->count == 0);
  CHECK_FALSE(res->lost_phase_uids.empty());
  CHECK(logs.contains("unknown phase"));
  CHECK(logs.contains("OF THE INHERITED CUTS ARE LOST"));
  std::filesystem::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "cut transfer (d): a uid reused by a different element is caught")
{
  const auto dir = gtopt::test::unique_test_dir("transfer_d_uid");
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();
  REQUIRE(solve_and_save(expansion_planning(), cuts_file, ct_sddp_opts(4)) > 0);

  // uid 1 now names ANOTHER expandable generator.
  auto imposter = expansion_planning();
  imposter.system.generator_array[0].name = "imposter_gen";

  SUBCASE("error (default): the load fails, naming both elements")
  {
    const auto res = load_into(imposter, cuts_file, CutLoadOptions {});
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().status == cut_transfer_refused_status);
    CHECK(res.error().message.contains("DIFFERENT element"));
    CHECK(res.error().message.contains("expandable_gen"));
    CHECK(res.error().message.contains("imposter_gen"));
  }
  SUBCASE("warn: re-resolved by name (absent here) -> cut left out")
  {
    gtopt::test::LogCapture logs(8192);
    const auto res =
        load_into(imposter,
                  cuts_file,
                  CutLoadOptions {
                      .missing_key_mode = CutMissingKeyMode::skip_cut,
                      .key_mismatch = CutKeyMismatchMode::warn,
                  });
    REQUIRE(res.has_value());
    CHECK(res->key_mismatches > 0);
    CHECK(res->cuts_skipped > 0);
    CHECK(logs.contains("DIFFERENT element"));
  }
  SUBCASE("cascade: the level fails instead of using the wrong element")
  {
    const auto sys_path = ct_write_system_file(imposter.system, "imposter");
    PlanningLP planning_lp(expansion_planning());
    CascadeOptions cascade;
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"L0"},
            .sddp_options = ct_level_method(5),
        },
        CascadeLevel {
            .name = OptName {"L1_imposter"},
            .system_file = OptName {sys_path.string()},
            .sddp_options = ct_level_method(2),
            .transition =
                CascadeTransition {
                    .inherit_optimality_cuts = OptInt {-1},
                },
        },
    };
    CascadePlanningMethod solver(ct_sddp_opts(20), std::move(cascade));
    const SolverOptions lp_opts;
    const auto res = solver.solve(planning_lp, lp_opts);
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().message.contains("DIFFERENT element"));
    std::filesystem::remove_all(sys_path.parent_path());
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "cut transfer (d): multicut α follows the scene uid, not its index")
{
  const auto dir = gtopt::test::unique_test_dir("transfer_d_alpha");
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();
  const auto multicut_planning = []
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.options.sddp_options.cut_sharing_mode = CutSharingMode::multicut;
    return planning;
  };
  auto opts = ct_sddp_opts(4);
  opts.cut_sharing = CutSharingMode::multicut;
  REQUIRE(solve_and_save(multicut_planning(), cuts_file, opts) > 0);

  SUBCASE("same scene order: no re-route")
  {
    const auto res =
        load_into(multicut_planning(), cuts_file, CutLoadOptions {}, opts);
    REQUIRE(res.has_value());
    CHECK(res->alpha_remapped == 0);
    CHECK(res->coeffs_unmapped == 0);
    CHECK(res->cuts_lost() == 0);
  }
  SUBCASE("reversed scene array: every foreign α re-routed by uid")
  {
    auto reversed = multicut_planning();
    std::ranges::reverse(reversed.simulation.scene_array);
    const auto res = load_into(reversed, cuts_file, CutLoadOptions {}, opts);
    REQUIRE(res.has_value());
    CHECK(res->alpha_remapped > 0);
    CHECK(res->coeffs_unmapped == 0);
    CHECK(res->cuts_lost() == 0);
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "cut transfer (d): cuts are physical, scale_objective does not enter")
{
  const auto dir = gtopt::test::unique_test_dir("transfer_d_scale");
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();
  REQUIRE(solve_and_save(expansion_planning(), cuts_file, ct_sddp_opts(4)) > 0);

  const auto first_lb = [&](double scale)
  {
    auto planning = expansion_planning();
    planning.options.model_options.scale_objective = OptReal {scale};
    PlanningLP planning_lp(std::move(planning));
    SDDPMethod sddp(planning_lp, ct_sddp_opts(1));
    REQUIRE(sddp.ensure_initialized().has_value());
    const auto res = sddp.load_cuts(cuts_file, CutLoadOptions {}, "scale");
    REQUIRE(res.has_value());
    REQUIRE(res->count > 0);
    const auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    return results->front().lower_bound;
  };
  const double lb1 = first_lb(1.0);
  const double lb1000 = first_lb(1000.0);
  CHECK(lb1 > 0.0);
  CHECK(lb1000 == doctest::Approx(lb1).epsilon(1e-6));
  std::filesystem::remove_all(dir);
}

TEST_CASE(
    "cut transfer (e): rows on unknown scenes are counted lost")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("transfer_e");
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();
  REQUIRE(solve_and_save(
              make_2scene_3phase_hydro_planning(), cuts_file, ct_sddp_opts(4))
          > 0);
  auto renamed = make_2scene_3phase_hydro_planning();
  renamed.simulation.scene_array[0].uid = Uid {11};
  renamed.simulation.scene_array[1].uid = Uid {12};
  const auto res = load_into(renamed, cuts_file, CutLoadOptions {});
  REQUIRE(res.has_value());
  CHECK(res->rows_read > 0);
  CHECK(res->cuts_scene_lost == res->rows_read);
  CHECK(res->count == 0);
  std::filesystem::remove_all(dir);
}

TEST_CASE("cut transfer: identity load reports nothing")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("transfer_identity");
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();
  const int saved =
      solve_and_save(expansion_planning(), cuts_file, ct_sddp_opts(4));
  gtopt::test::LogCapture logs(8192);
  const auto res =
      load_into(expansion_planning(), cuts_file, CutLoadOptions {});
  REQUIRE(res.has_value());
  CHECK(res->count == saved);
  CHECK(res->rows_read == saved);
  CHECK(res->coeffs_identity == res->coeffs_total);
  CHECK_FALSE(cut_transfer_needs_report(*res));
  CHECK_FALSE(logs.contains("inherited-cut transfer"));
  const auto report = format_cut_transfer_report(*res);
  CHECK(report.contains("0 LOST"));
  std::filesystem::remove_all(dir);
}
