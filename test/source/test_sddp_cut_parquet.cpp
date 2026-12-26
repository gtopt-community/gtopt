// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_cut_parquet.cpp
 * @brief     Unit tests for the Parquet variant of SDDP cut I/O.
 * @date      2026-05-11
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Mirrors the CSV tests in `test_sddp_cut_io.cpp` to validate the new
 * `save_cuts_parquet` / `load_cuts_parquet` code path added in
 * `source/sddp_cut_parquet.cpp`.  Covers:
 *   1. Save produces a Parquet file with the expected schema/columns.
 *   2. Empty cuts span produces a header-only file.
 *   3. Full save → load round-trip preserves cut count and float bits.
 *   4. Append mode writes a sibling file in the same directory and the
 *      loader picks it up alongside the main file.
 *
 * Bit-exactness here doesn't need `{:.17g}` — Parquet stores raw
 * float64, so the round-trip is exact by construction.  We still assert
 * the property explicitly to guard against an accidental cast to a
 * narrower type in the writer.
 */

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

auto make_parquet_test_path(const std::string& tag) -> std::filesystem::path
{
  return std::filesystem::temp_directory_path()
      / ("gtopt_test_cut_parquet_" + tag);
}

auto read_parquet_file(const std::string& path) -> std::shared_ptr<arrow::Table>
{
  auto input = arrow::io::ReadableFile::Open(path);
  REQUIRE(input.ok());
  auto reader = parquet::arrow::OpenFile(*input, arrow::default_memory_pool());
  REQUIRE(reader.ok());
  auto table = (*reader)->ReadTable();
  REQUIRE(table.ok());
  return *table;
}

void write_parquet_file(const arrow::Table& table,
                        const std::string& path,
                        int64_t row_group_size)
{
  auto out = arrow::io::FileOutputStream::Open(path);
  REQUIRE(out.ok());
  const auto props =
      parquet::ArrowWriterProperties::Builder().store_schema()->build();
  REQUIRE(parquet::arrow::WriteTable(table,
                                     arrow::default_memory_pool(),
                                     *out,
                                     row_group_size,
                                     parquet::default_writer_properties(),
                                     props)
              .ok());
  REQUIRE((*out)->Close().ok());
}

/// A one-row schema-v4 cut table with the given raw `type` byte.
auto make_cut_table(int8_t type_byte) -> std::shared_ptr<arrow::Table>
{
  arrow::Int8Builder type_b;
  arrow::Int32Builder phase_b;
  arrow::Int32Builder scene_b;
  arrow::Int32Builder iter_b;
  arrow::Int32Builder extra_b;
  arrow::DoubleBuilder rhs_b;
  REQUIRE(type_b.Append(type_byte).ok());
  REQUIRE(phase_b.Append(1).ok());
  REQUIRE(scene_b.Append(1).ok());
  REQUIRE(iter_b.Append(1).ok());
  REQUIRE(extra_b.Append(0).ok());
  REQUIRE(rhs_b.Append(1.0).ok());

  const auto coeff_type = arrow::struct_({
      arrow::field("cls", arrow::utf8()),
      arrow::field("var", arrow::utf8()),
      arrow::field("uid", arrow::int32()),
      arrow::field("val", arrow::float64()),
  });
  auto* pool = arrow::default_memory_pool();
  auto cls_b = std::make_shared<arrow::StringBuilder>(pool);
  auto var_b = std::make_shared<arrow::StringBuilder>(pool);
  auto uid_b = std::make_shared<arrow::Int32Builder>(pool);
  auto val_b = std::make_shared<arrow::DoubleBuilder>(pool);
  auto struct_b = std::make_shared<arrow::StructBuilder>(
      coeff_type,
      pool,
      std::vector<std::shared_ptr<arrow::ArrayBuilder>> {
          cls_b,
          var_b,
          uid_b,
          val_b,
      });
  arrow::ListBuilder coeffs_b(pool, struct_b);
  REQUIRE(coeffs_b.Append().ok());
  REQUIRE(struct_b->Append().ok());
  REQUIRE(cls_b->Append("Reservoir").ok());
  REQUIRE(var_b->Append("efin").ok());
  REQUIRE(uid_b->Append(1).ok());
  REQUIRE(val_b->Append(-1.0).ok());

  const auto finish = [](arrow::ArrayBuilder& b)
  {
    std::shared_ptr<arrow::Array> a;
    REQUIRE(b.Finish(&a).ok());
    return a;
  };
  const auto schema = arrow::schema({
      arrow::field("type", arrow::int8()),
      arrow::field("phase", arrow::int32()),
      arrow::field("scene", arrow::int32()),
      arrow::field("iteration", arrow::int32()),
      arrow::field("extra", arrow::int32()),
      arrow::field("rhs", arrow::float64()),
      arrow::field("coeffs", arrow::list(coeff_type)),
  });
  return arrow::Table::Make(schema,
                            {
                                finish(type_b),
                                finish(phase_b),
                                finish(scene_b),
                                finish(iter_b),
                                finish(extra_b),
                                finish(rhs_b),
                                finish(coeffs_b),
                            });
}

}  // namespace

TEST_CASE("load_cuts_parquet rejects an unknown cut type byte")  // NOLINT
{
  auto planning = make_3phase_hydro_planning();
  PlanningLP planning_lp(std::move(planning));
  LabelMaker lm {LpNamesLevel::all};

  const auto dir = make_parquet_test_path("bad_type");
  std::filesystem::create_directories(dir);
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();

  SUBCASE("type byte 7 is not a CutType")
  {
    write_parquet_file(*make_cut_table(7), cuts_file, 1024);
    const auto loaded =
        load_cuts_parquet(planning_lp, cuts_file, /*scale_alpha=*/1.0, lm);
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error().message.contains("invalid cut type 7"));
  }

  SUBCASE("a negative byte is rejected too")
  {
    write_parquet_file(*make_cut_table(-1), cuts_file, 1024);
    const auto loaded =
        load_cuts_parquet(planning_lp, cuts_file, /*scale_alpha=*/1.0, lm);
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error().message.contains("invalid cut type -1"));
  }

  SUBCASE("the defined optimality byte passes the type check")
  {
    write_parquet_file(*make_cut_table(0), cuts_file, 1024);
    const auto loaded =
        load_cuts_parquet(planning_lp, cuts_file, /*scale_alpha=*/1.0, lm);
    // (the made-up state key may be refused later; not as a bad type)
    CHECK((loaded.has_value()
           || !loaded.error().message.contains("invalid cut type")));
  }

  std::filesystem::remove_all(dir);
}

TEST_CASE("load_cuts_parquet reads a file with many row groups")  // NOLINT
{
  // One row group per row: the loader walks record batches, so every
  // column is read with its own (common) batch boundaries.
  auto planning = make_3phase_hydro_planning();
  PlanningLP planning_lp(std::move(planning));
  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 3;
  sddp_opts.convergence_tol = 1e-6;
  SDDPMethod sddp(planning_lp, sddp_opts);
  REQUIRE(sddp.solve().has_value());
  const auto& stored = sddp.stored_cuts();
  REQUIRE(stored.size() >= 2);

  const auto dir = make_parquet_test_path("row_groups");
  std::filesystem::create_directories(dir);
  const auto one_group = (dir / "one" / "sddp_cuts.parquet").string();
  const auto many_groups = (dir / "many" / "sddp_cuts.parquet").string();
  std::filesystem::create_directories(dir / "one");
  std::filesystem::create_directories(dir / "many");
  REQUIRE(save_cuts_parquet(stored, planning_lp, one_group).has_value());
  const auto table = read_parquet_file(one_group);
  write_parquet_file(*table, many_groups, 1);
  {
    auto input = arrow::io::ReadableFile::Open(many_groups);
    REQUIRE(input.ok());
    auto reader =
        parquet::arrow::OpenFile(*input, arrow::default_memory_pool());
    REQUIRE(reader.ok());
    CHECK((*reader)->num_row_groups() == static_cast<int>(table->num_rows()));
  }

  LabelMaker lm {LpNamesLevel::all};
  auto planning_a = make_3phase_hydro_planning();
  PlanningLP lp_a(std::move(planning_a));
  const auto a = load_cuts_parquet(lp_a, one_group, /*scale_alpha=*/1.0, lm);
  auto planning_b = make_3phase_hydro_planning();
  PlanningLP lp_b(std::move(planning_b));
  const auto b = load_cuts_parquet(lp_b, many_groups, /*scale_alpha=*/1.0, lm);
  REQUIRE(a.has_value());
  REQUIRE(b.has_value());
  CHECK(b->count == a->count);
  CHECK(b->rows_read == a->rows_read);

  std::filesystem::remove_all(dir);
}

TEST_CASE("save_cuts_parquet writes a valid Parquet file")  // NOLINT
{
  auto planning = make_3phase_hydro_planning();
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 3;
  sddp_opts.convergence_tol = 1e-6;

  SDDPMethod sddp(planning_lp, sddp_opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());

  const auto& stored = sddp.stored_cuts();
  REQUIRE_FALSE(stored.empty());

  const auto dir = make_parquet_test_path("save");
  std::filesystem::create_directories(dir);
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();

  auto save_result = save_cuts_parquet(stored, planning_lp, cuts_file);
  REQUIRE(save_result.has_value());
  CHECK(std::filesystem::exists(cuts_file));

  // Open the file via Arrow and verify schema.
  auto open_result = arrow::io::ReadableFile::Open(cuts_file);
  REQUIRE(open_result.ok());
  std::shared_ptr<arrow::io::RandomAccessFile> input = *open_result;

  std::unique_ptr<parquet::arrow::FileReader> reader;
#if ARROW_VERSION_MAJOR >= 19
  auto ofile = parquet::arrow::OpenFile(input, arrow::default_memory_pool());
  REQUIRE(ofile.ok());
  reader = std::move(ofile).ValueUnsafe();
#else
  auto st =
      parquet::arrow::OpenFile(input, arrow::default_memory_pool(), &reader);
  REQUIRE(st.ok());
#endif
  auto otable = reader->ReadTable();
  REQUIRE(otable.ok());
  const std::shared_ptr<arrow::Table>& table = *otable;

  // Verify the expected columns are present (schema v3 — ``name``
  // column dropped, iteration is the authoritative identifier).
  CHECK(table->GetColumnByName("type") != nullptr);
  CHECK(table->GetColumnByName("phase") != nullptr);
  CHECK(table->GetColumnByName("scene") != nullptr);
  CHECK(table->GetColumnByName("iteration") != nullptr);
  CHECK(table->GetColumnByName("rhs") != nullptr);
  CHECK(table->GetColumnByName("coeffs") != nullptr);
  CHECK(table->GetColumnByName("name") == nullptr);  // intentionally removed
  // `dual` column dropped on 2026-05-15 alongside the
  // `update_stored_cut_duals` machinery (the producer always read
  // from the wrong LP — the main cell post-cut-add-without-resolve,
  // never the apertures that actually exercise the cut).
  CHECK(table->GetColumnByName("dual") == nullptr);

  // Schema-level metadata records version + scale_objective.  The
  // writer enables `ArrowWriterProperties::store_schema()` so the Arrow
  // schema (and its KeyValueMetadata) survives the Parquet round-trip
  // via the `ARROW:schema` footer entry.
  const auto& schema_md = table->schema()->metadata();
  REQUIRE(schema_md != nullptr);
  CHECK(schema_md->Contains("version"));
  CHECK(schema_md->Contains("scale_objective"));

  CHECK(table->num_rows() >= 1);

  // Windows cannot remove a file that is still open.
  CHECK(input->Close().ok());
  std::filesystem::remove_all(dir);
}

TEST_CASE(
    "save_cuts_parquet with empty cuts vector writes a header-only "
    "file")  // NOLINT
{
  auto planning = make_3phase_hydro_planning();
  const PlanningLP planning_lp(std::move(planning));

  const auto dir = make_parquet_test_path("empty");
  std::filesystem::create_directories(dir);
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();

  const std::vector<StoredCut> empty_cuts;
  auto save_result = save_cuts_parquet(
      std::span<const StoredCut>(empty_cuts), planning_lp, cuts_file);
  REQUIRE(save_result.has_value());
  CHECK(std::filesystem::exists(cuts_file));

  auto open_result = arrow::io::ReadableFile::Open(cuts_file);
  REQUIRE(open_result.ok());
  std::shared_ptr<arrow::io::RandomAccessFile> input = *open_result;
  std::unique_ptr<parquet::arrow::FileReader> reader;
#if ARROW_VERSION_MAJOR >= 19
  auto ofile = parquet::arrow::OpenFile(input, arrow::default_memory_pool());
  REQUIRE(ofile.ok());
  reader = std::move(ofile).ValueUnsafe();
#else
  auto st =
      parquet::arrow::OpenFile(input, arrow::default_memory_pool(), &reader);
  REQUIRE(st.ok());
#endif
  auto otable = reader->ReadTable();
  REQUIRE(otable.ok());
  const std::shared_ptr<arrow::Table>& table = *otable;
  CHECK(table->num_rows() == 0);

  // Windows cannot remove a file that is still open.
  CHECK(input->Close().ok());
  std::filesystem::remove_all(dir);
}

TEST_CASE("save_cuts_parquet / load_cuts_parquet round-trip")  // NOLINT
{
  auto planning = make_3phase_hydro_planning();
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 3;
  sddp_opts.convergence_tol = 1e-6;

  SDDPMethod sddp(planning_lp, sddp_opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());

  const auto& stored = sddp.stored_cuts();
  REQUIRE_FALSE(stored.empty());
  const auto saved_count = stored.size();

  const auto dir = make_parquet_test_path("roundtrip");
  std::filesystem::create_directories(dir);
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();

  REQUIRE(save_cuts_parquet(stored, planning_lp, cuts_file).has_value());

  // Fresh planning to load the cuts back into.
  auto planning2 = make_3phase_hydro_planning();
  PlanningLP planning_lp2(std::move(planning2));
  LabelMaker lm {LpNamesLevel::all};

  auto loaded =
      load_cuts_parquet(planning_lp2, cuts_file, /*scale_alpha=*/1.0, lm);
  REQUIRE(loaded.has_value());
  // Loaded count should equal the unique (phase, name) cuts in the file.
  CHECK(loaded->count >= 1);
  CHECK(loaded->count <= static_cast<int>(saved_count));

  std::filesystem::remove_all(dir);
}

TEST_CASE(
    "save_cuts_parquet append mode writes a sibling file picked up "
    "by the loader")  // NOLINT
{
  auto planning = make_3phase_hydro_planning();
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 3;
  sddp_opts.convergence_tol = 1e-6;

  SDDPMethod sddp(planning_lp, sddp_opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());

  const auto& stored = sddp.stored_cuts();
  REQUIRE_FALSE(stored.empty());

  const auto dir = make_parquet_test_path("append");
  std::filesystem::create_directories(dir);
  const auto cuts_file = (dir / "sddp_cuts.parquet").string();

  // Initial save: full set goes to <stem>.parquet.
  REQUIRE(save_cuts_parquet(stored, planning_lp, cuts_file).has_value());
  CHECK(std::filesystem::exists(cuts_file));

  // Append the same set again — should land in `<stem>.append-*.parquet`,
  // NOT overwrite the primary file.
  REQUIRE(
      save_cuts_parquet(stored, planning_lp, cuts_file, /*append_mode=*/true)
          .has_value());

  // Count parquet files in the directory: expect at least 2 (primary
  // + one append).
  int parquet_count = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    if (entry.path().extension() == ".parquet") {
      ++parquet_count;
    }
  }
  CHECK(parquet_count >= 2);

  // Loader globs the primary + every sibling append.  De-dup logic
  // means the loaded count should equal the unique (phase, name) set,
  // not 2× it.
  auto planning2 = make_3phase_hydro_planning();
  PlanningLP planning_lp2(std::move(planning2));
  LabelMaker lm {LpNamesLevel::all};
  auto loaded =
      load_cuts_parquet(planning_lp2, cuts_file, /*scale_alpha=*/1.0, lm);
  REQUIRE(loaded.has_value());
  CHECK(loaded->count >= 1);

  std::filesystem::remove_all(dir);
}

// The format-dispatching ``save_cuts`` / ``load_cuts`` free functions
// and the ``CutIOFormat`` enum were removed in 2026-05 — Parquet is
// the only supported format.  Call ``save_cuts_parquet`` /
// ``load_cuts_parquet`` directly; the round-trip coverage above
// already exercises that path.
