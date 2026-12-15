// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_json_value_syntax.cpp
 * @brief     Syntax check of the documents read through daw's json_value
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * daw's `json_value` (the DOM reader of the cut manifest, case
 * credential, run policy, install manifest, attestation and output
 * certificate) takes malformed number tokens: a bare `-` reads as -0, so
 * `"max_input_files": -` became a limit of 0 files and
 * `"num_cuts": -` a manifest of 0 cuts.  `validate_json_syntax` runs
 * before each of them.
 */

#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/attestation.hpp>
#include <gtopt/case_credential.hpp>
#include <gtopt/cut_audit.hpp>
#include <gtopt/install_manifest.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/run_policy.hpp>

using namespace gtopt;

TEST_CASE("validate_json_syntax: malformed tokens"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  for (const std::string_view bad :
       {
           R"({"a": -})",
           R"({"a": 1.})",
           R"({"a": .5})",
           R"({"a": 01})",
           R"({"a": -x})",
           R"({"a": 1e})",
           R"({"a": 1e400})",
           R"({"a": "\x"})",
           R"({"a": "\u12G4"})",
           R"({"a": tru})",
           R"({"a": 1} {"b": 2})",
           R"({"a": 1)",
       })
  {
    CAPTURE(bad);
    CHECK(validate_json_syntax(bad).has_value());
  }
  CHECK(validate_json_syntax(R"({"a": -})").value_or("").contains("'-'"));

  for (const std::string_view ok :
       {
           R"({"a": -0, "b": [1, -2.5e3, true, null, "é"]})",
           R"([1, 2])",
           R"("text")",
           // Duplicates are left to the reader (its own message).
           R"({"a": 1, "a": 2})",
       })
  {
    CAPTURE(ok);
    CHECK_FALSE(validate_json_syntax(ok).has_value());
  }
}

TEST_CASE("json_value readers refuse a bare '-' number"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  SUBCASE("cut manifest: num_cuts")
  {
    constexpr std::string_view doc =
        R"({{"format": "gtopt-cuts-manifest", "format_version": 1,)"
        R"( "payload": {{"num_cuts": {}}}}})";
    const auto bad = cuts::parse_manifest(std::format(doc, "-"));
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().contains("invalid number"));
    const auto good = cuts::parse_manifest(std::format(doc, "5"));
    REQUIRE_MESSAGE(good.has_value(), good.error_or(""));
    CHECK((good && good->num_cuts == 5));
  }

  SUBCASE("run policy: limits.max_input_files")
  {
    constexpr std::string_view doc =
        R"({{"format": "gtopt-policy", "version": 1, "policy_id": "x",)"
        R"( "limits": {{"max_input_files": {}}}}})";
    const auto bad = parse_run_policy(std::format(doc, "-"));
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().contains("invalid number"));
    const auto good = parse_run_policy(std::format(doc, "7"));
    REQUIRE_MESSAGE(good.has_value(), good.error_or(""));
    CHECK((good && good->max_input_files.value_or(0) == 7));
    // The reader's own messages are unchanged.
    CHECK(parse_run_policy(std::format(doc, "7") + " {}")
              .error_or("")
              .contains("trailing data"));
    CHECK(parse_run_policy(R"({"format": "gtopt-policy", "version": 1,)"
                           R"( "policy_id": "x", "policy_id": "y"})")
              .error_or("")
              .contains("duplicate member 'policy_id'"));
  }

  SUBCASE("attestation: canonical form")
  {
    // Was {"a":0}: a malformed document canonicalised to a valid one.
    CHECK_FALSE(attestation::jcs_canonicalize(R"({"a": -})").has_value());
    CHECK_FALSE(attestation::jcs_canonicalize(R"({"a": 1.})").has_value());
    CHECK(attestation::jcs_canonicalize(R"({"b": 1, "a": -0})").value_or("")
          == R"({"a":0,"b":1})");
  }

  SUBCASE("case credential and install manifest")
  {
    const auto cred = case_cred::parse_credential(R"({"format_version": -})");
    REQUIRE_FALSE(cred.has_value());
    CHECK(cred.error().contains("invalid number"));
    const auto im = install_manifest::parse(R"({"version": -})");
    REQUIRE_FALSE(im.has_value());
    CHECK(im.error().contains("invalid number"));
  }
}
