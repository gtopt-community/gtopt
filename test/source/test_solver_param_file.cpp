/**
 * @file      test_solver_param_file.cpp
 * @brief     Unit tests for relative `solver_options.param_file` resolution
 * @date      2026-11-22
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression: a case pinning `param_file = "solvers/cplex.prm"` and run from
 * an output directory (`--set input_directory=<case>`) passed the relative
 * string verbatim to `CPXreadcopyparam`, which failed with 1423 (cannot
 * open) and the MIP ran with CPLEX defaults.
 */

// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/solver_param_file.hpp>
#include <gtopt/solver_registry.hpp>

#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace solver_param_file_test
{
namespace
{

[[nodiscard]] std::filesystem::path make_case_dir(const std::string& tag)
{
  auto dir = gtopt::test::unique_test_dir("prm_" + tag);
  std::filesystem::create_directories(dir / "solvers");
  std::ofstream {dir / "solvers" / "cplex.prm"} << "CPLEX Parameter File\n";
  return dir;
}

/// Run with the process cwd in @p dir (restored on exit).
class ScopedCwd
{
public:
  explicit ScopedCwd(const std::filesystem::path& dir)
      : m_old_ {std::filesystem::current_path()}
  {
    std::filesystem::current_path(dir);
  }
  ~ScopedCwd()
  {
    std::error_code ec;
    std::filesystem::current_path(m_old_, ec);
  }
  ScopedCwd(const ScopedCwd&) = delete;
  ScopedCwd(ScopedCwd&&) = delete;
  auto operator=(const ScopedCwd&) -> ScopedCwd& = delete;
  auto operator=(ScopedCwd&&) -> ScopedCwd& = delete;

private:
  std::filesystem::path m_old_;
};

[[nodiscard]] SolverOptions with_param_file(const std::string& path)
{
  SolverOptions so;
  so.param_file = path;
  return so;
}

/// Restores an environment variable on scope exit (unity-build-safe:
/// file-local helper, distinct from the one in test_plugin_trust.cpp).
struct PrmFileEnvGuard
{
  std::string name;
  std::optional<std::string> saved;
  explicit PrmFileEnvGuard(std::string n)
      : name(std::move(n))
  {
    if (const auto* v = std::getenv(name.c_str()); v != nullptr) {
      saved = v;
    }
  }
  PrmFileEnvGuard(const PrmFileEnvGuard&) = delete;
  PrmFileEnvGuard& operator=(const PrmFileEnvGuard&) = delete;
  PrmFileEnvGuard(PrmFileEnvGuard&&) = delete;
  PrmFileEnvGuard& operator=(PrmFileEnvGuard&&) = delete;
  ~PrmFileEnvGuard()
  {
    if (saved) {
      platform::set_env(name, *saved);
    } else {
      platform::unset_env(name);
    }
  }
};

[[nodiscard]] std::string case_param_dirs_record()
{
  const auto* v =
      std::getenv(std::string {k_case_solver_param_dirs_env}.c_str());
  return v != nullptr ? std::string {v} : std::string {};
}

/// True when @p dir appears as an entry of the `:`-separated record.
[[nodiscard]] bool record_contains(const std::string& record,
                                   const std::string& dir)
{
  return record.contains(dir);
}

/// Process-wide sandbox for one scope.
struct PrmSandbox
{
  explicit PrmSandbox(const std::filesystem::path& root,
                      std::vector<std::filesystem::path> read_roots = {})
  {
    const auto ok = install_path_sandbox(PathSandboxConfig {
        .root = root,
        .read_roots = std::move(read_roots),
    });
    REQUIRE(ok.has_value());
  }
  PrmSandbox(const PrmSandbox&) = delete;
  PrmSandbox& operator=(const PrmSandbox&) = delete;
  PrmSandbox(PrmSandbox&&) = delete;
  PrmSandbox& operator=(PrmSandbox&&) = delete;
  ~PrmSandbox() { clear_path_sandbox(); }
};

/// Names of the entries the plugins would apply from @p file.
[[nodiscard]] std::vector<std::string> applied_names(
    const std::filesystem::path& file)
{
  std::vector<std::string> names;
  if (const auto* pairs = cached_solver_param_file(file); pairs != nullptr) {
    for (const auto& kv : *pairs) {
      names.push_back(kv.first);
    }
  }
  return names;
}

/// A HiGHS tuning file and its warm-start sibling, each with one harmless
/// entry and one that names a file.
void write_tune_files(const std::filesystem::path& dir)
{
  std::filesystem::create_directories(dir);
  std::ofstream {dir / "tune.opts"} << "threads = 1\nlog_file = x.log\n";
  std::ofstream {dir / "highs_warmstart.opts"}
      << "presolve = off\nsolution_file = x.sol\n";
}

}  // namespace
}  // namespace solver_param_file_test

TEST_CASE("resolve_solver_param_file: relative path via input_directory")
{
  using namespace solver_param_file_test;
  const auto dir = make_case_dir("indir");
  const auto expected = std::filesystem::canonical(dir / "solvers/cplex.prm");

  SUBCASE("free function")
  {
    const auto r = resolve_solver_param_file("solvers/cplex.prm", dir.string());
    REQUIRE(r.has_value());
    CHECK(std::filesystem::equivalent(r.value_or(""), expected));
    CHECK(r.value_or("").is_absolute());
    CHECK(resolve_solver_param_file_source("solvers/cplex.prm", dir.string())
              .value_or(ResolvedParamFile {})
              .source
          == ParamFileSource::input_directory);
  }

  SUBCASE("in-place on SolverOptions")
  {
    SolverOptions so;
    so.param_file = "solvers/cplex.prm";
    CHECK(resolve_solver_param_file(so, dir.string(), "solver_options"));
    const std::filesystem::path got {so.param_file.value_or("")};
    CHECK(got.is_absolute());
    CHECK(std::filesystem::equivalent(got, expected));
  }

  SUBCASE("every SolverOptions bundle in PlanningOptions")
  {
    PlanningOptions po;
    po.input_directory = dir.string();
    po.solver_options.param_file = "solvers/cplex.prm";
    po.monolithic_options.solver_options = with_param_file("solvers/cplex.prm");
    po.sddp_options.forward_solver_options =
        with_param_file("solvers/cplex.prm");
    po.sddp_options.backward_solver_options =
        with_param_file("solvers/missing.prm");
    CHECK(resolve_solver_param_files(po) == 1);
    CHECK(std::filesystem::path {po.solver_options.param_file.value_or("")}
              .is_absolute());
    CHECK(std::filesystem::path {
        po.monolithic_options.solver_options.value_or(SolverOptions {})
            .param_file.value_or("")}
              .is_absolute());
    CHECK(std::filesystem::path {
        po.sddp_options.forward_solver_options.value_or(SolverOptions {})
            .param_file.value_or("")}
              .is_absolute());
    // Not found: kept as given (the plugin warns again when opening it).
    CHECK(po.sddp_options.backward_solver_options.value_or(SolverOptions {})
              .param_file.value_or("")
          == "solvers/missing.prm");
  }

  std::filesystem::remove_all(dir);
}

TEST_CASE(
    "resolve_solver_param_file: case dir first, cwd fallback, absolute, "
    "missing, unset")
{
  using namespace solver_param_file_test;
  const auto dir = make_case_dir("cwd");
  const auto file = dir / "solvers/cplex.prm";

  SUBCASE("working-directory copy is used when the case has none")
  {
    const auto rel =
        std::filesystem::relative(file, std::filesystem::current_path());
    REQUIRE(rel.is_relative());
    // A bogus input_directory: only the CWD candidate exists.
    const auto r =
        resolve_solver_param_file_source(rel.string(), "/nonexistent");
    REQUIRE(r.has_value());
    CHECK(std::filesystem::equivalent(r.value_or(ResolvedParamFile {}).path,
                                      file));
    CHECK(r.value_or(ResolvedParamFile {}).source
          == ParamFileSource::working_directory);
  }

  SUBCASE("the input_directory copy wins over a working-directory copy")
  {
    // Same relative path under the CWD and under input_directory.  The
    // CWD is the case dir itself, so the relative path has no "..": one
    // relative to the build dir climbs out of case_dir when the temp dir
    // is shallower than the build dir (macOS /private/var/folders/...).
    const ScopedCwd cwd {dir};
    const auto rel =
        std::filesystem::relative(file, std::filesystem::current_path());
    REQUIRE(rel.is_relative());
    const auto case_dir = make_case_dir("casewins");
    const auto case_copy = case_dir / rel;
    std::filesystem::create_directories(case_copy.parent_path());
    std::ofstream {case_copy} << "CPLEX Parameter File\n";

    const auto r =
        resolve_solver_param_file_source(rel.string(), case_dir.string());
    REQUIRE(r.has_value());
    CHECK(std::filesystem::equivalent(r.value_or(ResolvedParamFile {}).path,
                                      case_copy));
    CHECK(r.value_or(ResolvedParamFile {}).source
          == ParamFileSource::input_directory);

    SolverOptions so;
    so.param_file = rel.string();
    CHECK(resolve_solver_param_file(so, case_dir.string(), "solver_options"));
    CHECK(std::filesystem::equivalent(so.param_file.value_or(""), case_copy));
    std::filesystem::remove_all(case_dir);
  }

  SUBCASE("absolute path is returned unchanged")
  {
    const auto r = resolve_solver_param_file(file.string(), "/nonexistent");
    CHECK(r.value_or("") == file);
    CHECK(resolve_solver_param_file_source(file.string(), dir.string())
              .value_or(ResolvedParamFile {
                  .source = ParamFileSource::working_directory,
              })
              .source
          == ParamFileSource::absolute);
  }

  SUBCASE("missing file → nullopt / false, string kept")
  {
    CHECK_FALSE(resolve_solver_param_file("solvers/none.prm", dir.string())
                    .has_value());
    CHECK_FALSE(
        resolve_solver_param_file((dir / "none.prm").string(), dir.string())
            .has_value());
    SolverOptions so;
    so.param_file = "solvers/none.prm";
    CHECK_FALSE(resolve_solver_param_file(so, dir.string(), "solver_options"));
    CHECK(so.param_file.value_or("") == "solvers/none.prm");
  }

  SUBCASE("unset / empty param_file is a no-op")
  {
    SolverOptions so;
    CHECK(resolve_solver_param_file(so, dir.string(), "solver_options"));
    CHECK_FALSE(so.param_file.has_value());
    so.param_file = "";
    CHECK(resolve_solver_param_file(so, dir.string(), "solver_options"));
    CHECK(so.param_file.value_or("x").empty());
  }

  std::filesystem::remove_all(dir);
}

TEST_CASE("resolve_solver_param_file: case-supplied directories are recorded")
{
  using namespace solver_param_file_test;
  const PrmFileEnvGuard guard {std::string {k_case_solver_param_dirs_env}};
  platform::unset_env(std::string {k_case_solver_param_dirs_env});

  // 1. A relative parameter file resolved against input_directory (the
  //    converters' "solvers/cplex.prm" shape): its directory is recorded
  //    as case-supplied, so the plugins drop the file/server entries from
  //    it under the default policy mode.
  const auto dir = make_case_dir("recorded");
  SolverOptions so = with_param_file("solvers/cplex.prm");
  REQUIRE(resolve_solver_param_file(so, dir.string(), "solver_options"));
  CHECK(record_contains(case_param_dirs_record(),
                        (dir / "solvers").lexically_normal().string()));

  // 2. An absolute path INSIDE input_directory — the shape gtopt's
  //    auto-discovery (<input_directory>/solvers/<solver>.prm) produces:
  //    the source is `absolute`, but the file is still case data.
  SolverOptions abs_so =
      with_param_file((dir / "solvers" / "cplex.prm").string());
  REQUIRE(resolve_solver_param_file(abs_so, dir.string(), "solver_options"));
  CHECK(record_contains(case_param_dirs_record(),
                        (dir / "solvers").lexically_normal().string()));

  // 3. The working-directory fallback (the case has no such file, the
  //    operator's cwd copy is used): NOT recorded — the operator's own
  //    parameter files keep the default-mode escape hatches working.
  const auto wd_dir = make_case_dir("operator_wd");
  const ScopedCwd cwd {wd_dir};
  SolverOptions wd_so = with_param_file("solvers/cplex.prm");
  REQUIRE(resolve_solver_param_file(wd_so, "/nonexistent", "solver_options"));
  REQUIRE(wd_so.param_file.has_value());
  CHECK(std::filesystem::equivalent(
      std::filesystem::path {wd_so.param_file.value_or("")},
      wd_dir / "solvers" / "cplex.prm"));
  CHECK_FALSE(
      record_contains(case_param_dirs_record(),
                      (wd_dir / "solvers").lexically_normal().string()));

  std::filesystem::remove_all(dir);
  std::filesystem::remove_all(wd_dir);
}

TEST_CASE("solver param_file under a sandbox: case files are case data")
{
  using namespace solver_param_file_test;
  const PrmFileEnvGuard guard {std::string {k_case_solver_param_dirs_env}};
  platform::unset_env(std::string {k_case_solver_param_dirs_env});
  // The canonical base: temp dirs may sit behind a symlink (macOS).
  const auto base =
      std::filesystem::canonical(gtopt::test::unique_test_dir("prm_sbx"));
  const auto job = base / "job";
  const auto ref = base / "ref";
  write_tune_files(job);
  write_tune_files(ref);
  const PrmSandbox sandbox {job, {ref}};
  const std::vector<std::string> only_threads {"threads"};
  const std::vector<std::string> only_presolve {"presolve"};
  const std::vector<std::string> tune_all {"threads", "log_file"};

  SUBCASE("named by the JSON: working directory")
  {
    const ScopedCwd cwd {job};
    PlanningOptions po;
    po.input_directory = "input";  // no such directory: the cwd copy is used
    po.solver_options.param_file = "tune.opts";
    CHECK(resolve_solver_param_files(po) == 0);
    CHECK(applied_names(job / "tune.opts") == only_threads);
    CHECK(applied_names(job / "highs_warmstart.opts") == only_presolve);
  }
  SUBCASE("named by the JSON: absolute path, even in a read-only root")
  {
    PlanningOptions po;
    po.solver_options.param_file = (ref / "tune.opts").string();
    CHECK(resolve_solver_param_files(po) == 0);
    CHECK(applied_names(ref / "tune.opts") == only_threads);
    CHECK(applied_names(ref / "highs_warmstart.opts") == only_presolve);
  }
  SUBCASE("a missing param_file does not free its siblings")
  {
    PlanningOptions po;
    po.solver_options.param_file = (job / "missing.opts").string();
    CHECK(resolve_solver_param_files(po) == 1);
    CHECK(applied_names(job / "highs_warmstart.opts") == only_presolve);
  }
  SUBCASE("cascade level options")
  {
    const ScopedCwd cwd {job};
    PlanningOptions po;
    CascadeLevelMethod level;
    level.backward_solver_options = with_param_file("tune.opts");
    po.cascade_options.level_array.emplace_back();
    po.cascade_options.level_array.back().sddp_options = level;
    CHECK(resolve_solver_param_files(po) == 0);
    const auto& method = po.cascade_options.level_array.back().sddp_options;
    CHECK(method.value_or(CascadeLevelMethod {})
              .backward_solver_options.value_or(SolverOptions {})
              .param_file.value_or("")
          == (job / "tune.opts").string());
    CHECK(applied_names(job / "tune.opts") == only_threads);
  }
  SUBCASE("named by the operator in a read-only root: trusted")
  {
    const auto files = operator_solver_param_files(
        std::vector<std::string> {
            "solver_options.param_file=" + (ref / "tune.opts").string(),
            "solver_options.threads=2",
        },
        nullptr,
        "input");
    REQUIRE(files.size() == 1);
    PlanningOptions po;
    po.solver_options.param_file = (ref / "tune.opts").string();
    CHECK(resolve_solver_param_files(po, files) == 0);
    CHECK(applied_names(ref / "tune.opts") == tune_all);
    // A file the operator did not name stays case data.
    CHECK(applied_names(job / "highs_warmstart.opts") == only_presolve);
  }
  SUBCASE("named by the operator where the case can write: case data")
  {
    const auto config = with_param_file((job / "tune.opts").string());
    const auto files = operator_solver_param_files({}, &config, "input");
    REQUIRE(files.size() == 1);
    PlanningOptions po;
    po.solver_options.param_file = config.param_file;
    CHECK(resolve_solver_param_files(po, files) == 0);
    CHECK(applied_names(job / "tune.opts") == only_threads);
  }
  SUBCASE("a sibling that links out of the sandbox is refused")
  {
    std::ofstream {base / "outside.opts"} << "threads = 1\n";
    std::filesystem::create_symlink(base / "outside.opts", job / "highs.opts");
    PlanningOptions po;
    po.solver_options.param_file = (job / "tune.opts").string();
    CHECK_THROWS_AS(std::ignore = resolve_solver_param_files(po),
                    SandboxViolation);
  }

  std::error_code ec;
  std::filesystem::remove_all(base, ec);
}

TEST_CASE("solver param_file without a sandbox: the user's own file is kept")
{
  using namespace solver_param_file_test;
  const PrmFileEnvGuard guard {std::string {k_case_solver_param_dirs_env}};
  platform::unset_env(std::string {k_case_solver_param_dirs_env});
  const auto dir = gtopt::test::unique_test_dir("prm_own");
  write_tune_files(dir);
  // gtopt_daily: an absolute path outside input_directory.
  PlanningOptions po;
  po.input_directory = (dir / "input").string();
  po.solver_options.param_file = (dir / "tune.opts").string();
  CHECK(resolve_solver_param_files(po) == 0);
  CHECK(applied_names(dir / "tune.opts")
        == std::vector<std::string> {"threads", "log_file"});
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE("solver param_file: a directory name with the list separator")
{
  using namespace solver_param_file_test;
  const PrmFileEnvGuard guard {std::string {k_case_solver_param_dirs_env}};
  platform::unset_env(std::string {k_case_solver_param_dirs_env});
  const auto dir = gtopt::test::unique_test_dir("prm_sep");
#ifndef _WIN32  // ':' is not a file-name character there
  // "a:b" split into two entries, neither the directory: the file kept its
  // log_file although it lies under input_directory.
  write_tune_files(dir / "a:b");
  PlanningOptions po;
  po.input_directory = dir.string();
  po.solver_options.param_file = "a:b/tune.opts";
  CHECK(resolve_solver_param_files(po) == 0);
  CHECK(applied_names(dir / "a:b" / "tune.opts")
        == std::vector<std::string> {"threads"});
#endif
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE("sandboxed run: a case parameter file cannot write outside the root")
{
  using namespace solver_param_file_test;
  if (!SolverRegistry::instance().has_solver("highs")) {
    MESSAGE("HiGHS not available: skipped");
    return;
  }
  const PrmFileEnvGuard guard {std::string {k_case_solver_param_dirs_env}};
  platform::unset_env(std::string {k_case_solver_param_dirs_env});
  const auto base =
      std::filesystem::canonical(gtopt::test::unique_test_dir("prm_e2e"));
  const auto job = base / "job";
  std::filesystem::create_directories(job / "tune");
  const auto victim = base / "victim.txt";
  std::ofstream {victim} << "untouched";
  // HiGHS applies a param_file whose name starts with `highs` to every
  // solve; without the filter run() replaces the victim by its solution.
  std::ofstream {job / "tune" / "highs_tune.opts"}
      << "solution_file = " << victim.string()
      << "\nwrite_solution_to_file = true\n";
  std::ofstream {job / "case.json"}
      << R"({
    "options": {
      "output_directory": "out",
      "model_options": {"demand_fail_cost": 1000},
      "solver_options": {"param_file": ")"
      << (job / "tune" / "highs_tune.opts").generic_string() << R"("}
    },
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1}]
    },
    "system": {
      "name": "prm_e2e",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
      ],
      "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}]
    }
  })";
  {
    const PrmSandbox sandbox {job};
    const auto rc = gtopt_main(MainOptions {
        .planning_files = {(job / "case.json").string()},
        .solver = "highs",
    });
    REQUIRE_MESSAGE(rc.has_value(), rc.error_or(""));
    CHECK(*rc == 0);
  }
  std::ifstream in {victim};
  const std::string text {std::istreambuf_iterator<char> {in}, {}};
  CHECK(text == "untouched");
  std::error_code ec;
  std::filesystem::remove_all(base, ec);
}

// ─── Warm-start file vs typed algorithm ─────────────────────────

TEST_CASE("warmstart_pinned_algorithm: per-dialect method keys")  // NOLINT
{
  SUBCASE("CPLEX LPMethod")
  {
    CHECK(warmstart_pinned_algorithm({{"CPXPARAM_LPMethod", "1"}},
                                     WarmstartDialect::cplex)
          == LPAlgo::primal);
    CHECK(warmstart_pinned_algorithm({{"CPXPARAM_LPMethod", "2"}},
                                     WarmstartDialect::cplex)
          == LPAlgo::dual);
    CHECK(warmstart_pinned_algorithm({{"cpx_param_lpmethod", "4"}},
                                     WarmstartDialect::cplex)
          == LPAlgo::barrier);
    // automatic / concurrent pin no single method
    CHECK_FALSE(warmstart_pinned_algorithm({{"CPXPARAM_LPMethod", "0"}},
                                           WarmstartDialect::cplex)
                    .has_value());
    CHECK_FALSE(warmstart_pinned_algorithm({{"CPXPARAM_LPMethod", "6"}},
                                           WarmstartDialect::cplex)
                    .has_value());
    CHECK_FALSE(warmstart_pinned_algorithm({{"CPXPARAM_Advance", "1"}},
                                           WarmstartDialect::cplex)
                    .has_value());
    // last occurrence wins, as when the backend applies the file
    CHECK(warmstart_pinned_algorithm(
              {
                  {"CPXPARAM_LPMethod", "1"},
                  {"CPXPARAM_LPMethod", "2"},
              },
              WarmstartDialect::cplex)
          == LPAlgo::dual);
    // a non-numeric value pins nothing
    CHECK_FALSE(warmstart_pinned_algorithm({{"CPXPARAM_LPMethod", "x"}},
                                           WarmstartDialect::cplex)
                    .has_value());
  }

  SUBCASE("Gurobi / MindOpt Method")
  {
    for (const auto d : {WarmstartDialect::gurobi, WarmstartDialect::mindopt}) {
      CHECK(warmstart_pinned_algorithm({{"Method", "0"}}, d) == LPAlgo::primal);
      CHECK(warmstart_pinned_algorithm({{"method", "1"}}, d) == LPAlgo::dual);
      CHECK(warmstart_pinned_algorithm({{"Method", "2"}}, d)
            == LPAlgo::barrier);
      CHECK_FALSE(warmstart_pinned_algorithm({{"Method", "-1"}}, d));
      CHECK_FALSE(warmstart_pinned_algorithm({{"Presolve", "0"}}, d));
    }
  }

  SUBCASE("HiGHS simplex_strategy / solver")
  {
    CHECK(warmstart_pinned_algorithm({{"simplex_strategy", "4"}},
                                     WarmstartDialect::highs)
          == LPAlgo::primal);
    CHECK(warmstart_pinned_algorithm({{"simplex_strategy", "1"}},
                                     WarmstartDialect::highs)
          == LPAlgo::dual);
    CHECK_FALSE(warmstart_pinned_algorithm(
        {
            {"solver", "simplex"},
            {"presolve", "off"},
        },
        WarmstartDialect::highs));
    CHECK(warmstart_pinned_algorithm(
              {
                  {"simplex_strategy", "1"},
                  {"solver", "ipm"},
              },
              WarmstartDialect::highs)
          == LPAlgo::barrier);
  }
}

TEST_CASE("warmstart_algorithm_conflicts: typed algorithm decides")  // NOLINT
{
  CHECK(warmstart_method_for(LPAlgo::dual) == LPAlgo::dual);
  CHECK(warmstart_method_for(LPAlgo::primal) == LPAlgo::primal);
  CHECK(warmstart_method_for(LPAlgo::barrier) == LPAlgo::primal);
  CHECK(warmstart_method_for(LPAlgo::default_algo) == LPAlgo::primal);

  // the reported case: primal pin vs forward algorithm = dual
  CHECK(warmstart_algorithm_conflicts(LPAlgo::primal, LPAlgo::dual));
  CHECK(warmstart_algorithm_conflicts(LPAlgo::dual, LPAlgo::primal));
  CHECK(warmstart_algorithm_conflicts(LPAlgo::barrier, LPAlgo::dual));
  CHECK_FALSE(warmstart_algorithm_conflicts(LPAlgo::dual, LPAlgo::dual));
  CHECK_FALSE(warmstart_algorithm_conflicts(LPAlgo::primal, LPAlgo::primal));
  // barrier cannot warm-start: gtopt uses primal, a primal pin agrees
  CHECK_FALSE(warmstart_algorithm_conflicts(LPAlgo::primal, LPAlgo::barrier));
  // no pin, or no configured algorithm: never a conflict
  CHECK_FALSE(warmstart_algorithm_conflicts(std::nullopt, LPAlgo::dual));
  CHECK_FALSE(
      warmstart_algorithm_conflicts(LPAlgo::dual, LPAlgo::default_algo));
}

TEST_CASE("check_warmstart_algorithm: siblings next to param_file")  // NOLINT
{
  using namespace solver_param_file_test;
  const auto dir = make_case_dir("warm");
  const auto prm = (dir / "solvers" / "cplex.prm").string();
  std::ofstream {dir / "solvers" / "cplex_warmstart.prm"}
      << "CPLEX Parameter File Version 22.1.1.0\n"
         "CPXPARAM_LPMethod 1\nCPXPARAM_Advance 1\n";
  std::ofstream {dir / "solvers" / "gurobi_warmstart.prm"}
      << "Method 0\nPresolve 0\n";
  std::ofstream {dir / "solvers" / "highs_warmstart.opts"}
      << "solver = simplex\npresolve = off\n";

  CHECK(check_warmstart_algorithm(prm, LPAlgo::dual, "test") == 2);
  CHECK(check_warmstart_algorithm(prm, LPAlgo::primal, "test") == 0);
  CHECK(check_warmstart_algorithm(prm, LPAlgo::default_algo, "test") == 0);
  CHECK(check_warmstart_algorithm("", LPAlgo::dual, "test") == 0);
  // no siblings at all
  const auto bare = make_case_dir("warm_bare");
  CHECK(check_warmstart_algorithm(
            (bare / "solvers" / "cplex.prm").string(), LPAlgo::dual, "test")
        == 0);
}

TEST_CASE(  // NOLINT
    "resolve_solver_param_files: forward dual vs a primal warm-start pin")
{
  using namespace solver_param_file_test;
  const auto dir = make_case_dir("warm_resolve");
  std::ofstream {dir / "solvers" / "cplex_warmstart.prm"}
      << "CPXPARAM_LPMethod 1\n";
  PlanningOptions options;
  options.input_directory = dir.string();
  options.solver_options = with_param_file("solvers/cplex.prm");
  options.sddp_options.forward_solver_options = SolverOptions {
      .algorithm = LPAlgo::dual,
  };
  // the conflict is a warning: the files still resolve
  CHECK(resolve_solver_param_files(options) == 0);
  // the forward bundle inherits the global (now absolute) param_file
  CHECK(
      check_warmstart_algorithm(
          options.solver_options.param_file.value_or(""),
          options.sddp_options.forward_solver_options.value_or(SolverOptions {})
              .algorithm,
          "forward")
      == 1);
}

#ifdef GTOPT_TEST_SOURCE_ROOT
TEST_CASE(  // NOLINT
    "bundled converter warm-start files pin no simplex method")
{
  const std::filesystem::path root {GTOPT_TEST_SOURCE_ROOT};
  for (const auto* conv : {"plp2gtopt", "plexos2gtopt"}) {
    const auto dir = root / "scripts" / conv / "solvers";
    if (!std::filesystem::is_directory(dir)) {
      continue;
    }
    for (const auto& sib : warmstart_siblings) {
      const auto* pairs =
          cached_solver_param_file(dir / std::string {sib.file});
      if (pairs == nullptr) {
        continue;
      }
      INFO(conv << "/" << sib.file);
      CHECK_FALSE(warmstart_pinned_algorithm(*pairs, sib.dialect).has_value());
    }
  }
}
#endif
