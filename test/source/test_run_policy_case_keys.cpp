// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_run_policy_case_keys.cpp
 * @brief     Signed run policy rules for the case credential:
 *            `integrity.min_input_verify` and the pinned
 *            `case_signing_keys` (format, rules, guard facts, gtopt_main)
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/attestation.hpp>
#include <gtopt/case_credential.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/run_policy.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/std_compat.hpp>
#include <sys/stat.h>

#include "config_test_helpers.hpp"
#include "minisign_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string rk_read(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void rk_write(const fs::path& p, std::string_view text)
{
  fs::create_directories(p.parent_path());
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

/// The base64 key line of a test key (the second line of its `.pub`).
[[nodiscard]] std::string rk_key_line(const test::MsTestKey& k)
{
  const auto text = test::ms_public_key_text(k);
  const auto first = text.find('\n') + 1;
  return text.substr(first, text.find('\n', first) - first);
}

[[nodiscard]] RunPolicy rk_parse(std::string_view json)
{
  auto p = parse_run_policy(json);
  REQUIRE_MESSAGE(p.has_value(), p.error_or(""));
  return p.value_or(RunPolicy {});
}

[[nodiscard]] std::string rk_error(std::string_view json)
{
  const auto p = parse_run_policy(json);
  REQUIRE_FALSE(p.has_value());
  return p.error_or("");
}

[[nodiscard]] std::string rk_policy(std::string_view members)
{
  return std::format(
      R"({{"format": "gtopt-policy", "version": 1, "policy_id": "case-keys"{}}})",
      members);
}

[[nodiscard]] bool rk_has(const std::vector<std::string>& v,
                          std::string_view needle)
{
  return std::ranges::any_of(
      v, [&](const std::string& s) { return s.contains(needle); });
}

constexpr std::string_view rk_case_json = R"({
    "options": {"output_compression": "uncompressed"},
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1}]
    },
    "system": {
      "name": "case_keys",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
      ],
      "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}]
    }
  })";

/// A one-file case (`case.json`) with an unsigned credential.
struct RkCase
{
  fs::path dir;
  fs::path json;
  fs::path cred;
};

[[nodiscard]] RkCase rk_make_case(std::string_view tag)
{
  RkCase c;
  c.dir = test::unique_test_dir(tag);
  c.json = c.dir / "case.json";
  c.cred = c.dir / case_cred::credential_file_name;
  rk_write(c.json, rk_case_json);
  const std::vector<case_cred::CredentialFile> inputs {
      {
          .role = "planning_json",
          .path = "case.json",
          .size = fs::file_size(c.json),
          .sha256 = sha256_file_hex(c.json).value_or(""),
      },
  };
  rk_write(c.cred,
           std::format(
               R"({{"_type": "{}", "subject": [{{"name": "case.json", "digest":
  {{"sha256": "{}"}}}}], "predicateType": "{}", "predicate": {{
  "format": "gtopt-case-credential", "format_version": 1,
  "status": "uncertified", "producer": {{"tool": "unit", "version": "1",
  "created_at": "2026-12-02T00:00:00Z", "author": "tester"}},
  "inputs": [{{"path": "case.json", "role": "planning_json", "size": {}}}],
  "inputs_digest": "{}"}}}})",
               attestation::statement_type,
               inputs.front().sha256,
               attestation::credential_predicate_type,
               inputs.front().size,
               case_cred::compute_inputs_digest(inputs)));
  return c;
}

/// Trust dir holding the public keys of @p keys (0755 / 0644).
[[nodiscard]] fs::path rk_trust(const fs::path& base,
                                const std::vector<test::MsTestKey>& keys)
{
  const auto dir = base / "trust";
  fs::create_directories(dir);
  ::chmod(dir.c_str(), 0755);
  for (const auto& [i, k] : gtopt::compat::enumerate(keys)) {
    const auto f = dir / std::format("k{}.pub", i);
    rk_write(f, test::ms_public_key_text(k));
    ::chmod(f.c_str(), 0644);
  }
  return dir;
}

void rk_sign(const fs::path& cred, const test::MsTestKey& key)
{
  rk_write(cred.string() + ".minisig", test::ms_sign(rk_read(cred), key));
}

}  // namespace

TEST_CASE("run policy case keys: document format")  // NOLINT
{
  const auto a = test::ms_make_key();
  const auto b = test::ms_make_key();

  SUBCASE("absent: no rule (old policies unchanged)")
  {
    const auto p = rk_parse(rk_policy(""));
    CHECK_FALSE(p.min_input_verify.has_value());
    CHECK(p.case_signing_keys.empty());
  }
  SUBCASE("round trip of the new members")
  {
    const auto p = rk_parse(rk_policy(std::format(
        R"(, "integrity": {{"min_input_verify": "strict"}},
           "case_signing_keys": ["{}", "{}"])",
        rk_key_line(a),
        rk_key_line(b))));
    CHECK(p.min_input_verify.value_or("") == "strict");
    REQUIRE(p.case_signing_keys.size() == 2);
    // The parsed keys write back the same key lines.
    CHECK(p.case_signing_keys[0].base64() == rk_key_line(a));
    CHECK(p.case_signing_keys[1].base64() == rk_key_line(b));
    CHECK(p.case_signing_keys[0].key_id_hex() == minisign_key_id_hex(a.key_id));
    for (const auto* mode : {"off", "warn", "strict"}) {
      CAPTURE(mode);
      const auto q = rk_parse(rk_policy(
          std::format(R"(, "integrity": {{"min_input_verify": "{}"}})", mode)));
      CHECK(q.min_input_verify.value_or("") == mode);
    }
  }
  SUBCASE("strict parsing of the new members")
  {
    CHECK(rk_error(rk_policy(R"(, "integrity": {"min_input_verify": "hard"})"))
              .contains("integrity.min_input_verify must be"));
    CHECK(rk_error(rk_policy(R"(, "integrity": {"min_input_verify": 2})"))
              .contains("must be a string"));
    CHECK(rk_error(rk_policy(R"(, "case_signing_keys": "RWQ")"))
              .contains("array of minisign public keys"));
    CHECK(rk_error(rk_policy(R"(, "case_signing_keys": [])"))
              .contains("at least one key"));
    CHECK(rk_error(rk_policy(R"(, "case_signing_keys": ["not-a-key"])"))
              .contains("is not a minisign public key"));
    CHECK(rk_error(rk_policy(R"(, "case_signing_keys": [1])"))
              .contains("must be a string"));
    CHECK(rk_error(rk_policy(std::format(R"(, "case_signing_keys": ["{}"])",
                                         "untrusted comment: x")))
              .contains("key line of the .pub file only"));
    CHECK(rk_error(rk_policy(R"(, "case_signing_key": [])"))
              .contains("unknown member 'case_signing_key'"));
  }
}

TEST_CASE("run policy case keys: min_input_verify rule")  // NOLINT
{
  const auto strict =
      rk_parse(rk_policy(R"(, "integrity": {"min_input_verify": "strict"})"));
  const auto warn =
      rk_parse(rk_policy(R"(, "integrity": {"min_input_verify": "warn"})"));
  const auto state = [](std::string mode)
  {
    PolicyRunState s;
    s.input_verify = std::move(mode);
    return s;
  };

  CHECK(evaluate_run_policy(strict, state("strict")).empty());
  const auto v = evaluate_run_policy(strict, state("warn"));
  REQUIRE(v.size() == 1);
  CHECK(v.front().starts_with(
      "integrity.min_input_verify: run policy requires input_verify=strict, "
      "got warn"));
  CHECK(rk_has(evaluate_run_policy(strict, state("off")), "got off"));

  CHECK(evaluate_run_policy(warn, state("warn")).empty());
  CHECK(evaluate_run_policy(warn, state("strict")).empty());
  CHECK(rk_has(evaluate_run_policy(warn, state("off")),
               "requires input_verify=warn or stricter, got off"));
  // An unknown mode never satisfies the rule.
  CHECK_FALSE(evaluate_run_policy(warn, state("paranoid")).empty());
  // Not known at this stage: skipped.
  CHECK(evaluate_run_policy(strict, PolicyRunState {}).empty());
  // No rule: any mode passes.
  CHECK(evaluate_run_policy(rk_parse(rk_policy("")), state("off")).empty());
}

TEST_CASE("run policy case keys: case_signing_keys rule")  // NOLINT
{
  const auto pinned = test::ms_make_key();
  const auto other = test::ms_make_key();
  const auto policy = rk_parse(rk_policy(
      std::format(R"(, "case_signing_keys": ["{}"])", rk_key_line(pinned))));
  const auto with = [](std::vector<PolicyCaseCredential> creds)
  {
    PolicyRunState s;
    s.input_verify = "warn";
    s.case_credentials = std::move(creds);
    return s;
  };
  const PolicyCaseCredential good {
      .path = "/case/gtopt_case.cred.json",
      .signature = "verified",
      .key_id = minisign_key_id_hex(pinned.key_id),
      .signer_public_key = rk_key_line(pinned),
  };

  CHECK(evaluate_run_policy(policy, with({good})).empty());

  auto unpinned = good;
  unpinned.key_id = minisign_key_id_hex(other.key_id);
  unpinned.signer_public_key = rk_key_line(other);
  auto v = evaluate_run_policy(policy, with({good, unpinned}));
  REQUIRE(v.size() == 1);
  CHECK(v.front().contains("does not pin"));
  CHECK(v.front().contains(unpinned.key_id));

  // Same key id, other key bytes: the full key is compared, not the id.
  auto same_id = good;
  same_id.signer_public_key = rk_key_line(other);
  CHECK(rk_has(evaluate_run_policy(policy, with({same_id})), "does not pin"));

  auto unsigned_cred = good;
  unsigned_cred.signature = "unsigned";
  unsigned_cred.key_id.clear();
  unsigned_cred.signer_public_key.clear();
  CHECK(rk_has(evaluate_run_policy(policy, with({unsigned_cred})),
               "is unsigned"));

  auto invalid = good;
  invalid.signature = "invalid";
  invalid.signer_public_key.clear();
  CHECK(
      rk_has(evaluate_run_policy(policy, with({invalid})), "is invalid (key"));

  auto none = good;
  none.signature = "no-credential";
  CHECK(
      rk_has(evaluate_run_policy(policy, with({none})), "no case credential"));

  auto off = with({});
  off.input_verify = "off";
  CHECK(rk_has(evaluate_run_policy(policy, off), "input_verify=off"));

  // Unknown facts are skipped; no rule = anything passes.
  CHECK(evaluate_run_policy(policy, PolicyRunState {}).empty());
  CHECK(evaluate_run_policy(rk_parse(rk_policy("")), with({unpinned})).empty());
}

TEST_CASE(  // NOLINT
    "run policy case keys: pinned key vs a trusted but unpinned key")
{
  const auto c = rk_make_case("rk_guard");
  const auto pinned = test::ms_make_key();
  const auto other = test::ms_make_key();
  // Both keys are in the trust directory: the credential verifies either way.
  const auto trust = rk_trust(c.dir, {pinned, other});
  const auto policy = rk_parse(rk_policy(
      std::format(R"(, "case_signing_keys": ["{}"])", rk_key_line(pinned))));
  auto& guard = case_cred::CaseCredentialGuard::instance();
  const auto facts = [&]
  {
    PolicyRunState s;
    s.input_verify = "strict";
    s.case_credentials = policy_case_credentials();
    return s;
  };

  SUBCASE("signed by the pinned key: accepted")
  {
    rk_sign(c.cred, pinned);
    const auto a = guard.activate(case_cred::VerifyMode::strict,
                                  {c.json.string()},
                                  "",
                                  trust.string(),
                                  /*manifest_on=*/false,
                                  /*full=*/false);
    REQUIRE_MESSAGE(a.has_value(), a.error_or(""));
    const auto reports = guard.reports();
    REQUIRE(reports.size() == 1);
    CHECK(reports.front().signer_public_key == rk_key_line(pinned));
    CHECK(reports.front().to_json().contains(rk_key_line(pinned)));
    CHECK(evaluate_run_policy(policy, facts()).empty());
  }
  SUBCASE("signed by a trusted, unpinned key: refused")
  {
    rk_sign(c.cred, other);
    const auto a = guard.activate(case_cred::VerifyMode::strict,
                                  {c.json.string()},
                                  "",
                                  trust.string(),
                                  /*manifest_on=*/false,
                                  /*full=*/false);
    // The credential itself is trusted ...
    REQUIRE_MESSAGE(a.has_value(), a.error_or(""));
    // ... but the policy refuses its signer.
    const auto v = evaluate_run_policy(policy, facts());
    REQUIRE(v.size() == 1);
    CHECK(v.front().contains("does not pin"));
    CHECK(v.front().contains(minisign_key_id_hex(other.key_id)));
  }
  SUBCASE("guard inactive: no credential facts")
  {
    guard.reset();
    CHECK_FALSE(policy_case_credentials().has_value());
  }
  guard.reset();
}

TEST_CASE(  // NOLINT
    "run policy case keys: gtopt_main enforces input_verify and pinned keys")
{
  if (!test_hooks_enabled()) {
    MESSAGE("GTOPT_TEST_* hooks compiled out: test key override unavailable");
    return;
  }
  const auto c = rk_make_case("rk_e2e");
  const auto pinned = test::ms_make_key();
  const auto other = test::ms_make_key();
  const auto trust = rk_trust(c.dir, {pinned, other});
  const auto out = c.dir / "out";
  const auto approver = test::ms_make_key();
  const auto pub = c.dir / "approver.pub";
  rk_write(pub, test::ms_public_key_text(approver));
  const test::config::ScopedEnv key_env(
      std::string {test_policy_key_env}.c_str(), pub.string());
  const auto policy_file = c.dir / "policy.json";
  const auto sign_policy = [&](std::string_view members)
  {
    const auto text =
        rk_policy(std::format(R"(, "allow_test_hooks": true{})", members));
    rk_write(policy_file, text);
    rk_write(c.dir / "policy.json.minisig", test::ms_sign(text, approver));
  };
  const auto run = [&](std::string_view input_verify)
  {
    MainOptions opts {
        .planning_files = {c.json.string()},
        .set_options = {"output_directory=" + out.string(),
                        "integrity_options.case_trust_dir=" + trust.string()},
    };
    opts.policy_file = policy_file.string();
    opts.input_verify = std::string {input_verify};
    return gtopt_main(opts);
  };
  const auto pin_strict = std::format(
      R"(, "integrity": {{"min_input_verify": "strict"}},
         "case_signing_keys": ["{}"])",
      rk_key_line(pinned));

  SUBCASE("min_input_verify=strict refuses a warn run")
  {
    rk_sign(c.cred, pinned);
    sign_policy(R"(, "integrity": {"min_input_verify": "strict"})");
    const auto rc = run("warn");
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().contains(
        "run policy requires input_verify=strict, got warn"));
    CHECK(rk_read(out / RunManifest::file_name)
              .contains(R"("status": "policy_rejected")"));
  }
  SUBCASE("strict run, signed by the pinned key: solves")
  {
    rk_sign(c.cred, pinned);
    sign_policy(pin_strict);
    const auto rc = run("strict");
    REQUIRE_MESSAGE(rc.has_value(), rc.error_or(""));
    CHECK(*rc == 0);
    const auto m = rk_read(out / RunManifest::file_name);
    CHECK(m.contains(rk_key_line(pinned)));
    CHECK(m.contains(R"("result": "pass")"));
  }
  SUBCASE("signed by a trusted but unpinned key: refused")
  {
    rk_sign(c.cred, other);
    sign_policy(pin_strict);
    const auto rc = run("strict");
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().contains("case_signing_keys"));
    CHECK(rc.error().contains("does not pin"));
  }
  SUBCASE("pinned keys refuse input_verify=off")
  {
    rk_sign(c.cred, pinned);
    sign_policy(
        std::format(R"(, "case_signing_keys": ["{}"])", rk_key_line(pinned)));
    const auto rc = run("off");
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().contains("input_verify=off"));
  }
  SUBCASE("pinned keys refuse an unsigned case under warn")
  {
    sign_policy(
        std::format(R"(, "case_signing_keys": ["{}"])", rk_key_line(pinned)));
    const auto rc = run("warn");
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().contains("is unsigned"));
  }
  SUBCASE("without the new members the old behaviour is unchanged")
  {
    sign_policy("");
    const auto rc = run("warn");  // unsigned case, warn: runs
    REQUIRE_MESSAGE(rc.has_value(), rc.error_or(""));
    CHECK(*rc == 0);
  }
  case_cred::CaseCredentialGuard::instance().reset();
  PolicyGuard::instance().reset();
}
