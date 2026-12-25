// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_audit_parquet.cpp
 * @brief     Auditable cut files, part 2: certified Parquet with the
 *            manifest in the key-value metadata, format-independent payload
 *            hash, text <-> Parquet conversion keeping the signature valid,
 *            tamper detection on both formats, the logical payload of
 *            internal SDDP rows, strict catalog units and the
 *            hot-start splice plan
 * @date      2026-11-30
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/cut_audit.hpp>
#include <gtopt/sha256.hpp>
#include <parquet/arrow/writer.h>
#include <sys/stat.h>

#include "minisign_test_helpers.hpp"
#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] std::filesystem::path p2_fixtures()
{
  return std::filesystem::path {GTOPT_TEST_FIXTURES_DIR} / "cuts";
}

[[nodiscard]] std::string p2_slurp(const std::filesystem::path& p)
{
  std::ifstream in(p, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void p2_spit(const std::filesystem::path& p, std::string_view text)
{
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

/// `"key": "value"` (string) of the shared expected.json.
[[nodiscard]] std::string p2_expected(std::string_view key)
{
  const auto text = p2_slurp(p2_fixtures() / "expected.json");
  const auto k = std::format(R"("{}": ")", key);
  const auto b = text.find(k);
  if (b == std::string::npos) {
    return {};
  }
  const auto s = b + k.size();
  return text.substr(s, text.find('"', s) - s);
}

[[nodiscard]] cuts::CutTable p2_basic()
{
  auto t = cuts::parse_cut_csv(p2_slurp(p2_fixtures() / "basic.csv"));
  REQUIRE(t.has_value());
  return t.value_or(cuts::CutTable {});
}

/// A signed certified file in @p format with a trust dir.
struct P2Signed
{
  std::filesystem::path dir;
  std::filesystem::path file;
  std::filesystem::path trust;
  std::string manifest;
  std::string signature;
  test::MsTestKey key;
};

[[nodiscard]] P2Signed p2_signed(cuts::CutFileFormat format, bool sign = true)
{
  P2Signed s;
  s.dir = test::unique_test_dir("cut_audit_pq");
  s.file = s.dir
      / (format == cuts::CutFileFormat::parquet ? "cuts.parquet" : "cuts.csv");
  s.trust = s.dir / "trust";
  std::filesystem::create_directories(s.trust);
  ::chmod(s.trust.c_str(), 0755);
  const auto t = p2_basic();
  cuts::CutManifest m;
  m.payload_file = s.file.filename().string();
  m.payload_sha256 = cuts::payload_sha256(t);
  m.num_cuts = t.rows.size();
  s.manifest = cuts::manifest_to_json(m);
  s.key = test::ms_make_key();
  p2_spit(s.trust / "approver.pub", test::ms_public_key_text(s.key));
  ::chmod((s.trust / "approver.pub").c_str(), 0644);
  if (sign) {
    s.signature = test::ms_sign(s.manifest, s.key);
  }
  REQUIRE(cuts::write_cut_file(s.file, format, t, s.manifest, s.signature)
              .has_value());
  return s;
}

[[nodiscard]] std::vector<MinisignPublicKey> p2_keys(
    const std::filesystem::path& trust)
{
  auto k = cuts::load_trusted_cut_keys(trust);
  REQUIRE(k.has_value());
  return k.value_or(std::vector<MinisignPublicKey> {});
}

/// Write an arbitrary Arrow table as Parquet (malformed-input tests).
void p2_write_arrow(const std::filesystem::path& p,
                    const std::shared_ptr<arrow::Table>& t)
{
  auto out = arrow::io::FileOutputStream::Open(p.string());
  REQUIRE(out.ok());
  // store_schema: keep the key-value metadata (the C++ writer drops it
  // otherwise), as every cut writer does.
  parquet::ArrowWriterProperties::Builder ab;
  ab.store_schema();
  REQUIRE(parquet::arrow::WriteTable(*t,
                                     arrow::default_memory_pool(),
                                     *out,
                                     1024,
                                     parquet::default_writer_properties(),
                                     ab.build())
              .ok());
  REQUIRE((*out)->Close().ok());
}

template<typename Builder, typename V>
[[nodiscard]] std::shared_ptr<arrow::Array> p2_array(std::initializer_list<V> v)
{
  Builder b;
  for (const auto& x : v) {
    REQUIRE(b.Append(x).ok());
  }
  std::shared_ptr<arrow::Array> a;
  REQUIRE(b.Finish(&a).ok());
  return a;
}

}  // namespace

TEST_CASE("cut_audit parquet: certified round trip keeps the payload hash")
// NOLINT
{
  const auto dir = test::unique_test_dir("cut_audit_pq_rt");
  const auto t = p2_basic();
  const auto pq = dir / "basic.parquet";
  REQUIRE(cuts::write_cut_parquet(pq, t).has_value());
  CHECK(cuts::is_parquet_file(pq));
  CHECK_FALSE(cuts::is_parquet_file(p2_fixtures() / "basic.csv"));
  CHECK_FALSE(std::filesystem::exists(dir / "basic.parquet.tmp"));

  const auto c = cuts::read_cut_file(pq);
  REQUIRE(c.has_value());
  CHECK(c->format == cuts::CutFileFormat::parquet);
  CHECK_FALSE(c->manifest_text.has_value());
  CHECK(c->table.states == t.states);
  CHECK(c->table.has_phase == t.has_phase);
  CHECK(c->table.has_iteration == t.has_iteration);
  CHECK(c->table.has_scene == t.has_scene);
  REQUIRE(c->table.rows.size() == t.rows.size());
  // the format-independent hash == the text form's == the shared fixture
  CHECK(cuts::payload_sha256(c->table) == cuts::payload_sha256(t));
  CHECK(cuts::payload_sha256(c->table) == p2_expected("basic_payload_sha256"));
  // bit-exact values (float64 storage)
  for (std::size_t i = 0; i < t.rows.size(); ++i) {
    CHECK(c->table.rows[i].rhs == t.rows[i].rhs);
    CHECK(c->table.rows[i].coeffs == t.rows[i].coeffs);
    CHECK(c->table.rows[i].phase == t.rows[i].phase);
  }

  const auto peek = cuts::peek_cut_file(pq);
  REQUIRE(peek.has_value());
  CHECK(peek->format == cuts::CutFileFormat::parquet);
  CHECK_FALSE(peek->has_manifest);

  SUBCASE("parquet -> text gives the same canonical payload")
  {
    const auto csv = dir / "back.csv";
    REQUIRE(cuts::write_cut_file(csv, cuts::CutFileFormat::text, c->table)
                .has_value());
    const auto back = cuts::read_cut_file(csv);
    REQUIRE(back.has_value());
    CHECK(back->format == cuts::CutFileFormat::text);
    CHECK(cuts::canonical_payload(back->table) == cuts::canonical_payload(t));
  }
  SUBCASE("null integers are absent values, both ways")
  {
    auto t2 = t;
    t2.rows[0].iteration.reset();
    const auto p2 = dir / "nulls.parquet";
    REQUIRE(cuts::write_cut_parquet(p2, t2).has_value());
    const auto c2 = cuts::read_cut_file(p2);
    REQUIRE(c2.has_value());
    CHECK_FALSE(c2->table.rows[0].iteration.has_value());
    CHECK(cuts::payload_sha256(c2->table) == cuts::payload_sha256(t2));
    CHECK(cuts::payload_sha256(t2) != cuts::payload_sha256(t));
  }
  SUBCASE("a table without phase / iteration columns round trips")
  {
    auto plp = cuts::parse_cut_csv("scene,rhs,A,B\n1,-5,0.25,1\n2,3,0,-1\n");
    REQUIRE(plp.has_value());
    const auto p3 = dir / "plp.parquet";
    REQUIRE(cuts::write_cut_parquet(p3, *plp).has_value());
    const auto c3 = cuts::read_cut_file(p3);
    REQUIRE(c3.has_value());
    CHECK_FALSE(c3->table.has_phase);
    CHECK_FALSE(c3->table.has_iteration);
    CHECK(cuts::payload_sha256(c3->table) == cuts::payload_sha256(*plp));
  }
  SUBCASE("an empty cut set round trips")
  {
    cuts::CutTable e;
    e.states = {"Reservoir:r"};
    const auto p4 = dir / "empty.parquet";
    REQUIRE(cuts::write_cut_parquet(p4, e).has_value());
    const auto c4 = cuts::read_cut_file(p4);
    REQUIRE(c4.has_value());
    CHECK(c4->table.rows.empty());
    CHECK(cuts::payload_sha256(c4->table) == cuts::payload_sha256(e));
  }
}

TEST_CASE("cut_audit parquet: the Python-written fixture hashes the same")
// NOLINT
{
  const auto pq = p2_fixtures() / "basic.parquet";
  if (!std::filesystem::exists(pq)) {
    MESSAGE("basic.parquet fixture not present");
    return;
  }
  const auto c = cuts::read_cut_file(pq);
  REQUIRE_MESSAGE(c.has_value(),
                  (c ? std::string {} : std::string {c.error()}));
  CHECK(c->format == cuts::CutFileFormat::parquet);
  CHECK(cuts::payload_sha256(c->table) == p2_expected("basic_payload_sha256"));
}

TEST_CASE("cut_audit parquet: verify is identical on text and Parquet")
// NOLINT
{
  for (const auto fmt :
       {cuts::CutFileFormat::text, cuts::CutFileFormat::parquet})
  {
    CAPTURE(cuts::cut_file_format_name(fmt));
    auto s = p2_signed(fmt);
    const auto keys = p2_keys(s.trust);
    const auto r = cuts::verify_cut_file(s.file, keys);
    CHECK(r.format == fmt);
    CHECK(r.trusted());
    CHECK(r.problems.empty());
    CHECK(r.manifest_sha256 == sha256_hex(s.manifest));
    CHECK(r.payload_sha256 == p2_expected("basic_payload_sha256"));
    CHECK(r.to_json().contains(cuts::cut_file_format_name(fmt)));

    SUBCASE("no trusted key")
    {
      const auto r2 = cuts::verify_cut_file(s.file, {});
      CHECK_FALSE(r2.trusted());
      CHECK(r2.payload_ok);
    }
  }
}

TEST_CASE("cut_audit parquet: tamper detection on both formats")  // NOLINT
{
  for (const auto fmt :
       {cuts::CutFileFormat::text, cuts::CutFileFormat::parquet})
  {
    CAPTURE(cuts::cut_file_format_name(fmt));
    auto s = p2_signed(fmt);
    const auto keys = p2_keys(s.trust);
    auto t = p2_basic();

    SUBCASE("an rhs edit breaks the payload hash")
    {
      t.rows[0].rhs += (1e-9 * std::abs(t.rows[0].rhs)) + 1e-12;
      REQUIRE(cuts::write_cut_file(s.file, fmt, t, s.manifest, s.signature)
                  .has_value());
      const auto r = cuts::verify_cut_file(s.file, keys);
      CHECK_FALSE(r.payload_ok);
      CHECK_FALSE(r.trusted());
      CHECK(r.signature_ok);  // the manifest itself is intact
    }
    SUBCASE("a coefficient edit breaks the payload hash")
    {
      t.rows[1].coeffs[1] = std::nextafter(t.rows[1].coeffs[1], 1e300);
      REQUIRE(cuts::write_cut_file(s.file, fmt, t, s.manifest, s.signature)
                  .has_value());
      CHECK_FALSE(cuts::verify_cut_file(s.file, keys).payload_ok);
    }
    SUBCASE("a dropped row breaks the payload hash")
    {
      t.rows.pop_back();
      REQUIRE(cuts::write_cut_file(s.file, fmt, t, s.manifest, s.signature)
                  .has_value());
      CHECK_FALSE(cuts::verify_cut_file(s.file, keys).payload_ok);
    }
    SUBCASE("a reordered file keeps the hash (canonical sort)")
    {
      std::ranges::reverse(t.rows);
      REQUIRE(cuts::write_cut_file(s.file, fmt, t, s.manifest, s.signature)
                  .has_value());
      CHECK(cuts::verify_cut_file(s.file, keys).trusted());
    }
    SUBCASE("a manifest edit breaks the signature")
    {
      auto m2 = s.manifest;
      m2.replace(m2.find("uncertified"), 11, "validated  ");
      REQUIRE(cuts::write_cut_file(s.file, fmt, p2_basic(), m2, s.signature)
                  .has_value());
      const auto r = cuts::verify_cut_file(s.file, keys);
      CHECK(r.payload_ok);
      CHECK(r.has_signature);
      CHECK_FALSE(r.signature_ok);
    }
    SUBCASE("a removed signature is unsigned")
    {
      std::filesystem::remove_all(s.file);
      std::filesystem::remove(cuts::signature_path_for(s.file));
      REQUIRE(cuts::write_cut_file(s.file, fmt, p2_basic(), s.manifest)
                  .has_value());
      const auto r = cuts::verify_cut_file(s.file, keys);
      CHECK_FALSE(r.has_signature);
      CHECK(r.signature_state() == "unsigned");
      CHECK_FALSE(r.trusted());
    }
    SUBCASE("a signature by another key is refused")
    {
      const auto other = test::ms_make_key();
      REQUIRE(cuts::write_cut_file(s.file,
                                   fmt,
                                   p2_basic(),
                                   s.manifest,
                                   test::ms_sign(s.manifest, other))
                  .has_value());
      CHECK_FALSE(cuts::verify_cut_file(s.file, keys).signature_ok);
    }
    SUBCASE("no manifest at all is unaudited")
    {
      std::filesystem::remove(cuts::manifest_path_for(s.file));
      std::filesystem::remove(cuts::signature_path_for(s.file));
      REQUIRE(cuts::write_cut_file(s.file, fmt, p2_basic()).has_value());
      const auto r = cuts::verify_cut_file(s.file, keys);
      CHECK_FALSE(r.has_manifest);
      REQUIRE_FALSE(r.problems.empty());
      CHECK(r.problems.front().contains("no provenance manifest"));
    }
  }
}

TEST_CASE("cut_audit parquet: convert keeps the signature valid")  // NOLINT
{
  auto s = p2_signed(cuts::CutFileFormat::text);
  const auto keys = p2_keys(s.trust);
  const auto c = cuts::read_cut_file(s.file);
  REQUIRE(c.has_value());
  REQUIRE(c->manifest_text.has_value());
  REQUIRE(c->signature_text.has_value());

  // text -> parquet: manifest + signature embedded, byte for byte
  const auto pq = s.dir / "conv.parquet";
  REQUIRE(cuts::write_cut_file(pq,
                               cuts::CutFileFormat::parquet,
                               c->table,
                               c->manifest_text.value_or(""),
                               c->signature_text.value_or(""))
              .has_value());
  CHECK_FALSE(std::filesystem::exists(cuts::manifest_path_for(pq)));
  const auto rp = cuts::verify_cut_file(pq, keys);
  CHECK(rp.trusted());
  CHECK(rp.manifest_sha256 == sha256_hex(s.manifest));
  const auto cp = cuts::read_cut_file(pq);
  REQUIRE(cp.has_value());
  CHECK(cp->manifest_embedded);
  CHECK(cp->signature_embedded);
  CHECK(cp->manifest_text.value_or("") == s.manifest);

  // parquet -> text again: identical sidecars and hash
  const auto csv = s.dir / "conv.csv";
  REQUIRE(cuts::write_cut_file(csv,
                               cuts::CutFileFormat::text,
                               cp->table,
                               cp->manifest_text.value_or(""),
                               cp->signature_text.value_or(""))
              .has_value());
  const auto rt = cuts::verify_cut_file(csv, keys);
  CHECK(rt.trusted());
  CHECK(rt.payload_sha256 == rp.payload_sha256);
  CHECK(p2_slurp(cuts::manifest_path_for(csv)) == s.manifest);
  CHECK(p2_slurp(cuts::signature_path_for(csv)) == s.signature);

  SUBCASE("a Parquet file falls back to sidecars")
  {
    const auto bare = s.dir / "bare.parquet";
    REQUIRE(cuts::write_cut_parquet(bare, c->table).has_value());
    p2_spit(cuts::manifest_path_for(bare), s.manifest);
    p2_spit(cuts::signature_path_for(bare), s.signature);
    const auto rb = cuts::verify_cut_file(bare, keys);
    CHECK(rb.trusted());
    const auto cb = cuts::read_cut_file(bare);
    REQUIRE(cb.has_value());
    CHECK_FALSE(cb->manifest_embedded);
    const auto peek = cuts::peek_cut_file(bare);
    REQUIRE(peek.has_value());
    CHECK(peek->has_manifest);
  }
  SUBCASE("the internal layout is not writable through write_cut_file")
  {
    CHECK_FALSE(cuts::write_cut_file(s.dir / "x.parquet",
                                     cuts::CutFileFormat::internal_parquet,
                                     c->table)
                    .has_value());
  }
}

TEST_CASE("cut_audit parquet: malformed files are refused")  // NOLINT
{
  const auto dir = test::unique_test_dir("cut_audit_pq_bad");
  auto make = [&](const std::vector<std::shared_ptr<arrow::Field>>& f,
                  const std::vector<std::shared_ptr<arrow::Array>>& a)
  {
    const auto p =
        dir / std::format("bad{}.parquet", (f.size() * 10) + a.size());
    p2_write_arrow(p, arrow::Table::Make(arrow::schema(f), a));
    return p;
  };
  const auto d = [](std::initializer_list<double> v)
  { return p2_array<arrow::DoubleBuilder, double>(v); };
  const auto i32 = [](std::initializer_list<int32_t> v)
  { return p2_array<arrow::Int32Builder, int32_t>(v); };

  SUBCASE("int64 integer columns are accepted")
  {
    const auto p =
        make({arrow::field("scene", arrow::int64()),
              arrow::field("rhs", arrow::float64()),
              arrow::field("A", arrow::float64())},
             {p2_array<arrow::Int64Builder, int64_t>({1}), d({2.0}), d({3.0})});
    const auto c = cuts::read_cut_file(p);
    REQUIRE(c.has_value());
    CHECK(c->table.rows.at(0).scene.value_or(-1) == 1);
  }
  SUBCASE("no rhs")
  {
    const auto p = make({arrow::field("scene", arrow::int32()),
                         arrow::field("A", arrow::float64())},
                        {i32({1}), d({1.0})});
    CHECK_FALSE(cuts::read_cut_file(p).has_value());
  }
  SUBCASE("a state before rhs")
  {
    const auto p = make({arrow::field("A", arrow::float64()),
                         arrow::field("rhs", arrow::float64())},
                        {d({1.0}), d({2.0})});
    CHECK_FALSE(cuts::read_cut_file(p).has_value());
  }
  SUBCASE("a non-float state")
  {
    const auto p = make({arrow::field("rhs", arrow::float64()),
                         arrow::field("A", arrow::int32())},
                        {d({1.0}), i32({1})});
    CHECK_FALSE(cuts::read_cut_file(p).has_value());
  }
  SUBCASE("a float phase")
  {
    const auto p = make({arrow::field("phase", arrow::float64()),
                         arrow::field("rhs", arrow::float64())},
                        {d({1.0}), d({1.0})});
    CHECK_FALSE(cuts::read_cut_file(p).has_value());
  }
  SUBCASE("a non-finite number")
  {
    const auto inf = std::numeric_limits<double>::infinity();
    const auto p = make({arrow::field("rhs", arrow::float64()),
                         arrow::field("A", arrow::float64())},
                        {d({1.0}), d({inf})});
    const auto r = cuts::read_cut_file(p);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("finite"));
    const auto q =
        make({arrow::field("rhs", arrow::float64())}, {d({std::nan("")})});
    CHECK_FALSE(cuts::read_cut_file(q).has_value());
  }
  SUBCASE("an unknown layout tag")
  {
    auto schema =
        arrow::schema({arrow::field("rhs", arrow::float64())},
                      arrow::KeyValueMetadata::Make({"gtopt.cut_format"},
                                                    {"gtopt-cuts-parquet/9"}));
    const auto p = dir / "tag.parquet";
    p2_write_arrow(p, arrow::Table::Make(schema, {d({1.0})}));
    const auto r = cuts::read_cut_file(p);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("unsupported cut format"));
  }
  SUBCASE("garbage after the magic")
  {
    const auto p = dir / "junk.parquet";
    p2_spit(p, "PAR1 this is not parquet");
    CHECK(cuts::is_parquet_file(p));
    CHECK_FALSE(cuts::read_cut_file(p).has_value());
    CHECK_FALSE(cuts::verify_cut_file(p, {}).payload_ok);
  }
  SUBCASE("a missing file")
  {
    CHECK_FALSE(cuts::read_cut_file(dir / "nope.csv").has_value());
    CHECK_FALSE(cuts::peek_cut_file(dir / "nope.csv").has_value());
  }
}

TEST_CASE("cut_audit parquet: logical payload of internal SDDP rows")  // NOLINT
{
  std::vector<cuts::CutStateInfo> states(2);
  states[0].header = "Reservoir:r1";
  states[0].cls = "Reservoir";
  states[0].uid = 1;
  states[0].attribute = "efin";
  states[1].header = "Battery:b1";
  states[1].cls = "Battery";
  states[1].uid = 4;
  states[1].attribute = "efin";

  using C = cuts::InternalCoeff;
  std::vector<cuts::InternalCutRow> rows {
      {.type = 0,
       .phase = 1,
       .scene = 1,
       .iteration = 3,
       .rhs = 10.0,
       .coeffs = {C {.cls = "Sddp", .var = "alpha", .uid = 0, .val = 2.0},
                  C {.cls = "Reservoir", .var = "efin", .uid = 1, .val = 4.0},
                  C {.cls = "Battery", .var = "efin", .uid = 4, .val = -1.0}}},
      // feasibility cut: skipped
      {.type = 1,
       .phase = 1,
       .scene = 1,
       .iteration = 3,
       .rhs = 1.0,
       .coeffs = {C {.cls = "Reservoir", .var = "efin", .uid = 1, .val = 1.0}}},
      // no alpha: skipped
      {.type = 0,
       .phase = 2,
       .scene = 1,
       .iteration = 1,
       .rhs = 1.0,
       .coeffs = {C {.cls = "Reservoir", .var = "efin", .uid = 1, .val = 1.0}}},
      // two alphas: skipped
      {.type = 0,
       .phase = 2,
       .scene = 1,
       .iteration = 1,
       .rhs = 1.0,
       .coeffs = {C {.cls = "Sddp", .var = "alpha", .uid = 0, .val = 1.0},
                  C {.cls = "Sddp", .var = "alpha", .uid = 1, .val = 1.0}}},
      // a state not in the manifest: skipped
      {.type = 0,
       .phase = 2,
       .scene = 1,
       .iteration = 1,
       .rhs = 1.0,
       .coeffs = {C {.cls = "Sddp", .var = "alpha", .uid = 0, .val = 1.0},
                  C {.cls = "Junction", .var = "efin", .uid = 9, .val = 1.0}}},
      // zero alpha: skipped
      {.type = 0,
       .phase = 2,
       .scene = 1,
       .iteration = 1,
       .rhs = 1.0,
       .coeffs = {C {.cls = "Sddp", .var = "alpha", .uid = 0, .val = 0.0}}},
      // alpha only (no state): kept, coefficients 0
      {.type = 0,
       .phase = 2,
       .scene = 2,
       .iteration = 4,
       .rhs = -3.0,
       .coeffs = {C {.cls = "Sddp", .var = "alpha", .uid = 1, .val = 0.5}}},
  };
  std::size_t skipped = 0;
  const auto t = cuts::internal_rows_to_table(rows, states, skipped);
  CHECK(skipped == 5);
  REQUIRE(t.rows.size() == 2);
  CHECK(t.has_phase);
  CHECK(t.has_iteration);
  CHECK(t.has_scene);
  REQUIRE(t.states.size() == 2);
  const auto ir = static_cast<std::size_t>(
      std::ranges::find(t.states, std::string {"Reservoir:r1"})
      - t.states.begin());
  const auto ib = 1 - ir;
  CHECK(t.rows[0].rhs == doctest::Approx(5.0));
  CHECK(t.rows[0].coeffs[ir] == doctest::Approx(-2.0));
  CHECK(t.rows[0].coeffs[ib] == doctest::Approx(0.5));
  CHECK(t.rows[0].phase.value_or(-1) == 1);
  CHECK(t.rows[0].iteration.value_or(-1) == 3);
  CHECK(t.rows[1].rhs == doctest::Approx(-6.0));
  CHECK(t.rows[1].coeffs[0] == 0.0);
  CHECK(t.rows[1].scene.value_or(-1) == 2);
}

TEST_CASE("cut_audit units: strict catalog")  // NOLINT
{
  CHECK(cuts::unit_conversion("hm3", "Mm3").value_or(-1)
        == doctest::Approx(1.0));
  CHECK(cuts::unit_conversion("dam3", "hm3").value_or(-1)
        == doctest::Approx(1e-3));
  CHECK(cuts::unit_conversion("CMD", "hm3").value_or(-1)
        == doctest::Approx(0.0864));
  CHECK(cuts::unit_conversion("USD/CMD", "USD/hm3").value_or(-1)
        == doctest::Approx(1.0 / 0.0864));
  CHECK(cuts::unit_conversion("MUSD/hm3", "kUSD/hm3").value_or(-1)
        == doctest::Approx(1e3));
  CHECK(cuts::unit_conversion("USD/GWh", "USD/MWh").value_or(-1)
        == doctest::Approx(1e-3));
  CHECK_FALSE(cuts::unit_conversion("KWh", "MWh").has_value());
  CHECK_FALSE(cuts::unit_conversion("kwh", "MWh").has_value());
  CHECK_FALSE(cuts::unit_conversion("USD", "CLP").has_value());
  CHECK_FALSE(cuts::unit_conversion("USD/hm3", "USD/MWh").has_value());
  CHECK_FALSE(cuts::unit_conversion("USD/hm3", "USD").has_value());
  CHECK_FALSE(cuts::unit_conversion("hm³", "hm3").has_value());  // alias
  CHECK(cuts::validate_unit("USD/hm3").has_value());
  CHECK(cuts::validate_unit("unknown").has_value());
  CHECK(cuts::validate_unit("CLP").has_value());
  CHECK_FALSE(cuts::validate_unit("KWh").has_value());
  CHECK_FALSE(cuts::validate_unit("USD/kwh").has_value());

  SUBCASE("verify flags a manifest unit outside the catalog")
  {
    auto s = p2_signed(cuts::CutFileFormat::text, /*sign=*/false);
    auto m = cuts::parse_manifest(s.manifest);
    REQUIRE(m.has_value());
    cuts::CutStateInfo st;
    st.header = "Battery:bat1";
    st.cls = "Battery";
    st.unit = "KWh";
    st.coefficient_unit = "USD/KWh";
    m->states.push_back(st);
    p2_spit(cuts::manifest_path_for(s.file), cuts::manifest_to_json(*m));
    const auto r = cuts::verify_cut_file(s.file, {});
    CHECK(std::ranges::any_of(
        r.problems, [](const std::string& p) { return p.contains("KWh"); }));
  }
}

TEST_CASE("cut_audit splice: hot-start plan")  // NOLINT
{
  const auto src =
      cuts::parse_cut_csv(p2_slurp(p2_fixtures() / "splice_source.csv"));
  REQUIRE(src.has_value());
  const auto m = cuts::parse_manifest(
      p2_slurp(p2_fixtures() / "splice_source.csv.manifest.json"));
  REQUIRE(m.has_value());

  // a target with the same 3 phases (same times), at rate r_t
  cuts::SpliceTarget tgt;
  tgt.horizon_hours = 43800.0;
  tgt.annual_discount_rate = m->annual_discount_rate;
  tgt.phases = m->phases;
  tgt.scenes = m->scenes;
  tgt.elements = {
      {.cls = "Reservoir", .name = "rsv1", .uid = 1},
      {.cls = "Reservoir", .name = "old_name", .uid = 7},
      {.cls = "Battery", .name = "bat1", .uid = 3},
  };
  auto same_units = *m;
  for (auto& s : same_units.states) {
    s.unit = cuts::state_unit(s.cls, s.attribute);
    s.coefficient_unit = std::format("{}/{}", same_units.currency, s.unit);
  }
  same_units.rhs_scale = 1.0;
  // The same case as gtopt writes it since cut schema v5: rows at unit
  // probability.  (The fixture manifest is probability_folded, whose
  // source weight a splice divides out -- test_cut_audit.cpp.)
  same_units.probability_folded = false;
  const auto hot = cuts::SpliceRole::hot_start;

  SUBCASE("same case: identity, every phase kept")
  {
    const auto plan = cuts::plan_splice(
        *src, &same_units, tgt, {}, cuts::SpliceMode::automatic, hot);
    REQUIRE_MESSAGE(plan.has_value(),
                    (plan ? std::string {} : std::string {plan.error()}));
    CHECK(plan->identity());
    CHECK_FALSE(plan->select_phase.has_value());
    CHECK(plan->phase_time_factor.size() == 3);
    const auto out = cuts::apply_splice(*src, *plan);
    REQUIRE(out.has_value());
    CHECK(cuts::payload_sha256(*out) == cuts::payload_sha256(*src));
    CHECK(out->has_phase);
  }
  SUBCASE("a discount change gives one factor per phase")
  {
    auto t2 = tgt;
    t2.annual_discount_rate = 0.05;
    const auto plan = cuts::plan_splice(
        *src, &same_units, t2, {}, cuts::SpliceMode::automatic, hot);
    REQUIRE(plan.has_value());
    CHECK_FALSE(plan->identity());
    for (const auto& p : m->phases) {
      const double want = cuts::discount_factor_at(0.05, p.end_hours)
          / cuts::discount_factor_at(m->annual_discount_rate, p.end_hours);
      CHECK(plan->phase_time_factor.at(p.uid) == doctest::Approx(want));
    }
    const auto ops = plan->operations_json();
    CHECK(ops.contains(R"("op": "discount_shift", "phase": 1)"));
    CHECK(ops.contains(R"("op": "discount_shift", "phase": 3)"));
    CHECK(std::ranges::any_of(plan->warnings,
                              [](const std::string& w)
                              { return w.contains("discount rate changes"); }));
    const auto out = cuts::apply_splice(*src, *plan);
    REQUIRE(out.has_value());
    REQUIRE(out->rows.size() == src->rows.size());
    for (std::size_t i = 0; i < out->rows.size(); ++i) {
      const auto f = plan->phase_time_factor.at(src->rows[i].phase.value_or(0));
      CHECK(out->rows[i].rhs == doctest::Approx(src->rows[i].rhs * f));
      CHECK(out->rows[i].phase == src->rows[i].phase);
    }
  }
  SUBCASE("phase map: renumber, drop the unlisted phases")
  {
    auto t2 = tgt;
    for (auto& p : t2.phases) {
      p.uid += 10;
    }
    cuts::SpliceOverrides ov;
    ov.phase_map = "1:11,2:12";
    const auto plan = cuts::plan_splice(
        *src, &same_units, t2, ov, cuts::SpliceMode::automatic, hot);
    REQUIRE(plan.has_value());
    CHECK(plan->drop_phases == std::set<int> {3});
    const auto ops = plan->operations_json();
    CHECK(ops.contains(R"({"op": "map_phase", "from": 1, "to": 11})"));
    CHECK(ops.contains(R"({"op": "drop_phase", "phase": 3})"));
    const auto out = cuts::apply_splice(*src, *plan);
    REQUIRE(out.has_value());
    CHECK(out->rows.size() == 3);
    CHECK(std::ranges::all_of(out->rows,
                              [](const cuts::CutRow& r)
                              { return r.phase.value_or(0) > 10; }));
  }
  SUBCASE("a phase the target lacks is dropped with a warning")
  {
    auto t2 = tgt;
    t2.phases.pop_back();
    const auto plan = cuts::plan_splice(
        *src, &same_units, t2, {}, cuts::SpliceMode::automatic, hot);
    REQUIRE(plan.has_value());
    CHECK(plan->drop_phases.contains(3));
    CHECK_FALSE(plan->identity());
  }
  SUBCASE("a time mismatch warns")
  {
    cuts::SpliceOverrides ov;
    ov.pv_offset_hours = 8760.0;
    const auto plan = cuts::plan_splice(
        *src, &same_units, tgt, ov, cuts::SpliceMode::automatic, hot);
    REQUIRE(plan.has_value());
    CHECK(std::ranges::any_of(plan->warnings,
                              [](const std::string& w)
                              { return w.contains("mismatch"); }));
  }
  SUBCASE("no phase column / bad map / no rate are refused")
  {
    const auto flat = cuts::parse_cut_csv("scene,rhs,rsv1\n1,5,1\n");
    REQUIRE(flat.has_value());
    CHECK_FALSE(
        cuts::plan_splice(
            *flat, &same_units, tgt, {}, cuts::SpliceMode::automatic, hot)
            .has_value());
    cuts::SpliceOverrides ov;
    ov.phase_map = "1:x";
    CHECK_FALSE(
        cuts::plan_splice(
            *src, &same_units, tgt, ov, cuts::SpliceMode::automatic, hot)
            .has_value());
    ov.phase_map = "1:1,1:2";
    CHECK_FALSE(
        cuts::plan_splice(
            *src, &same_units, tgt, ov, cuts::SpliceMode::automatic, hot)
            .has_value());
    const auto np = cuts::plan_splice(
        *src, nullptr, tgt, {}, cuts::SpliceMode::automatic, hot);
    REQUIRE_FALSE(np.has_value());
    CHECK(np.error().contains("source discount rate"));
  }
  SUBCASE("manual scale and splice off")
  {
    cuts::SpliceOverrides ov;
    ov.scale = 2.0;
    const auto plan = cuts::plan_splice(
        *src, &same_units, tgt, ov, cuts::SpliceMode::automatic, hot);
    REQUIRE(plan.has_value());
    const auto out = cuts::apply_splice(*src, *plan);
    REQUIRE(out.has_value());
    CHECK(out->rows[0].rhs == doctest::Approx(2.0 * src->rows[0].rhs));
    const auto off =
        cuts::plan_splice(*src, nullptr, tgt, {}, cuts::SpliceMode::off, hot);
    REQUIRE(off.has_value());
    CHECK(off->identity());
  }
  SUBCASE("units and currency convert per state, as for a boundary")
  {
    cuts::SpliceOverrides ov;
    ov.target_currency = "USD";
    const auto plan =
        cuts::plan_splice(*src, &*m, tgt, ov, cuts::SpliceMode::automatic, hot);
    REQUIRE(plan.has_value());
    CHECK(plan->rhs_factor == doctest::Approx(1000.0));  // kUSD -> USD
    CHECK(plan->unit_factor.at("Reservoir:old_name")
          == doctest::Approx(1e6));  // kUSD/dam3 -> USD/hm3
  }
}

TEST_CASE("cut_audit splice: hot-start parity with the Python tool")  // NOLINT
{
  const auto src =
      cuts::parse_cut_csv(p2_slurp(p2_fixtures() / "splice_source.csv"));
  REQUIRE(src.has_value());
  const auto m = cuts::parse_manifest(
      p2_slurp(p2_fixtures() / "splice_source.csv.manifest.json"));
  REQUIRE(m.has_value());
  // The target of splice_target_hot.json: 3 one-year phases, 8 %.
  cuts::SpliceTarget tgt;
  tgt.horizon_hours = 26280.0;
  tgt.annual_discount_rate = 0.08;
  tgt.phases = {{.uid = 1, .start_hours = 0.0, .end_hours = 8760.0},
                {.uid = 2, .start_hours = 8760.0, .end_hours = 17520.0},
                {.uid = 3, .start_hours = 17520.0, .end_hours = 26280.0}};
  tgt.scenes = {{.uid = 1, .probability = 0.6}, {.uid = 2, .probability = 0.4}};
  tgt.elements = {{.cls = "Reservoir", .name = "rsv1", .uid = 1},
                  {.cls = "Reservoir", .name = "new_name", .uid = 7},
                  {.cls = "Reservoir", .name = "rsv_unused", .uid = 9},
                  {.cls = "Battery", .name = "bat1", .uid = 3}};
  cuts::SpliceOverrides ov;
  ov.phase_map = p2_expected("hot_start_phase_map");
  ov.state_map = p2_expected("hot_start_state_map");
  ov.target_currency = p2_expected("hot_start_target_currency");
  REQUIRE_FALSE(ov.phase_map.empty());
  const auto plan = cuts::plan_splice(*src,
                                      &*m,
                                      tgt,
                                      ov,
                                      cuts::SpliceMode::automatic,
                                      cuts::SpliceRole::hot_start);
  REQUIRE_MESSAGE(plan.has_value(),
                  (plan ? std::string {} : std::string {plan.error()}));
  CHECK(plan->phase_time_factor.at(1) == 1.0185185185185186);
  CHECK(plan->phase_time_factor.at(2) == 0.9605370116344053);
  auto ops = p2_slurp(p2_fixtures() / p2_expected("hot_start_operations_file"));
  while (!ops.empty() && (ops.back() == '\n' || ops.back() == '\r')) {
    ops.pop_back();
  }
  CHECK(plan->operations_json() == ops);
  const auto out = cuts::apply_splice(*src, *plan);
  REQUIRE(out.has_value());
  CHECK(cuts::payload_sha256(*out) == p2_expected("hot_start_payload_sha256"));
}
