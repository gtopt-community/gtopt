// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_plugin_load_order.cpp
 * @brief     Every solver plugin loads whatever plugin was loaded before it
 * @copyright Copyright (c) 2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Plugins are dlopen()ed RTLD_LOCAL, but the dynamic loader still
 * shares ONE copy of each soname per process: a library a plugin brings
 * in satisfies the same soname for every plugin loaded after it.  HiGHS
 * with HiPO used to ship its own CBLAS-only `libopenblas.so.0`; loaded
 * first (`gtopt --version` opens highs, then osi), it stood in for the
 * distro OpenBLAS the system `liblapack.so.3` (CoinUtils, so the CLP/CBC
 * plugin) is built against, and the OSI plugin failed with
 * `liblapack.so.3: undefined symbol: sgetrs_N_parallel`;
 * in the other order HiPO silently ran on the distro OpenBLAS.
 *
 * The test loads every plugin of the build tree alone (the baseline: a
 * plugin that cannot load by itself is not an ordering problem), then
 * all of them with each plugin first and with each plugin last, each run
 * in a fresh gtoptTests process (posix_spawn of the running image: a
 * loaded library can never be unloaded from this one), and requires that
 * every plugin that loads alone also loads in every order.  Load only
 * (`load_plugins_unprobed`): no backend, no licence, no solve.
 */

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/platform/platform.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/solver_registry.hpp>

#include "tmp_dir_helpers.hpp"

#ifndef _WIN32
#  include <fcntl.h>
#  include <spawn.h>
#  include <sys/wait.h>
#  include <unistd.h>

using namespace gtopt;

namespace
{

/// Comma-separated plugin names the spawned child loads, in this order.
constexpr const char* plo_order_env = "GTOPT_TEST_PLUGIN_LOAD_ORDER";
/// File the child writes its result to ("done", then one load error per
/// line), so a filter that matched nothing is not read as a pass.
constexpr const char* plo_result_env = "GTOPT_TEST_PLUGIN_LOAD_RESULT";
constexpr const char* plo_child_case =
    "solver plugins: load in order (spawned)";

/// The names of the solver plugins of the searched directories
/// (`libgtopt_solver_<name><plugin_suffix>`), sorted, no duplicates.
std::vector<std::string> plo_plugin_names()
{
  constexpr std::string_view prefix = "libgtopt_solver_";
  std::set<std::string> names;
  for (const auto& dir : SolverRegistry::instance().searched_directories()) {
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator {dir, ec}) {
      const auto file = entry.path().filename().string();
      if (file.starts_with(prefix) && file.ends_with(platform::plugin_suffix)
          && file.size() > prefix.size() + platform::plugin_suffix.size())
      {
        names.insert(file.substr(
            prefix.size(),
            file.size() - prefix.size() - platform::plugin_suffix.size()));
      }
    }
  }
  return {names.begin(), names.end()};
}

struct PloRun
{
  bool ran {false};  ///< the child wrote its result file
  int status {-1};  ///< raw waitpid status
  std::vector<std::string> errors {};  ///< the child's load errors
  std::string log {};  ///< the child's stdout + stderr
};

std::string plo_slurp(const std::filesystem::path& path)
{
  std::ifstream in {path};
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

/// Load @p order in a fresh gtoptTests process.
PloRun plo_spawn(const std::vector<std::string>& order)
{
  const auto dir = test::unique_test_dir("plugin_load_order");
  const auto log = dir / "child.log";
  const auto result = dir / "result.txt";
  std::string joined;
  for (const auto& name : order) {
    joined += joined.empty() ? name : "," + name;
  }
  const auto self = platform::running_image_path().string();
  std::vector<std::string> args {
      self,
      std::format("-tc={}", plo_child_case),
  };
  std::vector<std::string> env_store {
      std::format("{}={}", plo_order_env, joined),
      std::format("{}={}", plo_result_env, result.string()),
  };
  for (auto* const* e = platform::process_environment();
       e != nullptr && *e != nullptr;
       ++e)
  {
    const std::string_view var {*e};
    if (!var.starts_with(plo_order_env) && !var.starts_with(plo_result_env)) {
      env_store.emplace_back(*e);
    }
  }
  std::vector<char*> argv;
  argv.reserve(args.size() + 1);
  for (auto& a : args) {
    argv.push_back(a.data());
  }
  argv.push_back(nullptr);
  std::vector<char*> envp;
  envp.reserve(env_store.size() + 1);
  for (auto& e : env_store) {
    envp.push_back(e.data());
  }
  envp.push_back(nullptr);

  PloRun run;
  posix_spawn_file_actions_t actions {};
  if (::posix_spawn_file_actions_init(&actions) != 0) {
    return run;
  }
  const bool redirected =
      ::posix_spawn_file_actions_addopen(&actions,
                                         STDOUT_FILENO,
                                         log.c_str(),
                                         O_WRONLY | O_CREAT | O_TRUNC,
                                         0600)
          == 0
      && ::posix_spawn_file_actions_adddup2(
             &actions, STDOUT_FILENO, STDERR_FILENO)
          == 0;
  pid_t child = -1;
  const int rc = redirected
      ? ::posix_spawn(
            &child, self.c_str(), &actions, nullptr, argv.data(), envp.data())
      : -1;
  ::posix_spawn_file_actions_destroy(&actions);
  if (rc != 0) {
    return run;
  }
  if (::waitpid(child, &run.status, 0) != child) {
    run.status = -1;
  }
  run.log = plo_slurp(log);
  std::ifstream in {result};
  std::string line;
  if (std::getline(in, line) && line == "done") {
    run.ran = true;
    while (std::getline(in, line)) {
      run.errors.push_back(line);
    }
  }
  test::remove_test_path(dir);
  return run;
}

}  // namespace

TEST_CASE("solver plugins: load in order (spawned)")  // NOLINT
{
  // Runs only in the process plo_spawn() starts, where no plugin was
  // loaded before: the body opens exactly the plugins of $order.
  const char* const order = std::getenv(plo_order_env);
  const char* const result = std::getenv(plo_result_env);
  if (order == nullptr || result == nullptr || *result == '\0') {
    return;
  }
  auto& registry = SolverRegistry::instance();
  for (const auto part : std::string_view {order} | std::views::split(',')) {
    const std::string_view name {part.begin(), part.end()};
    if (!name.empty()) {
      const std::array<std::string_view, 1> one {name};
      registry.load_plugins_unprobed(one);
    }
  }
  std::ofstream out {result};
  out << "done\n";
  for (const auto& err : registry.load_errors()) {
    std::string flat = err;
    std::ranges::replace(flat, '\n', ' ');
    out << flat << '\n';
  }
}

TEST_CASE(
    "solver plugins: every plugin loads in every order "
    "(no shared-library clash)")  // NOLINT
{
  const auto names = plo_plugin_names();
  if (names.size() < 2) {
    MESSAGE(
        "fewer than two solver plugins in the build tree: nothing to "
        "order");
    return;
  }

  // Baseline: the plugins that load on their own.
  std::vector<std::string> loadable;
  for (const auto& name : names) {
    const auto run = plo_spawn({name});
    CAPTURE(name);
    CAPTURE(run.log);
    REQUIRE(run.ran);
    if (run.errors.empty()) {
      loadable.push_back(name);
    } else {
      MESSAGE(std::format(
          "plugin {} does not load on its own (not an ordering problem): {}",
          name,
          run.errors.front()));
    }
  }
  if (loadable.size() < 2) {
    return;
  }

  // Each plugin first, then each plugin last (`gtopt --version` opens
  // highs, then osi: the order that failed).
  std::set<std::vector<std::string>> orders;
  for (const auto& p : loadable) {
    std::vector<std::string> first {p};
    std::vector<std::string> last;
    for (const auto& q : loadable) {
      if (q != p) {
        first.push_back(q);
        last.push_back(q);
      }
    }
    last.push_back(p);
    orders.insert(std::move(first));
    orders.insert(std::move(last));
  }
  for (const auto& order : orders) {
    std::string joined;
    for (const auto& name : order) {
      joined += joined.empty() ? name : " -> " + name;
    }
    const auto run = plo_spawn(order);
    CAPTURE(joined);
    CAPTURE(run.log);
    REQUIRE(run.ran);
    for (const auto& err : run.errors) {
      CAPTURE(err);
      FAIL_CHECK("a plugin that loads on its own failed after another one");
    }
    CHECK(run.errors.empty());
  }
}

#endif  // !_WIN32
