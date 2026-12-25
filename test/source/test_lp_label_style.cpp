// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_label_style.cpp
 * @brief     `lp_label_style` (compact | extended) and the lazy ASCII-name
 *            cache of the LP labels (issue #508, phases 0-2)
 * @date      2026-12-10
 *
 * Design: the LP extended-labels design note (test plan §9: T0-T7, T9,
 * T11).  Ported from ac13776604 on feat/issue-508-lp-label-style.
 */

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/as_label.hpp>
#include <gtopt/ascii_name_cache.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/label_maker.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/validate_planning.hpp>

#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] auto lls_col(std::string_view class_name,
                           std::string_view variable,
                           Uid uid) -> SparseCol
{
  return SparseCol {
      .class_name = class_name,
      .variable_name = variable,
      .variable_uid = uid,
      .context = make_block_context(
          make_uid<Scenario>(1), make_uid<Stage>(2), make_uid<Block>(3)),
  };
}

[[nodiscard]] auto lls_row(std::string_view class_name,
                           std::string_view constraint,
                           Uid uid) -> SparseRow
{
  return SparseRow {
      .class_name = class_name,
      .constraint_name = constraint,
      .variable_uid = uid,
      .context = make_block_context(
          make_uid<Scenario>(1), make_uid<Stage>(2), make_uid<Block>(3)),
  };
}

/// A registry like the one `register_all_ampl_element_names` fills:
/// (snake_case class, name) -> uid.
[[nodiscard]] auto lls_registry() -> AmplElementNameMap
{
  AmplElementNameMap names;
  names.insert_or_assign(
      AmplElementNameKey {"line", "Jadresic220_II\xE2\x86\x92MonteMina220"},
      Uid {307});
  names.insert_or_assign(AmplElementNameKey {"generator", "Diesel #2"},
                         Uid {7});
  names.insert_or_assign(AmplElementNameKey {"generator", "Pangue@2026"},
                         Uid {8});
  // Same name in two classes (T11): the class prefix keeps them apart.
  names.insert_or_assign(AmplElementNameKey {"bus", "X"}, Uid {1});
  names.insert_or_assign(AmplElementNameKey {"generator", "X"}, Uid {9});
  names.insert_or_assign(
      AmplElementNameKey {"reservoir_production_factor", "Rapel PF"}, Uid {4});
  names.insert_or_assign(AmplElementNameKey {"demand", ""}, Uid {5});
  return names;
}

constexpr auto lls_extended_json = R"({
  "options": {"model_options": {"lp_label_style": "extended"}}
})";

/// Labels of the first cell of the 3-phase hydro case, synthesised as
/// `write_lp` does (`generate_labels_from_maps`).
struct LlsLabels
{
  std::vector<std::string> cols;
  std::vector<std::string> rows;
  bool cache_before = false;
  bool cache_after = false;
};

[[nodiscard]] auto lls_render(std::optional<std::string> style) -> LlsLabels
{
  auto planning = make_3phase_hydro_planning();
  planning.options.model_options.use_single_bus = OptBool {true};
  planning.options.model_options.scale_objective = OptReal {1.0};
  if (style) {
    planning.options.model_options.lp_label_style = std::move(style);
  }
  // LP names are off here: keep the label metadata the labels are
  // synthesised from (`label_meta_without_names`; off by default since
  // the memory options, so write_lp would fall back to c<i> / r<i>).
  LpMatrixOptions lp_opts;
  lp_opts.label_meta_without_names = OptBool {true};
  const PlanningLP plp(std::move(planning), lp_opts);
  const auto& cache = plp.simulation().ascii_name_cache();
  LlsLabels out;
  out.cache_before = cache.is_populated();
  const auto& li =
      plp.systems().front()[first_phase_index()].linear_interface();
  li.generate_labels_from_maps(out.cols, out.rows);
  out.cache_after = cache.is_populated();
  return out;
}

[[nodiscard]] bool lls_any_contains(const std::vector<std::string>& labels,
                                    std::string_view needle)
{
  return std::ranges::any_of(labels,
                             [needle](const std::string& label)
                             { return label.contains(needle); });
}

}  // namespace

// ── T0 / T1: asciify ────────────────────────────────────────────────────────

TEST_CASE("asciify - byte classes")  // NOLINT
{
  CHECK(asciify("").empty());
  CHECK(asciify("AZaz09_") == "AZaz09_");
  CHECK(asciify(" #@-.:/\\\"'") == "__________");
  // every non-[A-Za-z0-9_] byte maps to '_', one output byte per input byte
  for (int c = 0; c < 256; ++c) {
    const auto ch = static_cast<char>(c);
    const std::string in(1, ch);
    const auto out = asciify(in);
    REQUIRE(out.size() == 1);
    const bool keep = (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z')
        || (ch >= 'a' && ch <= 'z') || ch == '_';
    CHECK(out.front() == (keep ? ch : '_'));
  }
}

TEST_CASE("asciify - worked examples of the design doc")  // NOLINT
{
  CHECK(asciify("MyLine") == "MyLine");
  CHECK(asciify("Jadresic220_II\xE2\x86\x92MonteMina220")
        == "Jadresic220_II___MonteMina220");
  CHECK(asciify("Diesel #2") == "Diesel__2");
  CHECK(asciify("Pangue@2026") == "Pangue_2026");
  CHECK(asciify("nodo_\xCE\xB1") == "nodo___");  // nodo_α, 2-byte UTF-8

  std::string arena = "x";
  asciify_into(arena, "a b");
  CHECK(arena == "xa_b");
}

// ── T2 / T3: the lazy cache ────────────────────────────────────────────────

TEST_CASE("AsciiNameCache - empty until the first lookup")  // NOLINT
{
  const auto names = lls_registry();
  const AsciiNameCache cache {names};
  CHECK_FALSE(cache.is_populated());
  CHECK(cache.size() == 0);

  CHECK(cache.lookup("line", Uid {307}) == "Jadresic220_II___MonteMina220");
  CHECK(cache.is_populated());
  // every named entry, the empty demand name skipped
  CHECK(cache.size() == names.size() - 1);
}

TEST_CASE("AsciiNameCache - lookups by (class, uid)")  // NOLINT
{
  const auto names = lls_registry();
  const AsciiNameCache cache {names};
  CHECK(cache.lookup("generator", Uid {7}) == "Diesel__2");
  CHECK(cache.lookup("generator", Uid {8}) == "Pangue_2026");
  CHECK(cache.lookup("reservoir_production_factor", Uid {4}) == "Rapel_PF");
  // same name, two classes (T11)
  CHECK(cache.lookup("bus", Uid {1}) == "X");
  CHECK(cache.lookup("generator", Uid {9}) == "X");
  // misses: unknown uid, unknown class, empty name, other class's uid
  CHECK(cache.lookup("generator", Uid {99}).empty());
  CHECK(cache.lookup("battery", Uid {7}).empty());
  CHECK(cache.lookup("demand", Uid {5}).empty());
  CHECK(cache.lookup("bus", Uid {9}).empty());
  // repeated lookups return the same arena view (built once)
  const auto first = cache.lookup("generator", Uid {7});
  const auto second = cache.lookup("generator", Uid {7});
  CHECK(first.data() == second.data());
}

TEST_CASE("AsciiNameCache - colliding names are made unique")  // NOLINT
{
  AmplElementNameMap names;
  names.insert_or_assign(AmplElementNameKey {"commitment", "uc CC 1"},
                         Uid {11});
  names.insert_or_assign(AmplElementNameKey {"commitment", "uc CC-1"},
                         Uid {12});
  names.insert_or_assign(AmplElementNameKey {"commitment", "uc_CC_2"},
                         Uid {13});
  // already carries the suffixed form of the collision above
  names.insert_or_assign(AmplElementNameKey {"commitment", "uc_CC_1_11"},
                         Uid {14});
  // the same text in another class is no collision
  names.insert_or_assign(AmplElementNameKey {"generator", "uc CC 1"}, Uid {11});
  // two names of ONE element are no collision either
  names.insert_or_assign(AmplElementNameKey {"bus", "a b"}, Uid {1});
  names.insert_or_assign(AmplElementNameKey {"bus", "a-b"}, Uid {1});
  const AsciiNameCache cache {names};
  CHECK(cache.lookup("commitment", Uid {11}) == "uc_CC_1_11_");
  CHECK(cache.lookup("commitment", Uid {12}) == "uc_CC_1_12");
  CHECK(cache.lookup("commitment", Uid {13}) == "uc_CC_2");
  CHECK(cache.lookup("commitment", Uid {14}) == "uc_CC_1_11");
  CHECK(cache.lookup("generator", Uid {11}) == "uc_CC_1");
  CHECK(cache.lookup("bus", Uid {1}) == "a_b");

  const LabelMaker ext {LpNamesLevel::all, LpLabelStyle::extended, &cache};
  CHECK(ext.make_col_label(lls_col("Commitment", "generation", Uid {11}))
        != ext.make_col_label(lls_col("Commitment", "generation", Uid {12})));
}

TEST_CASE("AsciiNameCache - empty registry")  // NOLINT
{
  const AmplElementNameMap names;
  const AsciiNameCache cache {names};
  CHECK(cache.lookup("line", Uid {1}).empty());
  CHECK(cache.is_populated());
  CHECK(cache.size() == 0);
}

// ── T4-T6: LabelMaker styles ───────────────────────────────────────────────

TEST_CASE("LabelMaker - default style is compact, no cache")  // NOLINT
{
  const LabelMaker plain {LpNamesLevel::all};
  CHECK(plain.label_style() == LpLabelStyle::compact);
  CHECK(plain.ascii_name_cache() == nullptr);
  const LabelMaker deflt;
  CHECK(deflt.label_style() == LpLabelStyle::compact);
  CHECK(deflt.names_level() == LpNamesLevel::none);
}

TEST_CASE("LabelMaker - compact labels are the pre-#508 labels")  // NOLINT
{
  const auto names = lls_registry();
  const AsciiNameCache cache {names};
  const auto col = lls_col("Line", "flowp", Uid {307});
  const auto row = lls_row("Generator", "capacity", Uid {7});

  const LabelMaker legacy {LpNamesLevel::all};
  // compact with a cache pointer: the cache is never probed
  const LabelMaker compact {LpNamesLevel::all, LpLabelStyle::compact, &cache};
  CHECK(legacy.make_col_label(col) == "line_flowp_307_1_2_3");
  CHECK(compact.make_col_label(col) == legacy.make_col_label(col));
  CHECK(legacy.make_row_label(row) == "generator_capacity_7_1_2_3");
  CHECK(compact.make_row_label(row) == legacy.make_row_label(row));
  CHECK_FALSE(cache.is_populated());
}

TEST_CASE("LabelMaker - extended labels carry the element name")  // NOLINT
{
  const auto names = lls_registry();
  const AsciiNameCache cache {names};
  const LabelMaker ext {LpNamesLevel::all, LpLabelStyle::extended, &cache};

  CHECK(ext.make_col_label(lls_col("Line", "flowp", Uid {307}))
        == "line_flowp_Jadresic220_II___MonteMina220_1_2_3");
  CHECK(ext.make_row_label(lls_row("Generator", "capacity", Uid {7}))
        == "generator_capacity_Diesel__2_1_2_3");
  // PascalCase class -> snake_case registry key; the label prefix keeps
  // the existing lowercase form
  CHECK(ext.make_col_label(lls_col("ReservoirProductionFactor", "pf", Uid {4}))
        == "reservoirproductionfactor_pf_Rapel_PF_1_2_3");
  // T11: one name, two classes, two labels
  CHECK(ext.make_col_label(lls_col("Bus", "theta", Uid {1}))
        == "bus_theta_X_1_2_3");
  CHECK(ext.make_col_label(lls_col("Generator", "generation", Uid {9}))
        == "generator_generation_X_1_2_3");

  SUBCASE("no context")
  {
    SparseCol col;
    col.class_name = "Generator";
    col.variable_name = "gen";
    col.variable_uid = Uid {8};
    CHECK(ext.make_col_label(col) == "generator_gen_Pangue_2026");
  }
}

TEST_CASE("LabelMaker - extended falls back to the UID per label")  // NOLINT
{
  const auto names = lls_registry();
  const AsciiNameCache cache {names};
  const LabelMaker ext {LpNamesLevel::all, LpLabelStyle::extended, &cache};
  // T6: unregistered uid, empty name, class with no registry entry
  CHECK(ext.make_col_label(lls_col("Generator", "generation", Uid {99}))
        == "generator_generation_99_1_2_3");
  CHECK(ext.make_row_label(lls_row("Demand", "balance", Uid {5}))
        == "demand_balance_5_1_2_3");
  CHECK(ext.make_col_label(lls_col("Sddp", "alpha", Uid {0}))
        == "sddp_alpha_0_1_2_3");
  // extended without a cache: compact
  const LabelMaker no_cache {LpNamesLevel::all, LpLabelStyle::extended};
  CHECK(no_cache.make_col_label(lls_col("Line", "flowp", Uid {307}))
        == "line_flowp_307_1_2_3");
  // the level gate still wins
  const LabelMaker off {LpNamesLevel::none, LpLabelStyle::extended, &cache};
  CHECK(off.make_col_label(lls_col("Line", "flowp", Uid {307})).empty());
}

TEST_CASE("LabelMaker::with_level keeps style and cache")  // NOLINT
{
  const auto names = lls_registry();
  const AsciiNameCache cache {names};
  const LabelMaker flat {LpNamesLevel::none, LpLabelStyle::extended, &cache};
  const auto writer = flat.with_level(LpNamesLevel::all);
  CHECK(writer.names_level() == LpNamesLevel::all);
  CHECK(writer.label_style() == LpLabelStyle::extended);
  CHECK(writer.ascii_name_cache() == &cache);
  CHECK(writer.make_col_label(lls_col("Generator", "generation", Uid {8}))
        == "generator_generation_Pangue_2026_1_2_3");
}

// ── Option surface: JSON, merge, --set, CLI, validation (T9) ──────────────

TEST_CASE("lp_label_style - default, JSON and accessor")  // NOLINT
{
  CHECK(PlanningOptionsLP {}.lp_label_style() == LpLabelStyle::compact);

  const auto planning = parse_planning_json(lls_extended_json);
  CHECK(planning.options.model_options.lp_label_style.value_or("")
        == "extended");
  const PlanningOptionsLP options {planning.options};
  CHECK(options.lp_label_style() == LpLabelStyle::extended);

  const auto compact = parse_planning_json(
      R"({"options": {"model_options": {"lp_label_style": "compact"}}})");
  CHECK(PlanningOptionsLP {compact.options}.lp_label_style()
        == LpLabelStyle::compact);
}

TEST_CASE("lp_label_style - merged across planning files")  // NOLINT
{
  // a later file sets it
  auto first = parse_planning_json(R"({"options": {}})");
  first.merge(parse_planning_json(lls_extended_json));
  CHECK(first.options.model_options.lp_label_style.value_or("") == "extended");

  // a later file that omits it keeps the earlier value
  auto second = parse_planning_json(lls_extended_json);
  second.merge(parse_planning_json(
      R"({"options": {"model_options": {"use_single_bus": true}}})"));
  CHECK(second.options.model_options.lp_label_style.value_or("") == "extended");

  // the later explicit value wins
  auto third = parse_planning_json(lls_extended_json);
  third.merge(parse_planning_json(
      R"({"options": {"model_options": {"lp_label_style": "compact"}}})"));
  CHECK(third.options.model_options.lp_label_style.value_or("") == "compact");

  ModelOptions mo;
  CHECK_FALSE(mo.has_any());
  mo.lp_label_style = OptName {"extended"};
  CHECK(mo.has_any());
  ModelOptions other;
  other.lp_label_style = OptName {"compact"};
  CHECK_FALSE(mo.covers(other));
  other.lp_label_style = OptName {"extended"};
  CHECK(mo.covers(other));
}

TEST_CASE("lp_label_style - --set")  // NOLINT
{
  auto planning = parse_planning_json(R"({"options": {}})");
  REQUIRE(
      apply_set_options(planning, {"model_options.lp_label_style=extended"}));
  CHECK(PlanningOptionsLP {planning.options}.lp_label_style()
        == LpLabelStyle::extended);
}

TEST_CASE("lp_label_style - CLI flag beats the JSON")  // NOLINT
{
  auto planning = parse_planning_json(lls_extended_json);
  apply_cli_options(planning,
                    MainOptions {
                        .lp_label_style = std::string {"compact"},
                    });
  CHECK(planning.options.model_options.lp_label_style.value_or("")
        == "compact");

  apply_cli_options(planning,
                    MainOptions {
                        .lp_label_style = std::string {"EXTENDED"},
                    });
  // canonical name stored
  CHECK(planning.options.model_options.lp_label_style.value_or("")
        == "extended");

  const MainOptions bad {
      .lp_label_style = std::string {"long"},
  };
  CHECK_THROWS_AS(apply_cli_options(planning, bad), std::invalid_argument);
}

TEST_CASE("lp_label_style - validate_planning rejects a typo")  // NOLINT
{
  auto planning = make_3phase_hydro_planning();
  planning.options.model_options.lp_label_style = OptName {"extendd"};
  const auto result = validate_planning(planning);
  CHECK(std::ranges::any_of(result.errors,
                            [](const std::string& e)
                            { return e.contains("lp_label_style"); }));

  planning.options.model_options.lp_label_style = OptName {"extended"};
  const auto ok = validate_planning(planning);
  CHECK_FALSE(std::ranges::any_of(ok.errors,
                                  [](const std::string& e)
                                  { return e.contains("lp_label_style"); }));
}

// ── End to end: write_lp labels of a built LP (T4, T5, T7) ─────────────────

TEST_CASE("lp_label_style - write_lp labels end to end")  // NOLINT
{
  const auto unset = lls_render(std::nullopt);
  const auto compact = lls_render(std::string {"compact"});
  const auto extended = lls_render(std::string {"extended"});

  // default and explicit compact: byte-identical labels, cache untouched
  CHECK(compact.cols == unset.cols);
  CHECK(compact.rows == unset.rows);
  CHECK_FALSE(unset.cache_after);
  CHECK_FALSE(compact.cache_after);
  CHECK(lls_any_contains(unset.cols, "generator_generation_1_"));
  CHECK_FALSE(lls_any_contains(unset.cols, "hydro_gen"));

  // extended: built lazily by the label render, names in the labels
  CHECK_FALSE(extended.cache_before);
  CHECK(extended.cache_after);
  REQUIRE(extended.cols.size() == unset.cols.size());
  REQUIRE(extended.rows.size() == unset.rows.size());
  CHECK(lls_any_contains(extended.cols, "generator_generation_hydro_gen_"));
  CHECK(lls_any_contains(extended.cols, "generator_generation_thermal_gen_"));
  CHECK_FALSE(lls_any_contains(extended.cols, "generator_generation_1_"));
  // no duplicate labels: the names are unique per class
  auto sorted = extended.cols;
  std::ranges::sort(sorted);
  CHECK(std::ranges::adjacent_find(sorted) == sorted.end());
}
