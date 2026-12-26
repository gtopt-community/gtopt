// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_audit_e2e.cpp
 * @brief     End-to-end auditable cuts: SDDP writes text cuts +
 *            manifest, they are signed, verified under `cut_verify =
 *            strict`, and the cuts of phase 2 of a 5-phase run are spliced
 *            (automatically and by an explicit phase map) as the boundary
 *            of a 2-phase run, which must reproduce the 5-phase optimum
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <doctest/doctest.h>
#include <gtopt/cut_audit.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <sys/stat.h>

#include "minisign_test_helpers.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] std::string e2e_slurp(const std::filesystem::path& p)
{
  std::ifstream in(p, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void e2e_spit(const std::filesystem::path& p, std::string_view text)
{
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

struct CutE2eResult
{
  bool ok {false};
  double lb {0.0};
  double ub {0.0};
  std::string error;
};

[[nodiscard]] CutE2eResult cut_e2e_solve(Planning planning,
                                         const std::string& cuts_output = {},
                                         int max_iterations = 30)
{
  planning.options.method = MethodType::sddp;
  PlanningLP planning_lp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = max_iterations;
  opts.convergence_tol = 1e-9;
  opts.enable_api = false;
  opts.cuts_output_file = cuts_output;
  SDDPMethod sddp(planning_lp, opts);
  auto results = sddp.solve();
  if (!results) {
    return {.error = results.error().message};
  }
  if (results->empty()) {
    return {.error = "no iterations"};
  }
  return {.ok = true,
          .lb = results->back().lower_bound,
          .ub = results->back().upper_bound,
          .error = {}};
}

[[nodiscard]] Planning cut_e2e_target(const std::filesystem::path& dir,
                                      const std::filesystem::path& cuts,
                                      FutureCost extra = {})
{
  auto p = make_nphase_simple_hydro_planning(2);
  p.options.output_directory = (dir / "out2").string();
  extra.uid = Uid {1};
  extra.name = "fcf";
  extra.cuts_file = cuts.string();
  extra.mode = BoundaryCutsMode::separated;
  p.system.future_cost_array = {extra};
  return p;
}

}  // namespace

TEST_CASE(  // NOLINT
    "cut audit e2e: 5-phase SDDP text cuts reused as a 2-phase boundary")
{
  const auto dir = test::unique_test_dir("cut_audit_e2e");
  const auto parquet = dir / "cuts" / "sddp_cuts.parquet";
  const auto csv = dir / "cuts" / "sddp_cuts.csv";

  // ── 1. source: 5-phase SDDP to convergence, text twin on ─────────
  auto source = make_nphase_simple_hydro_planning(5);
  source.options.output_directory = (dir / "out5").string();
  source.options.integrity_options.cut_text_output = true;
  const auto ref = cut_e2e_solve(std::move(source), parquet.string());
  REQUIRE_MESSAGE(ref.ok, ref.error);
  CAPTURE(ref.lb);
  CAPTURE(ref.ub);
  CHECK(ref.lb == doctest::Approx(ref.ub).epsilon(1e-6));
  REQUIRE(std::filesystem::exists(csv));
  REQUIRE(std::filesystem::exists(cuts::manifest_path_for(csv)));

  const auto table = cuts::read_cut_csv(csv);
  REQUIRE(table.has_value());
  CHECK(table->has_phase);
  REQUIRE_FALSE(table->rows.empty());
  CHECK(std::ranges::find(table->states, std::string {"Reservoir:rsv1"})
        != table->states.end());

  const auto mtext = e2e_slurp(cuts::manifest_path_for(csv));
  const auto manifest = cuts::parse_manifest(mtext);
  REQUIRE(manifest.has_value());
  CHECK(manifest->origin == "gtopt");
  CHECK(manifest->status == "uncertified");
  CHECK(manifest->num_phases == 5);
  CHECK(manifest->phases.size() == 5);
  CHECK(manifest->horizon_hours == doctest::Approx(20.0));
  CHECK(manifest->payload_sha256 == cuts::payload_sha256(*table));
  REQUIRE_FALSE(manifest->states.empty());
  CHECK(manifest->states.front().cls == "Reservoir");
  CHECK(manifest->states.front().unit == "hm3");
  CHECK_FALSE(manifest->states.front().phases.empty());
  CHECK_FALSE(manifest->states.front().phases.front().lp_name.empty());

  // ── 2. sign the manifest, trust dir ──────────────────────────────
  const auto key = test::ms_make_key();
  const auto trust = dir / "trust";
  std::filesystem::create_directories(trust);
  ::chmod(trust.c_str(), 0755);
  e2e_spit(trust / "k.pub", test::ms_public_key_text(key));
  ::chmod((trust / "k.pub").c_str(), 0644);
  e2e_spit(cuts::signature_path_for(csv), test::ms_sign(mtext, key));

  // ── 3. reference: the 2-phase problem's optimum is the 5-phase one
  //       when the boundary carries the cost-to-go of phases 3..5 ──
  SUBCASE("automatic splice under strict verification")
  {
    auto p = cut_e2e_target(dir, csv);
    p.options.integrity_options.cut_verify = "strict";
    p.options.integrity_options.cut_trust_dir = trust.string();
    const auto r = cut_e2e_solve(std::move(p));
    REQUIRE_MESSAGE(r.ok, r.error);
    CAPTURE(r.lb);
    CHECK(r.lb == doctest::Approx(ref.lb).epsilon(1e-6));
    // the spliced copy and its manifest (origin transform) were written
    const auto spliced = dir / "out2" / "cuts_audit" / "sddp_cuts.spliced.csv";
    REQUIRE(std::filesystem::exists(spliced));
    const auto sm =
        cuts::parse_manifest(e2e_slurp(cuts::manifest_path_for(spliced)));
    REQUIRE(sm.has_value());
    CHECK(sm->origin == "transform");
    CHECK(sm->operations_json.find("select_phase") != std::string::npos);
  }
  SUBCASE("explicit phase map gives the same optimum (load-time = manual)")
  {
    FutureCost fc;
    fc.cut_splice = "off";
    fc.cut_phase_map = "2:2";
    const auto r = cut_e2e_solve(cut_e2e_target(dir, csv, fc));
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.lb == doctest::Approx(ref.lb).epsilon(1e-6));
  }
  SUBCASE("strict refuses a tampered coefficient")
  {
    auto tampered = *table;
    tampered.rows.front().rhs += 1.0;
    const auto text = cuts::write_cut_csv(tampered);
    e2e_spit(csv, text);
    auto p = cut_e2e_target(dir, csv);
    p.options.integrity_options.cut_verify = "strict";
    p.options.integrity_options.cut_trust_dir = trust.string();
    const auto r = cut_e2e_solve(std::move(p));
    CHECK_FALSE(r.ok);
    CHECK(r.error.contains("payload hash mismatch"));
  }
  SUBCASE("strict refuses an unsigned file, warn accepts it")
  {
    std::filesystem::remove(cuts::signature_path_for(csv));
    auto p = cut_e2e_target(dir, csv);
    p.options.integrity_options.cut_verify = "strict";
    p.options.integrity_options.cut_trust_dir = trust.string();
    CHECK_FALSE(cut_e2e_solve(std::move(p)).ok);
    auto q = cut_e2e_target(dir, csv);
    q.options.integrity_options.cut_trust_dir = trust.string();
    CHECK(cut_e2e_solve(std::move(q)).ok);
  }
  SUBCASE("a multi-phase file with splice off and no map is refused")
  {
    FutureCost fc;
    fc.cut_splice = "off";
    CHECK_FALSE(cut_e2e_solve(cut_e2e_target(dir, csv, fc)).ok);
  }
}

TEST_CASE(  // NOLINT
    "cut audit e2e: lineage — a run loading boundary cuts lists them")
{
  const auto dir = test::unique_test_dir("cut_audit_lineage");
  auto source = make_nphase_simple_hydro_planning(3);
  source.options.output_directory = (dir / "a").string();
  source.options.integrity_options.cut_text_output = true;
  REQUIRE(cut_e2e_solve(std::move(source), (dir / "a.parquet").string()).ok);
  const auto a_csv = dir / "a.csv";
  REQUIRE(std::filesystem::exists(a_csv));
  const auto a_sha = sha256_hex(e2e_slurp(cuts::manifest_path_for(a_csv)));

  // b: 2-phase run with a's cuts as boundary, writing its own text cuts
  auto p = make_nphase_simple_hydro_planning(2);
  p.options.output_directory = (dir / "b").string();
  p.options.integrity_options.cut_text_output = true;
  p.system.future_cost_array = {FutureCost {
      .uid = Uid {1},
      .name = "fcf",
      .cuts_file = a_csv.string(),
  }};
  REQUIRE(cut_e2e_solve(std::move(p), (dir / "b.parquet").string()).ok);
  const auto bm =
      cuts::parse_manifest(e2e_slurp(cuts::manifest_path_for(dir / "b.csv")));
  REQUIRE(bm.has_value());
  CHECK(std::ranges::any_of(
      bm->lineage,
      [&](const cuts::CutLineageEntry& e)
      { return e.role == "boundary" && e.manifest_sha256 == a_sha; }));
}
