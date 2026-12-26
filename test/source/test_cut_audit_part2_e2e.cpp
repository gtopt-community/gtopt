// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_audit_part2_e2e.cpp
 * @brief     End to end, auditable cuts part 2: the internal SDDP
 *            Parquet file carries the manifest with the text twin's payload
 *            hash; hot-start cuts from certified text / Parquet files
 *            (verified, spliced per phase, converted); 5-year cuts reused at
 *            the boundary of a 2-year case with a discount-rate change,
 *            automatically and through explicit overrides, reproducing the
 *            optimum of the equivalent single run
 * @date      2026-11-30
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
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

constexpr double p2e_block_hours = 2190.0;  // 4 blocks = 1 year per phase

struct P2eResult
{
  bool ok {false};
  double first_lb {0.0};
  double lb {0.0};
  double ub {0.0};
  std::string error;
};

[[nodiscard]] P2eResult p2e_solve(Planning planning,
                                  const std::string& cuts_output = {},
                                  int max_iterations = 40,
                                  const std::string& cuts_input = {})
{
  planning.options.method = MethodType::sddp;
  PlanningLP planning_lp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = max_iterations;
  opts.convergence_tol = 1e-10;
  opts.enable_api = false;
  opts.cuts_output_file = cuts_output;
  opts.cuts_input_file = cuts_input;
  SDDPMethod sddp(planning_lp, opts);
  auto results = sddp.solve();
  if (!results) {
    return {.error = results.error().message};
  }
  if (results->empty()) {
    return {.error = "no iterations"};
  }
  return {.ok = true,
          .first_lb = results->front().lower_bound,
          .lb = results->back().lower_bound,
          .ub = results->back().upper_bound,
          .error = {}};
}

/// The n-phase hydro case with 1-year phases (block 2190 h) and an annual
/// discount rate; volumes per block as in the 1-hour helper.
[[nodiscard]] Planning p2e_years(int num_phases,
                                 double rate,
                                 const std::filesystem::path& out)
{
  auto p = make_nphase_simple_hydro_planning(num_phases);
  for (auto& b : p.simulation.block_array) {
    b.duration = p2e_block_hours;
  }
  for (auto& r : p.system.reservoir_array) {
    r.flow_conversion_rate = 1.0 / p2e_block_hours;
  }
  p.simulation.annual_discount_rate = rate;
  p.options.output_directory = out.string();
  return p;
}

[[nodiscard]] std::string p2e_slurp(const std::filesystem::path& p)
{
  std::ifstream in(p, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void p2e_spit(const std::filesystem::path& p, std::string_view text)
{
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

}  // namespace

TEST_CASE(  // NOLINT
    "cut audit part 2 e2e: Parquet manifest + hot start from certified files")
{
  const auto dir = test::unique_test_dir("cut_audit_p2_hot");
  const auto parquet = dir / "cuts" / "sddp_cuts.parquet";
  const auto csv = dir / "cuts" / "sddp_cuts.csv";

  // ── source: 4-phase SDDP to convergence, text twin + Parquet manifest ─
  auto source = make_nphase_simple_hydro_planning(4);
  source.options.output_directory = (dir / "src").string();
  source.options.integrity_options.cut_text_output = true;
  const auto ref = p2e_solve(std::move(source), parquet.string());
  REQUIRE_MESSAGE(ref.ok, ref.error);
  CHECK(ref.lb == doctest::Approx(ref.ub).epsilon(1e-6));
  REQUIRE(std::filesystem::exists(csv));
  REQUIRE(std::filesystem::exists(parquet));

  // the internal Parquet file carries the manifest, and its logical
  // payload hashes exactly like the text twin
  const auto rp = cuts::verify_cut_file(parquet, {});
  CHECK(rp.format == cuts::CutFileFormat::internal_parquet);
  CHECK(rp.has_manifest);
  CHECK(rp.payload_ok);
  const auto rt = cuts::verify_cut_file(csv, {});
  CHECK(rt.payload_ok);
  CHECK(rp.payload_sha256 == rt.payload_sha256);
  REQUIRE(rp.manifest.has_value());
  CHECK((rp.manifest && rp.manifest->payload_file == "sddp_cuts.parquet"));
  CHECK((rp.manifest && rp.manifest->payload_sha256 == rt.payload_sha256));
  const auto peek = cuts::peek_cut_file(parquet);
  REQUIRE(peek.has_value());
  CHECK(peek->has_manifest);

  const auto target = [&](const std::string& name)
  {
    auto p = make_nphase_simple_hydro_planning(4);
    p.options.output_directory = (dir / name).string();
    return p;
  };

  SUBCASE("internal file with a manifest: identity, loaded as is")
  {
    const auto r = p2e_solve(target("h_int"), {}, 1, parquet.string());
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.first_lb == doctest::Approx(ref.lb).epsilon(1e-6));
    CHECK_FALSE(std::filesystem::exists(dir / "h_int" / "cuts_audit"));
  }
  SUBCASE("certified text file: converted, same optimum at iteration 1")
  {
    const auto r = p2e_solve(target("h_txt"), {}, 1, csv.string());
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.first_lb == doctest::Approx(ref.lb).epsilon(1e-6));
    const auto conv =
        dir / "h_txt" / "cuts_audit" / "sddp_cuts.hotstart.parquet";
    REQUIRE(std::filesystem::exists(conv));
    // the converted copy is itself audited: transform manifest, same
    // logical payload as the source
    const auto rc = cuts::verify_cut_file(conv, {});
    CHECK(rc.payload_ok);
    CHECK(rc.payload_sha256 == rt.payload_sha256);
  }
  SUBCASE("certified Parquet file (converted from text): same optimum")
  {
    const auto c = cuts::read_cut_file(csv);
    REQUIRE(c.has_value());
    const auto cpq = dir / "certified.parquet";
    REQUIRE(cuts::write_cut_file(cpq,
                                 cuts::CutFileFormat::parquet,
                                 c->table,
                                 c->manifest_text.value_or(""))
                .has_value());
    const auto r = p2e_solve(target("h_pq"), {}, 1, cpq.string());
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.first_lb == doctest::Approx(ref.lb).epsilon(1e-6));
  }
  SUBCASE("strict hot-start verification refuses an unsigned file")
  {
    auto p = target("h_strict");
    p.options.integrity_options.hot_start_cut_verify = "strict";
    p.options.integrity_options.cut_trust_dir = (dir / "trust").string();
    std::filesystem::create_directories(dir / "trust");
    ::chmod((dir / "trust").c_str(), 0755);
    const auto r = p2e_solve(std::move(p), {}, 1, csv.string());
    CHECK_FALSE(r.ok);
    CHECK(r.error.contains("hot_start_cut_verify=strict"));
  }
  SUBCASE("strict accepts a signed file; a tampered one is refused")
  {
    const auto key = test::ms_make_key();
    const auto trust = dir / "trust2";
    std::filesystem::create_directories(trust);
    ::chmod(trust.c_str(), 0755);
    p2e_spit(trust / "k.pub", test::ms_public_key_text(key));
    ::chmod((trust / "k.pub").c_str(), 0644);
    const auto mtext = p2e_slurp(cuts::manifest_path_for(csv));
    p2e_spit(cuts::signature_path_for(csv), test::ms_sign(mtext, key));
    auto p = target("h_signed");
    p.options.integrity_options.hot_start_cut_verify = "strict";
    p.options.integrity_options.cut_trust_dir = trust.string();
    const auto ok = p2e_solve(p, {}, 1, csv.string());
    REQUIRE_MESSAGE(ok.ok, ok.error);
    CHECK(ok.first_lb == doctest::Approx(ref.lb).epsilon(1e-6));

    auto t = cuts::read_cut_csv(csv);
    REQUIRE(t.has_value());
    t->rows.front().rhs *= 0.5;
    p2e_spit(csv, cuts::write_cut_csv(*t));
    const auto bad = p2e_solve(std::move(p), {}, 1, csv.string());
    CHECK_FALSE(bad.ok);
    CHECK(bad.error.contains("payload hash mismatch"));
  }
  SUBCASE("a phase map dropping every phase leaves a cold start")
  {
    auto p = target("h_drop");
    p.options.integrity_options.hot_start_cut_phase_map = "99:1";
    const auto r = p2e_solve(std::move(p), {}, 1, csv.string());
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.first_lb < ref.lb - 1e-6);
  }
}

TEST_CASE(  // NOLINT
    "cut audit part 2 e2e: 5-year cuts at the boundary of a 2-year case, "
    "discount-rate change")
{
  constexpr double r_src = 0.12;
  constexpr double r_tgt = 0.05;
  constexpr double year = 8760.0;
  const auto dir = test::unique_test_dir("cut_audit_p2_long");
  const auto csv = dir / "cuts" / "five_year.csv";

  // ── source: 5 one-year phases at 12 % ───────────────────────────────
  auto source = p2e_years(5, r_src, dir / "src");
  source.options.integrity_options.cut_text_output = true;
  const auto src = p2e_solve(
      std::move(source), (dir / "cuts" / "five_year.parquet").string(), 60);
  REQUIRE_MESSAGE(src.ok, src.error);
  CHECK(src.lb == doctest::Approx(src.ub).epsilon(1e-6));
  REQUIRE(std::filesystem::exists(csv));
  const auto m = cuts::parse_manifest(p2e_slurp(cuts::manifest_path_for(csv)));
  REQUIRE(m.has_value());
  CHECK(m->annual_discount_rate == doctest::Approx(r_src));
  CHECK(m->horizon_hours == doctest::Approx(5 * year));

  // ── reference: one 5-year run at 5 % whose years 3..5 are discounted
  //    like the spliced cuts: df_t(T2) * df_s(t) / df_s(T2) ───────────
  const double t2 = 2 * year;
  auto reference = p2e_years(5, r_tgt, dir / "ref");
  for (std::size_t k = 2; k < reference.simulation.stage_array.size(); ++k) {
    const double tk = static_cast<double>(k) * year;  // stage start
    const double want = cuts::discount_factor_at(r_tgt, t2)
        * cuts::discount_factor_at(r_src, tk)
        / cuts::discount_factor_at(r_src, t2);
    reference.simulation.stage_array[k].discount_factor =
        want / cuts::discount_factor_at(r_tgt, tk);
  }
  const auto ref = p2e_solve(std::move(reference), {}, 60);
  REQUIRE_MESSAGE(ref.ok, ref.error);
  CHECK(ref.lb == doctest::Approx(ref.ub).epsilon(1e-6));

  const auto two_year = [&](const std::string& name, FutureCost fc)
  {
    auto p = p2e_years(2, r_tgt, dir / name);
    fc.uid = Uid {1};
    fc.name = "fcf";
    if (!fc.cuts_file) {
      fc.cuts_file = csv.string();
    }
    fc.mode = BoundaryCutsMode::separated;
    p.system.future_cost_array = {fc};
    return p;
  };

  // ── automatic splice: phase 2 selected, PV shifted to the new rate ──
  const auto automatic = p2e_solve(two_year("auto", {}), {}, 60);
  REQUIRE_MESSAGE(automatic.ok, automatic.error);
  CAPTURE(automatic.lb);
  CAPTURE(ref.lb);
  CHECK(automatic.lb == doctest::Approx(ref.lb).epsilon(1e-6));
  const auto spliced = dir / "auto" / "cuts_audit" / "five_year.spliced.csv";
  REQUIRE(std::filesystem::exists(spliced));
  const auto sm =
      cuts::parse_manifest(p2e_slurp(cuts::manifest_path_for(spliced)));
  REQUIRE(sm.has_value());
  CHECK(sm->annual_discount_rate == doctest::Approx(r_tgt));
  CHECK(sm->operations_json.contains("discount_shift"));

  SUBCASE("explicit overrides (phase map + manual scale) give the same")
  {
    FutureCost fc;
    fc.cut_splice = "off";
    fc.cut_phase_map = "2:2";
    fc.cut_scale = cuts::discount_factor_at(r_tgt, t2)
        / cuts::discount_factor_at(r_src, t2);
    const auto manual = p2e_solve(two_year("manual", fc), {}, 60);
    REQUIRE_MESSAGE(manual.ok, manual.error);
    CHECK(manual.lb == doctest::Approx(automatic.lb).epsilon(1e-9));
  }
  SUBCASE("explicit source rate + phase map under auto give the same")
  {
    FutureCost fc;
    fc.cut_phase_map = "2:2";
    fc.cut_source_discount_rate = r_src;
    const auto manual = p2e_solve(two_year("manual2", fc), {}, 60);
    REQUIRE_MESSAGE(manual.ok, manual.error);
    CHECK(manual.lb == doctest::Approx(automatic.lb).epsilon(1e-9));
  }
  SUBCASE("the same cuts as certified Parquet give the same")
  {
    const auto c = cuts::read_cut_file(csv);
    REQUIRE(c.has_value());
    const auto pq = dir / "five_year.parquet";
    REQUIRE(cuts::write_cut_file(pq,
                                 cuts::CutFileFormat::parquet,
                                 c->table,
                                 c->manifest_text.value_or(""))
                .has_value());
    FutureCost fc;
    fc.cuts_file = pq.string();
    const auto r = p2e_solve(two_year("pq", fc), {}, 60);
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.lb == doctest::Approx(automatic.lb).epsilon(1e-9));
  }
  SUBCASE(
      "a PLP-style source (rate 0, stage discount factors) splices the same")
  {
    // plp2gtopt keeps PLP's discount in the stage discount_factor
    // (1/FactTasa) with a zero annual rate: the same 12 % carried that way
    // must reach the same optimum through the manifest phase factors.
    auto plp_like = p2e_years(5, 0.0, dir / "src_plp");
    plp_like.simulation.annual_discount_rate = 0.0;
    for (std::size_t k = 0; k < plp_like.simulation.stage_array.size(); ++k) {
      plp_like.simulation.stage_array[k].discount_factor =
          cuts::discount_factor_at(r_src, static_cast<double>(k) * year);
    }
    plp_like.options.integrity_options.cut_text_output = true;
    const auto pcsv = dir / "cuts_plp" / "five_year.csv";
    const auto psrc =
        p2e_solve(std::move(plp_like),
                  (dir / "cuts_plp" / "five_year.parquet").string(),
                  60);
    REQUIRE_MESSAGE(psrc.ok, psrc.error);
    CHECK(psrc.lb == doctest::Approx(src.lb).epsilon(1e-6));
    const auto pm =
        cuts::parse_manifest(p2e_slurp(cuts::manifest_path_for(pcsv)));
    REQUIRE(pm.has_value());
    CHECK(pm->annual_discount_rate == doctest::Approx(0.0));
    CHECK(pm->stage_discount_overrides);
    // the factor at the end of year 2 is the override of year 3's stage
    const auto it = std::ranges::find_if(
        pm->phases,
        [](const auto& ph)
        { return std::abs(ph.end_hours - (2 * 8760.0)) < 1.0; });
    REQUIRE(it != pm->phases.end());
    CHECK(it->discount_factor_end
          == doctest::Approx(cuts::discount_factor_at(r_src, t2)));

    FutureCost fc;
    fc.cuts_file = pcsv.string();
    const auto r = p2e_solve(two_year("plp_like", fc), {}, 60);
    REQUIRE_MESSAGE(r.ok, r.error);
    CAPTURE(r.lb);
    CHECK(r.lb == doctest::Approx(ref.lb).epsilon(1e-6));
  }
  SUBCASE("splice off without overrides is NOT the optimum (control)")
  {
    FutureCost fc;
    fc.cut_splice = "off";
    fc.cut_phase_map = "2:2";
    const auto raw = p2e_solve(two_year("raw", fc), {}, 60);
    REQUIRE_MESSAGE(raw.ok, raw.error);
    CHECK(std::abs(raw.lb - ref.lb) > 1e-6 * std::abs(ref.lb));
  }
}
