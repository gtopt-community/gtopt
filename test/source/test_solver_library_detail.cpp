// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solver_library_detail.cpp
 * @brief     Solver-library self-description (gtopt --version / --solvers)
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * internal #1120: `gtopt --version` / `--solvers` name the actual build of
 * each solver library -- for HiGHS the gtopt fork, its githash and HiPO.
 */

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/highs_library_description.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/solver_build_info.hpp>
#include <gtopt/solver_registry.hpp>

#include "test_paths.hpp"

using namespace gtopt;

namespace
{

constexpr std::string_view k_tag = "gtopt-1.16.1-dse.5";
constexpr std::string_view k_commit =
    "47258c7ee4573e5ba1843f3beb257c86e10962c8";

/// `KEY=VALUE` of tools/highs_pin.sh, "" when unreadable.
[[maybe_unused]] std::string highs_pin_value(const std::filesystem::path& file,
                                             std::string_view key)
{
  std::ifstream in {file};
  const std::string prefix = std::string {key} + "=";
  for (std::string line; std::getline(in, line);) {
    if (line.starts_with(prefix)) {
      return line.substr(prefix.size());
    }
  }
  return {};
}

}  // namespace

TEST_CASE("describe_highs_library names the fork, githash and HiPO")  // NOLINT
{
  SUBCASE("pinned fork by commit prefix, HiPO")
  {
    CHECK(describe_highs_library({
              .version = "1.16.1",
              .githash = "47258c7ee",
              .pinned_fork_tag = k_tag,
              .pinned_fork_commit = k_commit,
              .dse_options = true,
              .hipo = true,
          })
          == "HiGHS 1.16.1 (gtopt-community/HiGHS-dse gtopt-1.16.1-dse.5, "
             "githash 47258c7ee, HiPO)");
  }

  SUBCASE("pinned fork by the exact tag (annotated tag clone)")
  {
    CHECK(describe_highs_library({
              .version = "1.16.1",
              .githash = k_tag,
              .pinned_fork_tag = k_tag,
              .pinned_fork_commit = k_commit,
              .dse_options = true,
              .hipo = false,
          })
          == "HiGHS 1.16.1 (gtopt-community/HiGHS-dse gtopt-1.16.1-dse.5, "
             "githash gtopt-1.16.1-dse.5, no HiPO)");
  }

  SUBCASE("fork options but another commit: not the pinned fork")
  {
    CHECK(describe_highs_library({
              .version = "1.16.1",
              .githash = "0123abcd9",
              .pinned_fork_tag = k_tag,
              .pinned_fork_commit = k_commit,
              .dse_options = true,
              .hipo = true,
          })
          == "HiGHS 1.16.1 (gtopt-community/HiGHS-dse, not the pinned "
             "gtopt-1.16.1-dse.5, githash 0123abcd9, HiPO)");
  }

  SUBCASE("upstream HiGHS: no fork named")
  {
    CHECK(describe_highs_library({
              .version = "1.16.1",
              .githash = "ae2dc9ee9",
              .pinned_fork_tag = k_tag,
              .pinned_fork_commit = k_commit,
              .dse_options = false,
              .hipo = false,
          })
          == "HiGHS 1.16.1 (githash ae2dc9ee9, no HiPO)");
  }

  SUBCASE("plugin built without the pin, no githash")
  {
    CHECK(describe_highs_library({
              .version = "1.16.1",
              .dse_options = true,
              .hipo = true,
          })
          == "HiGHS 1.16.1 (gtopt-community/HiGHS-dse, HiPO)");
  }
}

TEST_CASE("highs_githash_is_pinned_fork accepts tag or >= 7 hex")  // NOLINT
{
  CHECK(highs_githash_is_pinned_fork("47258c7ee", k_tag, k_commit));
  CHECK(highs_githash_is_pinned_fork("47258c7", k_tag, k_commit));
  CHECK(highs_githash_is_pinned_fork(k_commit, k_tag, k_commit));
  CHECK(highs_githash_is_pinned_fork(k_tag, k_tag, k_commit));
  CHECK_FALSE(highs_githash_is_pinned_fork("47258c", k_tag, k_commit));
  CHECK_FALSE(highs_githash_is_pinned_fork("", k_tag, k_commit));
  CHECK_FALSE(highs_githash_is_pinned_fork("ae2dc9ee9", k_tag, k_commit));
  CHECK_FALSE(highs_githash_is_pinned_fork("47258c7ee", "", ""));
}

TEST_CASE("copy_c_text / read_c_text are bounded")  // NOLINT
{
  SUBCASE("short text round-trips")
  {
    std::array<char, 8> buf {};
    copy_c_text(buf, "abc");
    CHECK(read_c_text(buf) == "abc");
    CHECK(buf[3] == '\0');
  }

  SUBCASE("long text is truncated and NUL-terminated")
  {
    std::array<char, 4> buf {};
    copy_c_text(buf, "abcdef");
    CHECK(read_c_text(buf) == "abc");
    CHECK(buf[3] == '\0');
  }

  SUBCASE("a missing terminator never over-reads")
  {
    std::array<char, 4> buf {'w', 'x', 'y', 'z'};
    CHECK(read_c_text(buf) == "wxyz");
  }
}

TEST_CASE("SolverLibraryDetail: bounded versioned write")  // NOLINT
{
  SolverLibraryDetail src {
      .struct_version = k_solver_library_detail_version,
  };
  copy_c_text(src.description, "HiGHS 1.16.1 (githash 47258c7ee, HiPO)");
  copy_c_text(src.build, "47258c7ee");

  SolverLibraryDetail dst {};
  CHECK(versioned_pod_write(src, &dst, static_cast<int>(sizeof dst))
        == k_solver_library_detail_version);
  CHECK(read_c_text(dst.description)
        == "HiGHS 1.16.1 (githash 47258c7ee, HiPO)");
  CHECK(read_c_text(dst.build) == "47258c7ee");

  // A host buffer that cannot hold the version field: refused, untouched.
  std::array<char, 2> tiny {'q', 'q'};
  CHECK(versioned_pod_write(src, tiny.data(), static_cast<int>(tiny.size()))
        == -1);
  CHECK(tiny[0] == 'q');
}

TEST_CASE("solver_library_summary: description, else version")  // NOLINT
{
  SUBCASE("the plugin's own description wins")
  {
    const SolverLibraryReport lib {
        .solver = "highs",
        .runtime = {.major = 1, .minor = 16, .patch = 1},
        .library_description = "HiGHS 1.16.1 (githash 47258c7ee, HiPO)",
    };
    CHECK(solver_library_summary(lib)
          == "HiGHS 1.16.1 (githash 47258c7ee, HiPO)");
  }

  SUBCASE("fallback: runtime version and build-id")
  {
    const SolverLibraryReport lib {
        .solver = "cplex",
        .compiled = {.major = 22, .minor = 1, .patch = 1},
        .runtime = {.major = 22, .minor = 1, .patch = 2},
        .library_build_id = "1a2b3c4d5e6f7a8b9c0d",
    };
    const auto s = solver_library_summary(lib);
    CHECK(s.starts_with("cplex 22.1.2 [build-id "));
  }

  SUBCASE("fallback: compiled version when runtime is unknown")
  {
    const SolverLibraryReport lib {
        .solver = "cbc",
        .compiled = {.major = 2, .minor = 10, .patch = 12},
    };
    CHECK(solver_library_summary(lib) == "cbc 2.10.12");
  }

  SUBCASE("fallback: nothing reported")
  {
    const SolverLibraryReport lib {.solver = "x"};
    CHECK(solver_library_summary(lib) == "x (version not reported)");
  }
}

TEST_CASE(  // NOLINT
    "solver library detail: each loaded solver describes its own build")
{
  // Extends the SolverLibraryReport identity of `gtopt --solvers` (the
  // runtime / compiled versions the plugin reports): a plugin that
  // describes its library must name the same version, and HiGHS also its
  // githash, the fork when it is the pinned one, and HiPO or not.
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  for (const auto& rep : reg.plugin_reports()) {
    for (const auto& lib : rep.solvers) {
      if (lib.library_description.empty()) {
        continue;
      }
      CAPTURE(lib.solver);
      CAPTURE(lib.library_description);
      const auto& v = lib.runtime.known() ? lib.runtime : lib.compiled;
      if (v.known()) {
        CHECK(lib.library_description.contains(v.str()));
      }
      if (lib.solver != "highs") {
        continue;
      }
      CHECK(lib.library_description.starts_with("HiGHS "));
      CHECK((lib.library_description.ends_with(", HiPO)")
             || lib.library_description.ends_with(", no HiPO)")));
      if (!lib.library_build.empty()) {
        CHECK(lib.library_description.contains("githash " + lib.library_build));
      }
#ifdef GTOPT_TEST_SOURCE_ROOT
      const auto pin =
          std::filesystem::path {GTOPT_TEST_SOURCE_ROOT} / "tools/highs_pin.sh";
      const auto tag = highs_pin_value(pin, "HIGHS_FORK_TAG");
      const auto commit = highs_pin_value(pin, "HIGHS_FORK_COMMIT");
      if (highs_githash_is_pinned_fork(lib.library_build, tag, commit)) {
        CHECK(lib.library_description.contains(std::string {k_highs_fork_repo}
                                               + " " + tag));
      }
#endif
    }
  }
}
