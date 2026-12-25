// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_closed_runtime.cpp
 * @brief     Closed by default: own-tree plugin search, loader-env verdict
 *            and the CLI opt-ins (#798)
 */

#include <algorithm>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/closed_runtime.hpp>
#include <gtopt/gtopt_cli.hpp>
#include <gtopt/nlp_registry.hpp>
#include <gtopt/process_util.hpp>
#include <spdlog/spdlog.h>

#include "config_test_helpers.hpp"
#include "log_capture.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;
using gtopt::test::config::ScopedEnv;

bool contains(const std::vector<fs::path>& v, const fs::path& p)
{
  return std::ranges::find(v, p) != v.end();
}

struct CliResult
{
  int code {-1};
  std::string out;
  std::string err;
};

CliResult run_cli(const std::vector<std::string>& args)
{
  const auto level = spdlog::get_level();
  std::ostringstream out;
  std::ostringstream err;
  const int code = gtopt_cli_main(args, out, err, /*stdout_is_tty=*/true);
  spdlog::set_level(level);
  return {.code = code, .out = out.str(), .err = err.str()};
}

}  // namespace

TEST_CASE("closed_runtime - env_flag_on")  // NOLINT
{
  // Value table (shared parse_env_flag, case-insensitive):
  //   1/true/yes/on   -> on
  //   0/false/no/off  -> off: "false" must NOT turn the flag on (the old
  //                      code treated anything != "0" as on)
  //   "" / nullptr    -> off, no warning (set-but-empty / unset)
  //   anything else   -> off + a warning: garbage never opens the runtime
  CHECK_FALSE(env_flag_on(nullptr));
  for (const char* off : {"", "0", "false", "FALSE", "no", "No", "off", "OFF"})
  {
    const gtopt::test::LogCapture logs;
    CHECK_FALSE(env_flag_on(off));
    CHECK_FALSE(logs.contains("Ignoring"));
  }
  for (const char* on : {"1", "true", "TRUE", "yes", "Yes", "on", "ON"}) {
    const gtopt::test::LogCapture logs;
    CHECK(env_flag_on(on));
    CHECK_FALSE(logs.contains("Ignoring"));
  }
  for (const char* garbage : {"2", "maybe", "nope", "enabled"}) {
    const gtopt::test::LogCapture logs;
    CHECK_FALSE(env_flag_on(garbage));
    CHECK(logs.contains(std::format("Ignoring '{}'", garbage)));
    CHECK(logs.contains("expected 1/true/yes/on or 0/false/no/off"));
  }
  // The warning names the variable when one is given.
  {
    const gtopt::test::LogCapture logs;
    CHECK_FALSE(env_flag_on("maybe", "GTOPT_ALLOW_EXTERNAL_PLUGINS"));
    CHECK(logs.contains("Ignoring GTOPT_ALLOW_EXTERNAL_PLUGINS='maybe'"));
  }
  // Unset stays quiet even with a name.
  {
    const gtopt::test::LogCapture logs;
    CHECK_FALSE(env_flag_on(nullptr, "GTOPT_STRICT_LOADER"));
    CHECK_FALSE(logs.contains("Ignoring"));
  }
}

TEST_CASE("closed_runtime - external_plugins_allowed env table")  // NOLINT
{
  SUBCASE("unset is off")
  {
    const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", std::nullopt};
    CHECK_FALSE(external_plugins_allowed());
  }
  SUBCASE("0/false/no/off are off, not on")
  {
    for (const char* v : {"0", "false", "no", "off"}) {
      const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", v};
      CAPTURE(v);
      CHECK_FALSE(external_plugins_allowed());
    }
  }
  SUBCASE("1/true/yes/on are on")
  {
    for (const char* v : {"1", "true", "yes", "on"}) {
      const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", v};
      CAPTURE(v);
      CHECK(external_plugins_allowed());
    }
  }
  SUBCASE("garbage fails closed with a warning naming the variable")
  {
    const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", "banana"};
    const gtopt::test::LogCapture logs;
    CHECK_FALSE(external_plugins_allowed());
    CHECK(logs.contains("Ignoring GTOPT_ALLOW_EXTERNAL_PLUGINS='banana'"));
  }
}

TEST_CASE("closed_runtime - path_inside")  // NOLINT
{
  CHECK(path_inside("/a/b/c", "/a/b"));
  CHECK(path_inside("/a/b", "/a/b"));
  CHECK(path_inside("/a/b/x/../c", "/a/b"));
  CHECK_FALSE(path_inside("/a/bc", "/a/b"));
  CHECK_FALSE(path_inside("/a/b/../c", "/a/b"));
  CHECK_FALSE(path_inside("/usr/local/lib/gtopt/plugins", "/a/b"));
  CHECK_FALSE(path_inside("", "/a/b"));
  CHECK_FALSE(path_inside("/a/b", ""));
}

TEST_CASE("closed_runtime - own_tree_of")  // NOLINT
{
  SUBCASE("installed: the install prefix")
  {
    const auto t = own_tree_of("/opt/gtopt/bin", /*installed=*/true, "/build");
    CHECK(t.kind == OwnTreeKind::install);
    CHECK(t.root == fs::path {"/opt/gtopt"});
  }
  SUBCASE("inside the build dir: the build tree")
  {
    const auto t =
        own_tree_of("/build/standalone", /*installed=*/false, "/build");
    CHECK(t.kind == OwnTreeKind::build_tree);
    CHECK(t.root == fs::path {"/build"});
  }
  SUBCASE("a marker wins over the build dir")
  {
    const auto t =
        own_tree_of("/build/stage/bin", /*installed=*/true, "/build");
    CHECK(t.kind == OwnTreeKind::install);
    CHECK(t.root == fs::path {"/build/stage"});
  }
  SUBCASE("elsewhere: the parent of the executable's dir")
  {
    const auto t = own_tree_of("/copy/bin", /*installed=*/false, "/build");
    CHECK(t.kind == OwnTreeKind::relocated);
    CHECK(t.root == fs::path {"/copy"});
    CHECK(own_tree_of("/copy/bin", false, "").kind == OwnTreeKind::relocated);
  }
  SUBCASE("unknown executable dir")
  {
    CHECK(own_tree_of("", false, "/build").root.empty());
  }
  CHECK(to_string(OwnTreeKind::install) == "install");
  CHECK(to_string(OwnTreeKind::build_tree) == "build tree");
  CHECK(to_string(OwnTreeKind::relocated) == "tree");
}

TEST_CASE("closed_runtime - default_plugin_dirs")  // NOLINT
{
  const fs::path exe {"/p/bin"};
  SUBCASE("an install searches its own lib/gtopt/plugins only")
  {
    const auto dirs = default_plugin_dirs(exe, OwnTreeKind::install);
    REQUIRE(dirs.size() == 1);
    CHECK(dirs[0] == exe / ".." / "lib" / "gtopt" / "plugins");
  }
  SUBCASE("a build tree keeps the exe-relative dirs (+ legacy system dir)")
  {
    const auto dirs = default_plugin_dirs(exe, OwnTreeKind::build_tree);
    CHECK(dirs.size() == 5);
    CHECK(contains(dirs, exe / "plugins"));
    CHECK(contains(dirs, exe / ".." / "plugins"));
    CHECK(contains(dirs, exe));
    CHECK(dirs.back() == fs::path {"/usr/local/lib/gtopt/plugins"});
  }
}

TEST_CASE("closed_runtime - select_plugin_dirs")  // NOLINT
{
  const fs::path root {"/inst"};
  const std::vector<fs::path> defaults {
      "/inst/lib/gtopt/plugins",
      "/usr/local/lib/gtopt/plugins",
  };

  SUBCASE("closed: an external GTOPT_PLUGIN_DIR and system dir are refused")
  {
    const auto s = select_plugin_dirs(
        "/home/u/stale", defaults, root, /*allow_external=*/false);
    CHECK(s.dirs == std::vector<fs::path> {"/inst/lib/gtopt/plugins"});
    CHECK(contains(s.refused, "/home/u/stale"));
    CHECK(contains(s.refused, "/usr/local/lib/gtopt/plugins"));
    CHECK(s.external.empty());
  }
  SUBCASE("a GTOPT_PLUGIN_DIR inside the own tree is searched first")
  {
    const auto s = select_plugin_dirs(
        "/inst/extra", defaults, root, /*allow_external=*/false);
    REQUIRE(s.dirs.size() == 2);
    CHECK(s.dirs[0] == fs::path {"/inst/extra"});
  }
  SUBCASE("opt-in: external dirs searched, reported as external")
  {
    const auto s = select_plugin_dirs(
        "/home/u/stale", defaults, root, /*allow_external=*/true);
    REQUIRE(s.dirs.size() == 3);
    CHECK(s.dirs[0] == fs::path {"/home/u/stale"});
    CHECK(s.refused.empty());
    CHECK(contains(s.external, "/home/u/stale"));
    CHECK(contains(s.external, "/usr/local/lib/gtopt/plugins"));
  }
  SUBCASE("prefix /usr/local: the system dir is the install's own")
  {
    const auto s = select_plugin_dirs(
        "", defaults, fs::path {"/usr/local"}, /*allow_external=*/false);
    CHECK(contains(s.dirs, "/usr/local/lib/gtopt/plugins"));
  }
}

TEST_CASE("closed_runtime - running process search path")  // NOLINT
{
  // gtoptTests runs inside its build tree: the build tree is its own tree.
  CHECK(running_own_tree().kind == OwnTreeKind::build_tree);
  const auto exe = executable_directory();
  REQUIRE_FALSE(exe.empty());
  const auto outside = gtopt::test::unique_test_dir("closed_plugins");
  REQUIRE(fs::is_directory(outside));
  REQUIRE_FALSE(path_inside(outside, running_own_tree().root));

  SUBCASE("an external GTOPT_PLUGIN_DIR is ignored by default")
  {
    const ScopedEnv dir {"GTOPT_PLUGIN_DIR", outside.string()};
    const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", std::nullopt};
    const auto dirs = closed_plugin_search_dirs(exe);
    CHECK_FALSE(contains(dirs, outside));
    CHECK(contains(dirs, exe / "plugins"));
    CHECK_FALSE(contains(dirs, "/usr/local/lib/gtopt/plugins"));
  }
  SUBCASE("GTOPT_ALLOW_EXTERNAL_PLUGINS=0 keeps it closed")
  {
    const ScopedEnv dir {"GTOPT_PLUGIN_DIR", outside.string()};
    const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", "0"};
    CHECK_FALSE(contains(closed_plugin_search_dirs(exe), outside));
  }
  SUBCASE("GTOPT_ALLOW_EXTERNAL_PLUGINS=1 searches it first")
  {
    const ScopedEnv dir {"GTOPT_PLUGIN_DIR", outside.string()};
    const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", "1"};
    const auto dirs = closed_plugin_search_dirs(exe);
    REQUIRE_FALSE(dirs.empty());
    CHECK(dirs.front() == outside);
  }
  SUBCASE("a GTOPT_PLUGIN_DIR inside the build tree is searched")
  {
    const auto inside = exe / "plugin_dir_inside";
    const ScopedEnv dir {"GTOPT_PLUGIN_DIR", inside.string()};
    const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", std::nullopt};
    const auto dirs = closed_plugin_search_dirs(exe);
    REQUIRE_FALSE(dirs.empty());
    CHECK(dirs.front() == inside);
  }
  fs::remove_all(outside);
}

TEST_CASE("closed_runtime - warn_once texts, once per directory")  // NOLINT
{
  const auto exe = executable_directory();
  REQUIRE_FALSE(exe.empty());
  // A fresh directory per subcase: warn_once is process-wide, so each
  // message is new here and must appear exactly once over two calls.
  const auto outside = gtopt::test::unique_test_dir("closed_warn_once");
  REQUIRE_FALSE(path_inside(outside, running_own_tree().root));
  const auto count =
      [](const gtopt::test::LogCapture& logs, const std::string& needle)
  {
    return std::ranges::count_if(logs.messages(),
                                 [&needle](const std::string& m)
                                 { return m.contains(needle); });
  };

  SUBCASE("refused $GTOPT_PLUGIN_DIR names the dir and the opt-in")
  {
    const ScopedEnv dir {"GTOPT_PLUGIN_DIR", outside.string()};
    const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", std::nullopt};
    const gtopt::test::LogCapture logs;
    std::ignore = closed_plugin_search_dirs(exe);
    std::ignore = closed_plugin_search_dirs(exe);
    const auto needle =
        std::format("ignoring $GTOPT_PLUGIN_DIR={}", outside.string());
    CHECK(count(logs, needle) == 1);
    CHECK(logs.contains("closed by default"));
    CHECK(logs.contains("--allow-external-plugins"));
    CHECK(logs.contains("GTOPT_ALLOW_EXTERNAL_PLUGINS=1"));
  }

  SUBCASE("an allowed external dir is reported once")
  {
    const ScopedEnv dir {"GTOPT_PLUGIN_DIR", outside.string()};
    const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", "1"};
    const gtopt::test::LogCapture logs;
    std::ignore = closed_plugin_search_dirs(exe);
    std::ignore = closed_plugin_search_dirs(exe);
    const auto needle = std::format("searching {}", outside.string());
    CHECK(count(logs, needle) == 1);
    CHECK(logs.contains("external plugins allowed"));
  }
  fs::remove_all(outside);
}

TEST_CASE(
    "closed_runtime - the NLP registry refuses an external dir")  // NOLINT
{
  const auto outside = gtopt::test::unique_test_dir("closed_nlp");
  REQUIRE_FALSE(path_inside(outside, running_own_tree().root));
  const ScopedEnv dir {"GTOPT_PLUGIN_DIR", outside.string()};

  SUBCASE("closed by default")
  {
    const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", std::nullopt};
    const auto dirs = NlpRegistry::search_dirs();
    CHECK_FALSE(contains(dirs, outside));
    CHECK_FALSE(contains(dirs, "/usr/local/lib/gtopt/plugins"));
  }
  SUBCASE("opt-in searches it first")
  {
    const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", "1"};
    const auto dirs = NlpRegistry::search_dirs();
    REQUIRE_FALSE(dirs.empty());
    CHECK(dirs.front() == outside);
  }
  fs::remove_all(outside);
}

TEST_CASE("closed_runtime - loader variables")  // NOLINT
{
  std::map<std::string, std::string> env {
      {"LD_PRELOAD", "/evil.so"},
      {"LD_LIBRARY_PATH", ""},
      {"PATH", "/bin"},
  };
  const auto get = [&env](const char* n) -> const char*
  {
    const auto it = env.find(n);
    return it == env.end() ? nullptr : it->second.c_str();
  };
  auto vars = loader_variables_set(get);
  REQUIRE(vars.size() == 1);  // an empty LD_LIBRARY_PATH does not count
  CHECK(vars[0] == "LD_PRELOAD=/evil.so");
  env["LD_AUDIT"] = "/audit.so";
  env["LD_LIBRARY_PATH"] = "/opt/lib";
  vars = loader_variables_set(get);
  CHECK(vars.size() == 3);

  SUBCASE("nothing set: no verdict")
  {
    const auto v =
        loader_env_verdict({}, OwnTreeKind::install, /*strict=*/true);
    CHECK(v.level == LoaderEnvVerdict::Level::none);
    CHECK(v.message.empty());
  }
  SUBCASE("installed: warning naming the variables")
  {
    const auto v =
        loader_env_verdict(vars, OwnTreeKind::install, /*strict=*/false);
    CHECK(v.level == LoaderEnvVerdict::Level::warn);
    CHECK(v.message.contains("LD_PRELOAD=/evil.so"));
    // Every variable, in k_loader_variables order, ", "-separated.
    CHECK(v.message.contains(
        "(LD_PRELOAD=/evil.so, LD_AUDIT=/audit.so, LD_LIBRARY_PATH=/opt/lib)"));
    CHECK(v.message.contains("--strict-loader"));
  }
  SUBCASE("build tree: debug only (TSan sets LD_LIBRARY_PATH)")
  {
    CHECK(loader_env_verdict(vars, OwnTreeKind::build_tree, false).level
          == LoaderEnvVerdict::Level::debug);
    CHECK(loader_env_verdict(vars, OwnTreeKind::relocated, false).level
          == LoaderEnvVerdict::Level::debug);
  }
  SUBCASE("strict: an error everywhere")
  {
    for (const auto kind :
         {
             OwnTreeKind::install,
             OwnTreeKind::build_tree,
             OwnTreeKind::relocated,
         })
    {
      const auto v = loader_env_verdict(vars, kind, /*strict=*/true);
      CHECK(v.level == LoaderEnvVerdict::Level::error);
      CHECK(v.message.contains("strict loader"));
    }
  }
}

TEST_CASE("closed_runtime - CLI opt-ins")  // NOLINT
{
  const ScopedEnv preload {"LD_PRELOAD", std::nullopt};
  const ScopedEnv audit {"LD_AUDIT", std::nullopt};
  const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", std::nullopt};
  const ScopedEnv strict {"GTOPT_STRICT_LOADER", std::nullopt};

  SUBCASE("--strict-loader with LD_LIBRARY_PATH set: exit 2")
  {
    const ScopedEnv llp {"LD_LIBRARY_PATH", "/opt/foreign/lib"};
    const auto r = run_cli({"--strict-loader", "--version"});
    CHECK(r.code == 2);
    CHECK(r.err.contains("strict loader"));
    CHECK(r.err.contains("LD_LIBRARY_PATH=/opt/foreign/lib"));
    CHECK(r.out.empty());
  }
  SUBCASE("GTOPT_STRICT_LOADER=1 is the same")
  {
    const ScopedEnv llp {"LD_LIBRARY_PATH", "/opt/foreign/lib"};
    const ScopedEnv s {"GTOPT_STRICT_LOADER", "1"};
    CHECK(run_cli({"--version"}).code == 2);
  }
  SUBCASE("GTOPT_STRICT_LOADER=false/no/off stay permissive (the vuln)")
  {
    // With the old "anything but \"0\" is on" parsing these exited 2.
    for (const char* v : {"false", "no", "off"}) {
      const ScopedEnv llp {"LD_LIBRARY_PATH", "/opt/foreign/lib"};
      const ScopedEnv s {"GTOPT_STRICT_LOADER", v};
      CAPTURE(v);
      const auto r = run_cli({"--version"});
      CHECK(r.code == 0);
      CHECK_FALSE(r.err.contains("strict loader"));
    }
  }
  SUBCASE("GTOPT_STRICT_LOADER=true/yes/on are strict")
  {
    for (const char* v : {"true", "yes", "on"}) {
      const ScopedEnv llp {"LD_LIBRARY_PATH", "/opt/foreign/lib"};
      const ScopedEnv s {"GTOPT_STRICT_LOADER", v};
      CAPTURE(v);
      CHECK(run_cli({"--version"}).code == 2);
    }
  }
  SUBCASE("GTOPT_STRICT_LOADER=garbage fails closed, not open")
  {
    // Unparsable must not enable strict mode either: the run stays
    // permissive (build tree) and the value is reported on the log.
    const ScopedEnv llp {"LD_LIBRARY_PATH", "/opt/foreign/lib"};
    const ScopedEnv s {"GTOPT_STRICT_LOADER", "banana"};
    const auto r = run_cli({"--version"});
    CHECK(r.code == 0);
    CHECK_FALSE(r.err.contains("strict loader"));
  }
  SUBCASE("build tree, no strict: runs, no warning on stderr or stdout")
  {
    const ScopedEnv llp {"LD_LIBRARY_PATH", "/opt/foreign/lib"};
    const auto r = run_cli({"--version"});
    CHECK(r.code == 0);
    CHECK_FALSE(r.err.contains("WARNING"));
    CHECK_FALSE(r.out.contains("LD_LIBRARY_PATH"));
  }
  SUBCASE("--strict-loader with a clean environment runs")
  {
    const ScopedEnv llp {"LD_LIBRARY_PATH", std::nullopt};
    CHECK(run_cli({"--strict-loader", "--version"}).code == 0);
  }
  SUBCASE("--allow-external-plugins sets the opt-in for the registries")
  {
    const ScopedEnv llp {"LD_LIBRARY_PATH", std::nullopt};
    CHECK_FALSE(external_plugins_allowed());
    CHECK(run_cli({"--allow-external-plugins", "--version"}).code == 0);
    CHECK(external_plugins_allowed());
  }
  SUBCASE("--help documents both flags")
  {
    const auto r = run_cli({"--help"});
    CHECK(r.out.contains("--allow-external-plugins"));
    CHECK(r.out.contains("--strict-loader"));
  }
}

TEST_CASE(  // NOLINT
    "closed_runtime - an installed sealed gtopt implies the strict loader "
    "[regression]")
{
  // #1214 (H11): an installed sealed gtopt only WARNED about
  // LD_LIBRARY_PATH, which lets libhighs's run-time dlopen of an
  // unlisted companion take an unverified library.
  using gtopt::OwnTreeKind;
  CHECK(gtopt::strict_loader_implied(OwnTreeKind::install, true));
  CHECK_FALSE(gtopt::strict_loader_implied(OwnTreeKind::install, false));
  CHECK_FALSE(gtopt::strict_loader_implied(OwnTreeKind::build_tree, true));
  const std::vector<std::string> vars {"LD_LIBRARY_PATH=/x"};
  const auto v = gtopt::loader_env_verdict(
      vars,
      OwnTreeKind::install,
      gtopt::strict_loader_implied(OwnTreeKind::install, true));
  CHECK(v.level == gtopt::LoaderEnvVerdict::Level::error);
}
