// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_case_credential_units.cpp
 * @brief     State-variable units pinned by the case credential and the
 *            check of loaded cut files against them (off / warn / strict,
 *            old credentials without units, SDDP boundary cuts end to end)
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/attestation.hpp>
#include <gtopt/case_credential.hpp>
#include <gtopt/cut_audit.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sha256.hpp>
#include <sys/stat.h>

#include "minisign_test_helpers.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;
using namespace gtopt::case_cred;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string cu_read(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void cu_write(const fs::path& p, std::string_view text)
{
  fs::create_directories(p.parent_path());
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

/// A credential of one planning file with the extra predicate members
/// @p extra (e.g. `, "state_variables": [...]`).
[[nodiscard]] std::string cu_credential(const fs::path& json,
                                        std::string_view extra)
{
  const std::vector<CredentialFile> inputs {
      {
          .role = "planning_json",
          .path = json.filename().string(),
          .size = fs::file_size(json),
          .sha256 = sha256_file_hex(json).value_or(""),
      },
  };
  return std::format(
      R"({{"_type": "{}", "subject": [{{"name": "{}", "digest":
  {{"sha256": "{}"}}}}], "predicateType": "{}", "predicate": {{
  "format": "gtopt-case-credential", "format_version": 1,
  "status": "uncertified", "producer": {{"tool": "unit", "version": "1",
  "created_at": "2026-12-02T00:00:00Z", "author": "tester"}},
  "inputs": [{{"path": "{}", "role": "planning_json", "size": {}}}],
  "inputs_digest": "{}"{}}}}})",
      attestation::statement_type,
      inputs.front().path,
      inputs.front().sha256,
      attestation::credential_predicate_type,
      inputs.front().path,
      inputs.front().size,
      compute_inputs_digest(inputs),
      extra);
}

[[nodiscard]] std::string cu_states(std::string_view unit)
{
  return std::format(
      R"(, "state_variables": [{{"class": "Reservoir", "name": "rsv1",
      "uid": 1, "attribute": "efin", "unit": "{}"}}, {{"class": "Battery",
      "name": "bat1", "uid": 1, "attribute": "efin", "unit": "MWh"}}])",
      unit);
}

/// A signed case (planning file + credential with @p extra) and its trust
/// directory; `activate(mode)` arms the guard on it.
struct CuCase
{
  fs::path dir;
  fs::path json;
  fs::path trust;

  [[nodiscard]] std::expected<CaseCredentialGuard::Activation, std::string>
  activate(VerifyMode mode) const
  {
    return CaseCredentialGuard::instance().activate(mode,
                                                    {json.string()},
                                                    "",
                                                    trust.string(),
                                                    /*manifest_on=*/false,
                                                    /*full=*/false);
  }
};

[[nodiscard]] CuCase cu_make_case(std::string_view tag, std::string_view extra)
{
  CuCase c;
  c.dir = test::unique_test_dir(tag);
  c.json = c.dir / "case.json";
  cu_write(c.json, R"({"system": {"name": "units"}})");
  const auto cred = c.dir / credential_file_name;
  cu_write(cred, cu_credential(c.json, extra));
  const auto key = test::ms_make_key();
  c.trust = c.dir / "trust";
  fs::create_directories(c.trust);
  ::chmod(c.trust.c_str(), 0755);
  cu_write(c.trust / "k.pub", test::ms_public_key_text(key));
  ::chmod((c.trust / "k.pub").c_str(), 0644);
  cu_write(cred.string() + ".minisig", test::ms_sign(cu_read(cred), key));
  return c;
}

[[nodiscard]] cuts::CutStateInfo cu_state(std::string cls,
                                          std::string name,
                                          std::string unit)
{
  cuts::CutStateInfo s;
  s.header = std::format("{}:{}", cls, name);
  s.cls = std::move(cls);
  s.name = std::move(name);
  s.unit = std::move(unit);
  return s;
}

[[nodiscard]] bool cu_noted(std::string_view needle)
{
  for (const auto& r : CaseCredentialGuard::instance().reports()) {
    if (std::ranges::any_of(
            r.notes, [&](const std::string& n) { return n.contains(needle); }))
    {
      return true;
    }
  }
  return false;
}

}  // namespace

TEST_CASE("case credential units: state_variables format")  // NOLINT
{
  const auto dir = test::unique_test_dir("cu_format");
  const auto json = dir / "case.json";
  cu_write(json, "{}");

  SUBCASE("parsed with identity and unit")
  {
    const auto c = parse_credential(cu_credential(json, cu_states("hm3")));
    REQUIRE_MESSAGE(c.has_value(), c.error_or(""));
    CHECK(c->has_state_variables);
    REQUIRE(c->state_variables.size() == 2);
    CHECK(c->state_variables[0].cls == "Reservoir");
    CHECK(c->state_variables[0].name == "rsv1");
    CHECK(c->state_variables[0].uid == 1);
    CHECK(c->state_variables[0].attribute == "efin");
    CHECK(c->state_variables[0].unit == "hm3");
    CHECK(c->state_variables[1].unit == "MWh");
  }
  SUBCASE("an old credential without units still parses")
  {
    const auto c = parse_credential(cu_credential(json, ""));
    REQUIRE_MESSAGE(c.has_value(), c.error_or(""));
    CHECK_FALSE(c->has_state_variables);
    CHECK(c->state_variables.empty());
  }
  SUBCASE("an empty list pins no state but is recorded")
  {
    const auto c =
        parse_credential(cu_credential(json, R"(, "state_variables": [])"));
    REQUIRE(c.has_value());
    CHECK(c->has_state_variables);
  }
  SUBCASE("a unit outside the strict catalog is an error")
  {
    const auto c = parse_credential(cu_credential(json, cu_states("KWh")));
    REQUIRE_FALSE(c.has_value());
    CHECK(c.error().contains("state_variables: Reservoir:rsv1"));
  }
  SUBCASE("an entry without a name is an error")
  {
    const auto c = parse_credential(
        cu_credential(json, R"(, "state_variables": [{"unit": "hm3"}])"));
    REQUIRE_FALSE(c.has_value());
    CHECK(c.error().contains("without name"));
  }
  SUBCASE("unknown is accepted")
  {
    CHECK(parse_credential(cu_credential(json, cu_states("unknown")))
              .has_value());
  }
}

TEST_CASE(
    "case credential units: cut file check off / warn / strict")  // NOLINT
{
  const auto c = cu_make_case("cu_modes", cu_states("hm3"));
  auto& guard = CaseCredentialGuard::instance();
  const std::vector<cuts::CutStateInfo> same {
      cu_state("Reservoir", "rsv1", "hm3"),
      cu_state("Battery", "bat1", "MWh"),
  };
  const std::vector<cuts::CutStateInfo> mismatch {
      cu_state("Reservoir", "rsv1", "dam3"),
      cu_state("Battery", "bat1", "MWh"),
  };

  SUBCASE("off: nothing checked")
  {
    REQUIRE(c.activate(VerifyMode::off).has_value());
    CHECK(guard.check_cut_units("cuts.csv", &mismatch).has_value());
    CHECK(guard.manifest_json().empty());
  }
  SUBCASE("warn: a mismatch is a warning, the run continues")
  {
    REQUIRE(c.activate(VerifyMode::warn).has_value());
    CHECK(guard.check_cut_units("cuts.csv", &same).has_value());
    CHECK(guard.check_cut_units("cuts.csv", &mismatch).has_value());
    const auto m = guard.manifest_json();
    CHECK(m.contains(R"("result": "violated")"));
    CHECK(m.contains("is in dam3, the case credential pins hm3"));
  }
  SUBCASE("strict: a mismatch is an error")
  {
    REQUIRE(c.activate(VerifyMode::strict).has_value());
    CHECK(guard.check_cut_units("cuts.csv", &same).has_value());
    const auto r = guard.check_cut_units("cuts.csv", &mismatch);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().starts_with(
        "Invalid case credential (input_verify=strict, cut_units)"));
    CHECK(r.error().contains("state Reservoir:rsv1 (efin) is in dam3"));
    CHECK_FALSE(r.error().contains("bat1"));
  }
  SUBCASE("strict: identity matching")
  {
    REQUIRE(c.activate(VerifyMode::strict).has_value());
    // a bare name (class unknown) matches the pinned name
    auto bare = cu_state("", "rsv1", "dam3");
    bare.header = "rsv1";
    const std::vector bare_states {bare};
    CHECK_FALSE(guard.check_cut_units("bare.csv", &bare_states).has_value());
    // another class or attribute is another state: not pinned
    auto other_cls = cu_state("VolumeRight", "rsv1", "dam3");
    auto other_attr = cu_state("Reservoir", "rsv1", "dam3");
    other_attr.attribute = "vini";
    const std::vector unpinned {
        other_cls,
        other_attr,
        cu_state("Reservoir", "rsv2", "dam3"),
    };
    CHECK(guard.check_cut_units("unpinned.csv", &unpinned).has_value());
  }
  SUBCASE("strict: a cut state without a unit or a file without manifest")
  {
    REQUIRE(c.activate(VerifyMode::strict).has_value());
    const std::vector unknown {cu_state("Reservoir", "rsv1", "unknown")};
    CHECK(guard.check_cut_units("unknown.csv", &unknown).has_value());
    CHECK(cu_noted("declares no unit"));
    CHECK(guard.check_cut_units("plain.csv", nullptr).has_value());
    CHECK(cu_noted("has no manifest"));
  }
  guard.reset();
  CHECK(guard.check_cut_units("x.csv", &mismatch).has_value());
}

TEST_CASE("case credential units: an old credential without units")  // NOLINT
{
  const auto c = cu_make_case("cu_old", "");
  auto& guard = CaseCredentialGuard::instance();
  const std::vector mismatch {cu_state("Reservoir", "rsv1", "dam3")};
  for (const auto mode : {VerifyMode::warn, VerifyMode::strict}) {
    CAPTURE(cuts::cut_verify_mode_name(mode));
    REQUIRE(c.activate(mode).has_value());
    // still verifies, the cut file is not checked, a note says so
    CHECK(guard.check_cut_units("cuts.csv", &mismatch).has_value());
    CHECK(cu_noted("pins no state-variable units"));
    CHECK(guard.manifest_json().contains("pins no state-variable units"));
    CHECK(guard.manifest_json().contains(R"("result": "pass")"));
  }
  guard.reset();
}

namespace
{

[[nodiscard]] std::string cu_solve(Planning planning,
                                   const std::string& cuts_output = {})
{
  planning.options.method = MethodType::sddp;
  PlanningLP planning_lp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 30;
  opts.convergence_tol = 1e-9;
  opts.enable_api = false;
  opts.cuts_output_file = cuts_output;
  SDDPMethod sddp(planning_lp, opts);
  auto results = sddp.solve();
  if (!results) {
    return results.error().message;
  }
  return results->empty() ? std::string {"no iterations"} : std::string {};
}

}  // namespace

TEST_CASE(  // NOLINT
    "case credential units: SDDP boundary cuts against the credential")
{
  const auto dir = test::unique_test_dir("cu_e2e");
  const auto csv = dir / "cuts" / "sddp_cuts.csv";
  auto source = make_nphase_simple_hydro_planning(5);
  source.options.output_directory = (dir / "out5").string();
  source.options.integrity_options.cut_text_output = true;
  REQUIRE(
      cu_solve(std::move(source), (dir / "cuts" / "sddp_cuts.parquet").string())
          .empty());
  REQUIRE(fs::exists(cuts::manifest_path_for(csv)));

  const auto target = [&]
  {
    auto p = make_nphase_simple_hydro_planning(2);
    p.options.output_directory = (dir / "out2").string();
    FutureCost fc;
    fc.uid = Uid {1};
    fc.name = "fcf";
    fc.cuts_file = csv.string();
    fc.mode = BoundaryCutsMode::separated;
    p.system.future_cost_array = {fc};
    return p;
  };
  const auto pinned = [&](std::string_view tag, std::string_view unit)
  {
    return cu_make_case(
        tag,
        std::format(R"(, "state_variables": [{{"class": "Reservoir",
            "name": "rsv1", "attribute": "efin", "unit": "{}"}}])",
                    unit));
  };
  auto& guard = CaseCredentialGuard::instance();

  SUBCASE("strict, matching units: the boundary cuts load")
  {
    REQUIRE(pinned("cu_e2e_ok", "hm3").activate(VerifyMode::strict));
    const auto err = cu_solve(target());
    CHECK_MESSAGE(err.empty(), err);
  }
  SUBCASE("strict, the credential pins another unit: refused")
  {
    REQUIRE(pinned("cu_e2e_bad", "dam3").activate(VerifyMode::strict));
    const auto err = cu_solve(target());
    CHECK(err.contains("is in hm3, the case credential pins dam3"));
  }
  SUBCASE("warn, the credential pins another unit: loads with a warning")
  {
    REQUIRE(pinned("cu_e2e_warn", "dam3").activate(VerifyMode::warn));
    const auto err = cu_solve(target());
    CHECK_MESSAGE(err.empty(), err);
    CHECK(guard.manifest_json().contains("the case credential pins dam3"));
  }
  SUBCASE("off: not checked")
  {
    REQUIRE(pinned("cu_e2e_off", "dam3").activate(VerifyMode::off));
    const auto err = cu_solve(target());
    CHECK_MESSAGE(err.empty(), err);
  }
  guard.reset();
}
