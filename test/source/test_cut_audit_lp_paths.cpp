// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_audit_lp_paths.cpp
 * @brief     cut_audit_lp: boundary-cut preparation option errors, the
 *            unverified-manifest path, explicit splices, text-cut export
 *            failures, stored-cut filtering and the run context.
 * @date      2026-12-01 (ported 2026-12-10)
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cut_audit.hpp>
#include <gtopt/cut_audit_lp.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sha256.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string cal_slurp(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

auto cal_make_source_planning(const fs::path& dir) -> Planning
{
  auto source = make_nphase_simple_hydro_planning(3);
  source.options.output_directory = (dir / "a").string();
  source.options.integrity_options.cut_text_output = true;
  source.options.method = MethodType::sddp;
  return source;
}

/// Solve the 3-phase source case on @p plp (writes `<dir>/a.csv` +
/// manifest) and return the stored cuts.
auto cal_solve_source(PlanningLP& plp, const fs::path& dir)
    -> std::vector<StoredCut>
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 10;
  opts.convergence_tol = 1e-9;
  opts.enable_api = false;
  opts.cuts_output_file = (dir / "a.parquet").string();
  SDDPMethod sddp(plp, opts);
  REQUIRE(sddp.solve().has_value());
  REQUIRE(fs::exists(dir / "a.csv"));
  const auto stored = sddp.stored_cuts();
  return {stored.begin(), stored.end()};
}

/// Solve the source case in a throw-away LP; only its files are kept.
auto cal_write_source_cuts(const fs::path& dir) -> std::vector<StoredCut>
{
  PlanningLP plp(cal_make_source_planning(dir));
  return cal_solve_source(plp, dir);
}

/// 2-phase target case whose FutureCost points at @p cuts.
auto cal_make_target(const fs::path& dir,
                     const fs::path& cuts,
                     FutureCost fc = {}) -> Planning
{
  auto p = make_nphase_simple_hydro_planning(2);
  p.options.output_directory = (dir / "out2").string();
  fc.uid = Uid {1};
  fc.name = "fcf";
  fc.cuts_file = cuts.string();
  fc.mode = BoundaryCutsMode::separated;
  p.system.future_cost_array = {fc};
  return p;
}

}  // namespace

TEST_CASE("prepare_boundary_cuts_file - option validation")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("cal_opts");
  [[maybe_unused]] const auto cuts = cal_write_source_cuts(dir);
  const auto a_csv = dir / "a.csv";

  SUBCASE("unknown cut_verify mode")
  {
    auto p = cal_make_target(dir, a_csv);
    p.options.integrity_options.cut_verify = "paranoid";
    const PlanningLP plp(std::move(p));
    auto r = cuts::prepare_boundary_cuts_file(plp, a_csv.string());
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().code == ErrorCode::InvalidInput);
    CHECK(r.error().message.find("'paranoid'") != std::string::npos);
    CHECK(r.error().message.find("expected off, warn or strict")
          != std::string::npos);
  }

  SUBCASE("unknown cut_splice mode")
  {
    auto p = cal_make_target(dir, a_csv, FutureCost {.cut_splice = "sideways"});
    p.options.integrity_options.cut_verify = "off";
    const PlanningLP plp(std::move(p));
    auto r = cuts::prepare_boundary_cuts_file(plp, a_csv.string());
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.find("FutureCost.cut_splice 'sideways'")
          != std::string::npos);
  }

  SUBCASE("unknown cut_missing_state policy")
  {
    auto p =
        cal_make_target(dir, a_csv, FutureCost {.cut_missing_state = "maybe"});
    p.options.integrity_options.cut_verify = "off";
    const PlanningLP plp(std::move(p));
    auto r = cuts::prepare_boundary_cuts_file(plp, a_csv.string());
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.find("cut_missing_state 'maybe'")
          != std::string::npos);
  }

  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "prepare_boundary_cuts_file - cut_verify=off still reads the manifest")
{
  const auto dir = gtopt::test::unique_test_dir("cal_off");
  [[maybe_unused]] const auto cuts = cal_write_source_cuts(dir);
  const auto a_csv = dir / "a.csv";
  REQUIRE(fs::exists(cuts::manifest_path_for(a_csv)));
  const auto before = cal_slurp(a_csv);

  SUBCASE("no explicit operation: an existing output path is returned")
  {
    auto p = cal_make_target(dir, a_csv);
    p.options.integrity_options.cut_verify = "off";
    const PlanningLP plp(std::move(p));
    auto r = cuts::prepare_boundary_cuts_file(plp, a_csv.string());
    REQUIRE(r.has_value());
    CHECK(fs::exists(r.value_or("")));
    // The source file itself is never rewritten.
    CHECK(cal_slurp(a_csv) == before);
  }

  SUBCASE("explicit cut_scale splices into a new file with its manifest")
  {
    auto p = cal_make_target(dir, a_csv, FutureCost {.cut_scale = 2.0});
    p.options.integrity_options.cut_verify = "off";
    const PlanningLP plp(std::move(p));
    auto r = cuts::prepare_boundary_cuts_file(plp, a_csv.string());
    REQUIRE(r.has_value());
    const fs::path out = r.value_or("");
    CHECK(out != a_csv);
    REQUIRE(fs::exists(out));
    REQUIRE(fs::exists(cuts::manifest_path_for(out)));
    // The spliced manifest names the source manifest as its parent.
    const auto m =
        cuts::parse_manifest(cal_slurp(cuts::manifest_path_for(out)));
    REQUIRE(m.has_value());
    CHECK_FALSE(m->parent_manifest_sha256.empty());
    CHECK(m->parent_manifest_sha256
          == sha256_hex(cal_slurp(cuts::manifest_path_for(a_csv))));
    CHECK(m->num_cuts > 0);
    CHECK(cal_slurp(a_csv) == before);
  }

  SUBCASE("a manifest-less multi-phase file needs a phase map")
  {
    const auto bare = dir / "bare.csv";
    fs::copy_file(a_csv, bare);
    auto p = cal_make_target(dir, bare, FutureCost {.cut_splice = "off"});
    p.options.integrity_options.cut_verify = "off";
    const PlanningLP plp(std::move(p));
    auto r = cuts::prepare_boundary_cuts_file(plp, bare.string());
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().code == ErrorCode::InvalidInput);
    CHECK(r.error().message.find("set cut_phase_map") != std::string::npos);
    CHECK(r.error().message.find("no manifest") != std::string::npos);
  }

  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST_CASE("export_text_cuts / stored_cuts_to_table - edge cases")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("cal_export");
  // The solved LP: its state variables map cut columns to state headers.
  PlanningLP plp(cal_make_source_planning(dir));
  const auto stored = cal_solve_source(plp, dir);
  REQUIRE_FALSE(stored.empty());

  SUBCASE("non-optimality and unknown-phase cuts are skipped")
  {
    std::vector<StoredCut> cuts(stored.begin(), stored.end());
    const auto n_good = std::ranges::count_if(
        cuts, [](const StoredCut& c) { return c.type == CutType::Optimality; });
    auto feas = cuts.front();
    feas.type = CutType::Feasibility;
    auto lost = cuts.front();
    lost.type = CutType::Optimality;
    lost.phase_uid = make_uid<Phase>(9999);
    cuts.push_back(feas);
    cuts.push_back(lost);

    std::vector<cuts::CutStateInfo> states;
    std::size_t skipped = 0;
    const auto table = cuts::stored_cuts_to_table(cuts, plp, states, skipped);
    INFO("rows=" << table.rows.size() << " skipped=" << skipped);
    CHECK(skipped >= 2);
    CHECK(table.rows.size() + skipped == cuts.size());
    CHECK(std::cmp_less_equal(table.rows.size(), n_good));
    CHECK_FALSE(states.empty());
  }

  SUBCASE("an unwritable destination is a FileIOError")
  {
    const auto blocker = dir / "blocker";
    {
      std::ofstream(blocker) << "x";
    }
    auto r = cuts::export_text_cuts(
        stored, plp, blocker / "sub" / "cuts.csv", "sddp");
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().code == ErrorCode::FileIOError);
    CHECK(r.error().message.find("cannot") != std::string::npos);
  }

  SUBCASE("a writable destination returns the manifest digest")
  {
    const auto csv = dir / "exp" / "cuts.csv";
    auto r = cuts::export_text_cuts(stored, plp, csv, "sddp");
    REQUIRE(r.has_value());
    REQUIRE(fs::exists(csv));
    const auto msha = r.value_or("");
    CHECK(msha == sha256_hex(cal_slurp(cuts::manifest_path_for(csv))));
    const auto m =
        cuts::parse_manifest(cal_slurp(cuts::manifest_path_for(csv)));
    REQUIRE(m.has_value());
    CHECK(m->method == "sddp");
    CHECK(m->cut_layout == "per_scene");
  }

  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST_CASE("fill_run_context - manifest-enabled run identity")  // NOLINT
{
  auto planning = make_nphase_simple_hydro_planning(3);
  planning.system.name = "ctx_case";
  const PlanningLP plp(std::move(planning));
  auto& rm = RunManifest::instance();

  SUBCASE("disabled manifest: no run id, no case hash")
  {
    rm.begin_run();
    cuts::CutManifest m;
    cuts::fill_run_context(plp, m, "monolithic");
    CHECK(m.tool == "gtopt");
    CHECK(m.method == "monolithic");
    CHECK(m.case_name == "ctx_case");
    CHECK(m.run_id.empty());
    CHECK(m.case_hash.empty());
    CHECK(m.num_phases == 3);
    CHECK(m.phases.size() == 3);
    CHECK(m.horizon_hours > 0.0);
  }

  SUBCASE("enabled manifest: run id and input hashes are recorded")
  {
    rm.begin_run();
    rm.enable();
    cuts::CutManifest m;
    cuts::fill_run_context(plp, m, "sddp");
    CHECK(m.run_id == active_manifest_id());
    CHECK_FALSE(m.run_id.empty());
    CHECK(m.case_hash == rm.model_input_hash());
    CHECK(m.options_sha256 == rm.options_sha256());
  }

  rm.begin_run();
}
