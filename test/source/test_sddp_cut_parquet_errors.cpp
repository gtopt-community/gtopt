// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_cut_parquet_errors.cpp
 * @brief     Parquet cut I/O: loader rejection of missing / corrupt /
 *            schema-mismatched files, fingerprint refusal, legacy
 *            (fingerprint-less) files, the manifest cut chain, and the
 *            per-scene save / directory-load round-trip.
 * @date      2026-12-01 (ported 2026-12-10)
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Each malformed file is derived from a real file written by
 * `save_cuts_parquet` (3-phase hydro fixture), with exactly one defect
 * injected through Arrow, so every rejection is attributable to that
 * defect alone.
 */

#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_cut_transfer.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

auto cpq_read_table(const fs::path& path) -> std::shared_ptr<arrow::Table>
{
  auto open_result = arrow::io::ReadableFile::Open(path.string());
  REQUIRE(open_result.ok());
  std::unique_ptr<parquet::arrow::FileReader> reader;
#if ARROW_VERSION_MAJOR >= 19
  auto ofile =
      parquet::arrow::OpenFile(*open_result, arrow::default_memory_pool());
  REQUIRE(ofile.ok());
  reader = std::move(ofile).ValueUnsafe();
#else
  REQUIRE(parquet::arrow::OpenFile(
              *open_result, arrow::default_memory_pool(), &reader)
              .ok());
#endif
  std::shared_ptr<arrow::Table> table;
  REQUIRE(reader->ReadTable(&table).ok());
  return table;
}

void cpq_write_table(const arrow::Table& table, const fs::path& path)
{
  auto out = arrow::io::FileOutputStream::Open(path.string());
  REQUIRE(out.ok());
  parquet::ArrowWriterProperties::Builder ab;
  ab.store_schema();
  REQUIRE(parquet::arrow::WriteTable(table,
                                     arrow::default_memory_pool(),
                                     *out,
                                     1024,
                                     parquet::default_writer_properties(),
                                     ab.build())
              .ok());
  REQUIRE((*out)->Close().ok());
}

/// Fixture: a solved 3-phase hydro SDDP and its saved cut file.
struct CpqSavedCuts
{
  fs::path dir;
  fs::path file;
  std::vector<StoredCut> cuts;
  /// The solved LP: saving needs its registered state variables.
  std::unique_ptr<PlanningLP> plp;
};

auto cpq_make_saved_cuts(std::string_view tag) -> CpqSavedCuts
{
  auto plp_ptr = std::make_unique<PlanningLP>(make_3phase_hydro_planning());
  auto& plp = *plp_ptr;
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 3;
  opts.convergence_tol = 1e-6;
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  REQUIRE(sddp.solve().has_value());

  CpqSavedCuts out {
      .dir = gtopt::test::unique_test_dir(tag),
      .file = {},
      .cuts = {},
      .plp = nullptr,
  };
  out.file = out.dir / "sddp_cuts.parquet";
  const auto stored = sddp.stored_cuts();
  out.cuts.assign(stored.begin(), stored.end());
  REQUIRE_FALSE(out.cuts.empty());
  REQUIRE(save_cuts_parquet(out.cuts, plp, out.file.string()).has_value());
  out.plp = std::move(plp_ptr);
  return out;
}

auto cpq_try_load(const fs::path& file) -> std::expected<CutLoadResult, Error>
{
  auto planning = make_3phase_hydro_planning();
  PlanningLP plp(std::move(planning));
  const LabelMaker lm {LpNamesLevel::all};
  return load_cuts_parquet(plp, file.string(), 1.0, lm);
}

auto cpq_load_error(const fs::path& file) -> std::string
{
  auto r = cpq_try_load(file);
  REQUIRE_FALSE(r.has_value());
  return r.error().message;
}

/// Replace column @p name of @p table by @p field / @p array.
auto cpq_replace_column(const std::shared_ptr<arrow::Table>& table,
                        const std::string& name,
                        const std::shared_ptr<arrow::Field>& field,
                        const std::shared_ptr<arrow::Array>& array)
    -> std::shared_ptr<arrow::Table>
{
  const auto idx = table->schema()->GetFieldIndex(name);
  REQUIRE(idx >= 0);
  auto r = table->SetColumn(
      idx, field, std::make_shared<arrow::ChunkedArray>(array));
  REQUIRE(r.ok());
  return *r;
}

auto cpq_metadata_value(const arrow::Table& table, const std::string& key)
    -> std::optional<std::string>
{
  const auto& md = table.schema()->metadata();
  if (md == nullptr) {
    return std::nullopt;
  }
  const auto idx = md->FindKey(key);
  if (idx < 0) {
    return std::nullopt;
  }
  return md->value(idx);
}

auto cpq_with_fingerprint(const std::shared_ptr<arrow::Table>& table,
                          const std::string& value)
    -> std::shared_ptr<arrow::Table>
{
  auto md = table->schema()->metadata() != nullptr
      ? table->schema()->metadata()->Copy()
      : std::make_shared<arrow::KeyValueMetadata>();
  const std::string key {cut_fingerprint_meta_key};
  if (const auto idx = md->FindKey(key); idx >= 0) {
    REQUIRE(md->Delete(idx).ok());
  }
  md->Append(key, value);
  return table->ReplaceSchemaMetadata(md);
}

}  // namespace

TEST_CASE("load_cuts_parquet - missing and unreadable files")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("cutpq_missing");

  SUBCASE("no main file and no append siblings")
  {
    const auto msg = cpq_load_error(dir / "nothing_here.parquet");
    // The message names the missing file and both patterns it looked for.
    CHECK(msg.find("no cut files found") != std::string::npos);
    CHECK(msg.find("<stem>.parquet") != std::string::npos);
    CHECK(msg.find("<stem>.append-*.parquet") != std::string::npos);
    CHECK(msg.find("nothing_here.parquet") != std::string::npos);
  }

  SUBCASE("garbage bytes are rejected, naming the file")
  {
    const auto bad = dir / "sddp_cuts.parquet";
    {
      std::ofstream out(bad, std::ios::binary);
      out << "this is not a parquet file at all";
    }
    const auto msg = cpq_load_error(bad);
    CHECK(msg.find("sddp_cuts.parquet") != std::string::npos);
  }

  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST_CASE("load_cuts_parquet - schema defects are rejected")  // NOLINT
{
  const auto saved = cpq_make_saved_cuts("cutpq_schema");
  const auto good = cpq_read_table(saved.file);
  const auto n = good->num_rows();
  REQUIRE(n > 0);
  const auto bad = saved.dir / "bad.parquet";

  SUBCASE("required column missing")
  {
    const auto idx = good->schema()->GetFieldIndex("coeffs");
    REQUIRE(idx >= 0);
    auto r = good->RemoveColumn(idx);
    REQUIRE(r.ok());
    cpq_write_table(**r, bad);
    CHECK(cpq_load_error(bad).find("missing one of required columns")
          != std::string::npos);
  }

  SUBCASE("phase column with the wrong integer width")
  {
    arrow::Int64Builder b;
    for (int64_t i = 0; i < n; ++i) {
      REQUIRE(b.Append(1).ok());
    }
    std::shared_ptr<arrow::Array> arr;
    REQUIRE(b.Finish(&arr).ok());
    cpq_write_table(
        *cpq_replace_column(
            good, "phase", arrow::field("phase", arrow::int64()), arr),
        bad);
    CHECK(cpq_load_error(bad).find("schema mismatch") != std::string::npos);
  }

  SUBCASE("coeffs is a list of scalars, not of structs")
  {
    auto vb = std::make_shared<arrow::Int32Builder>();
    arrow::ListBuilder lb(arrow::default_memory_pool(), vb);
    for (int64_t i = 0; i < n; ++i) {
      REQUIRE(lb.Append().ok());
      REQUIRE(vb->Append(7).ok());
    }
    std::shared_ptr<arrow::Array> arr;
    REQUIRE(lb.Finish(&arr).ok());
    cpq_write_table(
        *cpq_replace_column(good,
                            "coeffs",
                            arrow::field("coeffs", arrow::list(arrow::int32())),
                            arr),
        bad);
    CHECK(cpq_load_error(bad).find("not list<struct>") != std::string::npos);
  }

  SUBCASE("coeff struct without the uid field")
  {
    auto st = arrow::struct_({
        arrow::field("cls", arrow::utf8()),
        arrow::field("var", arrow::utf8()),
        arrow::field("val", arrow::float64()),
    });
    auto cls_b = std::make_shared<arrow::StringBuilder>();
    auto var_b = std::make_shared<arrow::StringBuilder>();
    auto val_b = std::make_shared<arrow::DoubleBuilder>();
    auto sb = std::make_shared<arrow::StructBuilder>(
        st,
        arrow::default_memory_pool(),
        std::vector<std::shared_ptr<arrow::ArrayBuilder>> {
            cls_b,
            var_b,
            val_b,
        });
    arrow::ListBuilder lb(arrow::default_memory_pool(), sb);
    for (int64_t i = 0; i < n; ++i) {
      REQUIRE(lb.Append().ok());
      REQUIRE(sb->Append().ok());
      REQUIRE(cls_b->Append("Reservoir").ok());
      REQUIRE(var_b->Append("efin").ok());
      REQUIRE(val_b->Append(1.0).ok());
    }
    std::shared_ptr<arrow::Array> arr;
    REQUIRE(lb.Finish(&arr).ok());
    cpq_write_table(
        *cpq_replace_column(
            good, "coeffs", arrow::field("coeffs", arrow::list(st)), arr),
        bad);
    CHECK(cpq_load_error(bad).find("missing cls/var/uid/val")
          != std::string::npos);
  }

  std::error_code ec;
  fs::remove_all(saved.dir, ec);
}

TEST_CASE("load_cuts_parquet - writer fingerprint gates the load")  // NOLINT
{
  const auto saved = cpq_make_saved_cuts("cutpq_fp");
  const auto good = cpq_read_table(saved.file);
  const auto fp_text =
      cpq_metadata_value(*good, std::string {cut_fingerprint_meta_key});
  REQUIRE(fp_text.has_value());
  auto fp = CutFingerprint::decode(fp_text.value_or(""));
  REQUIRE(fp.has_value());
  const auto bad = saved.dir / "bad.parquet";

  SUBCASE("a fingerprinted file loads as fingerprinted")
  {
    auto r = cpq_try_load(saved.file);
    REQUIRE(r.has_value());
    CHECK(r->fingerprinted);
    CHECK(r->legacy_files == 0);
    CHECK(r->count >= 1);
  }

  SUBCASE("corrupt fingerprint text is refused")
  {
    cpq_write_table(*cpq_with_fingerprint(good, "{{not a fingerprint"), bad);
    auto r = cpq_try_load(bad);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.find("corrupt cut fingerprint")
          != std::string::npos);
    CHECK(r.error().status == cut_transfer_refused_status);
  }

  SUBCASE("non-physical cut space is refused")
  {
    auto scaled = *fp;
    scaled.cut_space = "scaled";
    cpq_write_table(*cpq_with_fingerprint(good, scaled.encode()), bad);
    auto r = cpq_try_load(bad);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.find("'scaled' space") != std::string::npos);
    CHECK(r.error().status == cut_transfer_refused_status);
  }

  SUBCASE("a file without a fingerprint loads as legacy")
  {
    auto md = good->schema()->metadata()->Copy();
    const auto idx = md->FindKey(cut_fingerprint_meta_key);
    REQUIRE(idx >= 0);
    REQUIRE(md->Delete(idx).ok());
    cpq_write_table(*good->ReplaceSchemaMetadata(md), bad);

    auto legacy = cpq_try_load(bad);
    auto modern = cpq_try_load(saved.file);
    REQUIRE(legacy.has_value());
    REQUIRE(modern.has_value());
    CHECK_FALSE(legacy->fingerprinted);
    CHECK(legacy->legacy_files == 1);
    // uid-only matching still installs every cut of this same LP.
    CHECK(legacy->count == modern->count);
  }

  std::error_code ec;
  fs::remove_all(saved.dir, ec);
}

TEST_CASE("save_cuts_parquet - manifest cut chain metadata")  // NOLINT
{
  auto saved = cpq_make_saved_cuts("cutpq_chain");
  const auto& plp = *saved.plp;

  auto& manifest = RunManifest::instance();

  SUBCASE("disabled manifest: no chain keys")
  {
    manifest.begin_run();
    REQUIRE_FALSE(manifest.enabled());
    const auto table = cpq_read_table(saved.file);
    CHECK_FALSE(cpq_metadata_value(*table, "gtopt.cut_chain").has_value());
    CHECK_FALSE(cpq_metadata_value(*table, "gtopt.cut_count").has_value());
  }

  SUBCASE("enabled manifest: deterministic chain head over every row")
  {
    manifest.begin_run();
    manifest.enable();
    REQUIRE_FALSE(active_manifest_id().empty());

    const auto f1 = saved.dir / "chain1.parquet";
    const auto f2 = saved.dir / "chain2.parquet";
    {
      auto r1 = save_cuts_parquet(saved.cuts, plp, f1.string());
      INFO((r1 ? std::string {} : r1.error().message));
      REQUIRE(r1.has_value());
    }
    REQUIRE(save_cuts_parquet(saved.cuts, plp, f2.string()).has_value());
    const auto t1 = cpq_read_table(f1);
    const auto t2 = cpq_read_table(f2);

    const auto head1 = cpq_metadata_value(*t1, "gtopt.cut_chain");
    const auto head2 = cpq_metadata_value(*t2, "gtopt.cut_chain");
    REQUIRE(head1.has_value());
    CHECK(head1.value_or("").size() == 64);  // SHA-256 hex
    CHECK(head1 == head2);
    CHECK(cpq_metadata_value(*t1, "gtopt.cut_count")
          == std::optional<std::string> {std::to_string(t1->num_rows())});

    // Dropping one cut changes the head.
    const auto f3 = saved.dir / "chain3.parquet";
    const std::span<const StoredCut> fewer(saved.cuts.data(),
                                           saved.cuts.size() - 1);
    REQUIRE(save_cuts_parquet(fewer, plp, f3.string()).has_value());
    const auto head3 =
        cpq_metadata_value(*cpq_read_table(f3), "gtopt.cut_chain");
    REQUIRE(head3.has_value());
    CHECK(head3 != head1);

    // A new run id re-keys the chain of the same rows.
    manifest.begin_run();
    manifest.enable();
    const auto f4 = saved.dir / "chain4.parquet";
    REQUIRE(save_cuts_parquet(saved.cuts, plp, f4.string()).has_value());
    CHECK(cpq_metadata_value(*cpq_read_table(f4), "gtopt.cut_chain") != head1);
  }

  manifest.begin_run();  // leave the singleton disabled for other tests
  std::error_code ec;
  fs::remove_all(saved.dir, ec);
}

TEST_CASE("save_scene_cuts_parquet / directory loader round-trip")  // NOLINT
{
  auto saved = cpq_make_saved_cuts("cutpq_scene");
  const auto& plp = *saved.plp;
  const auto scene_uid = plp.simulation().uid_of(SceneIndex {0});
  const auto scene_dir = saved.dir / "scenes";

  {
    auto rs = save_scene_cuts_parquet(
        saved.cuts, SceneIndex {0}, scene_uid, plp, scene_dir.string());
    INFO((rs ? std::string {} : rs.error().message));
    REQUIRE(rs.has_value());
  }
  const auto scene_file =
      scene_dir / std::format(sddp_file::scene_cuts_fmt, scene_uid);
  REQUIRE(fs::exists(scene_file));
  CHECK(cpq_read_table(scene_file)->num_rows()
        == static_cast<int64_t>(saved.cuts.size()));

  // Files the directory loader must skip: an error dump, a non-parquet
  // file and a parquet file that is neither scene_* nor the combined file.
  fs::copy_file(scene_file, scene_dir / "error_scene_1.parquet");
  {
    std::ofstream(scene_dir / "notes.txt") << "ignore me";
  }
  fs::copy_file(scene_file, scene_dir / "unrelated.parquet");

  const LabelMaker lm {LpNamesLevel::all};
  {
    auto planning2 = make_3phase_hydro_planning();
    PlanningLP plp2(std::move(planning2));
    auto direct = load_cuts_parquet(plp2, scene_file.string(), 1.0, lm);
    REQUIRE(direct.has_value());

    auto planning3 = make_3phase_hydro_planning();
    PlanningLP plp3(std::move(planning3));
    auto total = load_scene_cuts_from_directory_parquet(
        plp3, scene_dir.string(), 1.0, lm);
    REQUIRE(total.has_value());
    // Only scene_<uid>.parquet contributes.
    CHECK(total->count == direct->count);
    CHECK(total->count >= 1);
  }

  SUBCASE("a corrupt scene file is skipped with a warning")
  {
    {
      std::ofstream(scene_dir / "scene_99.parquet", std::ios::binary)
          << "corrupt";
    }
    auto planning4 = make_3phase_hydro_planning();
    PlanningLP plp4(std::move(planning4));
    auto total = load_scene_cuts_from_directory_parquet(
        plp4, scene_dir.string(), 1.0, lm);
    REQUIRE(total.has_value());
    CHECK(total->count >= 1);
  }

  SUBCASE("a missing directory loads nothing and is not an error")
  {
    auto planning5 = make_3phase_hydro_planning();
    PlanningLP plp5(std::move(planning5));
    auto total = load_scene_cuts_from_directory_parquet(
        plp5, (saved.dir / "absent").string(), 1.0, lm);
    REQUIRE(total.has_value());
    CHECK(total->count == 0);
  }

  SUBCASE("an unwritable scene directory is an error")
  {
    const auto blocker = saved.dir / "blocker";
    {
      std::ofstream(blocker) << "x";
    }
    auto r = save_scene_cuts_parquet(
        saved.cuts, SceneIndex {0}, scene_uid, plp, (blocker / "sub").string());
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().code == ErrorCode::FileIOError);
  }

  std::error_code ec;
  fs::remove_all(saved.dir, ec);
}
