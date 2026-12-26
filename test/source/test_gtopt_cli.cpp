/**
 * @file      test_gtopt_cli.cpp
 * @brief     Unit tests for the gtopt command-line front end (gtopt_cli)
 * @date      2026-11-22
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Drives `gtopt_cli_main()` — the body of the standalone binary's
 * `main()` — in-process with an argument vector and string streams:
 * informational sub-commands, CLI parse errors, the input-error /
 * success exit codes of a real run, and the logging side effects.
 */

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/build_info.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/gtopt_cli.hpp>
#include <gtopt/json/json_option_registry.hpp>
#include <gtopt/json_schema.hpp>
#include <gtopt/kappa_mode.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/names_registry.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/platform/dynlib.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/security_checks.hpp>
#include <gtopt/solver_registry.hpp>
#include <spdlog/spdlog.h>

#include "config_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// Restores the global spdlog level that gtopt_cli_main() changes.
struct SpdlogLevelGuard
{
  spdlog::level::level_enum saved {spdlog::get_level()};
  SpdlogLevelGuard() = default;
  SpdlogLevelGuard(const SpdlogLevelGuard&) = delete;
  SpdlogLevelGuard& operator=(const SpdlogLevelGuard&) = delete;
  SpdlogLevelGuard(SpdlogLevelGuard&&) = delete;
  SpdlogLevelGuard& operator=(SpdlogLevelGuard&&) = delete;
  ~SpdlogLevelGuard() { spdlog::set_level(saved); }
};

struct CliRun
{
  int code {-1};
  std::string out;
  std::string err;
};

CliRun run_cli(const std::vector<std::string>& args)
{
  const SpdlogLevelGuard guard;
  std::ostringstream out;
  std::ostringstream err;
  const int code = gtopt_cli_main(args, out, err, /*stdout_is_tty=*/true);
  return CliRun {
      .code = code,
      .out = out.str(),
      .err = err.str(),
  };
}

/// Fresh, empty per-test scratch directory.
std::filesystem::path scratch_dir(const std::string& name)
{
  return gtopt::test::unique_test_dir("cli_" + name);
}

// One bus, one 10 $/MWh generator, one 50 MW demand, one 1 h block:
// optimal objective = 50 MWh * 10 $/MWh = 500 $ (before scaling).
constexpr auto tiny_case_json = R"({
  "options": {
    "output_format": "csv",
    "output_compression": "uncompressed",
    "model_options": {"demand_fail_cost": 1000}
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "cli_tiny",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
    ],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}]
  }
})";

std::filesystem::path write_tiny_case(const std::filesystem::path& dir)
{
  const auto path = dir / "cli_tiny.json";
  std::ofstream(path) << tiny_case_json;
  return path;
}

bool contains(const std::string& haystack, std::string_view needle)
{
  return haystack.contains(needle);
}

}  // namespace

TEST_CASE("gtopt_cli_main - informational commands")  // NOLINT
{
  SUBCASE("--help prints options, examples and output layout")
  {
    const auto r = run_cli({"--help"});
    CHECK(r.code == 0);
    CHECK(contains(r.out, "--lp-only"));
    CHECK(contains(r.out, "Examples\n========"));
    CHECK(contains(r.out, "Outputs\n======="));
    CHECK(r.err.empty());
  }

  SUBCASE("-h short flag is the same as --help")
  {
    CHECK(run_cli({"-h"}).out == run_cli({"--help"}).out);
  }

  SUBCASE("--help does not list the deprecated flags")
  {
    const auto r = run_cli({"--help"});
    // Only the option list: the examples below it are free text.
    const auto options = r.out.substr(0, r.out.find("Examples\n========"));
    for (const auto flag : deprecated_cli_flags) {
      CAPTURE(flag);
      CHECK_FALSE(contains(options, std::format("     --{} ", flag)));
      CHECK_FALSE(contains(options, std::format("[ --{} ]", flag)));
    }
    CHECK_FALSE(contains(options, "deprecated shorthand"));
    // Their replacements are listed.
    CHECK(contains(options, "--set"));
    CHECK(contains(options, "--cpu-factor"));
  }

  SUBCASE("--help shows the compiled-in --plugin-check default")
  {
    const auto r = run_cli({"--help"});
    CHECK(contains(r.out, "--plugin-check"));
    CHECK(contains(r.out, "GTOPT_PLUGIN_CHECK_DEFAULT"));
  }

  SUBCASE("--version: build version, then the plugin check mode")
  {
    const test::config::ScopedEnv no_check {"GTOPT_PLUGIN_CHECK", std::nullopt};
    const test::config::ScopedEnv no_sec {"GTOPT_SECURITY_CHECKS",
                                          std::nullopt};
    const auto r = run_cli({"--version"});
    CHECK(r.code == 0);
    CHECK(r.out
          == build_info().version_string() + "\n"
              + std::format("plugin check: {} (compiled default)\n",
                            k_plugin_check_default_name)
              + effective_security_checks().describe() + "\n"
              + describe_kappa_mode() + "\n"
              + std::format(
                  "defaults file: {} (schema {}, sha256 {}, verified)\n",
                  builtin_defaults().path().string(),
                  builtin_defaults().schema_version(),
                  builtin_defaults().sha256())
              + describe_solver_libraries(SolverRegistry::instance()));
  }

  SUBCASE("--version opens only the open-source plugins, unprobed")
  {
    const auto r = run_cli({"--version"});
    CHECK(r.code == 0);
    CHECK(contains(r.out,
                   "  (run `gtopt --solvers` for all solver libraries)\n"));
    for (const auto* commercial : {"cplex", "gurobi", "mindopt", "cuopt"}) {
      CAPTURE(commercial);
      CHECK_FALSE(contains(r.out, std::format("\n  {:<10} ", commercial)));
    }
  }

  SUBCASE("--version restores the default logger after loading plugins")
  {
    // The plugin-load logs of --version go to a stderr-only, warn-level
    // logger (never stdout); the caller's logger is back afterwards.
    const auto before = spdlog::default_logger();
    const auto r = run_cli({"--version"});
    CHECK(r.code == 0);
    CHECK(spdlog::default_logger() == before);
  }

  SUBCASE("--version names each solver library build (#1120)")
  {
    const auto r = run_cli({"--version"});
    CHECK(r.code == 0);
    CHECK(contains(r.out, "\nLP solver libraries:\n"));
    // `head -1` stays the bare gtopt version.
    CHECK(r.out.starts_with(build_info().version_string() + "\n"));
    for (const auto& rep : SolverRegistry::instance().plugin_reports()) {
      for (const auto& lib : rep.solvers) {
        CHECK(contains(
            r.out,
            std::format(
                "  {:<10} {}\n", lib.solver, solver_library_summary(lib))));
        if (lib.solver == "highs") {
          CHECK(contains(r.out, "HiGHS "));
          CHECK(contains(r.out, "HiPO)"));
        }
      }
    }
  }

  SUBCASE("--version / --solvers show the security-check mode")
  {
    const test::config::ScopedEnv no_sec {"GTOPT_SECURITY_CHECKS",
                                          std::nullopt};
    // gtoptTests runs from the build tree: auto resolves to light.
    auto r = run_cli({"--version"});
    CHECK(r.code == 0);
    CHECK(contains(r.out,
                   "\nsecurity checks: light (auto: no install marker; "
                   "--security-checks full to force)\n"));
    // No install-marker path in --version (it lands in bug reports).
    CHECK_FALSE(contains(r.out, "gtopt-installed"));

    r = run_cli({"--security-checks", "full", "--version"});
    CHECK(r.code == 0);
    CHECK(
        contains(r.out, "\nsecurity checks: full (from --security-checks)\n"));
    set_security_checks_cli(std::nullopt);

    r = run_cli({"--security-checks", "paranoid", "--version"});
    CHECK(r.code == 2);
    CHECK(contains(r.out + r.err, "--security-checks must be"));
  }

  SUBCASE("--show-defaults prints the file identity and every default")
  {
    const auto r = run_cli({"--show-defaults"});
    CHECK(r.code == 0);
    CHECK(r.err.empty());
    const auto& d = builtin_defaults();
    CHECK(contains(r.out, "# file:           " + d.path().string() + "\n"));
    CHECK(contains(r.out, "# sha256:         " + d.sha256() + "\n"));
    CHECK(contains(r.out, "# hash verified:  yes\n"));
    CHECK(contains(r.out, "\n[model]\n"));
    CHECK(contains(r.out, "\n[sddp]\n"));
    CHECK(contains(r.out, "\n[cascade]\n"));
    CHECK(contains(r.out, "\ndemand-fail-cost = 1000.0\n"));
    CHECK(contains(r.out, "[$/MWh] (real)\n"));
    // One "key = value" line per spec (comment lines start with '#').
    std::size_t pairs = 0;
    std::istringstream lines {r.out};
    for (std::string line; std::getline(lines, line);) {
      if (!line.starts_with('#') && line.contains(" = ")) {
        ++pairs;
      }
    }
    CHECK(pairs == d.size());
  }

  SUBCASE("--options-registry-json prints one entry per default (#1103)")
  {
    const auto r = run_cli({"--options-registry-json"});
    CHECK(r.code == 0);
    CHECK(r.err.empty());
    const auto reg = daw::json::from_json<OptionRegistry>(r.out);
    const auto& d = builtin_defaults();
    CHECK(reg.options.size() == d.size());
    CHECK(reg.defaults_sha256 == d.sha256());
    CHECK(reg.schema_version == d.schema_version());
  }

  SUBCASE("--plugin-check on the command line shows as its source")
  {
    const auto r = run_cli({"--plugin-check", "warning", "--version"});
    SolverRegistry::set_plugin_check_mode(std::nullopt);
    CHECK(r.code == 0);
    CHECK(contains(r.out, "plugin check: warning (from --plugin-check"));
  }

  SUBCASE("--plugin-check rejects an unknown mode")
  {
    const auto r = run_cli({"--plugin-check", "strict", "--version"});
    SolverRegistry::set_plugin_check_mode(std::nullopt);
    CHECK(r.code == 2);
    CHECK(contains(r.err, "--plugin-check must be 'warning' or 'error'"));
  }

  SUBCASE("--help wins over --version (checked first)")
  {
    const auto r = run_cli({"--version", "--help"});
    CHECK(r.code == 0);
    CHECK(contains(r.out, "Examples"));
  }

  SUBCASE("--solvers lists the loadable plugins")
  {
    const auto r = run_cli({"--solvers"});
    CHECK(r.code == 0);
    const auto solvers = SolverRegistry::instance().available_solvers();
    if (solvers.empty()) {
      CHECK(contains(r.out, "No LP solver plugins found."));
      CHECK(contains(r.out, "GTOPT_PLUGIN_DIR"));
    } else {
      CHECK(contains(r.out, "Available LP solvers:\n"));
      for (const auto& s : solvers) {
        CHECK(contains(r.out, "  " + s + "\n"));
      }
      // Identity block after a blank line (name block stays parseable).
      CHECK(contains(r.out, "\n\nPlugin details:\n"));
      CHECK(contains(r.out, "    build-id   "));
      CHECK(contains(r.out, "    build tag  "));
      // Each solver's own build description (HiGHS: fork, githash, HiPO).
      for (const auto& rep : SolverRegistry::instance().plugin_reports()) {
        for (const auto& lib : rep.solvers) {
          if (!lib.library_description.empty()) {
            CHECK(contains(
                r.out,
                std::format(
                    "    {:<10} {}\n", lib.solver, lib.library_description)));
          }
        }
      }
    }
    CHECK(contains(r.out, "\nplugin check: "));
  }

  SUBCASE("--check-solvers with an unknown solver fails with exit 1")
  {
    const auto r = run_cli({"--check-solvers", "no_such_solver_xyz"});
    CHECK(r.code == 1);
    CHECK(contains(r.err, "ERROR: solver 'no_such_solver_xyz' not available."));
    CHECK(r.out.empty());
  }
}

TEST_CASE("gtopt_cli_main - --check-solvers runs one solver suite")  // NOLINT
{
  auto& registry = SolverRegistry::instance();
  registry.load_all_plugins();
  // Prefer a fast, non-CLP backend; skip when none is available.
  std::string solver;
  for (const auto* cand : {"highs", "cplex", "cbc"}) {
    if (registry.has_solver(cand)) {
      solver = cand;
      break;
    }
  }
  if (solver.empty()) {
    MESSAGE("no highs/cplex/cbc plugin: skipping");
    return;
  }
  const auto r = run_cli({"--check-solvers", solver});
  CHECK(r.code == 0);
  CHECK(contains(r.out, "passed, 0 failed"));
  CHECK(contains(r.out, "✓"));
  CHECK_FALSE(contains(r.out, "✗"));
}

TEST_CASE("gtopt_cli_main - --list-dialects")  // NOLINT
{
  SUBCASE("no filter dumps every dialect with a summary trailer")
  {
    const auto r = run_cli({"--list-dialects"});
    CHECK(r.code == 0);
    CHECK(r.out.starts_with("# canonical\tdialect\talias\tunit\n"));
    CHECK(contains(r.out, " canonicals, "));
    CHECK(contains(r.out, " dialects, names from "));
  }

  SUBCASE("a known filter restricts rows to that dialect")
  {
    // Pick a registered dialect from the registry instead of hard-coding.
    const auto& names = NamesRegistry::instance();
    std::string dialect;
    for (const auto& [canonical, aliases] : names.canonical_to_aliases()) {
      for (const auto& alias : aliases) {
        if (const auto d = names.dialect_for(alias); d && !d->empty()) {
          dialect = std::string {*d};
          break;
        }
      }
      if (!dialect.empty()) {
        break;
      }
    }
    REQUIRE_FALSE(dialect.empty());

    const auto r = run_cli({"--list-dialects", dialect});
    CHECK(r.code == 0);
    CHECK(contains(r.out, "rows matching dialect '" + dialect + "'"));
    // Every data row carries the requested dialect in column 2.
    std::istringstream lines(r.out);
    std::string line;
    int data_rows = 0;
    while (std::getline(lines, line)) {
      if (line.empty() || line.starts_with('#')) {
        continue;
      }
      const auto t1 = line.find('\t');
      REQUIRE(t1 != std::string::npos);
      const auto t2 = line.find('\t', t1 + 1);
      REQUIRE(t2 != std::string::npos);
      CHECK(line.substr(t1 + 1, t2 - t1 - 1) == dialect);
      ++data_rows;
    }
    CHECK(data_rows > 0);
  }

  SUBCASE("an unknown filter is an error listing the known dialects")
  {
    const auto r = run_cli({"--list-dialects", "no_such_dialect"});
    CHECK(r.code == 1);
    CHECK(contains(r.err, "unknown dialect 'no_such_dialect'"));
    CHECK(contains(r.err, "Known dialects: "));
    CHECK(r.out.empty());
  }
}

TEST_CASE("gtopt_cli_main - --json-schema")  // NOLINT
{
  SUBCASE("no name dumps the default schema")
  {
    const auto r = run_cli({"--json-schema"});
    CHECK(r.code == 0);
    CHECK(r.out == dump_json_schema() + "\n");
    CHECK(contains(r.out, "\"properties\""));
  }

  SUBCASE("every known schema name is accepted")
  {
    for (const auto name : known_schema_names()) {
      const auto r = run_cli({"--json-schema", std::string {name}});
      CHECK(r.code == 0);
      CHECK_FALSE(r.out.empty());
    }
  }

  SUBCASE("an unknown name exits 1 without stdout output")
  {
    const auto r = run_cli({"--json-schema", "no_such_schema"});
    CHECK(r.code == 1);
    CHECK(r.out.empty());
  }
}

TEST_CASE("gtopt_cli_main - parse errors")  // NOLINT
{
  SUBCASE("unknown option")
  {
    const auto r = run_cli({"--no-such-flag"});
    CHECK(r.code == 2);
    CHECK(r.out.starts_with("ERROR: "));
    // The option table is echoed after the error.
    CHECK(contains(r.out, "--lp-only"));
  }

  SUBCASE("value expected for a typed option")
  {
    const auto r = run_cli({"--threads", "not_an_int"});
    CHECK(r.code == 2);
    CHECK(r.out.starts_with(
        "ERROR: invalid value 'not_an_int' for option '--threads'"));
  }

  SUBCASE("out-of-range typed value")
  {
    const auto r = run_cli({"--threads", "99999999999999999999"});
    CHECK(r.code == 2);
    CHECK(
        r.out.starts_with("ERROR: value '99999999999999999999' out of "
                          "range for option '--threads'"));
  }
}

TEST_CASE("gtopt_cli_main - run exit codes")  // NOLINT
{
  SUBCASE("missing planning file is an input error (exit 2)")
  {
    const auto dir = scratch_dir("missing");
    const auto r = run_cli({
        (dir / "does_not_exist.json").string(),
        "--quiet",
    });
    CHECK(r.code == 2);
  }

  SUBCASE("bad --set key is an input error")
  {
    const auto dir = scratch_dir("badset");
    const auto json = write_tiny_case(dir);
    const auto r = run_cli({
        json.string(),
        "--quiet",
        "--set",
        "no_such_section.no_such_key=1",
    });
    CHECK(r.code != 0);
  }

  SUBCASE("--lp-only builds without solving and exits 0")
  {
    const auto dir = scratch_dir("lponly");
    const auto json = write_tiny_case(dir);
    const auto out_dir = dir / "out";
    const auto r = run_cli({
        json.string(),
        "--lp-only",
        "--quiet",
        "--output-directory",
        out_dir.string(),
    });
    CHECK(r.code == 0);
    // The pre-solve snapshot and README are always written.
    CHECK(std::filesystem::exists(out_dir / "gtopt_state.json"));
    CHECK(std::filesystem::exists(out_dir / "README.md"));
  }

  SUBCASE("full solve writes the solution and exits 0")
  {
    const auto dir = scratch_dir("solve");
    const auto json = write_tiny_case(dir);
    const auto out_dir = dir / "out";
    const auto merged = dir / "merged.json";
    const auto r = run_cli({
        json.string(),
        "--output-directory",
        out_dir.string(),
        "--json-file",
        merged.string(),
        "--quiet",
    });
    CHECK(r.code == 0);
    CHECK(std::filesystem::exists(merged));
    CHECK(std::filesystem::exists(out_dir / "gtopt_state.json"));
    // Generator output written as CSV (output_format from the JSON).
    CHECK(std::filesystem::exists(out_dir / "Generator"));
  }

  SUBCASE("--verbose and --quiet set the global spdlog level")
  {
    const auto dir = scratch_dir("levels");
    const auto json = write_tiny_case(dir);
    const SpdlogLevelGuard guard;
    std::ostringstream out;
    std::ostringstream err;
    CHECK(
        gtopt_cli_main({json.string(), "--lp-only", "--quiet"}, out, err, true)
        == 0);
    CHECK(spdlog::get_level() == spdlog::level::off);
    CHECK(gtopt_cli_main(
              {json.string(), "--lp-only", "--verbose"}, out, err, true)
          == 0);
    CHECK(spdlog::get_level() == spdlog::level::trace);
  }
}

TEST_CASE("gtopt_cli_main - --sandbox-root confines the run")  // NOLINT
{
  if constexpr (gtopt::platform::is_windows) {
    return;  // the path sandbox is POSIX-only (test_path_sandbox too)
  }
  struct SandboxGuard
  {
    SandboxGuard() = default;
    SandboxGuard(const SandboxGuard&) = delete;
    SandboxGuard& operator=(const SandboxGuard&) = delete;
    SandboxGuard(SandboxGuard&&) = delete;
    SandboxGuard& operator=(SandboxGuard&&) = delete;
    ~SandboxGuard() { clear_path_sandbox(); }
  };
  const SandboxGuard guard;
  const auto base = scratch_dir("sandbox");
  const auto root = base / "case";
  std::filesystem::create_directories(root);
  const auto json = write_tiny_case(root);

  SUBCASE("everything inside the root solves")
  {
    const auto out_dir = root / "out";
    const auto r = run_cli({
        json.string(),
        "--quiet",
        "--sandbox-root",
        root.string(),
        "--output-directory",
        out_dir.string(),
    });
    CHECK(r.code == 0);
    CHECK(std::filesystem::exists(out_dir / "gtopt_state.json"));
  }

  SUBCASE("an output directory outside the root is an input error")
  {
    const auto out_dir = base / "elsewhere";
    const auto r = run_cli({
        json.string(),
        "--quiet",
        "--sandbox-root",
        root.string(),
        "--output-directory",
        out_dir.string(),
    });
    CHECK(r.code == 2);
    CHECK_FALSE(std::filesystem::exists(out_dir / "gtopt_state.json"));
  }

  SUBCASE("a planning file outside the root is refused")
  {
    const auto other = base / "other";
    std::filesystem::create_directories(other);
    const auto outside_json = write_tiny_case(other);
    const auto r = run_cli({
        outside_json.string(),
        "--quiet",
        "--sandbox-root",
        root.string(),
        "--output-directory",
        (root / "out2").string(),
    });
    CHECK(r.code == 2);
  }

  SUBCASE("a missing sandbox root is a usage error")
  {
    const auto r = run_cli({
        json.string(),
        "--quiet",
        "--sandbox-root",
        (base / "missing").string(),
    });
    CHECK(r.code == 2);
    CHECK(contains(r.err, "path sandbox"));
  }

  SUBCASE("--sandbox-no-symlinks needs a root")
  {
    const auto r = run_cli({json.string(), "--quiet", "--sandbox-no-symlinks"});
    CHECK(r.code == 2);
  }
}

#ifdef GTOPT_TEST_FAKE_COMMERCIAL_PLUGIN
TEST_CASE(  // NOLINT
    "gtopt --version never opens a commercial plugin nor creates its env")
{
  // internal #1120: --version must stay cheap and side-effect free.  A
  // commercial plugin can open a vendor environment or check a licence
  // when loaded or asked for a backend; the fake one records both.
  const auto plugin = executable_directory() / "fake_commercial_plugins"
      / "libgtopt_solver_cplex.so";
  REQUIRE(std::filesystem::exists(plugin));
  const auto marker = scratch_dir("fake_cplex") / "marker.txt";
  const test::config::ScopedEnv env {"GTOPT_TEST_FAKE_PLUGIN_MARKER",
                                     marker.string()};

  auto& reg = SolverRegistry::instance();
  reg.discover_plugins(plugin.parent_path());
  const auto r = run_cli({"--version"});
  // Still pending: --version saw it and left it alone.
  const bool was_pending = reg.forget_pending_plugin(plugin);
  CHECK(r.code == 0);
  CHECK(was_pending);
  CHECK_FALSE(std::filesystem::exists(marker));  // never opened, no env

  // Control: opening the fake plugin and asking it for a backend IS
  // recorded, so the absent marker above means something.
  auto* handle = platform::dynlib_open(plugin);
  REQUIRE(handle != nullptr);
  auto* create = platform::dynlib_function<void* (*)(const char*)>(
      handle, "gtopt_create_backend");
  REQUIRE(create != nullptr);
  CHECK(create("cplex") == nullptr);
  CHECK(platform::dynlib_close(handle));
  std::ifstream in {marker};
  const std::string text {std::istreambuf_iterator<char> {in},
                          std::istreambuf_iterator<char> {}};
  CHECK(text == "open\nenv\n");
}
#endif
