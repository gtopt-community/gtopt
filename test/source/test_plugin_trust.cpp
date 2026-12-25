// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_plugin_trust.cpp
 * @brief     Plugin trust mode, plugin allow-list and solver-parameter
 *            policy
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/solver_cfg.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/solver_status.hpp>
#include <sys/stat.h>
#include <unistd.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

std::string sha_a()
{
  std::string sha(64, 'a');
  return sha;
}

std::string sha_b()
{
  std::string sha(64, 'b');
  return sha;
}

void set_env(std::string_view name, const char* value)
{
  platform::set_env(std::string {name}, value);
}

void unset_env(std::string_view name)
{
  platform::unset_env(std::string {name});
}

/// Restores an environment variable on scope exit.
struct EnvGuard
{
  std::string name;
  std::optional<std::string> saved;
  explicit EnvGuard(std::string n)
      : name(std::move(n))
  {
    if (const auto* v = std::getenv(name.c_str()); v != nullptr) {
      saved = v;
    }
  }
  EnvGuard(const EnvGuard&) = delete;
  EnvGuard& operator=(const EnvGuard&) = delete;
  EnvGuard(EnvGuard&&) = delete;
  EnvGuard& operator=(EnvGuard&&) = delete;
  ~EnvGuard()
  {
    if (saved) {
      platform::set_env(name, *saved);
    } else {
      platform::unset_env(name);
    }
  }
};

}  // namespace

TEST_CASE("parse_plugin_trust_mode")  // NOLINT
{
  CHECK(parse_plugin_trust_mode("standard") == PluginTrustMode::standard);
  CHECK(parse_plugin_trust_mode("Default") == PluginTrustMode::standard);
  // The solver-parameter escape hatch: plugin loading treats it as
  // standard (solver_cfg.hpp reads the same variable separately).
  CHECK(parse_plugin_trust_mode("permissive") == PluginTrustMode::standard);
  CHECK(parse_plugin_trust_mode("STRICT") == PluginTrustMode::strict);
  CHECK_FALSE(parse_plugin_trust_mode("paranoid").has_value());
  CHECK(to_string(PluginTrustMode::strict) == "strict");
  CHECK(to_string(PluginTrustMode::standard) == "standard");
}

TEST_CASE("plugin_trust_mode_from_env")  // NOLINT
{
  const EnvGuard guard {std::string {k_plugin_trust_env}};
  unset_env(k_plugin_trust_env);
  CHECK(plugin_trust_mode_from_env() == k_default_plugin_trust_mode);
  set_env(k_plugin_trust_env, "strict");
  CHECK(plugin_trust_mode_from_env() == PluginTrustMode::strict);
  set_env(k_plugin_trust_env, "standard");
  CHECK(plugin_trust_mode_from_env() == PluginTrustMode::standard);
  // Unparsable: fail closed.
  set_env(k_plugin_trust_env, "bogus");
  CHECK(plugin_trust_mode_from_env() == PluginTrustMode::strict);
}

TEST_CASE("pinned_plugin_directory")  // NOLINT
{
  if (k_plugin_pinned_dir.empty()) {
    CHECK(pinned_plugin_directory("/opt/gtopt/bin")
          == fs::path {"/opt/gtopt/lib/gtopt/plugins"});
    CHECK(pinned_plugin_directory("").empty());
  } else {
    CHECK(pinned_plugin_directory("/opt/gtopt/bin")
          == fs::path {k_plugin_pinned_dir});
  }
}

TEST_CASE("plugin_ownership_problem")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("plugin_trust");
  const auto so = dir / "libgtopt_solver_x.so";
  std::ofstream(so) << "x";
  fs::permissions(
      so,
      fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read);
  fs::permissions(dir,
                  fs::perms::owner_all | fs::perms::group_read
                      | fs::perms::group_exec | fs::perms::others_read
                      | fs::perms::others_exec);
  const auto me = static_cast<unsigned>(::geteuid());

  CHECK(plugin_ownership_problem(so, me).empty());

  SUBCASE("owned by somebody else")
  {
    if (me != 0) {
      CHECK(plugin_ownership_problem(so, me + 1).contains("owned by uid"));
    }
  }
  SUBCASE("group-writable file")
  {
    fs::permissions(so, fs::perms::group_write, fs::perm_options::add);
    CHECK(plugin_ownership_problem(so, me).contains("writable by its group"));
  }
  SUBCASE("world-writable directory")
  {
    fs::permissions(dir, fs::perms::others_write, fs::perm_options::add);
    const auto why = plugin_ownership_problem(so, me);
    CHECK(why.contains("directory"));
    CHECK(why.contains("others"));
  }
  SUBCASE("missing file")
  {
    CHECK(plugin_ownership_problem(dir / "nope.so", me).contains("stat"));
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

TEST_CASE("parse_plugin_allowlist")  // NOLINT
{
  SUBCASE("sha256sum format")
  {
    const auto list = parse_plugin_allowlist(
        "# trusted plugins\n\n" + sha_a() + "  libgtopt_solver_highs.so\n"
        + std::string(64, 'B') + " *lib/libgtopt_solver_clp.so\n" + sha_a()
        + "\n");
    REQUIRE(list.has_value());
    REQUIRE(list->size() == 3);
    CHECK((*list)[0].file_name == "libgtopt_solver_highs.so");
    CHECK((*list)[1].sha256 == sha_b());  // lower-cased
    CHECK((*list)[1].file_name == "libgtopt_solver_clp.so");  // basename
    CHECK((*list)[2].file_name.empty());
  }
  SUBCASE("malformed line")
  {
    const auto list = parse_plugin_allowlist("deadbeef  x.so\n");
    REQUIRE_FALSE(list.has_value());
    CHECK(list.error().contains("line 1"));
  }
}

TEST_CASE("check_plugin_allowlist")  // NOLINT
{
  const std::vector<PluginAllowEntry> list {
      {.sha256 = sha_a(), .file_name = "libgtopt_solver_highs.so"},
      {.sha256 = sha_b(), .file_name = ""},
  };
  CHECK(check_plugin_allowlist("/p/libgtopt_solver_highs.so", sha_a(), list)
            .verdict
        == IntegrityVerdict::ok);
  // A hash listed for another file name is not enough.
  CHECK(
      check_plugin_allowlist("/p/libgtopt_solver_clp.so", sha_a(), list).verdict
      == IntegrityVerdict::refuse);
  // A hash listed without a name matches any file.
  CHECK(
      check_plugin_allowlist("/p/libgtopt_solver_clp.so", sha_b(), list).verdict
      == IntegrityVerdict::ok);
  const auto d = check_plugin_allowlist("/p/x.so", std::string(64, 'c'), list);
  CHECK(d.verdict == IntegrityVerdict::refuse);
  CHECK(d.status == "NOT ALLOW-LISTED");
  CHECK(d.message.contains(std::string(64, 'c')));
  CHECK(check_plugin_allowlist("/p/x.so", "", list).verdict
        == IntegrityVerdict::refuse);
  CHECK(check_plugin_allowlist("/p/x.so", sha_a(), {}).verdict
        == IntegrityVerdict::refuse);
}

TEST_CASE("SolverParamPolicy")  // NOLINT
{
  const SolverCfgPairs pairs {
      {"time_limit", "10"},
      {"log_file", "/elsewhere/x.log"},
      {"CPXPARAM_WORKDIR", "/elsewhere"},
      {"Threads", "4"},
  };

  SUBCASE("default mode: inactive for operator files, restricts case files")
  {
    const SolverParamPolicy pol;
    CHECK_FALSE(pol.strict);
    CHECK_FALSE(pol.permissive);
    // An operator-supplied parameter file (absolute path or
    // working-directory fallback) keeps every entry.
    CHECK_FALSE(pol.active(/*case_supplied=*/false));
    CHECK(pol.refusal("log_file", /*case_supplied=*/false).empty());
    CHECK(filter_solver_params(pairs, "t.prm", /*case_supplied=*/false, pol)
              .size()
          == pairs.size());
    // A case-supplied parameter file loses the file/server entries.
    CHECK(pol.active(/*case_supplied=*/true));
    CHECK_FALSE(pol.refusal("log_file", /*case_supplied=*/true).empty());
    CHECK(pol.refusal("Log_File", /*case_supplied=*/true)
              .contains("case-supplied"));
    CHECK(pol.refusal("threads", /*case_supplied=*/true).empty());
    const auto kept = filter_solver_params(pairs,
                                           "t.prm",
                                           /*case_supplied=*/true,
                                           pol);
    REQUIRE(kept.size() == 2);
    CHECK(kept[0].first == "time_limit");
    CHECK(kept[1].first == "Threads");
  }
  SUBCASE("permissive keeps everything, even from a case file")
  {
    const SolverParamPolicy pol {.permissive = true};
    CHECK_FALSE(pol.active(/*case_supplied=*/true));
    CHECK(pol.refusal("log_file", /*case_supplied=*/true).empty());
    CHECK(
        filter_solver_params(pairs, "t.prm", /*case_supplied=*/true, pol).size()
        == pairs.size());
  }
  SUBCASE("strict drops file and server parameters, case-insensitively")
  {
    const SolverParamPolicy pol {.strict = true};
    CHECK(pol.active(/*case_supplied=*/false));
    CHECK_FALSE(pol.refusal("Log_File", /*case_supplied=*/false).empty());
    CHECK(pol.refusal("threads", /*case_supplied=*/false).empty());
    // CPLEX resolves the legacy CPX_PARAM_* aliases to the same parameter
    // numbers (verified with CPXgetparamnum on CPLEX 22.1): they used to
    // bypass the strict deny list.
    for (const auto* const alias : {"CPX_PARAM_WORKDIR",
                                    "CPX_PARAM_CLONELOG",
                                    "CPX_PARAM_NODEFILEIND",
                                    "cpx_param_workdir"})
    {
      CAPTURE(alias);
      CHECK_FALSE(pol.refusal(alias, /*case_supplied=*/false).empty());
    }
    const auto kept = filter_solver_params(pairs,
                                           "t.prm",
                                           /*case_supplied=*/false,
                                           pol);
    REQUIRE(kept.size() == 2);
    CHECK(kept[0].first == "time_limit");
    CHECK(kept[1].first == "Threads");
  }
  SUBCASE("every cuOpt file parameter is dropped from a case file")
  {
    // cuOpt's string parameters that name a file (constants.h of 26.08 /
    // 26.12): presolve_file was missing from the deny list, so a case's
    // solvers/cuopt.cfg could make cuOpt write the presolved model to any
    // path the gtopt user can write.
    const SolverParamPolicy pol;
    for (const auto* const name : {"log_file",
                                   "solution_file",
                                   "user_problem_file",
                                   "presolve_file",
                                   "Presolve_File"})
    {
      CAPTURE(name);
      CHECK_FALSE(pol.refusal(name, /*case_supplied=*/true).empty());
    }
    const SolverCfgPairs cuopt_pairs {
        {"method", "1"},
        {"presolve_file", "/elsewhere/presolved.mps"},
    };
    const auto kept = filter_solver_params(cuopt_pairs,
                                           "cuopt.cfg",
                                           /*case_supplied=*/true,
                                           pol);
    REQUIRE(kept.size() == 1);
    CHECK(kept[0].first == "method");
  }
  SUBCASE("spellings and names that used to pass the deny list")
  {
    // GRBsetparam ignores underscores (Gurobi 12.0.3 accepts
    // `Nodefile_Dir`); the CPLEX names resolve with CPXgetparamnum 22.1.1;
    // mip_improving_solution_file is a HiGHS 1.16.1 option.
    const SolverParamPolicy pol;
    for (const auto* const name : {"Log_File",
                                   "Nodefile_Dir",
                                   "_resultfile_",
                                   "Record",
                                   "WLSProxy",
                                   "CSRouter",
                                   "CPXPARAM_Record",
                                   "CPX_PARAM_RECORD",
                                   "CPXPARAM_Output_IntSolFilePrefix",
                                   "CPX_PARAM_INTSOLFILEPREFIX",
                                   "mip_improving_solution_file"})
    {
      CAPTURE(name);
      CHECK_FALSE(pol.refusal(name, /*case_supplied=*/true).empty());
    }
    for (const auto* const name :
         {"NodefileStart", "LogToConsole", "log_to_console", "", "_"})
    {
      CAPTURE(name);
      CHECK(pol.refusal(name, /*case_supplied=*/true).empty());
    }
  }
  SUBCASE("allow-list keeps only the listed names, also under strict")
  {
    const SolverParamPolicy pol {
        .strict = true,
        .allowlist = parse_solver_param_allowlist(
            "# allowed\n  threads \n; comment\nlog_file\n\n"),
    };
    const auto kept = filter_solver_params(pairs,
                                           "t.prm",
                                           /*case_supplied=*/false,
                                           pol);
    REQUIRE(kept.size() == 2);
    CHECK(kept[0].first == "log_file");
    CHECK(kept[1].first == "Threads");
  }
  SUBCASE("empty allow-list keeps nothing")
  {
    const SolverParamPolicy pol {.allowlist = std::vector<std::string> {}};
    CHECK(filter_solver_params(pairs, "t.prm", /*case_supplied=*/false, pol)
              .empty());
  }
  SUBCASE("from_env")
  {
    const EnvGuard g1 {std::string {k_plugin_trust_env}};
    const EnvGuard g2 {std::string {k_solver_param_allowlist_env}};
    const auto dir = gtopt::test::unique_test_dir("param_allow");
    const auto list = dir / "allow.txt";
    std::ofstream(list) << "threads\n";
    set_env(k_plugin_trust_env, "strict");
    set_env(k_solver_param_allowlist_env, list.c_str());
    const auto pol = SolverParamPolicy::from_env();
    CHECK(pol.strict);
    CHECK_FALSE(pol.permissive);
    REQUIRE(pol.allowlist.has_value());
    CHECK(pol.allowlist.value_or(std::vector<std::string> {}).size() == 1);
    // Unreadable allow-list: fail closed.
    set_env(k_solver_param_allowlist_env, (dir / "missing").c_str());
    const auto closed = SolverParamPolicy::from_env();
    REQUIRE(closed.allowlist.has_value());
    CHECK(closed.allowlist.value_or(std::vector<std::string> {"x"}).empty());
    // permissive is recognised; standard / unset select the default mode.
    set_env(k_solver_param_allowlist_env, "");
    unset_env(k_solver_param_allowlist_env);
    set_env(k_plugin_trust_env, "permissive");
    CHECK(SolverParamPolicy::from_env().permissive);
    set_env(k_plugin_trust_env, "standard");
    const auto standard = SolverParamPolicy::from_env();
    CHECK_FALSE(standard.strict);
    CHECK_FALSE(standard.permissive);
    unset_env(k_plugin_trust_env);
    const auto unset = SolverParamPolicy::from_env();
    CHECK_FALSE(unset.strict);
    CHECK_FALSE(unset.permissive);
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
}

TEST_CASE("case-supplied solver parameter files")  // NOLINT
{
  const EnvGuard guard {std::string {k_case_solver_param_dirs_env}};
  unset_env(k_case_solver_param_dirs_env);
  const auto dir = gtopt::test::unique_test_dir("case_prm");

  // Not recorded: nothing is case-supplied.
  CHECK_FALSE(is_case_supplied_solver_param_file(dir / "highs_warmstart.opts"));

  // gtopt writes the record during planning-option resolution; here the
  // two entries stand in for it (a case dir with spaces exercises the
  // list round-trip).
  const auto spaced = dir / "with space";
  std::error_code ec;
  std::filesystem::create_directories(spaced, ec);
  const std::string record = dir.lexically_normal().string() + ":"
      + spaced.lexically_normal().string();
  set_env(k_case_solver_param_dirs_env, record.c_str());

  CHECK(is_case_supplied_solver_param_file(dir / "highs_warmstart.opts"));
  // A file one directory deeper is NOT matched: the record is exact per
  // directory, and parameter files live next to their siblings.
  CHECK_FALSE(
      is_case_supplied_solver_param_file(dir / "solvers" / "cplex.prm"));
  CHECK(is_case_supplied_solver_param_file(spaced / "cuopt.cfg"));
  // Any file in the directory matches (the record is per directory, so a
  // parameter file and its warm-start siblings share the classification).
  CHECK(is_case_supplied_solver_param_file(dir / "anything.opts"));

  // The default policy mode drops file/server entries from a recorded
  // directory and keeps them elsewhere.
  const SolverCfgPairs pairs {
      {"simplex_strategy", "1"},
      {"log_file", "/tmp/x.log"},
  };
  const SolverParamPolicy pol;
  const auto kept = filter_solver_params(
      pairs,
      "highs_warmstart.opts",
      /*case_supplied=*/
      is_case_supplied_solver_param_file(dir / "highs_warmstart.opts"),
      pol);
  REQUIRE(kept.size() == 1);
  CHECK(kept.front().first == "simplex_strategy");

  // `*` (path sandbox): every directory is case data except `!<dir>`; a
  // plain entry of the same directory wins.
  set_env(k_case_solver_param_dirs_env, "*");
  CHECK(is_case_supplied_solver_param_file(dir / "tune.opts"));
  CHECK(is_case_supplied_solver_param_file("highs_warmstart.opts"));
  const auto exempt = "!" + dir.lexically_normal().string();
  set_env(k_case_solver_param_dirs_env, ("*:" + exempt).c_str());
  CHECK_FALSE(is_case_supplied_solver_param_file(dir / "tune.opts"));
  CHECK(is_case_supplied_solver_param_file(spaced / "tune.opts"));
  set_env(k_case_solver_param_dirs_env,
          (exempt + ":*:" + dir.lexically_normal().string()).c_str());
  CHECK(is_case_supplied_solver_param_file(dir / "tune.opts"));

  fs::remove_all(dir, ec);
}

TEST_CASE("solver_plugins_status")  // NOLINT
{
  auto& reg = SolverRegistry::instance();
  const auto plugins = solver_plugins_status();
  const auto reports = reg.plugin_reports();
  REQUIRE(plugins.size() == reports.size());
  for (const auto& [rep, st] : std::views::zip(reports, plugins)) {
    CHECK(st.name == rep.plugin_name);
    CHECK(st.path == rep.path.string());
    CHECK(st.sha256 == rep.sha256);
    CHECK(st.build_id == rep.build_id);
  }
}

// ── --plugin-trust strict: every plugin check failure is a hard error ──

TEST_CASE("strict trust forces plugin check mode error")  // NOLINT
{
  const EnvGuard trust {std::string {k_plugin_trust_env}};
  const EnvGuard check {std::string {k_plugin_check_env}};

  SUBCASE("strict beats --plugin-check=warning and $GTOPT_PLUGIN_CHECK")
  {
    set_env(k_plugin_trust_env, "strict");
    set_env(k_plugin_check_env, "warning");
    SolverRegistry::set_plugin_check_mode(PluginCheckMode::warning);
    const auto [mode, source] = SolverRegistry::effective_plugin_check();
    CHECK(mode == PluginCheckMode::error);
    CHECK(source == PluginCheckSource::plugin_trust_strict);
    const auto policy = SolverRegistry::plugin_check_policy();
    CHECK(policy.mode == PluginCheckMode::error);
    CHECK(policy.strict);
    CHECK(describe_plugin_check(mode, source)
              .contains("forced by plugin trust 'strict'"));
  }

  SUBCASE("standard trust: unchanged precedence (CLI wins)")
  {
    set_env(k_plugin_trust_env, "standard");
    set_env(k_plugin_check_env, "error");
    SolverRegistry::set_plugin_check_mode(PluginCheckMode::warning);
    CHECK(SolverRegistry::effective_plugin_check()
          == std::pair {PluginCheckMode::warning,
                        PluginCheckSource::command_line});
    CHECK_FALSE(SolverRegistry::plugin_check_policy().strict);
  }

  SolverRegistry::set_plugin_check_mode(std::nullopt);
}

TEST_CASE("strict trust: identity checks refuse with no override")  // NOLINT
{
  // Even a policy that says 'warning' refuses once strict is set.
  const PluginIntegrityPolicy strict {
      .mode = PluginCheckMode::warning,
      .strict = true,
  };
  const PluginIntegrityPolicy warning {.mode = PluginCheckMode::warning};
  const std::string id_a(40, 'a');
  const std::string id_b(40, 'b');

  SUBCASE("build-id does not match its manifest")
  {
    const auto d = check_plugin_build_id("libgtopt_solver_x.so",
                                         std::string_view {id_a},
                                         std::string_view {id_b},
                                         strict);
    CHECK(d.verdict == IntegrityVerdict::refuse);
    CHECK(d.message.contains(k_plugin_refused_marker));
    CHECK(d.message.contains("plugin trust 'strict'"));
    CHECK(check_plugin_build_id("libgtopt_solver_x.so",
                                std::string_view {id_a},
                                std::string_view {id_b},
                                warning)
              .verdict
          == IntegrityVerdict::warn);
  }

  SUBCASE("no build-id manifest")
  {
    const auto d = check_plugin_build_id(
        "libgtopt_solver_x.so", std::nullopt, std::string_view {id_a}, strict);
    CHECK(d.verdict == IntegrityVerdict::refuse);
    CHECK(d.status == "no manifest");
  }

  SUBCASE("plugin from another gtopt build")
  {
    const auto d = check_plugin_build_tag(
        "libgtopt_solver_x.so", "host", std::string_view {"other"}, strict);
    CHECK(d.verdict == IntegrityVerdict::refuse);
    CHECK(d.message.contains("plugin trust 'strict'"));
  }

  SUBCASE("compiled vs runtime solver library version")
  {
    const auto d = check_solver_version("highs",
                                        {.major = 1, .minor = 16, .patch = 0},
                                        {.major = 1, .minor = 15, .patch = 0},
                                        /*statically_linked=*/false,
                                        "/x/libhighs.so.1",
                                        strict);
    CHECK(d.verdict == IntegrityVerdict::refuse);
  }

  SUBCASE(
      "version pin ignores GTOPT_<SOLVER>_ALLOW_UNPINNED and the build "
      "flag")
  {
    const VersionPinOverrides overrides {
        .built_allow_unpinned = true,
        .env_allow_unpinned = true,
    };
    const SolverVersion pinned {.major = 1, .minor = 16, .patch = 0};
    const SolverVersion runtime {.major = 1, .minor = 15, .patch = 0};
    const auto d = check_solver_version_pin(
        "highs", pinned, runtime, "/x/libhighs.so.1", overrides, strict);
    CHECK(d.verdict == IntegrityVerdict::refuse);
    CHECK(d.message.contains(k_plugin_refused_marker));
    CHECK(d.message.contains("GTOPT_HIGHS_ALLOW_UNPINNED"));
    // Standard mode: the override still downgrades it to a warning.
    const PluginIntegrityPolicy error {.mode = PluginCheckMode::error};
    CHECK(check_solver_version_pin(
              "highs", pinned, runtime, "/x/libhighs.so.1", overrides, error)
              .verdict
          == IntegrityVerdict::warn);
  }
}

TEST_CASE("strict_trust_error")  // NOLINT
{
  CHECK(strict_trust_error({}).empty());

  // One message per failure kind the registry records under strict trust.
  const std::string plugin = "/p/libgtopt_solver_highs.so";
  const std::vector<std::string> failures {
      std::format("Refusing to load plugin {} (plugin trust 'strict'): its "
                  "directory /p is writable by its group",
                  plugin),
      std::format("Refusing to load plugin {} (plugin trust 'strict'): the "
                  "file is owned by uid 1234, not root or uid 1000",
                  plugin),
      std::format("Plugin {} (sha256 abc) is NOT ALLOW-LISTED", plugin),
      std::format("Refusing to load plugin {}: cannot read the plugin "
                  "allow-list $GTOPT_PLUGIN_ALLOWLIST=/nope",
                  plugin),
      std::string {"Solver 'highs' removed: failed subprocess validation"},
  };
  const auto e = strict_trust_error(failures);
  CHECK(e.starts_with(k_strict_trust_error_marker));
  CHECK(e.contains("5 plugin checks failed"));
  for (const auto& f : failures) {
    CHECK(e.contains(f));
  }
  CHECK(e.contains("--plugin-trust standard"));
  CHECK(
      strict_trust_error({failures.front()}).contains("1 plugin check failed"));

  // Exit code 2 (refused input / deployment), not 3 (internal error).
  CHECK(classify_error_exit_code(e) == 2);
  CHECK(classify_error_exit_code("Plugin x: something broke") == 3);
}
