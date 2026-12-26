// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_memory_checksum_options.cpp
 * @brief     sddp_options.memory_checksum: parsing, CLI, SDDP end to end
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 *   * JSON / merge / defaults / CLI (`--memory-checksum on|off`) / config
 *     file all reach `sddp_options.memory_checksum`;
 *   * SDDP under `low_memory_mode = compress` gives the same bounds with
 *     the option on and off, and the snapshots carry header v2 / v1;
 *   * a corruption injected into every restore (test hook) stops the run
 *     with a checksum error instead of solving a different LP.
 */

#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

struct MemckBounds
{
  double ub {0.0};
  double lb {0.0};
};

/// SDDP (5 iterations) on the 2-scene 3-phase hydro fixture under
/// `compress`, with the cross-scene dedup, @p checksum on/off.
/// @p during inspects the PlanningLP after every training iteration
/// (iteration callback: the compressed snapshots are alive); @p after
/// inspects it once `solve()` returned, i.e. after the simulation pass,
/// which drops every snapshot (`PlanningLP::drop_sim_snapshots`).
template<typename During, typename After>
[[nodiscard]] std::expected<MemckBounds, Error> memck_run_sddp(
    std::optional<bool> checksum,
    CompressionCodec codec,
    const During& during,
    After&& after)
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  planning.options.method = MethodType::sddp;
  planning.options.sddp_options.low_memory_mode = LowMemoryMode::compress;
  planning.options.sddp_options.memory_codec = codec;
  planning.options.sddp_options.memory_checksum = checksum;
  PlanningLP planning_lp(std::move(planning));

  const auto& po = planning_lp.options();
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 5;
  opts.convergence_tol = 1e-9;
  opts.stationary_tol = 0.0;
  opts.enable_api = false;
  opts.low_memory_mode = po.sddp_low_memory();
  opts.memory_codec = po.sddp_memory_codec();
  opts.memory_checksum = po.sddp_memory_checksum();
  SDDPMethod sddp(planning_lp, opts);
  sddp.set_iteration_callback(
      [&](const SDDPIterationResult& /*r*/)
      {
        during(planning_lp);
        return false;
      });
  auto results = sddp.solve();
  if (!results.has_value()) {
    return std::unexpected(results.error());
  }
  REQUIRE_FALSE(results->empty());
  std::forward<After>(after)(planning_lp);
  return MemckBounds {
      .ub = results->back().upper_bound,
      .lb = results->back().lower_bound,
  };
}

/// Backwards-compatible single-probe form (probe after `solve()`).
template<typename Probe>
[[nodiscard]] std::expected<MemckBounds, Error> memck_run_sddp(
    std::optional<bool> checksum, CompressionCodec codec, Probe&& probe)
{
  return memck_run_sddp(
      checksum, codec, [](PlanningLP&) {}, std::forward<Probe>(probe));
}

/// Every cell's snapshot header version (0 = no compressed snapshot).
[[nodiscard]] std::vector<int> memck_snapshot_versions(PlanningLP& plp)
{
  std::vector<int> out;
  const auto& sim = plp.simulation();
  for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
    for (const auto pi : iota_range<PhaseIndex>(0, sim.phase_count())) {
      out.push_back(
          plp.system(si, pi).linear_interface().snapshot_format_version());
    }
  }
  return out;
}

/// Header version of every deduplicated cell's shared base.
[[nodiscard]] std::vector<int> memck_base_versions(PlanningLP& plp)
{
  std::vector<int> out;
  const auto& sim = plp.simulation();
  for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
    for (const auto pi : iota_range<PhaseIndex>(0, sim.phase_count())) {
      const auto& li = plp.system(si, pi).linear_interface();
      if (li.is_snapshot_deduplicated()) {
        out.push_back(li.snapshot_base_format_version());
      }
    }
  }
  return out;
}

po::variables_map memck_parse_cli(const std::vector<std::string>& args)
{
  const auto desc = make_options_description();
  po::variables_map vm;
  po::store(po::command_line_parser(args).options(desc).allow_unregistered(),
            vm);
  po::notify(vm);
  return vm;
}

}  // namespace

TEST_CASE("memory_checksum option - JSON, merge and defaults")  // NOLINT
{
  const auto unset = daw::json::from_json<SddpOptions>("{}");
  CHECK_FALSE(unset.memory_checksum.has_value());

  for (const bool v : {true, false}) {
    CAPTURE(v);
    const auto set = daw::json::from_json<SddpOptions>(
        std::format(R"({{"memory_checksum": {}}})", v));
    REQUIRE(set.memory_checksum.has_value());
    CHECK(set.memory_checksum.value_or(!v) == v);

    const auto rt = daw::json::from_json<SddpOptions>(daw::json::to_json(set));
    CHECK(rt.memory_checksum == set.memory_checksum);

    SddpOptions merged;
    merged.merge(SddpOptions {set});
    CHECK(merged.memory_checksum == set.memory_checksum);

    PlanningOptions po;
    po.sddp_options.memory_checksum = v;
    CHECK(PlanningOptionsLP {std::move(po)}.sddp_memory_checksum() == v);
  }

  // Default on everywhere (resolved option, SDDPOptions, LpMatrixOptions).
  CHECK(PlanningOptionsLP {PlanningOptions {}}.sddp_memory_checksum());
  CHECK(SDDPOptions {}.memory_checksum);
  CHECK(LpMatrixOptions {}.memory_checksum);
}

TEST_CASE("memory_checksum option - CLI flag and config file")  // NOLINT
{
  SUBCASE("--memory-checksum off / on / bare")
  {
    for (const auto& [arg, expect] :
         std::vector<std::pair<std::string, bool>> {
             {"off", false},
             {"on", true},
             {"false", false},
             {"true", true},
         })
    {
      CAPTURE(arg);
      const auto vm = memck_parse_cli({"--memory-checksum", arg});
      const auto opts = parse_main_options(vm, {});
      REQUIRE(opts.memory_checksum.has_value());
      CHECK(opts.memory_checksum.value_or(!expect) == expect);

      Planning planning;
      apply_cli_options(planning, opts);
      CHECK(planning.options.sddp_options.memory_checksum.value_or(!expect)
            == expect);
    }
    const auto bare =
        parse_main_options(memck_parse_cli({"--memory-checksum"}), {});
    CHECK(bare.memory_checksum.value_or(false));

    // Not given: the JSON value (or the default) is kept.
    const auto none = parse_main_options(memck_parse_cli({}), {});
    CHECK_FALSE(none.memory_checksum.has_value());
    Planning planning;
    planning.options.sddp_options.memory_checksum = false;
    apply_cli_options(planning, none);
    CHECK_FALSE(planning.options.sddp_options.memory_checksum.value_or(true));
  }

  SUBCASE("[gtopt] memory-checksum in the config file")
  {
    const auto path = gtopt::test::unique_test_path("memck_conf");
    std::ofstream(path) << "[gtopt]\nmemory-checksum = off\n";
    const auto o = load_gtopt_config_from(path);
    CHECK_FALSE(o.memory_checksum.value_or(true));
    std::filesystem::remove(path);
  }
}

TEST_CASE(
    "memory_checksum option - SDDP compress on/off same bounds")  // NOLINT
{
  // The format is read in the iteration callback, while the compressed
  // snapshots are alive: after `solve()` the simulation pass has dropped
  // them (`drop_sim_snapshots`), so `snapshot_format_version()` is 0 there
  // for every cell, on or off.
  for (const auto codec :
       {
           CompressionCodec::zstd,
           CompressionCodec::lz4,
           CompressionCodec::gzip,
           CompressionCodec::snappy,
       })
  {
    if (!is_codec_available(codec)) {
      continue;
    }
    const auto cname = codec_name(codec);
    CAPTURE(cname);

    struct Seen
    {
      int probes {0};
      int cells {0};
      int bad {0};
      int bases {0};
      int bad_bases {0};
    };
    const auto probe_into = [](Seen& seen, int expect)
    {
      return [&seen, expect](PlanningLP& plp)
      {
        ++seen.probes;
        for (const auto v : memck_snapshot_versions(plp)) {
          ++seen.cells;
          seen.bad += v == expect ? 0 : 1;
        }
        for (const auto v : memck_base_versions(plp)) {
          ++seen.bases;
          seen.bad_bases += v == expect ? 0 : 1;
        }
      };
    };
    const auto all_dropped = [](PlanningLP& plp)
    {
      for (const auto v : memck_snapshot_versions(plp)) {
        CHECK(v == 0);
      }
    };

    reset_compression_stats();
    Seen seen_on;
    const auto on =
        memck_run_sddp(std::nullopt,  // default: on
                       codec,
                       probe_into(seen_on, CompressedBuffer::kFormatChecksum),
                       all_dropped);
    REQUIRE(on.has_value());
    CHECK(seen_on.probes > 0);
    CHECK(seen_on.cells == seen_on.probes * 6);  // 2 scenes x 3 phases
    CHECK(seen_on.bad == 0);
    CHECK(seen_on.bases > 0);  // the cross-scene dedup is active
    CHECK(seen_on.bad_bases == 0);
    const auto stats_on = get_checksum_stats();
    CHECK(stats_on.n_hash > 0);
    CHECK(stats_on.n_verify > 0);
    CHECK(stats_on.n_mismatch == 0);

    reset_compression_stats();
    Seen seen_off;
    const auto off =
        memck_run_sddp(/*checksum=*/false,
                       codec,
                       probe_into(seen_off, CompressedBuffer::kFormatPlain),
                       all_dropped);
    REQUIRE(off.has_value());
    CHECK(seen_off.probes > 0);
    CHECK(seen_off.cells == seen_off.probes * 6);
    CHECK(seen_off.bad == 0);
    CHECK(seen_off.bases > 0);
    CHECK(seen_off.bad_bases == 0);
    const auto stats_off = get_checksum_stats();
    CHECK(stats_off.n_hash == 0);
    CHECK(stats_off.n_verify == 0);

    // Identical results: the checksum never changes the LP.
    CHECK(on->ub == doctest::Approx(off->ub).epsilon(1e-12));
    CHECK(on->lb == doctest::Approx(off->lb).epsilon(1e-12));
  }
}

TEST_CASE(  // NOLINT
    "memory_checksum option - injected corruption fails the SDDP run cleanly")
{
  if (!test_hooks_enabled()) {
    MESSAGE("GTOPT_TEST_HOOKS compiled out: skipped");
    return;
  }
  set_test_corrupt_decompressed(/*enable=*/true);
  std::string failure;
  try {
    const auto r = memck_run_sddp(
        /*checksum=*/true, CompressionCodec::zstd, [](PlanningLP&) {});
    if (r.has_value()) {
      failure = "<run succeeded>";
    } else {
      failure = r.error().message;
    }
  } catch (const MemoryChecksumError& e) {
    failure = e.what();
  } catch (const std::exception& e) {
    failure = e.what();
  }
  set_test_corrupt_decompressed(/*enable=*/false);
  CAPTURE(failure);
  CHECK(failure != "<run succeeded>");
  CHECK(failure.find("checksum mismatch") != std::string::npos);
  CHECK(get_checksum_stats().n_mismatch > 0);
}
