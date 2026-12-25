// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_audit.cpp
 * @brief     Unit tests of the auditable cut files: format,
 *            canonical hash (pinned to the shared fixtures the Python
 *            tool also checks), manifest, sign / verify / tamper, units,
 *            splice arithmetic, lineage registry
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/cut_audit.hpp>
#include <gtopt/sha256.hpp>
#include <sys/stat.h>

#include "minisign_test_helpers.hpp"
#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;
using namespace gtopt::cuts;

namespace
{

[[nodiscard]] std::filesystem::path fixtures_dir()
{
  return std::filesystem::path {GTOPT_TEST_FIXTURES_DIR} / "cuts";
}

[[nodiscard]] std::string ca_slurp(const std::filesystem::path& p)
{
  std::ifstream in(p, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void ca_spit(const std::filesystem::path& p, std::string_view text)
{
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

/// Pull `"key": "value"` (string) out of the small expected.json.
[[nodiscard]] std::string expected_str(std::string_view key)
{
  const auto text = ca_slurp(fixtures_dir() / "expected.json");
  const auto k = std::format(R"("{}": ")", key);
  const auto b = text.find(k);
  if (b == std::string::npos) {
    return {};
  }
  const auto s = b + k.size();
  return text.substr(s, text.find('"', s) - s);
}

/// Write a cut file + manifest + (optional) signature + trust dir.
struct SignedFile
{
  std::filesystem::path dir;
  std::filesystem::path csv;
  std::filesystem::path trust;
  test::MsTestKey key;
};

[[nodiscard]] SignedFile make_signed_file(bool sign = true)
{
  SignedFile f;
  f.dir = test::unique_test_dir("cut_audit");
  f.csv = f.dir / "cuts.csv";
  f.trust = f.dir / "trust";
  std::filesystem::create_directories(f.trust);
  ::chmod(f.trust.c_str(), 0755);
  const auto text = ca_slurp(fixtures_dir() / "basic.csv");
  ca_spit(f.csv, text);
  auto table = parse_cut_csv(text);
  REQUIRE(table.has_value());
  CutManifest m;
  m.payload_file = "cuts.csv";
  m.payload_sha256 = payload_sha256(*table);
  m.file_sha256 = sha256_hex(text);
  m.num_cuts = table->rows.size();
  const auto mtext = manifest_to_json(m);
  ca_spit(manifest_path_for(f.csv), mtext);
  f.key = test::ms_make_key();
  ca_spit(f.trust / "approver.pub", test::ms_public_key_text(f.key));
  ::chmod((f.trust / "approver.pub").c_str(), 0644);
  if (sign) {
    ca_spit(signature_path_for(f.csv), test::ms_sign(mtext, f.key));
  }
  return f;
}

}  // namespace

TEST_CASE("cut_audit: CSV parse / write round trip")  // NOLINT
{
  const auto t = parse_cut_csv(ca_slurp(fixtures_dir() / "basic.csv"));
  REQUIRE(t.has_value());
  CHECK(t->has_phase);
  CHECK(t->has_iteration);
  CHECK(t->has_scene);
  REQUIRE(t->states.size() == 3);
  CHECK(t->states[0] == "Reservoir:rsv1");
  REQUIRE(t->rows.size() == 3);
  CHECK(t->rows[2].coeffs[0] == doctest::Approx(0.0));
  CHECK(t->rows[1].rhs == doctest::Approx(1e16));

  const auto back = parse_cut_csv(write_cut_csv(*t));
  REQUIRE(back.has_value());
  CHECK(payload_sha256(*back) == payload_sha256(*t));

  SUBCASE("legacy PLP layout without phase")
  {
    const auto p =
        parse_cut_csv("iteration,scene,rhs,A,B\r\n1,1,-5,0.25,1\r\n");
    REQUIRE(p.has_value());
    CHECK_FALSE(p->has_phase);
    CHECK(p->states.size() == 2);
  }
  SUBCASE("errors")
  {
    CHECK_FALSE(parse_cut_csv("scene,A\n1,2\n").has_value());  // no rhs
    // A leading `name` column is ignored, as the boundary-cut loader does.
    const auto named =
        parse_cut_csv("name,iteration,scene,rhs,A\nbc_1,1,2,-5,0.5\n");
    REQUIRE(named.has_value());
    CHECK(named->states == std::vector<std::string> {"A"});
    REQUIRE(named->rows.size() == 1);
    CHECK(named->rows[0].scene == 2);
    CHECK_FALSE(parse_cut_csv("scene,rhs,A\n1,x,2\n").has_value());
    CHECK_FALSE(parse_cut_csv("scene,rhs,A\n1,inf,2\n").has_value());
    CHECK_FALSE(parse_cut_csv("scene,rhs,A,A\n1,1,2,3\n").has_value());
    CHECK_FALSE(parse_cut_csv("").has_value());
  }
}

TEST_CASE("cut_audit: ragged rows and empty numbers are rejected")  // NOLINT
{
  SUBCASE("a short row is an error, not zero-padded")
  {
    const auto r = parse_cut_csv("scene,rhs,A,B\n1,1,2\n");
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("cut CSV"));
    CHECK_FALSE(parse_cut_csv("scene,rhs,A,B\n1,1\n").has_value());
  }
  SUBCASE("a long row is an error")
  {
    CHECK_FALSE(parse_cut_csv("scene,rhs,A\n1,1,2,3\n").has_value());
  }
  SUBCASE("an empty coefficient is an error naming the column")
  {
    const auto r = parse_cut_csv("scene,rhs,A,B\n1,1,,2\n");
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("column 'A'"));
    CHECK(r.error().contains("empty"));
  }
  SUBCASE("an empty rhs is an error")
  {
    const auto r = parse_cut_csv("scene,rhs,A\n1,,2\n");
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("rhs"));
  }
  SUBCASE("a blank optional metadata cell stays allowed")
  {
    const auto r = parse_cut_csv("scene,rhs,A\n,1,2\n");
    REQUIRE(r.has_value());
    CHECK_FALSE(r->rows[0].scene.has_value());
  }
}

TEST_CASE("cut_audit: names with commas and quotes round trip")  // NOLINT
{
  CutTable t;
  t.has_phase = true;
  t.has_iteration = false;
  t.has_scene = true;
  t.states = {
      "Reservoir:a,b",
      "Battery:say \"hi\"",
      "Line:x,\"y\",z",
  };
  t.rows.push_back(CutRow {
      .phase = 1,
      .iteration = {},
      .scene = 2,
      .rhs = -3.5,
      .coeffs = {1.0, -0.25, 7.0},
  });
  const auto text = write_cut_csv(t);
  REQUIRE_FALSE(text.empty());
  const auto back = parse_cut_csv(text);
  REQUIRE(back.has_value());
  CHECK(back->states == t.states);
  REQUIRE(back->rows.size() == 1);
  CHECK(back->rows[0].coeffs[2] == doctest::Approx(7.0));
  CHECK(payload_sha256(*back) == payload_sha256(t));
}

TEST_CASE("cut_audit: canonical payload matches the shared fixture")  // NOLINT
{
  const auto t = parse_cut_csv(ca_slurp(fixtures_dir() / "basic.csv"));
  REQUIRE(t.has_value());
  // Same hash as scripts/gtopt_cuts (tests/test_canonical.py).
  CHECK(payload_sha256(*t) == expected_str("basic_payload_sha256"));
  CHECK(canonical_number(-0.0) == "0");
  CHECK(canonical_number(1e-5) == "1.0000000000000001e-05");

  SUBCASE("invariant to column and row order")
  {
    const auto shuffled = parse_cut_csv(
        "rhs,scene,iteration,phase,Reservoir:rsv0,Battery:bat1,Reservoir:rsv1\n"
        "123456789.125,2,4,1,-2,7.5,0\n"
        "1e16,1,3,2,0,3,-1.0000000000000001e-05\n"
        "-5000.5,1,3,1,12,0,0.25\n");
    REQUIRE(shuffled.has_value());
    CHECK(payload_sha256(*shuffled) == payload_sha256(*t));
  }
  SUBCASE("a changed coefficient changes the hash")
  {
    auto m = *t;
    m.rows[0].coeffs[0] += 1e-12;
    CHECK(payload_sha256(m) != payload_sha256(*t));
  }
}

TEST_CASE("cut_audit: manifest JSON round trip")  // NOLINT
{
  CutManifest m;
  m.origin = "plp";
  m.status = "imported";
  m.payload_sha256 = std::string(64, 'a');
  m.horizon_hours = 43800.0;
  m.phases = {{.uid = 3, .start_hours = 1.0, .end_hours = 2.0}};
  m.states = {
      {.header = "Reservoir:A \"q\"",
       .cls = "Reservoir",
       .name = "A \"q\"",
       .uid = 4,
       .unit = "dam3",
       .scale = 2.0,
       .coefficient_unit = "kUSD/dam3",
       .coefficient_scale = 0.5,
       .phases = {{.phase_uid = 3, .lp_name = "reservoir_efin_4_1_3"}}}};
  m.scenes = {{.uid = 1, .probability = 0.25}};
  m.lineage = {{.role = "boundary", .manifest_sha256 = "x", .path = "p"}};
  m.operations_json = R"([{"op": "scale", "factor": 2}])";
  m.representative_phase_uid = 3;
  m.currency = "kUSD";
  m.rhs_scale = 3.0;

  const auto json = manifest_to_json(m);
  const auto back = parse_manifest(json);
  REQUIRE(back.has_value());
  CHECK(back->origin == "plp");
  CHECK(back->status == "imported");
  CHECK(back->payload_sha256 == m.payload_sha256);
  CHECK(back->horizon_hours == doctest::Approx(43800.0));
  REQUIRE(back->phases.size() == 1);
  CHECK(back->phases[0].uid == 3);
  REQUIRE(back->states.size() == 1);
  CHECK(back->states[0].name == "A \"q\"");
  CHECK(back->states[0].unit == "dam3");
  CHECK(back->states[0].scale == doctest::Approx(2.0));
  CHECK(back->states[0].coefficient_scale == doctest::Approx(0.5));
  CHECK(back->states[0].phases.at(0).lp_name == "reservoir_efin_4_1_3");
  CHECK(back->scenes.at(0).probability == doctest::Approx(0.25));
  CHECK(back->lineage.at(0).role == "boundary");
  CHECK(back->representative_phase_uid.value_or(-1) == 3);
  CHECK(back->currency == "kUSD");
  CHECK(back->rhs_scale == doctest::Approx(3.0));
  CHECK(back->operations_json.find("scale") != std::string::npos);

  CHECK_FALSE(parse_manifest("{\"format\": \"other\"}").has_value());
  CHECK_FALSE(
      parse_manifest(
          "{\"format\": \"gtopt-cuts-manifest\", \"format_version\": 99}")
          .has_value());
  CHECK_FALSE(parse_manifest("not json").has_value());

  // Untrusted numbers: a fractional / huge / negative value is a parse
  // error naming the member, never a float->int cast (UB).
  for (const auto* bad : {"1.5", "1e300", "-1e300"}) {
    CAPTURE(bad);
    const auto r = parse_manifest(std::format(
        R"({{"format": "gtopt-cuts-manifest", "format_version": {}}})", bad));
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("format_version"));
  }
  for (const auto* bad : {"-1", "1e300", "2.5"}) {
    CAPTURE(bad);
    const auto r = parse_manifest(std::format(
        R"({{"format": "gtopt-cuts-manifest", "format_version": 1,
             "payload": {{"num_cuts": {}}}}})",
        bad));
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("num_cuts"));
  }
}

TEST_CASE("cut_audit: verify — signed, unsigned, tampered")  // NOLINT
{
  SUBCASE("signed by a trusted key")
  {
    const auto f = make_signed_file();
    auto keys = load_trusted_cut_keys(f.trust);
    REQUIRE(keys.has_value());
    REQUIRE(keys->size() == 1);
    const auto r = verify_cut_file(f.csv, *keys);
    CHECK(r.payload_ok);
    CHECK(r.signature_ok);
    CHECK(r.trusted());
    CHECK(r.signature_state() == "verified");
    CHECK(r.problems.empty());
  }
  SUBCASE("unsigned")
  {
    const auto f = make_signed_file(/*sign=*/false);
    const auto r = verify_cut_file(f.csv, *load_trusted_cut_keys(f.trust));
    CHECK(r.payload_ok);
    CHECK_FALSE(r.trusted());
    CHECK(r.signature_state() == "unsigned");
  }
  SUBCASE("tampered coefficient breaks the payload hash")
  {
    const auto f = make_signed_file();
    auto text = ca_slurp(f.csv);
    text.replace(text.find("0.25"), 4, "0.26");
    ca_spit(f.csv, text);
    const auto r = verify_cut_file(f.csv, *load_trusted_cut_keys(f.trust));
    CHECK_FALSE(r.payload_ok);
    CHECK(r.signature_ok);  // the manifest itself is intact
    CHECK_FALSE(r.trusted());
  }
  SUBCASE("tampered manifest breaks the signature")
  {
    const auto f = make_signed_file();
    auto text = ca_slurp(manifest_path_for(f.csv));
    text.replace(text.find("uncertified"), 11, "validated");
    ca_spit(manifest_path_for(f.csv), text);
    const auto r = verify_cut_file(f.csv, *load_trusted_cut_keys(f.trust));
    CHECK(r.payload_ok);
    CHECK_FALSE(r.signature_ok);
    CHECK(r.signature_state() == "invalid");
  }
  SUBCASE("untrusted key")
  {
    const auto f = make_signed_file();
    const auto other = test::ms_make_key();
    ca_spit(f.trust / "approver.pub", test::ms_public_key_text(other));
    const auto r = verify_cut_file(f.csv, *load_trusted_cut_keys(f.trust));
    CHECK_FALSE(r.signature_ok);
  }
  SUBCASE("no manifest")
  {
    const auto dir = test::unique_test_dir("cut_audit_nomani");
    ca_spit(dir / "c.csv", "scene,rhs,A\n1,2,3\n");
    const auto r = verify_cut_file(dir / "c.csv", {});
    CHECK_FALSE(r.has_manifest);
    CHECK(r.signature_state() == "no-manifest");
  }
  SUBCASE("case hash difference is only a note")
  {
    const auto f = make_signed_file();
    auto text = ca_slurp(manifest_path_for(f.csv));
    text.replace(text.find(R"("case_hash": "")"),
                 15,
                 R"("case_hash": "aaaaaaaaaaaaaaaa")");
    ca_spit(manifest_path_for(f.csv), text);
    const auto r = verify_cut_file(f.csv, {}, "bbbbbbbbbbbbbbbb");
    CHECK(r.notes.size() == 1);
  }
  SUBCASE("a group-writable key file is refused")
  {
    const auto f = make_signed_file();
    ::chmod((f.trust / "approver.pub").c_str(), 0666);
    CHECK_FALSE(load_trusted_cut_keys(f.trust).has_value());
  }
}

TEST_CASE("cut_audit: unit catalog stub")  // NOLINT
{
  CHECK(unit_conversion("hm3", "Mm3").value_or(-1) == doctest::Approx(1.0));
  CHECK(unit_conversion("dam3", "hm3").value_or(-1) == doctest::Approx(1e-3));
  CHECK(unit_conversion("USD/dam3", "USD/hm3").value_or(-1)
        == doctest::Approx(1e3));
  CHECK(unit_conversion("kUSD/MWh", "USD/MWh").value_or(-1)
        == doctest::Approx(1e3));
  CHECK_FALSE(unit_conversion("KWh", "MWh").has_value());  // strict symbols
  CHECK_FALSE(unit_conversion("hm3", "MWh").has_value());  // dimensions
  CHECK_FALSE(unit_conversion("USD", "CLP").has_value());  // currencies
  CHECK_FALSE(unit_conversion("USD/hm3", "USD").has_value());
}

TEST_CASE("cut_audit: state headers and pair lists")  // NOLINT
{
  const auto k = parse_state_header("Reservoir:PANGUE");
  CHECK(k.cls == "Reservoir");
  CHECK(k.name == "PANGUE");
  CHECK(k.attribute == "efin");
  CHECK(k.header() == "Reservoir:PANGUE");
  const auto k2 = parse_state_header("VolumeRight:riego:eacc");
  CHECK(k2.attribute == "eacc");
  CHECK(k2.header() == "VolumeRight:riego:eacc");
  CHECK(parse_state_header("ELTORO").cls.empty());

  const auto p = parse_pair_list("Reservoir:A:Reservoir:B, X=Y ; Z:");
  REQUIRE(p.has_value());
  REQUIRE(p->size() == 3);
  CHECK((*p)[0].first == "Reservoir:A");
  CHECK((*p)[0].second == "Reservoir:B");
  CHECK((*p)[1].second == "Y");
  CHECK((*p)[2].second.empty());
  CHECK_FALSE(parse_pair_list("nocolon").has_value());
}

TEST_CASE("cut_audit: splice matches the Python fixture")  // NOLINT
{
  const auto src =
      parse_cut_csv(ca_slurp(fixtures_dir() / "splice_source.csv"));
  REQUIRE(src.has_value());
  const auto m = parse_manifest(
      ca_slurp(fixtures_dir() / "splice_source.csv.manifest.json"));
  REQUIRE(m.has_value());
  // The target of fixtures_dir() /cuts/splice_target.json (2 years, 8 %).
  SpliceTarget tgt;
  tgt.horizon_hours = (0.0 + 4380.0 + 4380.0) + 8760.0;
  tgt.annual_discount_rate = 0.08;
  tgt.scenes = {{.uid = 1, .probability = 0.6}, {.uid = 2, .probability = 0.4}};
  tgt.elements = {{.cls = "Reservoir", .name = "rsv1", .uid = 1},
                  {.cls = "Reservoir", .name = "new_name", .uid = 7},
                  {.cls = "Reservoir", .name = "rsv_unused", .uid = 9},
                  {.cls = "Battery", .name = "bat1", .uid = 3}};

  SUBCASE("automatic")
  {
    SpliceOverrides ov;
    ov.target_currency = "USD";
    const auto plan = plan_splice(*src, &*m, tgt, ov, SpliceMode::automatic);
    REQUIRE(plan.has_value());
    CHECK(plan->select_phase.value_or(-1) == 2);
    CHECK(plan->time_factor
          == doctest::Approx(discount_factor_at(0.08, 17520.0)
                             / discount_factor_at(0.1, 17520.0)));
    CHECK(plan->rhs_factor == doctest::Approx(1000.0));
    // probability_folded source (p = 0.5): divided out to unit probability
    CHECK(plan->scene_factor.at(1) == doctest::Approx(2.0));
    CHECK(plan->scene_factor.at(2) == doctest::Approx(2.0));
    CHECK(plan->unit_factor.at("Reservoir:new_name") == doctest::Approx(1e6));
    // rate change + unmatched target state are reported
    CHECK(plan->warnings.size() == 2);
    const auto out = apply_splice(*src, *plan);
    REQUIRE(out.has_value());
    CHECK_FALSE(out->has_phase);
    CHECK(out->states.at(1) == "Reservoir:new_name");
    CHECK(payload_sha256(*out) == expected_str("splice_auto_payload_sha256"));
    CHECK_FALSE(plan->identity());
    CHECK(plan->operations_json().find("discount_shift") != std::string::npos);
  }
  SUBCASE("manual overrides")
  {
    SpliceOverrides ov;
    ov.phase_map = "3:1";
    ov.scale = 0.5;
    ov.state_map = "old_name:new_name";
    const auto plan = plan_splice(*src, &*m, tgt, ov, SpliceMode::automatic);
    REQUIRE(plan.has_value());
    const auto out = apply_splice(*src, *plan);
    REQUIRE(out.has_value());
    CHECK(payload_sha256(*out) == expected_str("splice_manual_payload_sha256"));
  }
  SUBCASE("stage discount overrides use the recorded phase factor")
  {
    auto m2 = *m;
    m2.stage_discount_overrides = true;
    for (auto& p : m2.phases) {
      p.discount_factor_end = p.uid == 2 ? 0.6 : 0.9;
    }
    SpliceOverrides ov;
    ov.target_currency = "USD";
    const auto plan = plan_splice(*src, &m2, tgt, ov, SpliceMode::automatic);
    REQUIRE(plan.has_value());
    CHECK(plan->select_phase.value_or(-1) == 2);
    CHECK(plan->time_factor
          == doctest::Approx(discount_factor_at(0.08, 17520.0) / 0.6));
    CHECK(std::ranges::any_of(plan->log,
                              [](const std::string& l)
                              { return l.contains("manifest phase table"); }));
    // an explicit source rate always uses the rate
    auto ov_rate = ov;
    ov_rate.source_discount_rate = 0.1;
    const auto by_rate =
        plan_splice(*src, &m2, tgt, ov_rate, SpliceMode::automatic);
    REQUIRE(by_rate.has_value());
    CHECK(by_rate->time_factor
          == doctest::Approx(discount_factor_at(0.08, 17520.0)
                             / discount_factor_at(0.1, 17520.0)));
    // no usable recorded factor: annual rate + warning
    for (auto& p : m2.phases) {
      p.discount_factor_end = 0.0;
    }
    const auto no_factor =
        plan_splice(*src, &m2, tgt, ov, SpliceMode::automatic);
    REQUIRE(no_factor.has_value());
    CHECK(no_factor->time_factor
          == doctest::Approx(discount_factor_at(0.08, 17520.0)
                             / discount_factor_at(0.1, 17520.0)));
    CHECK(std::ranges::any_of(no_factor->warnings,
                              [](const std::string& w)
                              { return w.contains("records no factor"); }));
  }
  SUBCASE("representative-date mismatch warns")
  {
    auto t2 = tgt;
    t2.horizon_hours = 20000.0;
    const auto plan = plan_splice(*src, &*m, t2, {}, SpliceMode::automatic);
    REQUIRE(plan.has_value());
    CHECK(std::ranges::any_of(plan->warnings,
                              [](const std::string& w)
                              { return w.contains("mismatch"); }));
  }
  SUBCASE("missing state can fail")
  {
    auto t2 = tgt;
    t2.elements.pop_back();  // no bat1
    SpliceOverrides ov;
    ov.fail_on_missing_state = true;
    CHECK_FALSE(
        plan_splice(*src, &*m, t2, ov, SpliceMode::automatic).has_value());
  }
  SUBCASE("multi-phase file without manifest needs a phase map")
  {
    CHECK_FALSE(
        plan_splice(*src, nullptr, tgt, {}, SpliceMode::automatic).has_value());
    SpliceOverrides ov;
    ov.phase_map = "1:1";
    ov.source_discount_rate = 0.08;
    const auto plan =
        plan_splice(*src, nullptr, tgt, ov, SpliceMode::automatic);
    REQUIRE(plan.has_value());
    CHECK(plan->select_phase.value_or(-1) == 1);
  }
  SUBCASE("incompatible units are refused")
  {
    auto bad = *m;
    bad.states.at(0).unit = "MWh";
    bad.states.at(0).coefficient_unit = "USD/MWh";
    CHECK_FALSE(
        plan_splice(*src, &bad, tgt, {}, SpliceMode::automatic).has_value());
  }
  SUBCASE("off = as-is")
  {
    const auto legacy = parse_cut_csv("iteration,scene,rhs,rsv1\n1,1,5,1\n");
    REQUIRE(legacy.has_value());
    const auto plan = plan_splice(*legacy, nullptr, tgt, {}, SpliceMode::off);
    REQUIRE(plan.has_value());
    CHECK(plan->identity());
  }
}

TEST_CASE("cut_audit: lineage registry")  // NOLINT
{
  auto& reg = CutLineage::instance();
  reg.reset();
  reg.add_loaded({.role = "boundary", .manifest_sha256 = "a"});
  reg.add_loaded({.role = "boundary", .manifest_sha256 = "a"});  // dedup
  reg.add_written("/x/level0.csv",
                  {.role = "earlier_output", .manifest_sha256 = "b"});
  const auto l1 = reg.lineage_for("/x/level1.csv");
  CHECK(l1.size() == 2);
  const auto l0 = reg.lineage_for("/x/level0.csv");
  CHECK(l0.size() == 1);
  reg.add_audit_record("{\"k\": 1}");
  CHECK(reg.audit_json() == "[{\"k\": 1}]");
  reg.reset();
  CHECK(reg.audit_json() == "[]");
}
