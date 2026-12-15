// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_output_cert.cpp
 * @brief     Opt-in output certificate: activation rule, minisign signing,
 *            streaming hashes, light vs full tier, input-credential link,
 *            tamper detection, gtopt_main end to end
 * @date      2026-12-01
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <arrow/io/file.h>
#include <doctest/doctest.h>
#include <gtopt/attestation.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/integrity_options.hpp>
#include <gtopt/minisign.hpp>
#include <gtopt/output_cert.hpp>
#include <gtopt/sha256.hpp>

#include "config_test_helpers.hpp"
#include "minisign_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;
using namespace gtopt::output_cert;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string oc_read(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void oc_write(const fs::path& p, std::string_view text)
{
  fs::create_directories(p.parent_path());
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

/// Unencrypted minisign secret key text of a test key.
[[nodiscard]] std::string oc_secret_text(const test::MsTestKey& k)
{
  std::vector<unsigned char> raw {'E', 'd', 0, 0, 'B', '2'};
  raw.resize(raw.size() + 32 + 8 + 8, 0);
  raw.insert(raw.end(), k.key_id.begin(), k.key_id.end());
  raw.insert(raw.end(), k.sk.begin(), k.sk.end());
  std::vector<unsigned char> chk_in {'E', 'd'};
  chk_in.insert(chk_in.end(), k.key_id.begin(), k.key_id.end());
  chk_in.insert(chk_in.end(), k.sk.begin(), k.sk.end());
  std::array<unsigned char, 32> chk {};
  ::crypto_generichash(
      chk.data(), chk.size(), chk_in.data(), chk_in.size(), nullptr, 0);
  raw.insert(raw.end(), chk.begin(), chk.end());
  return "untrusted comment: test secret key\n" + test::ms_b64(raw) + "\n";
}

constexpr std::string_view oc_case_json = R"({
    "options": {"output_compression": "uncompressed", "output_format": "csv"},
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1}]
    },
    "system": {
      "name": "cert_case",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
      ],
      "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}]
    }
  })";

}  // namespace

TEST_CASE("output cert: activation rule")  // NOLINT
{
  IntegrityOptions o;
  CHECK_FALSE(resolve_output_cert(o));  // off by default
  o.manifest = true;
  CHECK(resolve_output_cert(o));  // implied by the manifest
  o.output_cert = "off";
  CHECK_FALSE(resolve_output_cert(o));  // explicit off wins
  IntegrityOptions s;
  s.input_verify = "strict";
  CHECK(resolve_output_cert(s));
  s.input_verify = "warn";
  CHECK_FALSE(resolve_output_cert(s));
  s.output_cert = "on";
  CHECK(resolve_output_cert(s));
}

TEST_CASE("output cert: minisign signing round trip")  // NOLINT
{
  const auto k = test::ms_make_key();
  const auto sk = parse_minisign_secret_key(oc_secret_text(k));
  REQUIRE_MESSAGE(sk.has_value(), sk.error_or(""));
  CHECK(sk->key_id_hex() == minisign_key_id_hex(k.key_id));
  const auto pubs = parse_minisign_public_keys(sk->public_key_text());
  REQUIRE(pubs.has_value());
  const auto sig = sign_minisign("hello", *sk, "timestamp:1\tfile:x");
  REQUIRE(sig.has_value());
  const auto parsed = parse_minisign_signature(*sig);
  REQUIRE(parsed.has_value());
  CHECK(parsed->prehashed());
  CHECK(verify_minisign("hello", *parsed, *pubs).has_value());
  CHECK_FALSE(verify_minisign("hellO", *parsed, *pubs).has_value());

  SUBCASE("a multi-line trusted comment is refused")
  {
    // The comment is line 3 of the .minisig: a newline would forge lines.
    for (const auto* const bad : {"a\nb", "a\rb", "x\n"}) {
      const auto r = sign_minisign("hello", *sk, bad);
      REQUIRE_FALSE(r.has_value());
      CHECK(r.error().contains("single line"));
    }
  }

  SUBCASE("wipe() zeroes one copy only")
  {
    // Copies are independent (each also wipes itself when destroyed).
    auto copy = *sk;
    copy.wipe();
    CHECK(std::ranges::all_of(copy.secret_key,
                              [](std::uint8_t b) { return b == 0; }));
    CHECK_FALSE(std::ranges::all_of(sk->secret_key,
                                    [](std::uint8_t b) { return b == 0; }));
  }

  SUBCASE("bad keys")
  {
    CHECK_FALSE(parse_minisign_secret_key("garbage").has_value());
    auto text = oc_secret_text(k);
    // flip a byte of the secret key -> checksum mismatch.  Base64 char
    // 100 encodes raw byte 75, inside the secret key (bytes 62..125);
    // the KDF salt / limits before byte 54 are not covered by the
    // checksum of an unencrypted key, so a flip there is inert.
    auto raw_line = text.substr(text.find('\n') + 1);
    raw_line[100] = raw_line[100] == 'A' ? 'B' : 'A';
    CHECK_FALSE(parse_minisign_secret_key("untrusted comment: x\n" + raw_line)
                    .has_value());
  }
}

TEST_CASE("output cert: streaming hash equals the file hash")  // NOLINT
{
  const auto dir = test::unique_test_dir("oc_stream");
  const auto file = dir / "a.bin";
  auto& reg = OutputHashRegistry::instance();
  reg.reset(/*active=*/true);
  {
    auto raw = arrow::io::FileOutputStream::Open(file.string());
    REQUIRE(raw.ok());
    auto s = hashing_stream(*raw, file);
    REQUIRE(s->Write("abc", 3).ok());
    REQUIRE(s->Write("defg", 4).ok());
    CHECK(s->Tell().ValueOr(0) == 7);
    REQUIRE(s->Close().ok());
    CHECK(s->closed());
  }
  const auto e = reg.entries();
  REQUIRE(e.size() == 1);
  CHECK(e.begin()->second.size == 7);
  CHECK(e.begin()->second.sha256 == sha256_file_hex(file).value_or(""));

  reg.reset(/*active=*/false);
  auto raw = arrow::io::FileOutputStream::Open((dir / "b.bin").string());
  REQUIRE(raw.ok());
  auto same = hashing_stream(*raw, dir / "b.bin");
  CHECK(same.get() == raw->get());  // inactive: not wrapped
}

TEST_CASE("output cert: build ids")  // NOLINT
{
  const auto ids = loaded_build_ids("");
  // Toolchains without --build-id produce none; when present it is hex.
  for (const auto& [path, id] : ids) {
    CHECK_FALSE(path.empty());
    CHECK(id.size() >= 16);
  }
}

TEST_CASE("output cert: live log files are skipped, never hashed")  // NOLINT
{
  const auto out = test::unique_test_dir("oc_live_log");
  const auto logs = out / "logs";
  fs::create_directories(logs);
  {
    std::ofstream(out / "solution.csv") << "scene,phase,status\n1,1,0\n";
    std::ofstream(logs / "gtopt_1.log") << "first line\n";
    std::ofstream(logs / "notes.txt") << "not a log\n";
  }
  OutputHashRegistry::instance().reset(/*active=*/false);
  const RunInfo run {
      .status = "optimal",
      .method = "monolithic",
      .solver_name = {},
      .solver_version = {},
      .options_json = "{}",
      .fingerprints = {},
      .log_directory = logs.string(),
  };
  const auto cert = write_certificate(out, run, /*full=*/true, /*sign_key=*/"");
  REQUIRE_MESSAGE(cert.has_value(), cert.error_or(""));
  const auto doc = oc_read(*cert);
  CHECK(doc.contains(R"("skipped": ["logs/gtopt_1.log"])"));
  const auto sums = oc_read(out / attestation::sums_file_name);
  CHECK_FALSE(sums.contains("gtopt_1.log"));
  CHECK(sums.contains("logs/notes.txt"));
  CHECK(sums.contains("solution.csv"));
}

TEST_CASE("output cert: solution.csv rows are parsed as CSV")  // NOLINT
{
  // A quoted cell with a comma (a version string, a status) stays one
  // field; the old hand split shifted it into the next column.
  const auto out = test::unique_test_dir("oc_solution_csv");
  {
    std::ofstream(out / "solution.csv")
        << "scene,phase,status_name,gtopt_version\r\n"
        << "1,2,optimal,\"1.2.0,dirty \"\"x\"\"\"\r\n";
  }
  OutputHashRegistry::instance().reset(/*active=*/false);
  const RunInfo run {
      .status = "optimal",
      .method = "monolithic",
      .solver_name = {},
      .solver_version = {},
      .options_json = "{}",
      .fingerprints = {},
      .log_directory = {},
  };
  const auto cert = write_certificate(out, run, /*full=*/true, /*sign_key=*/"");
  REQUIRE_MESSAGE(cert.has_value(), cert.error_or(""));
  const auto doc = oc_read(*cert);
  CHECK(doc.contains(R"("phase": "2")"));
  CHECK(doc.contains(R"("status_name": "optimal")"));
  CHECK(doc.contains(R"("gtopt_version": "1.2.0,dirty \"x\"")"));
}

TEST_CASE("output cert: hostile output directory content")  // NOLINT
{
  const auto out = test::unique_test_dir("oc_hostile");
  {
    std::ofstream(out / "solution.csv") << "scene,phase,status\n1,1,0\n";
    // A status string with a comma, a quote and a newline escape: it used
    // to be spliced verbatim (up to the first ',') into the signed JSON.
    std::ofstream(out / "solver_status.json")
        << "{\n  \"status\": \"opt,imal \\\"x\\\"\\n\",\n"
           "  \"iterations\": 12,\n  \"gap\": 1.5e-07,\n"
           "  \"other\": [1, 2]\n}\n";
  }
  // A symlink to a file outside the output directory is not run output.
  const auto outside = test::unique_test_dir("oc_hostile_outside");
  std::ofstream(outside / "secret.txt") << "s";
  // (Windows without the symlink privilege, and Wine, cannot create one:
  // the rest of the case still runs.)
  std::error_code sec;
  fs::create_symlink(outside / "secret.txt", out / "link.txt", sec);
  if (sec) {
    MESSAGE("symlink not available here: " << sec.message());
  }
  // An unreadable sub-directory: the walk skips it instead of throwing.
  fs::create_directories(out / "locked" / "inner");
  std::ofstream(out / "locked" / "inner" / "f.csv") << "a\n";
  fs::permissions(out / "locked", fs::perms::none);

  OutputHashRegistry::instance().reset(/*active=*/false);
  const RunInfo run {
      .status = "optimal",
      .method = "monolithic",
      .solver_name = {},
      .solver_version = {},
      .options_json = "{}",
      .fingerprints = {},
      .log_directory = {},
  };
  const auto cert = write_certificate(out, run, /*full=*/true, /*sign_key=*/"");
  fs::permissions(out / "locked", fs::perms::owner_all);
  REQUIRE_MESSAGE(cert.has_value(), cert.error_or(""));
  const auto doc = oc_read(*cert);
  // Still one valid JSON document, the status re-escaped.
  CHECK(attestation::jcs_canonicalize(doc).has_value());
  CHECK(doc.contains(
      R"("solver_status": {"status": "opt,imal \"x\"\n", "gap": 1.5e-7, )"
      R"("iterations": 12})"));
  const auto sums = oc_read(out / attestation::sums_file_name);
  CHECK(sums.contains("solution.csv"));
  CHECK_FALSE(sums.contains("link.txt"));
  gtopt::test::remove_test_path(out);
  gtopt::test::remove_test_path(outside);
}

TEST_CASE("output cert: gtopt_main end to end")  // NOLINT
{
  const auto dir = test::unique_test_dir("oc_e2e");
  const auto json = dir / "case.json";
  oc_write(json, oc_case_json);
  const auto out = dir / "out";
  const auto key = test::ms_make_key();
  const auto key_file = dir / "out.key";
  oc_write(key_file, oc_secret_text(key));
  const auto run = [&](std::vector<std::string> extra)
  {
    MainOptions opts {
        .planning_files = {json.string()},
        .set_options = {"output_directory=" + out.string()},
    };
    for (auto& e : extra) {
      opts.set_options.push_back(std::move(e));
    }
    return gtopt_main(opts);
  };
  const auto cert = out / file_name;

  SUBCASE("off by default")
  {
    REQUIRE(run({}).has_value());
    CHECK_FALSE(fs::exists(cert));
  }
  SUBCASE("on, unsigned, light tier: says so")
  {
    const test::config::ScopedEnv light("GTOPT_SECURITY_CHECKS",
                                        std::string {"light"});
    REQUIRE(run({"integrity_options.output_cert=on"}).has_value());
    REQUIRE(fs::exists(cert));
    const auto doc = oc_read(cert);
    CHECK(doc.contains(R"("signed": false)"));
    CHECK(doc.contains("unsigned: no output_sign_key"));
    CHECK(doc.contains(R"("tier": "light")"));
    CHECK(doc.contains(R"("hash": "streamed")"));
    CHECK(doc.contains(R"("gtopt_version": ")"));
    CHECK(doc.contains(R"("solution": [{)"));
    CHECK(doc.contains(R"("_type": "https://in-toto.io/Statement/v1")"));
    CHECK(doc.contains(std::format(R"("predicateType": "{}")",
                                   attestation::run_predicate_type)));
    CHECK(doc.contains(R"("options_sha256": ")"));
    CHECK_FALSE(fs::exists(cert.string() + ".minisig"));
    // SHA256SUMS next to it; its SHA-256 is the outputs_digest
    const auto sums = oc_read(out / attestation::sums_file_name);
    CHECK(sums.contains("  solution.csv\n"));
    CHECK(doc.contains(
        std::format(R"("outputs_digest": "{}")", sha256_hex(sums))));
    // every SHA256SUMS line matches the file on disk (sha256sum -c)
    std::istringstream lines(sums);
    std::string line;
    int n = 0;
    while (std::getline(lines, line)) {
      const auto sha = line.substr(0, 64);
      const auto rel = line.substr(66);
      CHECK(sha256_file_hex(out / rel).value_or("") == sha);
      ++n;
    }
    CHECK(n > 0);
  }
  SUBCASE("signed, full tier: verifiable, tamper detected by signature")
  {
    const test::config::ScopedEnv full("GTOPT_SECURITY_CHECKS",
                                       std::string {"full"});
    REQUIRE(run({"integrity_options.output_cert=on",
                 "integrity_options.output_sign_key=" + key_file.string()})
                .has_value());
    const auto doc = oc_read(cert);
    CHECK(doc.contains(R"("signed": true)"));
    CHECK(doc.contains(R"("tier": "full")"));
    CHECK_FALSE(doc.contains(R"("hash": "skipped")"));
    const auto sig =
        parse_minisign_signature(oc_read(cert.string() + ".minisig"));
    REQUIRE(sig.has_value());
    const auto pubs = parse_minisign_public_keys(test::ms_public_key_text(key));
    REQUIRE(pubs.has_value());
    CHECK(verify_minisign(doc, *sig, *pubs).has_value());
    // the certificate carries its own public key (run keys)
    CHECK(doc.contains(
        std::format(R"("key_id": "{}")", minisign_key_id_hex(key.key_id))));
    // SHA256SUMS is signed with the same key (minisign -Vm SHA256SUMS)
    const auto sums = oc_read(out / attestation::sums_file_name);
    const auto sums_sig = parse_minisign_signature(
        oc_read((out / attestation::sums_file_name).string() + ".minisig"));
    REQUIRE(sums_sig.has_value());
    CHECK(verify_minisign(sums, *sums_sig, *pubs).has_value());
    auto tampered = doc;
    tampered.replace(
        tampered.find(R"("tier": "full")"), 14, R"("tier": "fulL")");
    CHECK_FALSE(verify_minisign(tampered, *sig, *pubs).has_value());
    // unknown key
    const auto other = test::ms_make_key();
    const auto other_pub =
        parse_minisign_public_keys(test::ms_public_key_text(other));
    REQUIRE(other_pub.has_value());
    CHECK_FALSE(verify_minisign(doc, *sig, *other_pub).has_value());
  }
  SUBCASE("implied by the manifest; explicit off wins")
  {
    REQUIRE(run({"integrity_options.manifest=true"}).has_value());
    CHECK(fs::exists(cert));
    const auto doc = oc_read(cert);
    CHECK(doc.contains(R"("manifest_inputs_digest": ")"));
    CHECK(doc.contains(R"("role": "planning_json")"));
    gtopt::test::remove_test_path(out);
    REQUIRE(run({"integrity_options.manifest=true",
                 "integrity_options.output_cert=off"})
                .has_value());
    CHECK_FALSE(fs::exists(cert));
  }
  SUBCASE("bad key: certificate not written, run still succeeds")
  {
    oc_write(key_file, "garbage\n");
    const auto rc =
        run({"integrity_options.output_cert=on",
             "integrity_options.output_sign_key=" + key_file.string()});
    REQUIRE(rc.has_value());
    CHECK_FALSE(fs::exists(cert));
  }
  OutputHashRegistry::instance().reset(/*active=*/false);
}

TEST_CASE("attestation: RFC 8785 numbers and canonical JSON")  // NOLINT
{
  using attestation::es_number;
  using attestation::jcs_canonicalize;
  CHECK(es_number(0.0) == "0");
  CHECK(es_number(-0.0) == "0");
  CHECK(es_number(1.0) == "1");
  CHECK(es_number(1000.0) == "1000");
  CHECK(es_number(0.1) == "0.1");
  CHECK(es_number(-4.5) == "-4.5");
  CHECK(es_number(1e21) == "1e+21");
  CHECK(es_number(1e20) == "100000000000000000000");
  CHECK(es_number(1e-7) == "1e-7");
  CHECK(es_number(1e-6) == "0.000001");
  CHECK(es_number(1.5e-7) == "1.5e-7");
  CHECK(es_number(333333333.3333333) == "333333333.3333333");
  CHECK(es_number(5e-324) == "5e-324");
  CHECK(es_number(1.7976931348623157e308) == "1.7976931348623157e+308");
  CHECK(es_number(123456789012345680000.0) == "123456789012345680000");

  // RFC 8785 sec. 3.2.3 member ordering (UTF-16 code units)
  const auto canon = jcs_canonicalize(
      "{ \"\\u20ac\": 1, \"\\ud83d\\ude00\": 2, \"\\ufb33\": 3, "
      "\"1\": [true, false, null, 1.50, \"a\\nb\\u0001\"] }");
  REQUIRE_MESSAGE(canon.has_value(), canon.error_or(""));
  CHECK(*canon
        == "{\"1\":[true,false,null,1.5,\"a\\nb\\u0001\"],"
           "\"\u20ac\":1,\"\U0001F600\":2,\"\uFB33\":3}");
  CHECK_FALSE(jcs_canonicalize("").has_value());
  CHECK_FALSE(jcs_canonicalize("{\"a\": 1, \"a\": 2}").has_value());
  CHECK_FALSE(jcs_canonicalize("{bad").has_value());

  CHECK(attestation::sha256sums_text({{"b", "2"}, {"a", "1"}})
        == "1  a\n2  b\n");
  CHECK(attestation::sums_safe_path("a/b.csv"));
  CHECK_FALSE(attestation::sums_safe_path("../x"));
  CHECK_FALSE(attestation::sums_safe_path("/abs"));
  CHECK_FALSE(attestation::sums_safe_path("a\\b"));
  CHECK_FALSE(attestation::sums_safe_path("a\nb"));
  CHECK_FALSE(attestation::sums_safe_path(""));
}

TEST_CASE(
    "attestation: model options leave out run-environment members")  // NOLINT
{
  using attestation::jcs_canonicalize_without;
  using attestation::jcs_model_options;
  const auto a = jcs_model_options(
      R"({"method": "sddp", "output_directory": "/a/out",
          "input_directory": "in", "output_compression": "zstd",
          "integrity_options": {"output_cert": "on"},
          "solver_options": {"threads": 4, "algorithm": 2},
          "log_directory": "logs", "lp_compression": "lz4"})");
  REQUIRE(a.has_value());
  CHECK(a.value_or("")
        == R"({"method":"sddp","solver_options":{"algorithm":2}})");
  const auto b = jcs_model_options(
      R"({"solver_options": {"algorithm": 2, "threads": 32},
          "method": "sddp", "output_directory": "/elsewhere"})");
  CHECK(a.value_or("x") == b.value_or("y"));
  // A model option still changes the form.
  const auto c = jcs_model_options(
      R"({"method": "monolithic", "solver_options": {"algorithm": 2}})");
  CHECK(a.value_or("x") != c.value_or("x"));
  // Paths are matched from the root object only, never inside arrays or
  // at another depth.
  const std::array<std::string_view, 1> excl {"x.threads"};
  CHECK(
      jcs_canonicalize_without(
          R"({"threads": 1, "x": {"threads": 2, "k": [{"threads": 3}]}})", excl)
          .value_or("")
      == R"({"threads":1,"x":{"k":[{"threads":3}]}})");
  CHECK_FALSE(jcs_canonicalize_without("[1]", excl).has_value());
  CHECK(jcs_canonicalize_without("[1]", {}).value_or("") == "[1]");
}

TEST_CASE("attestation: validity does not depend on the exclusions")  // NOLINT
{
  // A duplicate member used to be detected only among the kept members:
  // `{"x":1,"x":2}` with `x` excluded canonicalised without error, while
  // the plain form failed.  Same for an invalid excluded sub-tree.
  using attestation::jcs_canonicalize;
  using attestation::jcs_canonicalize_without;
  const std::array<std::string_view, 1> excl {"x"};
  CHECK_FALSE(jcs_canonicalize(R"({"x": 1, "x": 2})").has_value());
  const auto dup = jcs_canonicalize_without(R"({"x": 1, "x": 2})", excl);
  REQUIRE_FALSE(dup.has_value());
  CHECK(dup.error().contains("duplicate member 'x'"));
  const auto nested =
      jcs_canonicalize_without(R"({"x": {"a": 1, "a": 2}, "y": 3})", excl);
  REQUIRE_FALSE(nested.has_value());
  CHECK(nested.error().contains("duplicate member 'a'"));
  CHECK(
      jcs_canonicalize_without(R"({"x": {"a": 1}, "y": 3})", excl).value_or("")
      == R"({"y":3})");
}

TEST_CASE("attestation: write_file_atomic")  // NOLINT
{
  const auto dir = test::unique_test_dir("oc_atomic");
  const auto file = dir / "a.json";
  REQUIRE(attestation::write_file_atomic(file, "first").has_value());
  REQUIRE(attestation::write_file_atomic(file, "second!").has_value());
  std::ifstream in(file);
  const std::string got {std::istreambuf_iterator<char> {in}, {}};
  CHECK(got == "second!");
  // Unique temp names, none left behind.
  int entries = 0;
  for ([[maybe_unused]] const auto& e :
       std::filesystem::directory_iterator(dir))
  {
    ++entries;
  }
  CHECK(entries == 1);
  // An unwritable target directory is an error, never a silent success.
  const auto r = attestation::write_file_atomic(dir / "nope" / "b.json", "x");
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().contains("cannot write"));
  gtopt::test::remove_test_path(dir);
}
