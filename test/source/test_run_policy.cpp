// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_run_policy.cpp
 * @brief     Signed run policy: trusted keys, format, rules, enforcement
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <type_traits>

#include <doctest/doctest.h>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/integrity_options.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/run_policy.hpp>
#include <gtopt/sha256.hpp>
#include <sys/stat.h>
#include <unistd.h>

#include "config_test_helpers.hpp"
#include "minisign_test_helpers.hpp"
#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string rp_read(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void rp_write(const fs::path& p, std::string_view text)
{
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

[[nodiscard]] fs::path rp_fixture(std::string_view name)
{
  return fs::path {GTOPT_TEST_FIXTURES_DIR} / "minisign" / name;
}

[[nodiscard]] RunPolicy rp_parse(std::string_view json)
{
  auto p = parse_run_policy(json);
  REQUIRE_MESSAGE(p.has_value(), p.error_or(""));
  return p.value_or(RunPolicy {});
}

[[nodiscard]] std::string rp_error(std::string_view json)
{
  const auto p = parse_run_policy(json);
  REQUIRE_FALSE(p.has_value());
  return p.error_or("");
}

[[nodiscard]] std::string rp_hex(char c)
{
  // Not `return {64, c};`: that would be the two-char initializer list.
  std::string out(64, c);
  return out;
}

/// Scoped environment variable (restores the previous value).  The
/// former local guard kept the *name* as a `const char*` taken from a
/// temporary `std::string` (dangling in its destructor); ScopedEnv owns
/// its copy.
using RpScopedEnv = gtopt::test::config::ScopedEnv;

[[nodiscard]] TrustedPolicyKeys rp_trusted(const gtopt::test::MsTestKey& k)
{
  auto keys = parse_minisign_public_keys(gtopt::test::ms_public_key_text(k));
  REQUIRE(keys.has_value());
  return TrustedPolicyKeys {
      .keys = keys.value_or(std::vector<MinisignPublicKey> {}),
      .source = "unit-test",
  };
}

constexpr std::string_view rp_minimal_policy = R"({
  "format": "gtopt-policy", "version": 1, "policy_id": "p1"
})";

constexpr std::string_view rp_case_json = R"({
    "options": {"output_compression": "uncompressed"},
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1}]
    },
    "system": {
      "name": "policy_case",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
      ],
      "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}]
    }
  })";

}  // namespace

namespace
{
/// Routes self_exe_sha256() to a fixed digest for the scope.
struct ScopedSelfExeDigest
{
  explicit ScopedSelfExeDigest(std::string digest)
  {
    set_self_exe_sha256_for_testing(std::move(digest));
  }
  ScopedSelfExeDigest(const ScopedSelfExeDigest&) = delete;
  ScopedSelfExeDigest(ScopedSelfExeDigest&&) = delete;
  auto operator=(const ScopedSelfExeDigest&) -> ScopedSelfExeDigest& = delete;
  auto operator=(ScopedSelfExeDigest&&) -> ScopedSelfExeDigest& = delete;
  ~ScopedSelfExeDigest() { set_self_exe_sha256_for_testing(std::nullopt); }
};
}  // namespace

TEST_CASE("run policy: self_exe_sha256 returns an owned copy")  // NOLINT
{
  static_assert(std::is_same_v<decltype(self_exe_sha256()), std::string>);
  std::string first;
  {
    const ScopedSelfExeDigest seam {std::string(64, 'a')};
    const auto& held = self_exe_sha256();
    first = held;
    // Replacing the test digest must not change (or free) a value the
    // caller already holds.
    set_self_exe_sha256_for_testing(std::string(64, 'b'));
    CHECK(held == std::string(64, 'a'));
    CHECK(self_exe_sha256() == std::string(64, 'b'));
  }
  CHECK(first == std::string(64, 'a'));
}

TEST_CASE("run policy: off by default")  // NOLINT
{
  const IntegrityOptions none {};
  CHECK_FALSE(none.has_policy());
  CHECK_FALSE(none.effective_manifest());

  IntegrityOptions empty_path {};
  empty_path.policy_file = "";
  CHECK_FALSE(empty_path.has_policy());

  IntegrityOptions with {};
  with.policy_file = "policy.json";
  CHECK(with.has_policy());
  CHECK(with.effective_manifest());  // the policy result goes in it

  IntegrityOptions merged {};
  merged.merge(with);
  CHECK(merged.policy_file.value_or("") == "policy.json");

  auto& guard = PolicyGuard::instance();
  guard.reset();
  CHECK_FALSE(guard.active());
  CHECK_FALSE(guard.violated());
  CHECK(guard.manifest_json().empty());
  CHECK(guard.check("activation", PolicyRunState {}).has_value());
  CHECK(guard.check_plugin("/no/such/plugin.so").has_value());
}

TEST_CASE("run policy: document format")  // NOLINT
{
  SUBCASE("the committed fixture parses")
  {
    const auto p = rp_parse(rp_read(rp_fixture("policy.json")));
    CHECK(p.policy_id == "test-fixture-policy");
    CHECK(p.expires_at.value_or("") == "2099-12-31T23:59:59Z");
    CHECK(p.min_fingerprint_level.value_or(-1) == 1);
    CHECK(p.solvers == std::vector<std::string> {"highs", "clp"});
    CHECK(p.options.size() == 2);
    CHECK(p.max_input_files.value_or(0) == 1000);
    CHECK(p.allow_test_hooks);
  }

  SUBCASE("every member")
  {
    const auto json = std::format(
        R"({{"format": "gtopt-policy", "version": 1, "policy_id": "all",
            "description": "d", "expires_at": "2030-01-01T00:00:00Z",
            "integrity": {{"min_fingerprint_level": 3, "deterministic": true}},
            "solvers": ["highs"], "plugin_sha256": ["{0}"],
            "binary_sha256": ["{1}"], "input_sha256": ["{0}", "{1}"],
            "model_input_hash": ["{1}"],
            "options": {{"method": "sddp", "scale_objective": 1000,
                         "use_kirchhoff": false}},
            "limits": {{"max_input_files": 7, "max_input_bytes": 1e9}},
            "allow_test_hooks": false}})",
        rp_hex('a'),
        rp_hex('B'));
    const auto p = rp_parse(json);
    CHECK(p.description == "d");
    CHECK(p.require_deterministic);
    CHECK(p.min_fingerprint_level.value_or(0) == 3);
    // Upper-case hex is normalised.
    CHECK(p.binary_sha256 == std::vector<std::string> {rp_hex('b')});
    CHECK(p.input_sha256.size() == 2);
    CHECK(p.options.size() == 3);
    CHECK(p.max_input_bytes.value_or(0) == doctest::Approx(1e9));
    CHECK_FALSE(p.allow_test_hooks);
  }

  SUBCASE("strict: a typo or a wrong type is an error")
  {
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "input_sha": []})")
              .find("unknown member 'input_sha'")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "policy_id": "y"})")
              .find("duplicate member 'policy_id'")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "other", "version": 1, "policy_id": "x"})")
              .find("format must be")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 2,
                      "policy_id": "x"})")
              .find("unsupported policy version")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1})")
              .find("policy_id")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": ""})")
              .find("policy_id")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "input_sha256": ["abc"]})")
              .find("not a SHA-256")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "solvers": "highs"})")
              .find("array")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "solvers": [1]})")
              .find("string")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "expires_at": "2030-01-01"})")
              .find("expires_at")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "integrity": {"level": 1}})")
              .find("integrity.level")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x",
                      "integrity": {"min_fingerprint_level": 4}})")
              .find("0..3")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x",
                      "integrity": {"deterministic": 1}})")
              .find("true or false")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "limits": {"max_input_files": -1}})")
              .find("non-negative integer")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "limits": {"max_input_files": 1.5}})")
              .find("non-negative integer")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "limits": {"max_input_bytes": -1}})")
              .find(">= 0")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "limits": {"files": 1}})")
              .find("limits.files")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "limits": {"max_input_bytes": "1"}})")
              .find("number")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "options": {"a": {"b": 1}}})")
              .find("string, number or boolean")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "options": {"": 1}})")
              .find("empty key")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "allow_test_hooks": "yes"})")
              .find("true or false")
          != std::string::npos);
    CHECK(rp_error(R"({"format": "gtopt-policy", "version": 1,
                      "policy_id": "x", "integrity": []})")
              .find("JSON object")
          != std::string::npos);
    CHECK(rp_error("[1, 2]").find("JSON object") != std::string::npos);
    CHECK(rp_error("  \n ").find("empty") != std::string::npos);
    CHECK(
        rp_error(std::string {rp_minimal_policy} + " {}").find("trailing data")
        != std::string::npos);
    // Leading / trailing whitespace is fine.
    CHECK(rp_parse("\n  " + std::string {rp_minimal_policy} + "\n\n").policy_id
          == "p1");
    CHECK(rp_error(R"({"format": 1})").find("string") != std::string::npos);
  }
}

TEST_CASE("run policy: rules")  // NOLINT
{
  const auto json = std::format(
      R"({{"format": "gtopt-policy", "version": 1, "policy_id": "rules",
          "expires_at": "2030-01-01T00:00:00Z",
          "integrity": {{"min_fingerprint_level": 2, "deterministic": true}},
          "solvers": ["highs"], "plugin_sha256": ["{0}"],
          "binary_sha256": ["{0}"], "input_sha256": ["{0}"],
          "model_input_hash": ["{0}"],
          "options": {{"method": "sddp", "scale_objective": 1000,
                       "use_kirchhoff": true}},
          "limits": {{"max_input_files": 1, "max_input_bytes": 100}}}})",
      rp_hex('a'));
  const auto policy = rp_parse(json);

  const ManifestEntry good_input {
      .role = "planning_json",
      .path = "case.json",
      .abs_path = "/case.json",
      .size = 10,
      .sha256 = rp_hex('a'),
  };
  const ManifestEntry good_plugin {
      .role = "solver_plugin",
      .path = "p.so",
      .abs_path = "/p.so",
      .size = 5,
      .sha256 = rp_hex('a'),
      .process_scope = true,
  };
  const PolicyRunState compliant {
      .now_utc = "2029-06-01T00:00:00Z",
      .options_json =
          R"({"method": "sddp", "scale_objective": 1000.0,
              "use_kirchhoff": true})",
      .fingerprint_level = 2,
      .deterministic = true,
      .solver = "highs",
      .binary_sha256 = rp_hex('a'),
      .model_input_hash = rp_hex('a'),
      .entries = {good_input, good_plugin},
      .test_hook_vars = {},
  };

  const auto violations = [&](const PolicyRunState& s)
  { return evaluate_run_policy(policy, s); };
  const auto has = [](const std::vector<std::string>& v, std::string_view what)
  {
    return std::ranges::any_of(
        v, [&](const std::string& s) { return s.starts_with(what); });
  };

  CHECK(violations(compliant).empty());
  // Unknown facts (not yet known at this stage) are skipped.
  CHECK(violations(PolicyRunState {}).empty());

  auto s = compliant;
  s.now_utc = "2030-01-01T00:00:01Z";
  CHECK(has(violations(s), "expires_at"));

  s = compliant;
  s.test_hook_vars = {"GTOPT_TEST_FORCE_SOS_BAIL"};
  CHECK(has(violations(s), "allow_test_hooks"));

  s = compliant;
  s.fingerprint_level = 1;
  CHECK(has(violations(s), "integrity.min_fingerprint_level"));

  s = compliant;
  s.deterministic = false;
  CHECK(has(violations(s), "integrity.deterministic"));

  s = compliant;
  s.solver = "cplex";
  CHECK(has(violations(s), "solvers"));

  s = compliant;
  s.binary_sha256 = rp_hex('c');
  CHECK(has(violations(s), "binary_sha256"));
  s.binary_sha256 = "";
  CHECK(has(violations(s), "binary_sha256"));

  s = compliant;
  s.model_input_hash = "";
  CHECK(has(violations(s), "model_input_hash"));

  s = compliant;
  s.entries[1].sha256 = rp_hex('d');
  CHECK(has(violations(s), "plugin_sha256"));
  s.entries[1].sha256.clear();
  CHECK(has(violations(s), "plugin_sha256"));

  s = compliant;
  s.entries[0].sha256 = rp_hex('e');
  CHECK(has(violations(s), "input_sha256"));
  s.entries[0].sha256.clear();
  CHECK(has(violations(s), "input_sha256"));

  s = compliant;
  s.entries.push_back(good_input);
  s.entries.back().abs_path = "/other.json";
  CHECK(has(violations(s), "limits.max_input_files"));

  s = compliant;
  s.entries[0].size = 101;
  CHECK(has(violations(s), "limits.max_input_bytes"));

  s = compliant;
  s.options_json = R"({"method": "monolithic", "scale_objective": 1,
                       "use_kirchhoff": false})";
  const auto v = violations(s);
  CHECK(v.size() == 3);
  CHECK(has(v, "options.method: is \"monolithic\""));
  CHECK(has(v, "options.scale_objective"));
  CHECK(has(v, "options.use_kirchhoff"));

  s = compliant;
  s.options_json = R"({"method": 1, "use_kirchhoff": "true"})";
  const auto types = violations(s);
  CHECK(has(types, "options.method"));
  CHECK(has(types, "options.use_kirchhoff"));
  CHECK(has(types, "options.scale_objective: is unset"));

  // Nested keys use dotted paths.
  const auto nested = rp_parse(
      R"({"format": "gtopt-policy", "version": 1, "policy_id": "n",
          "options": {"model_options.demand_fail_cost": 1000}})");
  PolicyRunState ns;
  ns.options_json = R"({"model_options": {"demand_fail_cost": 1000}})";
  CHECK(evaluate_run_policy(nested, ns).empty());
  ns.options_json = R"({"model_options": {"demand_fail_cost": 5}})";
  CHECK(evaluate_run_policy(nested, ns).size() == 1);
  ns.options_json = R"({"model_options": {}})";
  CHECK(evaluate_run_policy(nested, ns).size() == 1);
}

TEST_CASE("run policy: protected key file checks")  // NOLINT
{
  const auto base = gtopt::test::unique_test_dir("policy_keyfile");
  const auto dir = base / "etc_gtopt";
  fs::create_directories(dir);
  ::chmod(dir.c_str(), 0755);
  const auto file = dir / "policy.pub";
  const auto me = static_cast<unsigned>(::getuid());
  const std::string text = rp_read(rp_fixture("test.pub"));

  SUBCASE("missing file or directory: not an error, no key")
  {
    const auto r = read_protected_key_file(file, me);
    REQUIRE(r.has_value());
    CHECK_FALSE(r->has_value());
    const auto r2 = read_protected_key_file(base / "nodir" / "policy.pub", me);
    REQUIRE(r2.has_value());
    CHECK_FALSE(r2->has_value());
  }

  rp_write(file, text);
  ::chmod(file.c_str(), 0644);

  SUBCASE("owner + 0644 file in a 0755 directory: accepted")
  {
    const auto r = read_protected_key_file(file, me);
    REQUIRE(r.has_value());
    CHECK(r->value_or("") == text);
  }

  SUBCASE("not owned by the required owner (root in production)")
  {
    const auto r = read_protected_key_file(file, me + 1);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().find("must be owned by uid") != std::string::npos);
  }

  SUBCASE("group- or world-writable file")
  {
    for (const auto mode : {0664, 0646}) {
      ::chmod(file.c_str(), static_cast<mode_t>(mode));
      const auto r = read_protected_key_file(file, me);
      REQUIRE_FALSE(r.has_value());
      CHECK(r.error().find("writable") != std::string::npos);
    }
  }

  SUBCASE("group- or world-writable directory")
  {
    for (const auto mode : {0775, 0757}) {
      ::chmod(dir.c_str(), static_cast<mode_t>(mode));
      const auto r = read_protected_key_file(file, me);
      REQUIRE_FALSE(r.has_value());
      CHECK(r.error().find("directory") != std::string::npos);
    }
    ::chmod(dir.c_str(), 0755);
  }

  SUBCASE("the key file is a symlink")
  {
    const auto real = base / "real.pub";
    rp_write(real, text);
    ::chmod(real.c_str(), 0644);
    fs::remove(file);
    fs::create_symlink(real, file);
    const auto r = read_protected_key_file(file, me);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().find("symlink") != std::string::npos);
  }

  SUBCASE("the directory is a symlink")
  {
    const auto link = base / "linkdir";
    fs::create_directory_symlink(dir, link);
    const auto r = read_protected_key_file(link / "policy.pub", me);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().find("symlink") != std::string::npos);
  }

  SUBCASE("not a regular file / not a directory")
  {
    fs::remove(file);
    fs::create_directory(file);
    ::chmod(file.c_str(), 0755);
    auto r = read_protected_key_file(file, me);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().find("not a regular file") != std::string::npos);
    fs::remove(file);

    const auto plain = base / "plain";
    rp_write(plain, "x");
    r = read_protected_key_file(plain / "policy.pub", me);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().find("not a directory") != std::string::npos);
  }
}

TEST_CASE("run policy: trusted key resolution")  // NOLINT
{
  const auto base = gtopt::test::unique_test_dir("policy_keys");
  const auto dir = base / "etc";
  fs::create_directories(dir);
  ::chmod(dir.c_str(), 0755);
  const auto sys_file = dir / "policy.pub";
  const auto me = static_cast<unsigned>(::getuid());
  const auto test_key = rp_read(rp_fixture("test.pub"));
  const auto other_key = rp_read(rp_fixture("other.pub"));
  const auto other_line = other_key.substr(other_key.find('\n') + 1);
  const auto builtin =
      std::string {other_line.substr(0, other_line.find('\n'))};

  SUBCASE("compiled-in keys when there is no system file")
  {
    const auto k = load_trusted_policy_keys(builtin, sys_file, me, nullptr);
    REQUIRE(k.has_value());
    CHECK(k->source == "compiled-in");
    REQUIRE(k->keys.size() == 1);
  }

  SUBCASE("several compiled-in keys (rotation)")
  {
    const auto t = test_key.substr(test_key.find('\n') + 1);
    const auto both = builtin + " " + t.substr(0, t.find('\n'));
    const auto k = load_trusted_policy_keys(both, sys_file, me, nullptr);
    REQUIRE(k.has_value());
    CHECK(k->keys.size() == 2);
  }

  SUBCASE("no key anywhere: a clear error")
  {
    const auto k = load_trusted_policy_keys("", sys_file, me, nullptr);
    REQUIRE_FALSE(k.has_value());
    CHECK(k.error().find("no trusted policy key") != std::string::npos);
    CHECK(k.error().find("GTOPT_POLICY_PUBKEY_FILE") != std::string::npos);
  }

  SUBCASE("a broken compiled-in key")
  {
    const auto k =
        load_trusted_policy_keys("RWQgarbage", sys_file, me, nullptr);
    REQUIRE_FALSE(k.has_value());
    CHECK(k.error().find("compiled-in") != std::string::npos);
  }

  SUBCASE("a secure system file replaces the compiled-in key")
  {
    rp_write(sys_file, test_key);
    ::chmod(sys_file.c_str(), 0644);
    const auto k = load_trusted_policy_keys(builtin, sys_file, me, nullptr);
    REQUIRE(k.has_value());
    CHECK(k->source == sys_file.string());
    REQUIRE(k->keys.size() == 1);
    CHECK(k->keys.front().key_id_hex() == "BD74F9719C402B7E");
  }

  SUBCASE("an insecure system file is an error, never skipped")
  {
    rp_write(sys_file, test_key);
    ::chmod(sys_file.c_str(), 0666);
    const auto k = load_trusted_policy_keys(builtin, sys_file, me, nullptr);
    REQUIRE_FALSE(k.has_value());
    CHECK(k.error().find("insecure") != std::string::npos);
  }

  SUBCASE("a system file not owned by root (production owner 0)")
  {
    rp_write(sys_file, test_key);
    ::chmod(sys_file.c_str(), 0644);
    if (me != 0) {
      const auto k = load_trusted_policy_keys(builtin, sys_file, 0, nullptr);
      REQUIRE_FALSE(k.has_value());
      CHECK(k.error().find("owned by uid") != std::string::npos);
    }
  }

  SUBCASE("a system file that is not a key")
  {
    rp_write(sys_file, "hello\n");
    ::chmod(sys_file.c_str(), 0644);
    const auto k = load_trusted_policy_keys(builtin, sys_file, me, nullptr);
    REQUIRE_FALSE(k.has_value());
    CHECK(k.error().find(sys_file.string()) != std::string::npos);
  }

  SUBCASE("the test-hook override wins (no permission checks)")
  {
    const auto f = base / "test.pub";
    rp_write(f, test_key);
    const auto k = load_trusted_policy_keys(builtin, sys_file, me, f.c_str());
    REQUIRE(k.has_value());
    CHECK(k->source == "test-hook:" + f.string());
    const auto missing = base / "missing.pub";
    CHECK_FALSE(load_trusted_policy_keys(builtin, sys_file, me, missing.c_str())
                    .has_value());
    rp_write(f, "garbage\n");
    CHECK_FALSE(
        load_trusted_policy_keys(builtin, sys_file, me, f.c_str()).has_value());
  }

  SUBCASE("production resolution never reads the environment without hooks")
  {
    const RpScopedEnv env(std::string {test_policy_key_env}.c_str(),
                          (base / "nothing.pub").string());
    const auto k = load_trusted_policy_keys();
    if (test_hooks_enabled()) {
      // The (missing) override is honoured, hence the error.
      REQUIRE_FALSE(k.has_value());
      CHECK(k.error().find("test policy key") != std::string::npos);
    } else {
      CHECK((!k.has_value() || !k->source.contains("test-hook")));
    }
  }
}

TEST_CASE("run policy: PolicyGuard verifies before it enforces")  // NOLINT
{
  const auto base = gtopt::test::unique_test_dir("policy_guard");
  const auto key = gtopt::test::ms_make_key();
  const auto trusted = rp_trusted(key);
  auto& guard = PolicyGuard::instance();
  guard.reset();

  const auto policy_file = base / "policy.json";
  const std::string policy_text = std::format(
      R"({{"format": "gtopt-policy", "version": 1, "policy_id": "guard",
          "plugin_sha256": ["{}"]}})",
      rp_hex('a'));
  rp_write(policy_file, policy_text);
  rp_write(base / "policy.json.minisig",
           gtopt::test::ms_sign(policy_text, key, "approved by unit test"));

  SUBCASE("good signature: active, recorded")
  {
    const auto r = guard.activate(policy_file, {}, trusted);
    REQUIRE_MESSAGE(r.has_value(), r.error_or(""));
    CHECK(guard.active());
    CHECK_FALSE(guard.violated());
    CHECK(guard.policy().value_or(RunPolicy {}).policy_id == "guard");
    const auto json = guard.manifest_json();
    CHECK(json.find(minisign_key_id_hex(key.key_id)) != std::string::npos);
    CHECK(json.find(sha256_hex(policy_text)) != std::string::npos);
    CHECK(json.find(R"("result": "pass")") != std::string::npos);
    CHECK(json.find("approved by unit test") != std::string::npos);
    CHECK(json.find(R"("key_source": "unit-test")") != std::string::npos);

    // Rules are checked against the run facts.
    CHECK(guard.check("activation", PolicyRunState {}).has_value());
    // Plugin hash pin: any real file hashes differently -> refused.
    const auto plugin = base / "libgtopt_solver_fake.so";
    rp_write(plugin, "not a plugin");
    const auto refused = guard.check_plugin(plugin);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().find("plugin_sha256") != std::string::npos);
    CHECK(guard.violated());
    const auto stage = guard.check("final", PolicyRunState {});
    REQUIRE_FALSE(stage.has_value());
    CHECK(stage.error().find("violates policy 'guard'") != std::string::npos);
    CHECK(guard.manifest_json().find(R"("result": "violated")")
          != std::string::npos);
    CHECK(guard.manifest_json().find(R"("checked": ["activation", "final"])")
          != std::string::npos);
  }

  SUBCASE("a plugin whose hash is listed is allowed")
  {
    const auto plugin = base / "libgtopt_solver_ok.so";
    rp_write(plugin, "plugin bytes");
    const auto allowed = std::format(
        R"({{"format": "gtopt-policy", "version": 1, "policy_id": "ok",
            "plugin_sha256": ["{}"]}})",
        sha256_hex(std::string_view {"plugin bytes"}));
    rp_write(policy_file, allowed);
    rp_write(base / "policy.json.minisig", gtopt::test::ms_sign(allowed, key));
    REQUIRE(guard.activate(policy_file, {}, trusted).has_value());
    CHECK(guard.check_plugin(plugin).has_value());
    CHECK_FALSE(guard.violated());
  }

  SUBCASE("explicit signature path and legacy signature")
  {
    const auto sig = base / "custom.sig";
    rp_write(sig,
             gtopt::test::ms_sign(policy_text, key, "legacy", /*legacy=*/true));
    CHECK(guard.activate(policy_file, sig, trusted).has_value());
  }

  SUBCASE("bad signature: tampered policy file")
  {
    rp_write(policy_file, policy_text + " ");
    const auto r = guard.activate(policy_file, {}, trusted);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().find("REJECTED") != std::string::npos);
    CHECK(r.error().find("verification failed") != std::string::npos);
    CHECK_FALSE(guard.active());
  }

  SUBCASE("bad signature: corrupted signature bytes")
  {
    auto sig = rp_read(base / "policy.json.minisig");
    const auto line2 = sig.find('\n') + 20;
    sig[line2] = sig[line2] == 'A' ? 'B' : 'A';
    rp_write(base / "policy.json.minisig", sig);
    const auto r = guard.activate(policy_file, {}, trusted);
    REQUIRE_FALSE(r.has_value());
    CHECK_FALSE(guard.active());
  }

  SUBCASE("wrong key")
  {
    const auto other = rp_trusted(gtopt::test::ms_make_key());
    const auto r = guard.activate(policy_file, {}, other);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().find("not a trusted key") != std::string::npos);
    CHECK_FALSE(guard.active());
  }

  SUBCASE("missing policy or signature file")
  {
    auto r = guard.activate(base / "none.json", {}, trusted);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().find("policy:") != std::string::npos);
    r = guard.activate(policy_file, base / "none.minisig", trusted);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().find("policy signature") != std::string::npos);
    rp_write(base / "garbage.minisig", "garbage\n");
    r = guard.activate(policy_file, base / "garbage.minisig", trusted);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().find("4 lines") != std::string::npos);
  }

  SUBCASE("signed but invalid policy: parsed only after verification")
  {
    const std::string bad = R"({"format": "gtopt-policy", "version": 1,
                                "policy_id": "x", "typo": 1})";
    rp_write(policy_file, bad);
    rp_write(base / "policy.json.minisig", gtopt::test::ms_sign(bad, key));
    const auto r = guard.activate(policy_file, {}, trusted);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().find("unknown member 'typo'") != std::string::npos);
    CHECK_FALSE(guard.active());
  }

  guard.reset();
  CHECK_FALSE(guard.active());
}

TEST_CASE("run policy: gtopt_main verifies and enforces")  // NOLINT
{
  if (!test_hooks_enabled()) {
    MESSAGE("GTOPT_TEST_* hooks compiled out: test key override unavailable");
    return;
  }
  const auto base = gtopt::test::unique_test_dir("policy_e2e");
  const auto json = base / "policy_case.json";
  rp_write(json, rp_case_json);
  const auto out = base / "out";
  const auto key = gtopt::test::ms_make_key();
  const auto pub = base / "approver.pub";
  rp_write(pub, gtopt::test::ms_public_key_text(key));
  const RpScopedEnv key_env(std::string {test_policy_key_env}.c_str(),
                            pub.string());
  const auto policy_file = base / "policy.json";

  const auto sign = [&](const std::string& text)
  {
    rp_write(policy_file, text);
    rp_write(base / "policy.json.minisig", gtopt::test::ms_sign(text, key));
  };
  const auto run = [&]
  {
    // `--policy` (MainOptions::policy_file) and
    // `--set integrity_options.policy_file=` are the same option.
    MainOptions opts {
        .planning_files = {json.string()},
        .set_options = {"output_directory=" + out.string()},
    };
    opts.policy_file = policy_file.string();
    return gtopt_main(opts);
  };
  const auto manifest = [&] { return rp_read(out / RunManifest::file_name); };
  // No subcase may hash the test executable itself (GBs under coverage):
  // the binary_sha256 rule goes through the test seam.
  const int exe_hashes_before = self_exe_sha256_computations();

  SUBCASE("compliant run: solves, manifest records the policy")
  {
    sign(std::format(
        R"({{"format": "gtopt-policy", "version": 1, "policy_id": "e2e-ok",
            "input_sha256": ["{}"], "allow_test_hooks": true,
            "options": {{"output_compression": "uncompressed"}}}})",
        sha256_hex(rp_read(json))));
    const auto rc = run();
    REQUIRE_MESSAGE(rc.has_value(), rc.error_or(""));
    CHECK(*rc == 0);
    const auto m = manifest();
    CHECK(m.find(R"("status": "optimal")") != std::string::npos);
    CHECK(m.find(R"("policy": {"policy_id": "e2e-ok")") != std::string::npos);
    CHECK(m.find(minisign_key_id_hex(key.key_id)) != std::string::npos);
    CHECK(m.find(R"("result": "pass")") != std::string::npos);
    CHECK(m.find(R"("checked": ["activation", "pre_solve", "final"])")
          != std::string::npos);
    CHECK(m.find("test-hook:") != std::string::npos);
  }

  SUBCASE("tampered policy: rejected before anything is solved")
  {
    sign(R"({"format": "gtopt-policy", "version": 1, "policy_id": "t",
             "allow_test_hooks": true})");
    rp_write(policy_file,
             R"({"format": "gtopt-policy", "version": 1, "policy_id": "t",
             "allow_test_hooks": true, "solvers": ["highs", "clp"]})");
    const auto rc = run();
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().find("REJECTED") != std::string::npos);
    CHECK(manifest().find(R"("status": "policy_rejected")")
          != std::string::npos);
    CHECK_FALSE(fs::exists(out / "solution.csv"));
  }

  SUBCASE("unapproved input: violation at activation")
  {
    sign(std::format(
        R"({{"format": "gtopt-policy", "version": 1, "policy_id": "pin",
            "input_sha256": ["{}"], "allow_test_hooks": true}})",
        rp_hex('0')));
    const auto rc = run();
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().find("input_sha256") != std::string::npos);
    const auto m = manifest();
    CHECK(m.find(R"("status": "policy_rejected")") != std::string::npos);
    CHECK(m.find(R"("result": "violated")") != std::string::npos);
  }

  SUBCASE("pinned option differs")
  {
    sign(R"({"format": "gtopt-policy", "version": 1, "policy_id": "opt",
             "allow_test_hooks": true,
             "options": {"model_options.demand_fail_cost": 5}})");
    const auto rc = run();
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().find("demand_fail_cost") != std::string::npos);
  }

  SUBCASE("solver not allowed: violation before the solve")
  {
    sign(R"({"format": "gtopt-policy", "version": 1, "policy_id": "slv",
             "allow_test_hooks": true, "solvers": ["no-such-solver"]})");
    const auto rc = run();
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().find("solvers") != std::string::npos);
    CHECK(manifest().find(R"("status": "policy_violation")")
          != std::string::npos);
    CHECK_FALSE(fs::exists(out / "solution.csv"));
  }

  SUBCASE("test hooks set, policy forbids them")
  {
    const RpScopedEnv hook("GTOPT_TEST_POLICY_UNIT_DUMMY", "1");
    sign(R"({"format": "gtopt-policy", "version": 1, "policy_id": "hooks"})");
    const auto rc = run();
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().find("allow_test_hooks") != std::string::npos);
    CHECK(rc.error().find("GTOPT_TEST_POLICY_UNIT_DUMMY") != std::string::npos);
  }

  SUBCASE("expired policy")
  {
    sign(R"({"format": "gtopt-policy", "version": 1, "policy_id": "old",
             "allow_test_hooks": true, "expires_at": "2000-01-01T00:00:00Z"})");
    const auto rc = run();
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().find("expired") != std::string::npos);
  }

  SUBCASE("binary_sha256 rule: the approved binary runs")
  {
    const ScopedSelfExeDigest seam(rp_hex('e'));
    sign(std::format(
        R"({{"format": "gtopt-policy", "version": 1, "policy_id": "bin",
            "allow_test_hooks": true, "binary_sha256": ["{}"]}})",
        rp_hex('e')));
    const auto rc = run();
    REQUIRE_MESSAGE(rc.has_value(), rc.error_or(""));
    CHECK(*rc == 0);
  }

  SUBCASE("binary_sha256 rule: another binary is refused")
  {
    const ScopedSelfExeDigest seam(rp_hex('e'));
    sign(std::format(
        R"({{"format": "gtopt-policy", "version": 1, "policy_id": "bin2",
            "allow_test_hooks": true, "binary_sha256": ["{}"]}})",
        rp_hex('f')));
    const auto rc = run();
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().find("binary_sha256") != std::string::npos);
    CHECK(manifest().find(R"("status": "policy_rejected")")
          != std::string::npos);
  }

  CHECK(self_exe_sha256_computations() == exe_hashes_before);
  PolicyGuard::instance().reset();
}

TEST_CASE("run policy: the binary hash is computed once, on demand")  // NOLINT
{
  PolicyGuard::instance().reset();
  const int before = self_exe_sha256_computations();

  // No policy (or one without a binary_sha256 rule): never hashed.
  const auto state = policy_state_from_manifest();
  CHECK_FALSE(state.binary_sha256.has_value());
  CHECK(self_exe_sha256_computations() == before);

  // The seam answers without touching the executable ...
  {
    const ScopedSelfExeDigest seam(rp_hex('d'));
    CHECK(self_exe_sha256() == rp_hex('d'));
    CHECK(self_exe_sha256_computations() == before);
  }
  // ... and is gone after its scope (the real digest is not computed here:
  // under coverage the test binary is several GB).
  CHECK(self_exe_sha256_computations() == before);
}
