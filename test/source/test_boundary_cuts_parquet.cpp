// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_boundary_cuts_parquet.cpp
 * @brief     Boundary cuts read from Parquet directly; cut CSV via Arrow
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * - `read_boundary_cuts_table` gives the same table from the cut CSV
 *   (Arrow CSV reader) and the certified Parquet cut file (Parquet cut
 *   reader), state names with a comma / quote / space included.
 * - The cut CSV text twin round-trips through Arrow (write_cut_csv /
 *   parse_cut_csv): same payload hash, tricky names intact.
 * - A Parquet boundary-cut file is loaded as is: no `cuts_audit/<name>.csv`
 *   staging copy, the cut lands on the reservoir column.
 */

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <arrow/api.h>
#include <arrow/compute/api.h>
#include <doctest/doctest.h>
#include <gtopt/cut_audit.hpp>
#include <gtopt/cut_audit_lp.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_types.hpp>  // register_alpha_variables

#include "require_value.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] cuts::CutTable tricky_cut_table()
{
  cuts::CutTable t;
  t.has_phase = false;
  t.has_iteration = true;
  t.has_scene = true;
  t.states = {
      "Reservoir:rsv1",
      R"(Reservoir:a,b "x")",
      "Battery:bat one",
  };
  t.rows = {
      cuts::CutRow {
          .iteration = 1,
          .scene = 0,
          .rhs = 1.0 / 3.0,
          .coeffs = {-2.5, 1e-05, 0.0},
      },
      cuts::CutRow {
          .iteration = 2,
          .scene = 1,
          .rhs = 1e16,
          .coeffs = {0.125, -7.0, 123456789.125},
      },
  };
  return t;
}

/// Column @p name of @p table as doubles (int columns cast).
[[nodiscard]] std::vector<double> doubles(const arrow::Table& table,
                                          const std::string& name)
{
  std::vector<double> out;
  const auto col = table.GetColumnByName(name);
  REQUIRE(col != nullptr);
  auto cast = arrow::compute::Cast(col, arrow::float64());
  REQUIRE(cast.ok());
  for (const auto& chunk : cast->chunked_array()->chunks()) {
    const auto arr = std::static_pointer_cast<arrow::DoubleArray>(chunk);
    for (int64_t i = 0; i < arr->length(); ++i) {
      out.push_back(arr->Value(i));
    }
  }
  return out;
}

}  // namespace

TEST_CASE("cut CSV text twin: Arrow round trip with tricky names")  // NOLINT
{
  const auto t = tricky_cut_table();
  const auto csv = cuts::write_cut_csv(t);
  REQUIRE_FALSE(csv.empty());
  // Arrow quoted the header (a state name holds a comma and quotes).
  CHECK(csv.starts_with(R"("iteration","scene","rhs","Reservoir:rsv1",)"));
  const auto back = cuts::parse_cut_csv(csv);
  REQUIRE(back.has_value());
  CHECK(back->states == t.states);
  REQUIRE(back->rows.size() == 2);
  CHECK(back->rows[1].rhs == doctest::Approx(1e16));
  CHECK(back->rows[0].coeffs[1] == doctest::Approx(1e-05));
  CHECK(cuts::payload_sha256(*back) == cuts::payload_sha256(t));

  SUBCASE("plain names keep the historical bytes")
  {
    cuts::CutTable plain = t;
    plain.states = {"Reservoir:rsv1", "Reservoir:rsv2", "Battery:bat1"};
    const auto text = cuts::write_cut_csv(plain);
    CHECK(text.starts_with("iteration,scene,rhs,Reservoir:rsv1,"));
    CHECK(
        text.contains("\n1,0,0.33333333333333331,-2.5,"
                      "1.0000000000000001e-05,0\n"));
  }
}

TEST_CASE("read_boundary_cuts_table: CSV and Parquet give the same")  // NOLINT
{
  const auto dir = test::unique_test_dir("bc_parquet_table");
  const auto t = tricky_cut_table();
  const auto csv = dir / "cuts.csv";
  const auto pq = dir / "cuts.parquet";
  REQUIRE(cuts::write_cut_file(csv, cuts::CutFileFormat::text, t).has_value());
  REQUIRE(
      cuts::write_cut_file(pq, cuts::CutFileFormat::parquet, t).has_value());

  const auto from_csv = read_boundary_cuts_table(csv.string());
  const auto from_pq = read_boundary_cuts_table(pq.string());
  REQUIRE(from_csv.has_value());
  REQUIRE(from_pq.has_value());
  const auto& a = **from_csv;
  const auto& b = **from_pq;
  CHECK(a.schema()->field_names() == b.schema()->field_names());
  REQUIRE(a.num_rows() == b.num_rows());
  CHECK(b.GetColumnByName("scene")->type()->id() == arrow::Type::INT32);
  for (const auto& name : a.schema()->field_names()) {
    CAPTURE(name);
    const auto x = doubles(a, name);
    const auto y = doubles(b, name);
    REQUIRE(x.size() == y.size());
    for (std::size_t i = 0; i < x.size(); ++i) {
      CHECK(x[i] == y[i]);  // %.17g text and Parquet doubles: exact
    }
  }
  CHECK(boundary_cut_scene_count(pq.string()) == 2);
  CHECK(boundary_cut_scene_count(csv.string()) == 2);
  std::filesystem::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "Parquet boundary cuts load directly, no cuts_audit CSV staging")
{
  const auto dir = test::unique_test_dir("bc_parquet_load");
  auto planning = make_3phase_hydro_planning();
  planning.options.sddp_options.low_memory_mode = LowMemoryMode::off;
  planning.options.output_directory = (dir / "out").string();
  PlanningLP planning_lp(std::move(planning));

  constexpr double phys_rhs = 42.0;
  constexpr double phys_coeff = 5.0;
  cuts::CutTable t;
  t.has_iteration = true;
  t.states = {"Reservoir:rsv1"};
  t.rows = {cuts::CutRow {
      .iteration = 1,
      .scene = 0,
      .rhs = phys_rhs,
      .coeffs = {phys_coeff},
  }};
  const auto pq = dir / "boundary.parquet";
  REQUIRE(
      cuts::write_cut_file(pq, cuts::CutFileFormat::parquet, t).has_value());

  // No manifest, no phase column: the file is used as is (it used to be
  // staged as `cuts_audit/boundary.csv` for a text-only loader).
  const auto prepared =
      cuts::prepare_boundary_cuts_file(planning_lp, pq.string());
  REQUIRE(prepared.has_value());
  CHECK(std::filesystem::path {prepared.value_or("")} == pq);
  CHECK_FALSE(std::filesystem::exists(dir / "out" / "cuts_audit"));

  register_alpha_variables(planning_lp, first_scene_index(), 1.0);
  const auto& sim = planning_lp.simulation();
  const auto last_phase = sim.last_phase_index();
  auto& last_li =
      planning_lp.system(first_scene_index(), last_phase).linear_interface();
  const auto& svar_map = sim.state_variables(first_scene_index(), last_phase);
  std::optional<ColIndex> rsv_col;
  for (const auto& [key, svar] : svar_map) {
    if (key.class_name == std::string_view {"Reservoir"} && key.uid == Uid {1}
        && key.col_name == std::string_view {"efin"})
    {
      rsv_col = svar.col();
    }
  }
  REQUIRE(rsv_col.has_value());

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.boundary_cuts_mode = BoundaryCutsMode::separated;
  const LabelMaker label_maker {LpNamesLevel::none};
  auto states = make_default_scene_phase_states(planning_lp);
  const auto rows_before = last_li.get_numrows();
  auto result = load_boundary_cuts_csv(
      planning_lp, prepared.value_or(""), opts, label_maker, states);
  REQUIRE(result.has_value());
  CHECK(result->count == 1);
  REQUIRE(last_li.get_numrows() == rows_before + 1);
  const auto cut_row = RowIndex {static_cast<Index>(rows_before)};
  CHECK(last_li.get_coeff(cut_row, test_support::require_value(rsv_col))
        == doctest::Approx(-phys_coeff)
               .epsilon(PlanningOptionsLP::default_sddp_cut_coeff_eps));
  CHECK_FALSE(std::filesystem::exists(dir / "out" / "cuts_audit"));
  std::filesystem::remove_all(dir);
}
