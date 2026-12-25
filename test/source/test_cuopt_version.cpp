// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cuopt_version.cpp
 * @brief     cuOpt version parsing and the pre-release gate (no GPU).
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `cuOptGetVersion` reports 26.12.0 for the 26.12.0a93 nightly, which then
 * passed every ">= 26.12" fix gate.  These pin the VERSION-file parser, the
 * runtime merge and the gate that treats a 26.12.0 pre-release as 26.11.
 */

#include <filesystem>
#include <optional>

#include <doctest/doctest.h>
#include <gtopt/cuopt_barrier_interior.hpp>
#include <gtopt/cuopt_presolve_default.hpp>
#include <gtopt/cuopt_version.hpp>

using namespace gtopt;

TEST_CASE("parse_cuopt_version - releases and pre-releases")  // NOLINT
{
  const auto check =
      [](std::string_view text, int major, int minor, int patch, bool pre)
  {
    CAPTURE(text);
    const auto v = parse_cuopt_version(text);
    REQUIRE(v.has_value());
    const auto got = v.value_or(CuOptVersion {});
    CHECK(got.major == major);
    CHECK(got.minor == minor);
    CHECK(got.patch == patch);
    CHECK(got.prerelease == pre);
  };
  check("26.10.1", 26, 10, 1, false);
  check("26.12.00", 26, 12, 0, false);
  check("26.08.00", 26, 8, 0, false);  // zero-padded is decimal
  check("26.12", 26, 12, 0, false);
  check("26.12.0a93", 26, 12, 0, true);
  // The wheel's VERSION file of the installed nightly, newline included.
  check("26.12.00a93.post261114050428\n", 26, 12, 0, true);
  check("26.08.00a98", 26, 8, 0, true);
  check("26.12.0rc1", 26, 12, 0, true);
  check("26.12.0b2", 26, 12, 0, true);
  check("26.12.0.dev5", 26, 12, 0, true);
  check("26.12.0.post1", 26, 12, 0, false);  // post-release of a final
  check("26.12.0+cu12", 26, 12, 0, false);  // local version label
  check("  26.12.1 ", 26, 12, 1, false);

  CHECK_FALSE(parse_cuopt_version("").has_value());
  CHECK_FALSE(parse_cuopt_version("   ").has_value());
  CHECK_FALSE(parse_cuopt_version("26").has_value());
  CHECK_FALSE(parse_cuopt_version("v26.12.0").has_value());
  CHECK_FALSE(parse_cuopt_version("26.x").has_value());
  static_assert(
      parse_cuopt_version("26.12.0a93").value_or(CuOptVersion {}).prerelease);
}

TEST_CASE("cuopt_gate_version - a 26.12.0 pre-release is not 26.12")  // NOLINT
{
  const auto gate = [](std::string_view text)
  {
    return cuopt_gate_version(
        parse_cuopt_version(text).value_or(CuOptVersion {}));
  };

  SUBCASE("finals gate as themselves")
  {
    CHECK(gate("26.12.0").major == 26);
    CHECK(gate("26.12.0").minor == 12);
    CHECK(gate("26.10.1").minor == 10);
  }
  SUBCASE("X.Y.0 pre-release gates as the line before X.Y")
  {
    const auto g = gate("26.12.0a93");
    CHECK(g.major == 26);
    CHECK(g.minor == 11);
    const auto g0 = gate("27.0.0a1");
    CHECK(g0.major == 26);
    CHECK(g0.minor == 99);
  }
  SUBCASE("a pre-release of a patch release follows X.Y.0")
  {
    CHECK(gate("26.12.1rc1").minor == 12);
  }
  SUBCASE("the fix gates follow")
  {
    const auto pre = gate("26.12.0a93");
    const auto fin = gate("26.12.0");
    // #1082: LPs keep presolve OFF on the nightly, PSLP on final.
    CHECK(cuopt_default_presolve(false, pre.major, pre.minor)
          == k_cuopt_presolve_off);
    CHECK(cuopt_default_presolve(false, fin.major, fin.minor)
          == k_cuopt_presolve_pslp);
    // #1093: lone-barrier vertex.
    CHECK_FALSE(cuopt_barrier_presolve_off(
        k_cuopt_method_barrier, false, pre.major, pre.minor));
    CHECK(cuopt_barrier_presolve_off(
        k_cuopt_method_barrier, false, fin.major, fin.minor));
    // The WSL2 barrier guard ends at 26.10, so both run lone barrier; a
    // 26.10.0 pre-release still gates before it.
    CHECK_FALSE(cuopt_barrier_guarded_on_host(
        LPAlgo::barrier, /*wsl=*/true, pre.major, pre.minor));
    CHECK_FALSE(cuopt_barrier_guarded_on_host(
        LPAlgo::barrier, /*wsl=*/true, fin.major, fin.minor));
    const auto pre10 = gate("26.10.0a5");
    CHECK(cuopt_barrier_guarded_on_host(
        LPAlgo::barrier, /*wsl=*/true, pre10.major, pre10.minor));
  }
}

TEST_CASE(
    "cuopt_runtime_version - VERSION file only when it matches")  // NOLINT
{
  const auto nightly = parse_cuopt_version("26.12.00a93.post261114050428");
  SUBCASE("matching file: pre-release flag taken")
  {
    const auto v = cuopt_runtime_version(26, 12, 0, nightly);
    CHECK(v.prerelease);
    CHECK(v.same_numbers(26, 12, 0));
  }
  SUBCASE("file of another release: ignored")
  {
    CHECK_FALSE(cuopt_runtime_version(26, 12, 1, nightly).prerelease);
    CHECK_FALSE(cuopt_runtime_version(26, 10, 1, nightly).prerelease);
  }
  SUBCASE("no file (conda / source install): final")
  {
    CHECK_FALSE(cuopt_runtime_version(26, 12, 0, std::nullopt).prerelease);
  }
}

TEST_CASE("cuopt_version_file_for_library - wheel layout")  // NOLINT
{
  const std::filesystem::path lib {
      "/x/site-packages/libcuopt_mathopt/lib64/libcuopt_mathopt.so"};
  CHECK(cuopt_version_file_for_library(lib)
        == std::filesystem::path {"/x/site-packages/libcuopt_mathopt/VERSION"});
}
