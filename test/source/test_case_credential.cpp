// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_case_credential.cpp
 * @brief     Signed input-case credential: format, verification
 *            tiers, guard semantics (off / warn / strict), cut list, LP
 *            fingerprint comparison, and gtopt_main end to end
 * @date      2026-12-01
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/attestation.hpp>
#include <gtopt/case_credential.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/lp_fingerprint.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/security_checks.hpp>
#include <gtopt/sha256.hpp>
#include <sys/stat.h>

#include "config_test_helpers.hpp"
#include "minisign_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;
using namespace gtopt::case_cred;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string cc_read(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void cc_write(const fs::path& p, std::string_view text)
{
  fs::create_directories(p.parent_path());
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

constexpr std::string_view cc_case_json = R"({
    "options": {"output_compression": "uncompressed", "input_format": "csv",
                "input_directory": "input"},
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1}]
    },
    "system": {
      "name": "cred_case",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
      ],
      "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": "lmax"}]
    }
  })";

constexpr std::string_view cc_table = "stage,block,uid,value\n1,1,1,50\n";

/// in-toto Statement around @p predicate_members.
[[nodiscard]] std::string cc_statement(std::string_view subject,
                                       std::string_view predicate_members)
{
  return std::format(
      R"({{"_type": "{}", "subject": [{}], "predicateType": "{}",
  "predicate": {{{}}}}})",
      attestation::statement_type,
      subject,
      attestation::credential_predicate_type,
      predicate_members);
}

struct CcFile
{
  std::string role;
  std::string path;
};

/// Credential JSON for the files of @p dir (sha256 computed now).
[[nodiscard]] std::string cc_credential(const fs::path& dir,
                                        const std::vector<CcFile>& files,
                                        std::string_view extra = {})
{
  std::vector<CredentialFile> inputs;
  inputs.reserve(files.size());
  for (const auto& f : files) {
    inputs.push_back({
        .role = f.role,
        .path = f.path,
        .size = fs::file_size(dir / f.path),
        .sha256 = sha256_file_hex(dir / f.path).value_or(""),
    });
  }
  std::string subject;
  std::string arr;
  for (const auto& e : inputs) {
    subject +=
        std::format(R"({}{{"name": "{}", "digest": {{"sha256": "{}"}}}})",
                    subject.empty() ? "" : ", ",
                    e.path,
                    e.sha256);
    arr += std::format(R"({}{{"path": "{}", "role": "{}", "size": {}}})",
                       arr.empty() ? "" : ", ",
                       e.path,
                       e.role,
                       e.size);
  }
  return cc_statement(subject,
                      std::format(R"("format": "gtopt-case-credential",
  "format_version": 1, "status": "uncertified",
  "producer": {{"tool": "unit", "version": "1", "created_at":
    "2026-12-01T00:00:00Z", "author": "tester"}},
  "source": {{"description": "unit fixture", "source_hash": ""}},
  "inputs": [{}], "inputs_digest": "{}"{})",
                                  arr,
                                  compute_inputs_digest(inputs),
                                  extra));
}

/// A case dir with the planning JSON, one CSV table and a credential.
struct CcCase
{
  fs::path dir;
  fs::path json;
  fs::path table;
  fs::path cred;
};

[[nodiscard]] CcCase cc_make_case(std::string_view tag,
                                  std::string_view extra = {})
{
  CcCase c;
  c.dir = test::unique_test_dir(tag);
  c.json = c.dir / "case.json";
  c.table = c.dir / "input" / "Demand" / "lmax.csv";
  c.cred = c.dir / credential_file_name;
  cc_write(c.json, cc_case_json);
  cc_write(c.table, cc_table);
  cc_write(c.cred,
           cc_credential(
               c.dir,
               {
                   {.role = "planning_json", .path = "case.json"},
                   {.role = "input_table", .path = "input/Demand/lmax.csv"},
               },
               extra));
  return c;
}

struct CcKeys
{
  test::MsTestKey key;
  fs::path trust;
};

[[nodiscard]] CcKeys cc_trust(const fs::path& base)
{
  CcKeys k {.key = test::ms_make_key(), .trust = base / "trust"};
  fs::create_directories(k.trust);
  ::chmod(k.trust.c_str(), 0755);
  cc_write(k.trust / "k.pub", test::ms_public_key_text(k.key));
  ::chmod((k.trust / "k.pub").c_str(), 0644);
  return k;
}

void cc_sign(const fs::path& cred, const test::MsTestKey& key)
{
  cc_write(cred.string() + ".minisig", test::ms_sign(cc_read(cred), key));
}

[[nodiscard]] std::vector<MinisignPublicKey> cc_keys(const CcKeys& k)
{
  auto keys = cuts::load_trusted_cut_keys(k.trust);
  REQUIRE(keys.has_value());
  return keys.value_or(std::vector<MinisignPublicKey> {});
}

[[nodiscard]] bool cc_has(const std::vector<std::string>& v,
                          std::string_view needle)
{
  return std::ranges::any_of(
      v, [&](const std::string& s) { return s.contains(needle); });
}

}  // namespace

TEST_CASE("case credential: format")  // NOLINT
{
  const auto c = cc_make_case("cred_format");
  const auto parsed = parse_credential(cc_read(c.cred));
  REQUIRE_MESSAGE(parsed.has_value(), parsed.error_or(""));
  CHECK(parsed->tool == "unit");
  CHECK(parsed->author == "tester");
  CHECK(parsed->source_description == "unit fixture");
  CHECK(parsed->inputs.size() == 2);
  CHECK(parsed->inputs_digest == compute_inputs_digest(parsed->inputs));

  SUBCASE("digest independent of the listing order")
  {
    auto rev = parsed->inputs;
    std::ranges::reverse(rev);
    CHECK(compute_inputs_digest(rev) == parsed->inputs_digest);
    rev.front().sha256.back() = rev.front().sha256.back() == '0' ? '1' : '0';
    CHECK(compute_inputs_digest(rev) != parsed->inputs_digest);
  }
  SUBCASE("rejects")
  {
    CHECK_FALSE(parse_credential("").has_value());
    CHECK_FALSE(parse_credential("[]").has_value());
    CHECK_FALSE(
        parse_credential(R"({"format": "gtopt-cuts-manifest"})").has_value());
    const std::string sha(64, 'a');
    const auto subj =
        std::format(R"({{"name": "a", "digest": {{"sha256": "{}"}}}})", sha);
    // not an in-toto statement / wrong predicate type
    CHECK_FALSE(parse_credential(R"({"format": "gtopt-case-credential",
                                    "format_version": 1})")
                    .has_value());
    CHECK_FALSE(parse_credential(R"({"_type": "https://in-toto.io/Statement/v1",
        "subject": [], "predicateType": "https://example.com/other",
        "predicate": {"format": "gtopt-case-credential",
                      "format_version": 1}})")
                    .has_value());
    // newer format version
    CHECK_FALSE(
        parse_credential(cc_statement("",
                                      R"("format": "gtopt-case-credential",
        "format_version": 2)"))
            .has_value());
    // malformed digest
    CHECK_FALSE(
        parse_credential(
            cc_statement(R"({"name": "a", "digest": {"sha256": "nothex"}})",
                         R"("format": "gtopt-case-credential",
        "format_version": 1, "inputs": [{"role": "x", "path": "a"}])"))
            .has_value());
    // absolute path
    CHECK_FALSE(
        parse_credential(
            cc_statement(
                std::format(
                    R"({{"name": "/etc/passwd", "digest": {{"sha256": "{}"}}}})",
                    sha),
                R"("format": "gtopt-case-credential",
        "format_version": 1, "inputs": [{"role": "x",
        "path": "/etc/passwd"}])"))
            .has_value());
    // `..` components escape the credential directory (the Python twin
    // already rejected them).
    for (const auto* const bad : {"../x", "../../etc/passwd", "a/../../x"}) {
      const auto r = parse_credential(cc_statement(
          std::format(
              R"({{"name": "{}", "digest": {{"sha256": "{}"}}}})", bad, sha),
          std::format(R"("format": "gtopt-case-credential",
        "format_version": 1, "inputs": [{{"role": "x", "path": "{}"}}])",
                      bad)));
      REQUIRE_FALSE(r.has_value());
      CHECK(r.error().contains("'..' component"));
    }
    // An LP-fingerprint reference file is a path below the credential
    // directory too (an absolute one replaced the directory entirely).
    for (const auto* const bad : {"/etc/passwd", "../ref.json"}) {
      const auto r = parse_credential(
          cc_statement("",
                       std::format(R"("format": "gtopt-case-credential",
        "format_version": 1, "lp_fingerprint": {{"level": 2, "cells":
        [{{"scene_uid": 1, "phase_uid": 1, "reference": "{}"}}]}})",
                                   bad)));
      REQUIRE_FALSE(r.has_value());
      CHECK(r.error().contains("reference"));
    }
    // subject without an inputs entry, and the reverse
    CHECK_FALSE(
        parse_credential(cc_statement(subj,
                                      R"("format": "gtopt-case-credential",
        "format_version": 1, "inputs": [])"))
            .has_value());
    CHECK_FALSE(
        parse_credential(cc_statement("",
                                      R"("format": "gtopt-case-credential",
        "format_version": 1, "inputs": [{"role": "x", "path": "a"}])"))
            .has_value());
    CHECK_FALSE(
        parse_credential(cc_statement("",
                                      R"("format": "gtopt-case-credential",
        "format_version": 1, "lp_fingerprint": {"level": 7})"))
            .has_value());
  }
  SUBCASE("roles")
  {
    CHECK(cheap_role("planning_json"));
    CHECK(cheap_role("pampl"));
    CHECK_FALSE(cheap_role("input_table"));
    CHECK(credential_path_for("/a/b/case.json")
          == fs::path("/a/b/gtopt_case.cred.json"));
    CHECK(table_check_name(TableCheck::skip) == "skipped");
    CHECK(table_check_name(TableCheck::hash) == "hashed");
    CHECK(table_check_name(TableCheck::manifest) == "manifest");
  }
}

TEST_CASE("case credential: out-of-range numbers are rejected")  // NOLINT
{
  // Numbers of an untrusted credential are parsed before the signature
  // check: a fractional / huge / negative value must be a parse error,
  // never a float->int cast (undefined behaviour).
  const auto c = cc_make_case("cred_bad_numbers");
  const auto text = cc_read(c.cred);
  REQUIRE(parse_credential(text).has_value());
  const auto replaced = [&](std::string_view from, std::string_view to)
  {
    auto t = text;
    const auto pos = t.find(from);
    REQUIRE(pos != std::string::npos);
    t.replace(pos, from.size(), to);
    return t;
  };

  for (const auto* bad : {"1.5", "1e300", "-1e300"}) {
    CAPTURE(bad);
    const auto r = parse_credential(replaced(
        R"("format_version": 1)", std::format(R"("format_version": {})", bad)));
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("format_version"));
  }
  for (const auto* bad : {"-1", "1e300", "2.5"}) {
    CAPTURE(bad);
    const auto r = parse_credential(
        replaced(R"("size": )", std::format(R"("size": {}, "x": )", bad)));
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("size"));
  }
}

TEST_CASE("case credential: verification tiers")  // NOLINT
{
  const auto c = cc_make_case("cred_verify");
  const auto keys = cc_trust(c.dir);
  const std::vector<fs::path> planning {c.json};
  const auto verify = [&](TableCheck t, std::string_view now = "")
  { return verify_credential(c.cred, planning, cc_keys(keys), now, t); };

  SUBCASE("unsigned: integrity ok, not trusted")
  {
    const auto r = verify(TableCheck::hash);
    CHECK(r.has_credential);
    CHECK_FALSE(r.has_signature);
    CHECK(r.signature_state() == "unsigned");
    CHECK(r.files_verified == 2);
    REQUIRE(r.problems.size() == 1);
    CHECK(r.problems.front().starts_with("unsigned"));
    CHECK_FALSE(r.trusted());
    CHECK(r.credential_id == sha256_hex(cc_read(c.cred)));
  }
  cc_sign(c.cred, keys.key);
  SUBCASE("signed by a trusted key")
  {
    const auto r = verify(TableCheck::hash);
    CHECK(r.signature_ok);
    CHECK(r.trusted());
    CHECK(r.key_id == minisign_key_id_hex(keys.key.key_id));
    CHECK(r.to_json().contains(R"("signature": "verified")"));
  }
  SUBCASE("unknown key")
  {
    const auto other = test::ms_make_key();
    cc_sign(c.cred, other);
    const auto r = verify(TableCheck::hash);
    CHECK_FALSE(r.signature_ok);
    CHECK(cc_has(r.problems, "credential signature"));
  }
  SUBCASE("no trusted key configured")
  {
    const auto r =
        verify_credential(c.cred, planning, {}, "", TableCheck::hash);
    CHECK(cc_has(r.problems, "no trusted case key"));
  }
  SUBCASE("tampered credential: signature fails")
  {
    auto text = cc_read(c.cred);
    text.replace(text.find("tester"), 6, "forger");
    cc_write(c.cred, text);
    CHECK(cc_has(verify(TableCheck::hash).problems, "credential signature"));
  }
  SUBCASE("tampered planning JSON: caught in every tier")
  {
    cc_write(c.json, std::string {cc_case_json} + " ");
    CHECK(cc_has(verify(TableCheck::skip).problems, "case.json was modified"));
  }
  SUBCASE("tampered table: full tier catches, light skips, manifest defers")
  {
    cc_write(c.table, "stage,block,uid,value\n1,1,1,51\n");
    const auto full = verify(TableCheck::hash);
    CHECK(cc_has(full.problems, "input/Demand/lmax.csv was modified"));
    const auto light = verify(TableCheck::skip);
    CHECK(light.trusted());
    CHECK(light.tables_skipped == 1);
    CHECK(light.files_verified == 1);
    auto deferred = verify(TableCheck::manifest);
    CHECK(deferred.trusted());
    CHECK(deferred.tables_deferred == 1);

    const auto table_sha = sha256_file_hex(c.table).value_or("");
    const ManifestEntry read {
        .role = "input_table",
        .path = c.table.string(),
        .abs_path = fs::absolute(c.table).lexically_normal().string(),
        .sha256 = table_sha,
    };
    const auto probs = check_against_manifest(deferred, {read});
    CHECK(cc_has(probs, "lmax.csv was modified"));
  }
  SUBCASE("table not read: note")
  {
    auto deferred = verify(TableCheck::manifest);
    CHECK(check_against_manifest(deferred, {}).empty());
    CHECK(cc_has(deferred.notes, "not read"));
  }
  SUBCASE("missing table")
  {
    fs::remove(c.table);
    CHECK(cc_has(verify(TableCheck::hash).problems, "missing"));
  }
  SUBCASE("planning file not certified")
  {
    const auto other = c.dir / "other.json";
    cc_write(other, cc_case_json);
    const auto r =
        verify_credential(c.cred, {other}, cc_keys(keys), "", TableCheck::skip);
    CHECK(cc_has(r.problems, "other.json is not certified"));
  }
  SUBCASE("no credential")
  {
    fs::remove(c.cred);
    const auto r = verify(TableCheck::hash);
    CHECK_FALSE(r.has_credential);
    CHECK(r.signature_state() == "no-credential");
    CHECK(cc_has(r.problems, "no case credential"));
  }
}

TEST_CASE("case credential: expiry")  // NOLINT
{
  const auto c =
      cc_make_case("cred_expiry", R"(, "expires_at": "2026-06-01T00:00:00Z")");
  const auto r = verify_credential(
      c.cred, {c.json}, {}, "2026-12-01T00:00:00Z", TableCheck::skip);
  CHECK(cc_has(r.problems, "expired at 2026-06-01"));
  const auto ok = verify_credential(
      c.cred, {c.json}, {}, "2026-01-01T00:00:00Z", TableCheck::skip);
  CHECK_FALSE(cc_has(ok.problems, "expired"));
}

TEST_CASE("case credential: guard off / warn / strict")  // NOLINT
{
  const auto c = cc_make_case("cred_guard");
  const auto keys = cc_trust(c.dir);
  auto& guard = CaseCredentialGuard::instance();
  const std::vector<std::string> files {c.json.string()};

  SUBCASE("off: nothing checked")
  {
    auto a = guard.activate(VerifyMode::off,
                            files,
                            "",
                            keys.trust.string(),
                            /*manifest_on=*/false,
                            /*full=*/true);
    CHECK(a.has_value());
    CHECK_FALSE(guard.active());
    CHECK(guard.manifest_json().empty());
  }
  SUBCASE("warn: unsigned case logged, continues")
  {
    auto a = guard.activate(VerifyMode::warn,
                            files,
                            "",
                            keys.trust.string(),
                            /*manifest_on=*/false,
                            /*full=*/true);
    CHECK(a.has_value());
    CHECK(guard.active());
    CHECK(guard.credential_id() == sha256_hex(cc_read(c.cred)));
    CHECK(guard.manifest_json().contains(R"("result": "violated")"));
  }
  SUBCASE("strict: unsigned refused")
  {
    auto a = guard.activate(VerifyMode::strict,
                            files,
                            "",
                            keys.trust.string(),
                            /*manifest_on=*/false,
                            /*full=*/true);
    REQUIRE_FALSE(a.has_value());
    CHECK(a.error().starts_with("Invalid case credential"));
    CHECK(a.error().contains("unsigned"));
  }
  SUBCASE("strict: signed and intact passes")
  {
    cc_sign(c.cred, keys.key);
    auto a = guard.activate(VerifyMode::strict,
                            files,
                            "",
                            keys.trust.string(),
                            /*manifest_on=*/false,
                            /*full=*/true);
    REQUIRE_MESSAGE(a.has_value(), a.error_or(""));
    CHECK(a->required_fingerprint_level == 0);
    CHECK(guard.manifest_json().contains(R"("result": "pass")"));
    CHECK(guard.manifest_json().contains(R"("tables": "hashed")"));
  }
  SUBCASE("strict: no credential refused, warn accepts")
  {
    fs::remove(c.cred);
    CHECK_FALSE(
        guard
            .activate(
                VerifyMode::strict, files, "", keys.trust.string(), false, true)
            .has_value());
    CHECK(guard
              .activate(
                  VerifyMode::warn, files, "", keys.trust.string(), false, true)
              .has_value());
  }
  SUBCASE("explicit credential path")
  {
    const auto moved = c.dir / "elsewhere.cred.json";
    fs::rename(c.cred, moved);
    cc_sign(moved, keys.key);
    auto a = guard.activate(VerifyMode::strict,
                            files,
                            moved.string(),
                            keys.trust.string(),
                            /*manifest_on=*/false,
                            /*full=*/true);
    CHECK_MESSAGE(a.has_value(), a.error_or(""));
  }
  SUBCASE("manifest tier: read tables compared, uncertified reads flagged")
  {
    cc_sign(c.cred, keys.key);
    REQUIRE(guard
                .activate(VerifyMode::strict,
                          files,
                          "",
                          keys.trust.string(),
                          /*manifest_on=*/true,
                          false)
                .has_value());
    const ManifestEntry good {
        .role = "input_table",
        .path = c.table.string(),
        .abs_path = fs::absolute(c.table).lexically_normal().string(),
        .sha256 = sha256_file_hex(c.table).value_or(""),
    };
    CHECK(guard.check_pre_solve({good}).has_value());
    const ManifestEntry stray {
        .role = "input_table",
        .path = "stray.csv",
        .abs_path = (c.dir / "stray.csv").string(),
        .sha256 = std::string(64, 'a'),
    };
    auto r = guard.check_pre_solve({good, stray});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("no case credential certifies it"));
  }
  SUBCASE("options hash")
  {
    const auto pinned = cc_make_case(
        "cred_guard_opts",
        std::format(R"(, "case": {{"model_options_sha256": "{}"}})",
                    std::string(64, 'b')));
    REQUIRE(guard
                .activate(VerifyMode::strict,
                          {pinned.json.string()},
                          "",
                          keys.trust.string(),
                          /*manifest_on=*/false,
                          /*full=*/false)
                .error()
                .contains("unsigned"));
    cc_sign(pinned.cred, keys.key);
    REQUIRE(guard
                .activate(VerifyMode::strict,
                          {pinned.json.string()},
                          "",
                          keys.trust.string(),
                          /*manifest_on=*/false,
                          /*full=*/false)
                .has_value());
    CHECK(guard.check_options(std::string(64, 'b')).has_value());
    auto bad = guard.check_options(std::string(64, 'c'));
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().contains("model options hash"));
  }
  guard.reset();
}

TEST_CASE("case credential: allowed cut files")  // NOLINT
{
  const auto good = std::string(64, '1');
  const auto bad = std::string(64, '2');
  const auto c = cc_make_case(
      "cred_cuts",
      std::format(R"(, "cuts": [{{"cut_manifest_id": "", "payload_sha256":
          "{}", "path": "cuts.csv"}}])",
                  good));
  const auto keys = cc_trust(c.dir);
  cc_sign(c.cred, keys.key);
  auto& guard = CaseCredentialGuard::instance();
  for (const auto mode : {VerifyMode::warn, VerifyMode::strict}) {
    CAPTURE(cuts::cut_verify_mode_name(mode));
    REQUIRE(
        guard
            .activate(
                mode, {c.json.string()}, "", keys.trust.string(), false, false)
            .has_value());
    CHECK(guard.check_cut("cuts.csv", "", good).has_value());
    const auto r = guard.check_cut("other.csv", "", bad);
    CHECK(r.has_value() == (mode == VerifyMode::warn));
    CHECK(guard.manifest_json().contains("not one the case credential allows"));
  }
  SUBCASE("no list: no restriction")
  {
    const auto open = cc_make_case("cred_cuts_open");
    cc_sign(open.cred, keys.key);
    REQUIRE(guard
                .activate(VerifyMode::strict,
                          {open.json.string()},
                          "",
                          keys.trust.string(),
                          /*manifest_on=*/false,
                          /*full=*/false)
                .has_value());
    CHECK(guard.check_cut("any.csv", "", bad).has_value());
  }
  guard.reset();
  CHECK(guard.check_cut("x", "", bad).has_value());
}

TEST_CASE("case credential: LP fingerprint comparison")  // NOLINT
{
  // Hand-built fingerprints: two classes, two generators.
  const auto make_fp = [](std::string_view g2_digest)
  {
    LpFingerprint fp;
    fp.level = 2;
    fp.structural_hash = std::string(64, 's');
    FingerprintClassDigest gen {
        .class_name = "Generator",
        .exact = {},
        .rounded = {},
        .elements = {},
    };
    gen.elements = {
        {
            .uid = 1,
            .cols = 0,
            .rows = 0,
            .exact = std::string(64, '1'),
            .rounded = {},
        },
        {
            .uid = 2,
            .cols = 0,
            .rows = 0,
            .exact = std::string {g2_digest},
            .rounded = {},
        },
    };
    gen.exact = sha256_hex(std::format(
        "1:{}\n2:{}\n", gen.elements[0].exact, gen.elements[1].exact));
    FingerprintClassDigest bus {
        .class_name = "Bus",
        .exact = std::string(64, 'b'),
        .rounded = {},
        .elements = {},
    };
    fp.value_classes = {bus, gen};
    fp.values_exact =
        sha256_hex(std::format("Bus:{}\nGenerator:{}\n", bus.exact, gen.exact));
    return fp;
  };
  const auto ref = make_fp(std::string(64, '2'));
  const auto base = test::unique_test_dir("cred_fp");
  // Reference fingerprint file with the element digests.
  write_lp_fingerprint(ref, (base / "ref_fp.json").string(), 1, 1);

  const auto cell_json = [&](const LpFingerprint& fp)
  {
    return std::format(
        R"(, "lp_fingerprint": {{"level": 2, "cells": [{{"scene_uid": 1,
        "phase_uid": 1, "structural": "{}", "values_exact": "{}",
        "classes": {{"Bus": "{}", "Generator": "{}"}},
        "reference": "fingerprints/ref_fp.json"}}]}})",
        fp.structural_hash,
        fp.values_exact,
        fp.value_classes[0].exact,
        fp.value_classes[1].exact);
  };
  const auto c = cc_make_case("cred_fp_case", cell_json(ref));
  // The reference sits below the case dir, where gtopt_check_fingerprint
  // writes it (a `..` reference is refused).
  fs::create_directories(c.dir / "fingerprints");
  fs::copy_file(base / "ref_fp.json",
                c.dir / "fingerprints" / "ref_fp.json",
                fs::copy_options::overwrite_existing);
  const auto keys = cc_trust(c.dir);
  cc_sign(c.cred, keys.key);
  auto& guard = CaseCredentialGuard::instance();

  for (const auto mode : {VerifyMode::warn, VerifyMode::strict}) {
    CAPTURE(cuts::cut_verify_mode_name(mode));
    auto a = guard.activate(mode,
                            {c.json.string()},
                            "",
                            keys.trust.string(),
                            /*manifest_on=*/false,
                            /*full=*/false);
    REQUIRE_MESSAGE(a.has_value(), a.error_or(""));
    CHECK(a->required_fingerprint_level == 2);
    CHECK(guard.pins_fingerprint());

    // identical: pass
    CHECK(guard
              .check_fingerprints(
                  {{.scene_uid = 1, .phase_uid = 1, .fingerprint = &ref}})
              .has_value());

    // same structure, one value changed: names the element
    const auto tampered = make_fp(std::string(64, '9'));
    auto r = guard.check_fingerprints(
        {{.scene_uid = 1, .phase_uid = 1, .fingerprint = &tampered}});
    CHECK(r.has_value() == (mode == VerifyMode::warn));
    CHECK(guard.manifest_json().contains("CHANGED Generator uid=2"));
    CHECK_FALSE(guard.manifest_json().contains("CHANGED Bus"));

    // added element (same structure template)
    auto added = make_fp(std::string(64, '2'));
    added.value_classes[1].elements.push_back({
        .uid = 3,
        .cols = 0,
        .rows = 0,
        .exact = std::string(64, '3'),
        .rounded = {},
    });
    added.value_classes[1].exact = std::string(64, 'x');
    added.values_exact = std::string(64, 'y');
    CHECK(guard
              .check_fingerprints(
                  {{.scene_uid = 1, .phase_uid = 1, .fingerprint = &added}})
              .has_value()
          == (mode == VerifyMode::warn));
    CHECK(guard.manifest_json().contains("ADDED Generator uid=3"));

    // structure changed
    auto restructured = ref;
    restructured.structural_hash = std::string(64, 't');
    CHECK(guard
              .check_fingerprints({{.scene_uid = 1,
                                    .phase_uid = 1,
                                    .fingerprint = &restructured}})
              .has_value()
          == (mode == VerifyMode::warn));
    CHECK(guard.manifest_json().contains("structure changed"));

    // cell not built: a note, never a failure
    CHECK(guard.check_fingerprints({}).has_value());
  }
  guard.reset();
}

TEST_CASE("case credential: security tier resolver")  // NOLINT
{
  {
    const test::config::ScopedEnv env(
        std::string {k_security_checks_env}.c_str(), std::string {"full"});
    CHECK(security_checks_full());
  }
  {
    const test::config::ScopedEnv env(
        std::string {k_security_checks_env}.c_str(), std::string {"light"});
    CHECK_FALSE(security_checks_full());
  }
  {
    // auto: gtoptTests runs from the build tree
    const test::config::ScopedEnv env(
        std::string {k_security_checks_env}.c_str(), std::string {"auto"});
    CHECK_FALSE(security_checks_full());
  }
  CHECK(resolve_trust_dir("/x") == "/x");
  {
    const test::config::ScopedEnv env(std::string {trust_dir_env}.c_str(),
                                      std::string {"/from/env"});
    CHECK(resolve_trust_dir("") == "/from/env");
  }
}

TEST_CASE("case credential: reads are confined, regular and capped")  // NOLINT
{
  const auto c = cc_make_case("cred_reads");
  const auto verify = [&](const fs::path& cred)
  {
    return verify_credential(
        cred, {c.json}, {}, "2026-12-23T00:00:00Z", TableCheck::hash, {});
  };

  SUBCASE("control: the case's own credential is read")
  {
    CHECK(verify(c.cred).credential.has_value());
  }
#ifndef _WIN32
  SUBCASE("a device is refused before it is read")
  {
    const auto r = verify("/dev/zero");
    CHECK_FALSE(r.credential.has_value());
    CHECK(r.has_credential);  // refused, not "hand-written case"
    CHECK(cc_has(r.problems, "not a regular file"));
  }
  SUBCASE("a device as signature or as certified table is refused")
  {
    fs::create_symlink("/dev/zero", c.cred.string() + ".minisig");
    fs::remove(c.table);
    fs::create_symlink("/dev/zero", c.table);
    const auto r = verify(c.cred);
    CHECK(cc_has(r.problems, "credential signature: "));
    CHECK(cc_has(r.problems, "certified file: "));
  }
#endif
  SUBCASE("over the size cap")
  {
    // A sparse file one byte over the limit.
    const auto big = c.dir / "big.cred.json";
    cc_write(big, "{}");
    fs::resize_file(big, credential_max_bytes + 1);
    CHECK(cc_has(verify(big).problems, "larger than the"));
  }
  SUBCASE("outside the sandbox")
  {
    const auto other = cc_make_case("cred_reads_outside");
    const auto installed =
        install_path_sandbox(PathSandboxConfig {.root = c.dir});
    REQUIRE(installed.has_value());
    const auto outside = verify(other.cred);
    const auto inside = verify(c.cred);
    clear_path_sandbox();
    CHECK_FALSE(outside.credential.has_value());
    CHECK(cc_has(outside.problems, "case credential: "));
    CHECK(inside.credential.has_value());
  }
}

TEST_CASE("case credential: a case cannot bring its own trust dir")  // NOLINT
{
  // The case ships a public key, signs its credential with it and names the
  // key directory in its own JSON.
  const auto c = cc_make_case("cred_own_trust");
  const auto keys = cc_trust(c.dir);
  std::string json {cc_case_json};
  const std::string head = R"("options": {)";
  json.insert(
      json.find(head) + head.size(),
      std::format(R"("integrity_options": {{"case_trust_dir": "{}"}}, )",
                  keys.trust.generic_string()));
  cc_write(c.json, json);
  cc_write(c.cred,
           cc_credential(
               c.dir,
               {
                   {.role = "planning_json", .path = "case.json"},
                   {.role = "input_table", .path = "input/Demand/lmax.csv"},
               },
               {}));
  cc_sign(c.cred, keys.key);
  const auto empty = c.dir / "operator_keys";
  fs::create_directories(empty);
  ::chmod(empty.c_str(), 0755);

  const auto run = [&](const fs::path& operator_dir)
  {
    const test::config::ScopedEnv env(std::string {trust_dir_env}.c_str(),
                                      operator_dir.string());
    return gtopt_main(MainOptions {
        .planning_files = {c.json.string()},
        .input_verify = "strict",
        .set_options = {"output_directory=" + (c.dir / "out").string()},
    });
  };
  // Operator trusts no key: refused, exit code 2.
  const auto refused = run(empty);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().contains("no trusted case key"));
  CHECK(classify_error_exit_code(refused.error()) == 2);
  // The same case passes once the operator trusts the key.
  const auto accepted = run(keys.trust);
  REQUIRE_MESSAGE(accepted.has_value(), accepted.error_or(""));
  CHECK(*accepted == 0);
}

TEST_CASE("case credential: gtopt_main end to end")  // NOLINT
{
  const auto c = cc_make_case("cred_e2e");
  const auto keys = cc_trust(c.dir);
  const auto out = c.dir / "out";
  const auto run =
      [&](std::string_view mode, std::vector<std::string> extra = {})
  {
    MainOptions opts {
        .planning_files = {c.json.string()},
        .set_options = {"output_directory=" + out.string(),
                        "integrity_options.case_trust_dir="
                            + keys.trust.string()},
    };
    for (auto& e : extra) {
      opts.set_options.push_back(std::move(e));
    }
    opts.input_verify = std::string {mode};
    return gtopt_main(opts);
  };
  const test::config::ScopedEnv full(
      std::string {k_security_checks_env}.c_str(), std::string {"full"});

  SUBCASE("strict, signed, intact: solves")
  {
    cc_sign(c.cred, keys.key);
    const auto rc = run("strict");
    REQUIRE_MESSAGE(rc.has_value(), rc.error_or(""));
    CHECK(*rc == 0);
  }
  SUBCASE("strict, tampered table (full tier): refused, exit code 2")
  {
    cc_sign(c.cred, keys.key);
    cc_write(c.table, "stage,block,uid,value\n1,1,1,60\n");
    const auto rc = run("strict");
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().contains("lmax.csv was modified"));
    CHECK(classify_error_exit_code(rc.error()) == 2);
    CHECK_FALSE(fs::exists(out / "solution.csv"));
  }
  SUBCASE("warn, tampered table: solves with a warning")
  {
    cc_sign(c.cred, keys.key);
    cc_write(c.table, "stage,block,uid,value\n1,1,1,60\n");
    const auto rc = run("warn");
    REQUIRE_MESSAGE(rc.has_value(), rc.error_or(""));
    CHECK(*rc == 0);
  }
  SUBCASE("strict, tampered table, manifest on: refused before the solve")
  {
    cc_sign(c.cred, keys.key);
    cc_write(c.table, "stage,block,uid,value\n1,1,1,60\n");
    const auto rc = run("strict", {"integrity_options.manifest=true"});
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().contains("lmax.csv was modified"));
    const auto m = cc_read(out / RunManifest::file_name);
    CHECK(m.contains(R"("status": "case_credential_violation")"));
    CHECK(m.contains(R"("case_credential_id": ")"));
  }
  SUBCASE("light tier: tampered table not hashed")
  {
    const test::config::ScopedEnv light(
        std::string {k_security_checks_env}.c_str(), std::string {"light"});
    cc_sign(c.cred, keys.key);
    cc_write(c.table, "stage,block,uid,value\n1,1,1,60\n");
    const auto rc = run("strict");
    REQUIRE_MESSAGE(rc.has_value(), rc.error_or(""));
  }
  SUBCASE("off: unsigned and tampered accepted")
  {
    cc_write(c.table, "stage,block,uid,value\n1,1,1,60\n");
    CHECK(run("off").has_value());
  }
  SUBCASE("invalid mode")
  {
    const auto rc = run("paranoid");
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().contains("input_verify"));
  }
  SUBCASE("manifest records the credential")
  {
    cc_sign(c.cred, keys.key);
    const auto rc = run("warn", {"integrity_options.manifest=true"});
    REQUIRE_MESSAGE(rc.has_value(), rc.error_or(""));
    const auto m = cc_read(out / RunManifest::file_name);
    CHECK(m.contains(std::format(R"("case_credential_id": "{}")",
                                 sha256_hex(cc_read(c.cred)))));
    CHECK(m.contains(R"("tables": "manifest")"));
    CHECK(m.contains(R"("result": "pass")"));
  }
  SUBCASE(
      "pinned fingerprint + fingerprint_level 0 under strict: config "
      "error")
  {
    cc_write(c.cred,
             cc_credential(
                 c.dir,
                 {{.role = "planning_json", .path = "case.json"},
                  {.role = "input_table", .path = "input/Demand/lmax.csv"}},
                 // no scene_array / phase_array: the one cell is the
                 // default scene 0 / phase 0 (simulation_lp.cpp)
                 std::format(
                     R"(, "lp_fingerprint": {{"level": 2, "cells": [{{
                     "scene_uid": 0, "phase_uid": 0, "values_exact": "{}"}}]}})",
                     std::string(64, 'e'))));
    cc_sign(c.cred, keys.key);
    const auto rc = run("strict", {"integrity_options.fingerprint_level=0"});
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().contains("fingerprint_level = 0"));
    // Without the explicit 0 the level is raised and the bogus root fails.
    const auto rc2 = run("strict");
    REQUIRE_FALSE(rc2.has_value());
    CHECK(rc2.error().contains("LP fingerprint scene"));
  }
  case_cred::CaseCredentialGuard::instance().reset();
}

TEST_CASE("case credential: pinned LP fingerprint on a real case")  // NOLINT
{
  // Two stages in two SDDP phases = two pinned cells (an empty
  // phase_array would be one default phase holding both stages).
  constexpr std::string_view sddp_json = R"({
    "options": {"output_compression": "uncompressed", "input_format": "csv",
                "input_directory": "input", "method": "sddp"},
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                      {"uid": 2, "first_block": 1, "count_block": 1}],
      "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 1},
                      {"uid": 2, "first_stage": 1, "count_stage": 1}],
      "scenario_array": [{"uid": 1}]
    },
    "system": {
      "name": "cred_fp_case",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0},
        {"uid": 2, "name": "g2", "bus": 1, "gcost": 20.0, "capacity": 200.0}
      ],
      "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": "lmax"}]
    }
  })";
  const auto dir = test::unique_test_dir("cred_fp_real");
  const auto json = dir / "case.json";
  const auto table = dir / "input" / "Demand" / "lmax.csv";
  cc_write(json, sddp_json);
  cc_write(table, "stage,block,uid,value\n1,1,1,50\n2,2,1,40\n");
  const auto keys = cc_trust(dir);
  const auto out = dir / "out";
  const test::config::ScopedEnv light(
      std::string {k_security_checks_env}.c_str(), std::string {"light"});

  const auto run = [&](std::string_view mode,
                       std::vector<std::string> extra = {},
                       bool lp_only = false)
  {
    MainOptions opts {
        .planning_files = {json.string()},
        .set_options = {"output_directory=" + out.string(),
                        "integrity_options.case_trust_dir="
                            + keys.trust.string()},
    };
    for (auto& e : extra) {
      opts.set_options.push_back(std::move(e));
    }
    opts.input_verify = std::string {mode};
    if (lp_only) {
      opts.lp_only = true;
    }
    return gtopt_main(opts);
  };

  // ── 1. reference: an LP-build-only run writes the fingerprints ──────
  const auto ref_rc =
      run("off", {"integrity_options.fingerprint_level=2"}, /*lp_only=*/true);
  REQUIRE_MESSAGE(ref_rc.has_value(), ref_rc.error_or(""));
  std::string cells;
  int n_cells = 0;
  fs::create_directories(dir / "fingerprints");
  for (const auto& e : fs::directory_iterator(out)) {
    const auto name = e.path().filename().string();
    if (!name.starts_with("lp_fingerprint_")) {
      continue;
    }
    fs::copy_file(e.path(),
                  dir / "fingerprints" / name,
                  fs::copy_options::overwrite_existing);
    auto cell = cell_from_fingerprint_file(e.path());
    REQUIRE_MESSAGE(cell.has_value(), cell.error_or(""));
    std::string classes;
    for (const auto& [k, v] : cell->classes) {
      classes +=
          std::format(R"({}"{}": "{}")", classes.empty() ? "" : ", ", k, v);
    }
    cells += std::format(
        R"({}{{"scene_uid": {}, "phase_uid": {}, "structural": "{}",
        "values_exact": "{}", "classes": {{{}}},
        "reference": "fingerprints/{}"}})",
        cells.empty() ? "" : ", ",
        cell->scene_uid,
        cell->phase_uid,
        cell->structural,
        cell->values_exact,
        classes,
        name);
    ++n_cells;
  }
  CHECK(n_cells == 2);
  cc_write(
      dir / credential_file_name,
      cc_credential(dir,
                    {{.role = "planning_json", .path = "case.json"},
                     {.role = "input_table", .path = "input/Demand/lmax.csv"}},
                    std::format(R"(, "lp_fingerprint": {{"level": 2, "cells":
                   [{}]}})",
                                cells)));
  cc_sign(dir / credential_file_name, keys.key);

  SUBCASE("unchanged: solves under strict")
  {
    const auto rc = run("strict");
    REQUIRE_MESSAGE(rc.has_value(), rc.error_or(""));
    CHECK(*rc == 0);
  }
  SUBCASE("scale_objective changed: not flagged (physical values)")
  {
    const auto rc = run("strict", {"model_options.scale_objective=10"});
    REQUIRE_MESSAGE(rc.has_value(), rc.error_or(""));
  }
  SUBCASE("table value changed, same structure: names the element")
  {
    // light tier: the table hash is not checked, the fingerprint is.
    cc_write(table, "stage,block,uid,value\n1,1,1,55\n2,2,1,40\n");
    const auto rc = run("strict");
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().contains("LP fingerprint scene"));
    CHECK(rc.error().contains("Demand uid=1"));
    CHECK_FALSE(rc.error().contains("Generator"));
  }
  SUBCASE("warn: logged, solves")
  {
    cc_write(table, "stage,block,uid,value\n1,1,1,55\n2,2,1,40\n");
    const auto rc = run("warn");
    REQUIRE_MESSAGE(rc.has_value(), rc.error_or(""));
  }
  case_cred::CaseCredentialGuard::instance().reset();
}
