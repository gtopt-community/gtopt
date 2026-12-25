// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sealed_mode.cpp
 * @brief     Sealed build: mode switch, built-in solver backends, refusals
 *            (verified loading: test_sealed_loader.cpp)
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/install_manifest.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/sealed_mode.hpp>
#include <gtopt/solver_registry.hpp>

using namespace gtopt;

namespace
{

/// Restores sealed mode (normal builds) at scope exit.
struct SealedGuard
{
  explicit SealedGuard(bool on) { sealed::set_active_for_testing(on); }
  SealedGuard(const SealedGuard&) = delete;
  SealedGuard& operator=(const SealedGuard&) = delete;
  SealedGuard(SealedGuard&&) = delete;
  SealedGuard& operator=(SealedGuard&&) = delete;
  ~SealedGuard() { sealed::set_active_for_testing(/*on=*/false); }
};

// ── A fake built-in backend: delegates to the process's default solver ──

std::string& delegate_solver()
{
  static std::string name;
  return name;
}

int fake_abi()
{
  return k_solver_abi_version;
}
int wrong_abi()
{
  return k_solver_abi_version + 1;
}
const char* fake_name()
{
  return "gtopt_test_builtin";
}
const char* empty_name()
{
  return "";
}
const char* const* fake_solvers()
{
  static constexpr std::array<const char*, 2> names {
      "gtopt_test_builtin_lp",
      nullptr,
  };
  return names.data();
}
const char* const* no_solvers()
{
  static constexpr std::array<const char*, 1> names {nullptr};
  return names.data();
}
SolverBackend* fake_create(const char* /*solver_name*/)
{
  return SolverRegistry::instance().create(delegate_solver()).release();
}
double fake_infinity(const char* /*solver_name*/)
{
  return SolverRegistry::instance()
      .plugin_infinity(delegate_solver())
      .value_or(1e30);
}

BuiltinSolverPlugin fake_plugin()
{
  return {
      .abi_version = &fake_abi,
      .name = &fake_name,
      .solver_names = &fake_solvers,
      .create = &fake_create,
      .infinity = &fake_infinity,
      .resource_descriptor = nullptr,
  };
}

bool any_contains(const std::vector<std::string>& lines, std::string_view s)
{
  return std::ranges::any_of(
      lines, [s](const std::string& l) { return l.contains(s); });
}

}  // namespace

TEST_CASE("sealed::active follows the build and the test override")  // NOLINT
{
  if (sealed::built_sealed()) {
    // A sealed build cannot be unsealed.
    const SealedGuard guard {/*on=*/false};
    CHECK(sealed::active());
  } else {
    CHECK_FALSE(sealed::active());
    {
      const SealedGuard guard {/*on=*/true};
      CHECK(sealed::active());
    }
    CHECK_FALSE(sealed::active());
  }
}

TEST_CASE("sealed::load_refusal names the module and the marker")  // NOLINT
{
  const auto msg = sealed::load_refusal(
      "solver plugin", "/opt/x/libgtopt_solver_evil.so", "not listed");
  CHECK(msg.find("solver plugin") != std::string::npos);
  CHECK(msg.find("/opt/x/libgtopt_solver_evil.so") != std::string::npos);
  CHECK(msg.find(sealed::refusal_marker) != std::string::npos);
  CHECK(msg.find("sealed build") != std::string::npos);
  CHECK(msg.find("not listed") != std::string::npos);
  CHECK(msg.find("install manifest") != std::string::npos);
}

TEST_CASE("builtin_plugin_problem validates the entry table")  // NOLINT
{
  SUBCASE("valid")
  {
    CHECK(builtin_plugin_problem(fake_plugin()).empty());
  }
  SUBCASE("missing required entry")
  {
    auto p = fake_plugin();
    p.create = nullptr;
    CHECK(builtin_plugin_problem(p).find("missing") != std::string::npos);
    p = fake_plugin();
    p.name = nullptr;
    CHECK_FALSE(builtin_plugin_problem(p).empty());
    p = fake_plugin();
    p.solver_names = nullptr;
    CHECK_FALSE(builtin_plugin_problem(p).empty());
    p = fake_plugin();
    p.abi_version = nullptr;
    CHECK_FALSE(builtin_plugin_problem(p).empty());
  }
  SUBCASE("optional entries may be null")
  {
    auto p = fake_plugin();
    p.infinity = nullptr;
    p.resource_descriptor = nullptr;
    CHECK(builtin_plugin_problem(p).empty());
  }
  SUBCASE("ABI mismatch")
  {
    auto p = fake_plugin();
    p.abi_version = &wrong_abi;
    CHECK(builtin_plugin_problem(p).find("ABI") != std::string::npos);
  }
  SUBCASE("no name")
  {
    auto p = fake_plugin();
    p.name = &empty_name;
    CHECK(builtin_plugin_problem(p).find("no name") != std::string::npos);
  }
  SUBCASE("no solver")
  {
    auto p = fake_plugin();
    p.solver_names = &no_solvers;
    CHECK(builtin_plugin_problem(p).find("no solver") != std::string::npos);
  }
}

TEST_CASE("set_builtin_solver_plugins installs the table")  // NOLINT
{
  const auto saved = builtin_solver_plugins();
  const std::array table {fake_plugin(), fake_plugin()};
  set_builtin_solver_plugins(table);
  CHECK(builtin_solver_plugins().size() == 2);
  CHECK(builtin_solver_plugins().data() == table.data());
  set_builtin_solver_plugins(saved);
  CHECK(builtin_solver_plugins().size() == saved.size());
}

TEST_CASE(
    "SolverRegistry refuses plugins without an install manifest")  // NOLINT
{
  auto& reg = SolverRegistry::instance();
  const SealedGuard guard {/*on=*/true};
  const auto before = reg.load_errors().size();
  // The test binary runs from a build tree: no install manifest, so no
  // file is trusted and the refusal comes before the file is looked at.
  const std::filesystem::path plugin = "/nonexistent/libgtopt_solver_x.so";
  CHECK_FALSE(reg.load_plugin(plugin));
  const auto& errors = reg.load_errors();
  REQUIRE(errors.size() == before + 1);
  CHECK(errors.back().find(sealed::refusal_marker) != std::string::npos);
  CHECK(errors.back().find("libgtopt_solver_x.so") != std::string::npos);
}

TEST_CASE("SolverRegistry registers a built-in backend")  // NOLINT
{
  auto& reg = SolverRegistry::instance();
  REQUIRE_FALSE(reg.has_solver("gtopt_test_builtin_lp"));

  REQUIRE(reg.register_builtin_plugin(fake_plugin()));
  CHECK(reg.has_solver("gtopt_test_builtin_lp"));
  const auto solvers = reg.available_solvers();
  CHECK(std::ranges::contains(solvers, std::string {"gtopt_test_builtin_lp"}));

  // Listed as built in, with no file.
  const auto reports = reg.plugin_reports();
  const auto it =
      std::ranges::find_if(reports,
                           [](const PluginReport& r)
                           { return r.plugin_name == "gtopt_test_builtin"; });
  REQUIRE(it != reports.end());
  CHECK(it->path == std::filesystem::path {"<built-in>"});
  CHECK(it->build_tag_check.status == "built-in");

  SUBCASE("a second registration of the same name is ignored")
  {
    CHECK_FALSE(reg.register_builtin_plugin(fake_plugin()));
  }
  SUBCASE("an invalid entry is refused and reported")
  {
    auto bad = fake_plugin();
    bad.abi_version = &wrong_abi;
    const auto before = reg.load_errors().size();
    CHECK_FALSE(reg.register_builtin_plugin(bad));
    REQUIRE(reg.load_errors().size() == before + 1);
    CHECK(any_contains(reg.load_errors(), "ABI version"));
  }
  SUBCASE("the backend solves an LP (delegating to the default solver)")
  {
    std::string def;
    try {
      def = std::string {reg.default_solver()};
    } catch (const std::exception&) {
      def.clear();
    }
    if (!def.empty() && def != "gtopt_test_builtin_lp") {
      delegate_solver() = def;
      CHECK(reg.plugin_infinity("gtopt_test_builtin_lp").has_value());
      LinearInterface li {"gtopt_test_builtin_lp"};
      const auto x = li.add_col(SparseCol {
          .uppb = 4.0,
          .cost = -3.0,
      });
      const auto y = li.add_col(SparseCol {
          .uppb = 3.0,
          .cost = -2.0,
      });
      SparseRow row;
      row[x] = 1.0;
      row[y] = 2.0;
      row.uppb = 8.0;
      (void)li.add_row(row);
      const auto r = li.initial_solve(SolverOptions {});
      REQUIRE(r.has_value());
      CHECK(r.value_or(-1) == 0);
      // x = 4, y = 2: objective -16.
      CHECK(li.get_obj_value_raw() == doctest::Approx(-16.0));
      // A built-in backend is never probed on first use (only plugins
      // loaded by `load_plugins_unprobed` are): its factory calls back
      // into the registry, whose mutex the probing thread holds across
      // the fork, so the probe child deadlocked (internal #1120).
      CHECK(reg.validation_probe_count("gtopt_test_builtin_lp") == 0);
    }
  }

  CHECK(reg.unregister_builtin_plugin("gtopt_test_builtin"));
  CHECK_FALSE(reg.has_solver("gtopt_test_builtin_lp"));
  CHECK_FALSE(reg.unregister_builtin_plugin("gtopt_test_builtin"));
}

TEST_CASE("unregister_builtin_plugin never removes a loaded plugin")  // NOLINT
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  for (const auto& rep : reg.plugin_reports()) {
    if (rep.path != std::filesystem::path {"<built-in>"}) {
      CHECK_FALSE(reg.unregister_builtin_plugin(rep.plugin_name));
    }
  }
}

TEST_CASE("install_manifest::sealed_default_verify")  // NOLINT
{
  // The test binary runs from a build tree (no install marker): the
  // sealed default check stays off, sealed or not.
  {
    const SealedGuard guard {/*on=*/true};
    CHECK_FALSE(install_manifest::sealed_default_verify());
  }
  if (!sealed::built_sealed()) {
    CHECK_FALSE(install_manifest::sealed_default_verify());
  }
}
