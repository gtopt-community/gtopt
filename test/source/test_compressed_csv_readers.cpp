// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_compressed_csv_readers.cpp
 * @brief     Every CSV reader of gtopt accepts `.csv.zst` / `.csv.gz`
 * @date      2026-12-05
 *
 * Committed CSV files >= 4 KiB are stored as `.csv.zst` (zstd, level 19),
 * smaller ones stay plain (docs/input-data.md, "Compressed CSV files").
 * These tests pin the shared resolver (`resolve_csv_file`,
 * `read_csv_file_text`, `existing_csv_variants`) and the readers that used
 * to open only a plain `.csv`: boundary cuts, the MIP-start commitment
 * seed, the cut-transfer state map and the cut-audit CSV reader.
 */

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include <arrow/api.h>
#include <arrow/io/compressed.h>
#include <arrow/io/file.h>
#include <arrow/util/compression.h>
#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/cut_audit.hpp>
#include <gtopt/domain_rules.hpp>
#include <gtopt/mip_start.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_cut_transfer.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// Write @p content to @p path compressed with @p codec (Arrow streams).
void write_zst_file(const std::filesystem::path& path,
                    std::string_view content,
                    arrow::Compression::type codec = arrow::Compression::ZSTD)
{
  auto file = arrow::io::FileOutputStream::Open(path.string());
  REQUIRE(file.ok());
  auto maybe_codec = arrow::util::Codec::Create(codec);
  REQUIRE(maybe_codec.ok());
  auto out = arrow::io::CompressedOutputStream::Make(maybe_codec->get(), *file);
  REQUIRE(out.ok());
  REQUIRE(
      (*out)->Write(content.data(), static_cast<int64_t>(content.size())).ok());
  REQUIRE((*out)->Close().ok());
}

void write_plain_file(const std::filesystem::path& path,
                      std::string_view content)
{
  std::ofstream out {path, std::ios::binary};
  out << content;
}

constexpr std::string_view kBoundaryCuts =
    "iteration,scene,rhs,rsv1,rsv2\n"
    "1,1,-100.5,0.25,-3\n"
    "1,2,-200,0.5,-4\n";

constexpr std::string_view kSeed =
    "generator_uid,block_uid,u\n"
    "7,10,1.0\n"
    "7,11,0\n"
    "8,10,0.75\n";

constexpr std::string_view kStateMap =
    "from_class,from_var,from_uid,to_class,to_var,to_uid,coeff\n"
    "Reservoir,efin,5,Reservoir,efin,9,0.5\n";

constexpr std::string_view kCutCsv =
    "phase,iteration,scene,rhs,Reservoir:rsv1,Battery:bat1\n"
    "1,3,1,-5000.5,0.25,-0\n"
    "2,3,1,12,-1e-05,3\n";

}  // namespace

TEST_CASE("resolve_csv_file: plain wins, compressed fallback")  // NOLINT
{
  const auto dir = test::unique_test_dir("csv_resolve");

  SUBCASE("named .csv missing, .csv.zst present -> the .zst")
  {
    write_zst_file(dir / "a.csv.zst", "x\n1\n");
    CHECK(resolve_csv_file(dir / "a.csv") == dir / "a.csv.zst");
    const auto text = read_csv_file_text(dir / "a.csv");
    REQUIRE(text.has_value());
    CHECK(text.value_or("") == "x\n1\n");
  }

  SUBCASE("named .csv missing, .csv.gz present -> the .gz")
  {
    write_zst_file(dir / "g.csv.gz", "x\n2\n", arrow::Compression::GZIP);
    CHECK(resolve_csv_file(dir / "g.csv") == dir / "g.csv.gz");
    CHECK(read_csv_file_text(dir / "g.csv").value_or("") == "x\n2\n");
  }

  SUBCASE("plain .csv is preferred when both exist")
  {
    write_plain_file(dir / "b.csv", "x\nplain\n");
    write_zst_file(dir / "b.csv.zst", "x\nzst\n");
    CHECK(existing_csv_variants(dir / "b").size() == 2);
    CHECK(resolve_csv_file(dir / "b.csv") == dir / "b.csv");
    CHECK(read_csv_file_text(dir / "b.csv").value_or("") == "x\nplain\n");
    // An explicitly named compressed variant is read as named.
    CHECK(resolve_csv_file(dir / "b.csv.zst") == dir / "b.csv.zst");
    CHECK(read_csv_file_text(dir / "b.csv.zst").value_or("") == "x\nzst\n");
  }

  SUBCASE("variants in precedence order")
  {
    write_zst_file(dir / "p.csv.zst", "x\n1\n");
    write_zst_file(dir / "p.csv.gz", "x\n1\n", arrow::Compression::GZIP);
    write_plain_file(dir / "p.csv", "x\n1\n");
    const auto v = existing_csv_variants(dir / "p");
    REQUIRE(v.size() == 3);
    CHECK(v[0] == dir / "p.csv");
    CHECK(v[1] == dir / "p.csv.gz");
    CHECK(v[2] == dir / "p.csv.zst");
  }

  SUBCASE("non-CSV names and missing files are returned unchanged")
  {
    CHECK(resolve_csv_file(dir / "c.parquet") == dir / "c.parquet");
    CHECK(resolve_csv_file(dir / "none.csv") == dir / "none.csv");
    CHECK_FALSE(read_csv_file_text(dir / "none.csv").has_value());
  }

  SUBCASE("the size cap applies to the decompressed content")
  {
    const std::string big(8192, 'a');
    write_zst_file(dir / "bomb.csv.zst", big);
    CHECK(std::filesystem::file_size(dir / "bomb.csv.zst") < 1024);
    const auto capped = read_csv_file_text(dir / "bomb.csv.zst", 4096);
    REQUIRE_FALSE(capped.has_value());
    CHECK(capped.error().find("4096") != std::string::npos);
    CHECK(read_csv_file_text(dir / "bomb.csv.zst", 8192).has_value());
  }

  SUBCASE("a corrupt .csv.zst is an error, not a crash")
  {
    write_plain_file(dir / "bad.csv.zst", "not zstd at all");
    CHECK_FALSE(read_csv_file_text(dir / "bad.csv").has_value());
  }

  std::filesystem::remove_all(dir);
}

TEST_CASE("boundary cuts: .csv.zst read like the plain CSV")  // NOLINT
{
  const auto dir = test::unique_test_dir("csv_zst_boundary");
  write_plain_file(dir / "plain.csv", kBoundaryCuts);
  write_zst_file(dir / "packed.csv.zst", kBoundaryCuts);

  const auto plain = read_boundary_cuts_table((dir / "plain.csv").string());
  REQUIRE(plain.has_value());
  for (const auto* name : {"packed.csv.zst", "packed.csv"}) {
    CAPTURE(name);
    const auto t = read_boundary_cuts_table((dir / name).string());
    REQUIRE(t.has_value());
    const auto table = t.value_or(nullptr);
    REQUIRE(table != nullptr);
    CHECK(table->num_rows() == 2);
    CHECK(table->Equals(*plain.value_or(nullptr)));
  }
  CHECK(boundary_cut_scene_count((dir / "packed.csv").string()) == 2);
  std::filesystem::remove_all(dir);
}

TEST_CASE("MIP-start seed commitment: .csv.zst accepted")  // NOLINT
{
  const auto dir = test::unique_test_dir("csv_zst_seed");
  write_zst_file(dir / "seed.csv.zst", kSeed);
  for (const auto* name : {"seed.csv.zst", "seed.csv"}) {
    CAPTURE(name);
    const auto seed = load_seed_commitment((dir / name).string());
    REQUIRE(seed.has_value());
    CHECK(seed->size() == 3);
    const auto it =
        seed->by_generator.find(seed_commitment_key(Uid {8}, Uid {10}));
    REQUIRE(it != seed->by_generator.end());
    CHECK(it->second == doctest::Approx(0.75));
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("cut-transfer state map: .csv.zst accepted")  // NOLINT
{
  const auto dir = test::unique_test_dir("csv_zst_state_map");
  write_zst_file(dir / "map.csv.zst", kStateMap);
  for (const auto* name : {"map.csv.zst", "map.csv"}) {
    CAPTURE(name);
    const auto parsed = load_state_map_csv((dir / name).string());
    REQUIRE(parsed.has_value());
    const auto terms = parsed->find(StateKey {
        .cls = "Reservoir",
        .var = "efin",
        .uid = Uid {5},
    });
    REQUIRE(terms.size() == 1);
    CHECK(terms[0].coeff == doctest::Approx(0.5));
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("cut-audit CSV reader: .csv.zst accepted")  // NOLINT
{
  const auto dir = test::unique_test_dir("csv_zst_cut_audit");
  write_plain_file(dir / "plain.csv", kCutCsv);
  write_zst_file(dir / "cuts.csv.zst", kCutCsv);
  const auto plain = cuts::read_cut_csv(dir / "plain.csv");
  REQUIRE(plain.has_value());
  for (const auto* name : {"cuts.csv.zst", "cuts.csv"}) {
    CAPTURE(name);
    const auto t = cuts::read_cut_csv(dir / name);
    REQUIRE(t.has_value());
    CHECK(t->rows.size() == plain->rows.size());
    CHECK(t->states == plain->states);
  }
  // The generic cut-file reader dispatches a .csv.zst to the CSV path.
  const auto contents = cuts::read_cut_file(dir / "cuts.csv.zst");
  REQUIRE(contents.has_value());
  CHECK(contents->table.rows.size() == 2);
  std::filesystem::remove_all(dir);
}
