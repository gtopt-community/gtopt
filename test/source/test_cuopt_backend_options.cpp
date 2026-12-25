#include <doctest/doctest.h>

/**
 * @file      test_cuopt_backend_options.cpp
 * @brief     Unit tests for cuOpt pluggable LU / crossover option mapping.
 * @date      2026-12-17
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Pure host policy (no GPU, no cuOpt or HiGHS library required):
 *  - named values `native|gtlu` and `native|highs|off` translate to cuOpt's
 *    integer codes (notably `crossover_backend = off` -> 2, not bool 0),
 *  - defaults add nothing (cuOpt stays on native LU + native crossover),
 *  - GTOPT_CUOPT_* env overrides win over tuning files, invalid values drop,
 *  - probing a libhighs without highs_xover_* (or with the wrong ABI)
 *    degrades cleanly with a warning instead of failing the solve.
 */

// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <string_view>

#include <gtopt/cuopt_backend_options.hpp>
#include <gtopt/cuopt_mip_defaults.hpp>
#include <gtopt/cuopt_tolerances.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace cuopt_backend_options_test
{
namespace
{

auto translate(std::string_view key, std::string_view value)
{
  const auto keys = cuopt_backend_enum_keys();
  return translate_solver_cfg_value(keys, key, value);
}

/// A function pointer as the `void*` `dlsym` returns (the probe's
/// lookup signature).
template<typename Fn>
[[nodiscard]] void* as_symbol(Fn* fn) noexcept
{
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  return reinterpret_cast<void*>(fn);
}

}  // namespace
}  // namespace cuopt_backend_options_test

using namespace cuopt_backend_options_test;

TEST_CASE("cuOpt backend options - keys and defaults")  // NOLINT
{
  const auto keys = cuopt_backend_enum_keys();
  REQUIRE(keys.size() == 3);
  CHECK(keys[0].key == "simplex_factor_backend");
  CHECK(keys[1].key == "crossover_backend");
  CHECK(keys[2].key == "crossover_highs_cleanup");

  // No tuning file entries and no env: nothing is injected, so cuOpt keeps
  // its built-in native LU + native crossover defaults.
  SolverCfgPairs pairs;
  apply_cuopt_backend_env_overrides(
      pairs, [](const char*) -> const char* { return nullptr; });
  CHECK(pairs.empty());
}

TEST_CASE("cuOpt backend options - named values map to cuOpt codes")  // NOLINT
{
  CHECK(translate("simplex_factor_backend", "native").value_or("") == "0");
  CHECK(translate("simplex_factor_backend", "cuopt").value_or("") == "0");
  CHECK(translate("simplex_factor_backend", "gtlu").value_or("") == "1");
  CHECK(translate("simplex_factor_backend", "GTLU").value_or("") == "1");
  CHECK(translate("simplex_factor_backend", "0").value_or("") == "0");
  CHECK(translate("simplex_factor_backend", "1").value_or("") == "1");

  CHECK(translate("crossover_backend", "native").value_or("") == "0");
  CHECK(translate("crossover_backend", "highs").value_or("") == "1");
  CHECK(translate("crossover_backend", "HiGHS").value_or("") == "1");
  // Must hit the enum table, not the generic boolean off -> 0 (native).
  CHECK(translate("crossover_backend", "off").value_or("") == "2");
  CHECK(translate("crossover_backend", "none").value_or("") == "2");
  CHECK(translate("crossover_backend", "2").value_or("") == "2");

  // cuOpt fork 4b507511: 0 none, 1 HiGHS primal simplex, 2 cuOpt primal.
  CHECK(translate("crossover_highs_cleanup", "none").value_or("") == "0");
  CHECK(translate("crossover_highs_cleanup", "highs").value_or("") == "1");
  CHECK(translate("crossover_highs_cleanup", "cuopt").value_or("") == "2");
  CHECK(translate("crossover_highs_cleanup", "off").value_or("") == "0");
  CHECK(translate("crossover_highs_cleanup", "2").value_or("") == "2");
  CHECK_FALSE(translate("crossover_highs_cleanup", "fast").has_value());

  CHECK_FALSE(translate("simplex_factor_backend", "gpu").has_value());
  CHECK_FALSE(translate("crossover_backend", "fast").has_value());
  CHECK_FALSE(translate("crossover_backend", "on").has_value());
}

TEST_CASE("cuOpt backend options - tuning file keeps presolve and MIP policy")
// NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("cuopt_backend_opts");
  {
    std::ofstream out(dir / "cuopt.cfg");
    out << "[cuopt]\n"
        << "presolve = 2\n"
        << "method = 1\n"
        << "crossover = on\n"
        << "simplex_factor_backend = gtlu\n"
        << "crossover_backend = highs\n";
  }
  {
    std::ofstream out(dir / "cuopt.prm");
    out << "crossover_backend off\n";
  }
  const auto keys = cuopt_backend_enum_keys();
  const auto pairs =
      load_solver_cfg((dir / "cplex.prm").string(), "cuopt", keys);

  CHECK(cuopt_effective_param(pairs, "presolve").value_or("") == "2");
  CHECK(cuopt_effective_param(pairs, "method").value_or("") == "1");
  CHECK(cuopt_effective_param(pairs, "crossover").value_or("") == "1");
  CHECK(
      cuopt_effective_param(pairs, k_cuopt_simplex_factor_backend).value_or("")
      == "1");
  CHECK(cuopt_effective_param(pairs, k_cuopt_crossover_backend).value_or("")
        == "1");

  SolverCfgPairs mip_pairs = pairs;
  CHECK(apply_cuopt_mip_defaults(mip_pairs, /*is_mip=*/true));
  CHECK(cuopt_effective_param(mip_pairs, k_cuopt_mip_knapsack_cuts).value_or("")
        == "0");
  CHECK(cuopt_effective_param(mip_pairs, "presolve").value_or("") == "2");
}

TEST_CASE("cuOpt backend options - GTOPT_CUOPT_* env overrides file")  // NOLINT
{
  const std::map<std::string, std::string> env {
      {k_cuopt_factor_backend_env, "native"},
      {k_cuopt_crossover_backend_env, "off"},
  };
  SolverCfgPairs pairs {
      {"simplex_factor_backend", "1"},
      {"crossover_backend", "1"},
  };
  apply_cuopt_backend_env_overrides(
      pairs,
      [&](const char* name) -> const char*
      {
        const auto it = env.find(name);
        return it == env.end() ? nullptr : it->second.c_str();
      });
  CHECK(
      cuopt_effective_param(pairs, k_cuopt_simplex_factor_backend).value_or("")
      == "0");
  CHECK(cuopt_effective_param(pairs, k_cuopt_crossover_backend).value_or("")
        == "2");

  SUBCASE("invalid env value does not clobber the file setting")
  {
    SolverCfgPairs file_pairs {{"crossover_backend", "1"}};
    apply_cuopt_backend_env_overrides(file_pairs,
                                      [](const char* name) -> const char*
                                      {
                                        return std::string_view {name}
                                                == k_cuopt_crossover_backend_env
                                            ? "invalid"
                                            : nullptr;
                                      });
    CHECK(cuopt_effective_param(file_pairs, k_cuopt_crossover_backend)
              .value_or("")
          == "1");
  }
}

TEST_CASE("cuOpt backend options - rejection hint on older cuOpt")  // NOLINT
{
  CHECK(cuopt_backend_rejection_hint("simplex_factor_backend")
            .value_or("")
            .find("native LU")
        != std::string::npos);
  CHECK(cuopt_backend_rejection_hint("crossover_backend")
            .value_or("")
            .find("native crossover")
        != std::string::npos);
  CHECK(cuopt_backend_rejection_hint("crossover_highs_cleanup")
            .value_or("")
            .find("cuOpt's default")
        != std::string::npos);
  CHECK_FALSE(cuopt_backend_rejection_hint("presolve").has_value());
}

TEST_CASE("cuOpt backend options - libhighs for the crossover")  // NOLINT
{
  const auto prefix = gtopt::test::unique_test_dir("cuopt_highs_library");
  const auto plugins = prefix / "lib" / "gtopt" / "plugins";
  std::filesystem::create_directories(plugins);
  const auto touch = [](const std::filesystem::path& file)
  {
    std::ofstream(file) << "x";
    return file;
  };

  CHECK(cuopt_highs_library(plugins, "").empty());
  // never a name for the loader's search path
  CHECK(cuopt_highs_library("", "libhighs.so.1").empty());
  const auto in_prefix = touch(prefix / "lib" / "libhighs.so.1");
  CHECK(cuopt_highs_library(plugins, prefix / "gone.so") == in_prefix);
  const auto built = touch(prefix / "libhighs.so");
  CHECK(cuopt_highs_library(plugins, built) == built);
  const auto beside = touch(plugins / "libhighs.so.1");
  CHECK(cuopt_highs_library(plugins, built) == beside);

  SUBCASE("passed only to the HiGHS crossover")
  {
    SolverCfgPairs pairs {{"crossover_backend", "1"}};
    CHECK(apply_cuopt_highs_library(pairs, built) == built.string());
    CHECK(cuopt_effective_param(pairs, k_cuopt_crossover_highs_library)
              .value_or("")
          == built.string());
    // the last crossover_backend wins, as in cuOpt
    SolverCfgPairs native {{"crossover_backend", "1"},
                           {"crossover_backend", "0"}};
    CHECK(apply_cuopt_highs_library(native, built).empty());
    CHECK(native.size() == 2);
    SolverCfgPairs none;
    CHECK(apply_cuopt_highs_library(none, built).empty());
    CHECK(none.empty());
  }
  SUBCASE("the tuning file's own library wins")
  {
    SolverCfgPairs pairs {
        {"crossover_highs_library", "/opt/x/libhighs.so.1"},
        {"crossover_backend", "1"},
    };
    CHECK(apply_cuopt_highs_library(pairs, built) == "/opt/x/libhighs.so.1");
    CHECK(pairs.size() == 2);
  }
  SUBCASE("none found: nothing is passed")
  {
    SolverCfgPairs pairs {{"crossover_backend", "1"}};
    CHECK(apply_cuopt_highs_library(pairs, {}).empty());
    CHECK(pairs.size() == 1);
  }
  CHECK(cuopt_backend_rejection_hint("crossover_highs_library").has_value());
}

TEST_CASE("cuOpt backend options - LP crossover default is HiGHS")  // NOLINT
{
  const CuOptCrossoverDefaultInputs supported {
      .is_mip = false,
      .crossover = true,
      .chosen_elsewhere = false,
      .highs_available = true,
      .key_supported = true,
  };
  SUBCASE("unset: HiGHS, together with its library")
  {
    SolverCfgPairs pairs {{"presolve", "0"}};
    CHECK(apply_cuopt_crossover_default(pairs, supported));
    CHECK(cuopt_effective_param(pairs, k_cuopt_crossover_backend).value_or("")
          == "1");
    CHECK(apply_cuopt_highs_library(pairs, "/opt/x/libhighs.so.1")
          == "/opt/x/libhighs.so.1");
    CHECK(pairs.size() == 3);
  }
  SUBCASE("a choice of the tuning file or environment stays")
  {
    for (const std::string value : {"0", "1", "2"}) {
      CAPTURE(value);
      SolverCfgPairs pairs {{"crossover_backend", value}};
      CHECK_FALSE(apply_cuopt_crossover_default(pairs, supported));
      CHECK(pairs.size() == 1);
      CHECK(cuopt_effective_param(pairs, k_cuopt_crossover_backend).value_or("")
            == value);
    }
  }
  SUBCASE("any missing condition keeps cuOpt's own crossover")
  {
    auto mip = supported;
    mip.is_mip = true;
    auto off = supported;
    off.crossover = false;
    auto env = supported;
    env.chosen_elsewhere = true;
    auto no_highs = supported;
    no_highs.highs_available = false;
    auto old_cuopt = supported;
    old_cuopt.key_supported = false;
    for (const auto& in : {mip, off, env, no_highs, old_cuopt}) {
      SolverCfgPairs pairs;
      CHECK_FALSE(apply_cuopt_crossover_default(pairs, in));
      CHECK(pairs.empty());
    }
  }
}

TEST_CASE("cuOpt backend options - clean degradation without highs_xover_*")
// NOLINT
{
  SUBCASE("libhighs lacks highs_xover_* symbols")
  {
    const auto probe =
        probe_cuopt_highs_xover([](const char*) -> void* { return nullptr; });
    CHECK_FALSE(probe.available);
    CHECK(probe.warning.find("highs_xover_*") != std::string::npos);
    CHECK(probe.warning.find("native crossover") != std::string::npos);
  }

  SUBCASE("partial ABI (missing highs_xover_compute)")
  {
    const auto probe = probe_cuopt_highs_xover(
        [](const char* sym) -> void*
        {
          if (std::string_view {sym} == "highs_xover_abi_version") {
            return as_symbol(+[] -> std::uint32_t { return 1; });
          }
          if (std::string_view {sym} == "highs_xover_build_info") {
            return as_symbol(+[] -> const char* { return "partial"; });
          }
          return nullptr;
        });
    CHECK_FALSE(probe.available);
    CHECK_FALSE(probe.warning.empty());
  }

  SUBCASE("ABI version mismatch")
  {
    const auto probe = probe_cuopt_highs_xover(
        [](const char* sym) -> void*
        {
          if (std::string_view {sym} == "highs_xover_abi_version") {
            return as_symbol(+[] -> std::uint32_t { return 2; });
          }
          if (std::string_view {sym} == "highs_xover_build_info") {
            return as_symbol(+[] -> const char* { return "future-abi"; });
          }
          return as_symbol(+[] -> int { return 0; });
        });
    CHECK_FALSE(probe.available);
    CHECK(probe.warning.find("ABI") != std::string::npos);
  }

  SUBCASE("ABI v1 present")
  {
    const auto probe = probe_cuopt_highs_xover(
        [](const char* sym) -> void*
        {
          if (std::string_view {sym} == "highs_xover_abi_version") {
            return as_symbol(+[] -> std::uint32_t { return 1; });
          }
          if (std::string_view {sym} == "highs_xover_build_info") {
            return as_symbol(+[] -> const char*
                             { return "gtopt-1.16.1-dse.3 IPX"; });
          }
          if (std::string_view {sym} == "highs_xover_compute") {
            return as_symbol(+[] -> int { return 0; });
          }
          return nullptr;
        });
    CHECK(probe.available);
    CHECK(probe.build_info == "gtopt-1.16.1-dse.3 IPX");
    CHECK(probe.warning.empty());
  }
}

TEST_CASE("cuOpt backend options - optimal_eps is no gap below 1e-6")  // NOLINT
{
  SUBCASE("the default of scale_objective 1000")
  {
    const auto t = cuopt_tolerances(1e-9, /*is_mip=*/false, /*robust=*/false);
    CHECK(t.relative_gap.value_or(-1.0) == doctest::Approx(1e-6));
    CHECK(t.absolute_dual.value_or(-1.0) == doctest::Approx(1e-9));
  }
  SUBCASE("a looser value sets both")
  {
    const auto t = cuopt_tolerances(1e-3, /*is_mip=*/false, /*robust=*/false);
    CHECK(t.relative_gap.value_or(-1.0) == doctest::Approx(1e-3));
    CHECK(t.absolute_dual.value_or(-1.0) == doctest::Approx(1e-3));
  }
  SUBCASE("unset or not positive: an LP still gets the gap of 1e-6")
  {
    for (const auto eps : {std::optional<double> {}, std::optional {0.0}}) {
      const auto lp = cuopt_tolerances(eps, /*is_mip=*/false, /*robust=*/false);
      CHECK(lp.relative_gap.value_or(-1.0) == doctest::Approx(1e-6));
      CHECK_FALSE(lp.absolute_dual.has_value());
      const auto mip = cuopt_tolerances(eps, /*is_mip=*/true, /*robust=*/false);
      CHECK_FALSE(mip.relative_gap.has_value());
      CHECK_FALSE(mip.absolute_dual.has_value());
    }
  }
  SUBCASE("a MIP keeps the dual tolerance of cuOpt")
  {
    const auto t = cuopt_tolerances(1e-9, /*is_mip=*/true, /*robust=*/false);
    CHECK(t.relative_gap.value_or(-1.0) == doctest::Approx(1e-6));
    CHECK_FALSE(t.absolute_dual.has_value());
  }
  SUBCASE("a retry asks for a looser gap")
  {
    const auto t = cuopt_tolerances(1e-8, /*is_mip=*/false, /*robust=*/true);
    CHECK(t.relative_gap.value_or(-1.0) == doctest::Approx(1e-5));
    CHECK(t.absolute_dual.value_or(-1.0) == doctest::Approx(1e-8));
  }
}
