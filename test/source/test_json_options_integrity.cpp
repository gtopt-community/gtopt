// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_json_options_integrity.cpp
 * @brief     `options.integrity_options` survives the PlanningOptions parse
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The PlanningOptions constructor of the daw contract takes the parsed
 * IntegrityOptions by const reference (cppcheck passedByValue: it holds
 * strings) and copies it once; every member must still arrive.
 */

#include <string>
#include <string_view>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_options.hpp>

using namespace gtopt;

TEST_CASE("PlanningOptions parse keeps integrity_options")  // NOLINT
{
  const std::string_view js = R"({
    "integrity_options": {
      "manifest": true,
      "fingerprint_level": 2,
      "policy_file": "policy.json",
      "cut_trust_dir": "trusted/cuts",
      "cascade_cut_seal_digest": "rows"
    }
  })";
  const auto opts = daw::json::from_json<PlanningOptions>(js);
  const auto& io = opts.integrity_options;
  CHECK(io.manifest.value_or(false));
  CHECK(io.fingerprint_level.value_or(0) == 2);
  CHECK(io.policy_file.value_or("") == "policy.json");
  CHECK(io.cut_trust_dir.value_or("") == "trusted/cuts");
  CHECK(io.cascade_cut_seal_digest.value_or("") == "rows");
  CHECK_FALSE(io.deterministic.has_value());

  // and the round trip
  const std::string round = daw::json::to_json(opts);
  const auto rt =
      daw::json::from_json<PlanningOptions>(std::string_view {round});
  CHECK(rt.integrity_options.policy_file.value_or("") == "policy.json");
  CHECK(rt.integrity_options.fingerprint_level.value_or(0) == 2);
}
