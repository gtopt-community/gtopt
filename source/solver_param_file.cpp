/**
 * @file      solver_param_file.cpp
 * @brief     Resolve relative `solver_options.param_file` paths against the
 *            case `input_directory`.
 * @date      2026-11-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>

#include <gtopt/enum_option.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/solver_param_file.hpp>

namespace gtopt
{

namespace
{

[[nodiscard]] bool is_existing_file(const std::filesystem::path& p) noexcept
{
  std::error_code ec;
  return std::filesystem::is_regular_file(p, ec) && !ec;
}

[[nodiscard]] std::filesystem::path to_absolute(
    const std::filesystem::path& p) noexcept
{
  std::error_code ec;
  const auto abs = std::filesystem::absolute(p, ec);
  return ec ? p : abs.lexically_normal();
}

/// True when @p p lies under @p dir (both absolutised first).
[[nodiscard]] bool path_under_directory(
    const std::filesystem::path& p, const std::filesystem::path& dir) noexcept
{
  std::error_code ec;
  const auto rel =
      std::filesystem::relative(to_absolute(p), to_absolute(dir), ec);
  return !ec && !rel.empty() && *rel.begin() != "..";
}

/// Record the directory of a case-supplied parameter file so the solver
/// plugins drop the entries that name files or servers from it in the
/// default policy mode (issue #1079).  The record crosses the host ->
/// plugin boundary through $GTOPT_CASE_SOLVER_PARAM_DIRS (the plugins
/// hold their own copies of the core library); appending is idempotent
/// for the reader and resolution runs single-threaded at startup.
void note_case_supplied_solver_param_dir(const std::filesystem::path& dir)
{
  const auto normalized = dir.lexically_normal().string();
  const auto* existing =
      std::getenv(std::string {k_case_solver_param_dirs_env}.c_str());
  const std::string all = existing != nullptr && *existing != '\0'
      ? std::string {existing} + k_env_list_separator + normalized
      : normalized;
  platform::set_env(std::string {k_case_solver_param_dirs_env}, all);
}

std::optional<ResolvedParamFile> resolve_unconfined(
    std::string_view file, std::string_view input_directory)
{
  const std::filesystem::path p {file};
  if (p.is_absolute()) {
    return is_existing_file(p) ? std::optional {ResolvedParamFile {
                                     .path = p,
                                     .source = ParamFileSource::absolute,
                                 }}
                               : std::nullopt;
  }
  // The case directory wins: a relative param_file is case data, like every
  // other input file the case references.  The working directory is only a
  // fallback for a file that does not exist under input_directory.
  if (!input_directory.empty()) {
    const auto alt = std::filesystem::path {input_directory} / p;
    if (is_existing_file(alt)) {
      return ResolvedParamFile {
          .path = to_absolute(alt),
          .source = ParamFileSource::input_directory,
      };
    }
  }
  if (is_existing_file(p)) {
    return ResolvedParamFile {
        .path = to_absolute(p),
        .source = ParamFileSource::working_directory,
    };
  }
  return std::nullopt;
}

}  // namespace

std::optional<ResolvedParamFile> resolve_solver_param_file_source(
    std::string_view file, std::string_view input_directory)
{
  if (file.empty()) {
    return std::nullopt;
  }
  auto resolved = resolve_unconfined(file, input_directory);
  if (resolved) {
    // The plugin reads the file the host resolved: confine it here.
    sandbox_require(resolved->path, SandboxAccess::read, "solver param_file");
  }
  return resolved;
}

std::optional<std::filesystem::path> resolve_solver_param_file(
    std::string_view file, std::string_view input_directory)
{
  if (auto r = resolve_solver_param_file_source(file, input_directory)) {
    return std::move(r->path);
  }
  return std::nullopt;
}

bool resolve_solver_param_file(SolverOptions& opts,
                               std::string_view input_directory,
                               std::string_view where)
{
  if (!opts.param_file.has_value() || opts.param_file->empty()) {
    return true;
  }
  const std::string given = *opts.param_file;
  if (const auto resolved =
          resolve_solver_param_file_source(given, input_directory))
  {
    opts.param_file = resolved->path.string();
    // A parameter file the case supplies — resolved against
    // input_directory, or an auto-discovered
    // <input_directory>/solvers/<solver>.prm handed in as an absolute
    // path — is classified as case data: the solver plugins refuse the
    // entries that name files or servers in it under the default policy
    // mode (see solver_cfg.hpp).  Operator files (absolute paths outside
    // input_directory, the working-directory fallback) are not recorded.
    if (resolved->source == ParamFileSource::input_directory
        || path_under_directory(resolved->path, input_directory))
    {
      note_case_supplied_solver_param_dir(resolved->path.parent_path());
    }
    switch (resolved->source) {
      case ParamFileSource::absolute:
        SPDLOG_INFO("{}.param_file: '{}'", where, given);
        break;
      case ParamFileSource::input_directory:
        SPDLOG_INFO(
            "{}.param_file '{}' resolved against input_directory '{}': '{}'",
            where,
            given,
            input_directory,
            *opts.param_file);
        break;
      case ParamFileSource::working_directory:
        SPDLOG_INFO(
            "{}.param_file '{}' not found under input_directory '{}'; using "
            "the working-directory copy '{}'",
            where,
            given,
            input_directory,
            *opts.param_file);
        break;
    }
    return true;
  }
  SPDLOG_WARN(
      "{}.param_file '{}' NOT FOUND (tried it relative to input_directory "
      "'{}' and to the working directory '{}') — the solver will run "
      "with its DEFAULT parameters, not the case's tuning",
      where,
      given,
      input_directory,
      std::filesystem::current_path().string());
  return false;
}

namespace
{

/// Record a solver parameter file and its implicit siblings (plugins
/// derive `cplex_warmstart.prm`, `cuopt.cfg`, ... from its directory) in
/// the run manifest.  The sibling scan is bounded so a parameter file
/// placed in a large directory cannot turn into a directory crawl.
void record_param_file_inputs(const std::string& param_file)
{
  namespace fs = std::filesystem;
  record_input_file(manifest_role::solver_param_file, param_file);
  constexpr std::size_t max_siblings = 64;
  std::error_code ec;
  const auto dir = fs::path(param_file).parent_path();
  std::size_t seen = 0;
  for (fs::directory_iterator it(dir.empty() ? fs::path {"."} : dir, ec), end;
       !ec && it != end && seen < max_siblings;
       it.increment(ec), ++seen)
  {
    if (it->is_regular_file(ec)) {
      record_input_file(
          manifest_role::solver_param_file, it->path(), "sibling");
    }
  }
}

}  // namespace

namespace
{

[[nodiscard]] bool iequals(std::string_view a, std::string_view b) noexcept
{
  return std::ranges::equal(
      a,
      b,
      [](char x, char y)
      {
        return std::tolower(static_cast<unsigned char>(x))
            == std::tolower(static_cast<unsigned char>(y));
      });
}

[[nodiscard]] std::optional<int> to_int(std::string_view text) noexcept
{
  int v {};
  const char* const first = std::to_address(text.begin());
  const char* const last = std::to_address(text.end());
  const auto [ptr, ec] = std::from_chars(first, last, v);
  if (ec != std::errc {} || ptr != last) {
    return std::nullopt;
  }
  return v;
}

/// CPLEX `LPMethod`: 1 primal, 2 dual, 4 barrier (0 auto, 3 network,
/// 5 sifting, 6 concurrent: no single simplex method).
[[nodiscard]] std::optional<LPAlgo> cplex_method(int v) noexcept
{
  switch (v) {
    case 1:
      return LPAlgo::primal;
    case 2:
      return LPAlgo::dual;
    case 4:
      return LPAlgo::barrier;
    default:
      return std::nullopt;
  }
}

/// Gurobi / MindOpt `Method`: 0 primal, 1 dual, 2 barrier (-1 auto,
/// 3+ concurrent / deterministic concurrent).
[[nodiscard]] std::optional<LPAlgo> gurobi_method(int v) noexcept
{
  switch (v) {
    case 0:
      return LPAlgo::primal;
    case 1:
      return LPAlgo::dual;
    case 2:
      return LPAlgo::barrier;
    default:
      return std::nullopt;
  }
}

/// HiGHS `simplex_strategy`: 1-3 dual variants, 4 primal (0 = choose).
[[nodiscard]] std::optional<LPAlgo> highs_strategy(int v) noexcept
{
  if (v >= 1 && v <= 3) {
    return LPAlgo::dual;
  }
  if (v == 4) {
    return LPAlgo::primal;
  }
  return std::nullopt;
}

}  // namespace

std::optional<LPAlgo> warmstart_pinned_algorithm(const SolverCfgPairs& pairs,
                                                 WarmstartDialect dialect)
{
  std::optional<LPAlgo> pinned;
  bool highs_ipm = false;
  for (const auto& [name, value] : pairs) {
    const auto v = to_int(value);
    switch (dialect) {
      case WarmstartDialect::cplex:
        if (v
            && (iequals(name, "CPXPARAM_LPMethod")
                || iequals(name, "CPX_PARAM_LPMETHOD")))
        {
          pinned = cplex_method(*v);
        }
        break;
      case WarmstartDialect::gurobi:
      case WarmstartDialect::mindopt:
        if (v && iequals(name, "Method")) {
          pinned = gurobi_method(*v);
        }
        break;
      case WarmstartDialect::highs:
        if (v && iequals(name, "simplex_strategy")) {
          pinned = highs_strategy(*v);
        } else if (iequals(name, "solver")) {
          highs_ipm = iequals(value, "ipm") || iequals(value, "hipo");
        }
        break;
    }
  }
  // HiGHS `solver = ipm` overrides any simplex strategy.
  return highs_ipm ? std::optional {LPAlgo::barrier} : pinned;
}

int check_warmstart_algorithm(std::string_view param_file,
                              LPAlgo algorithm,
                              std::string_view where)
{
  if (param_file.empty() || algorithm == LPAlgo::default_algo) {
    return 0;
  }
  const auto dir = std::filesystem::path {param_file}.parent_path();
  int conflicts = 0;
  for (const auto& sib : warmstart_siblings) {
    const auto path = dir / std::string {sib.file};
    const auto* pairs = cached_solver_param_file(path);
    if (pairs == nullptr) {
      continue;
    }
    const auto pinned = warmstart_pinned_algorithm(*pairs, sib.dialect);
    if (!warmstart_algorithm_conflicts(pinned, algorithm)) {
      continue;
    }
    ++conflicts;
    SPDLOG_WARN(
        "{}: warm-start file '{}' pins the {} method, but algorithm = {} "
        "selects {} for warm (advanced-basis) solves; the file is applied "
        "last and would override it.  Drop the method key from the file "
        "(every backend derives the warm method from `algorithm`) or make "
        "it match",
        where,
        path.string(),
        enum_name(pinned.value_or(LPAlgo::default_algo)),
        enum_name(algorithm),
        enum_name(warmstart_method_for(algorithm)));
  }
  return conflicts;
}

int resolve_solver_param_files(PlanningOptions& options)
{
  const std::string input_dir =
      options.input_directory.value_or(std::string {"input"});
  int missing = 0;
  const auto resolve = [&](SolverOptions& so, std::string_view where)
  {
    if (!resolve_solver_param_file(so, input_dir, where)) {
      ++missing;
      return;
    }
    if (so.param_file && !so.param_file->empty()) {
      record_param_file_inputs(*so.param_file);
    }
  };
  const auto resolve_opt =
      [&](std::optional<SolverOptions>& so, std::string_view where)
  {
    if (so.has_value()) {
      resolve(*so, where);
    }
  };

  resolve(options.solver_options, "solver_options");
  auto& mono = options.monolithic_options;
  resolve_opt(mono.solver_options, "monolithic_options.solver_options");
  if (mono.mip_start.has_value()) {
    resolve_opt(mono.mip_start->relax.solver_options,
                "monolithic_options.mip_start.relax.solver_options");
  }
  resolve_opt(options.sddp_options.forward_solver_options,
              "sddp_options.forward_solver_options");
  resolve_opt(options.sddp_options.backward_solver_options,
              "sddp_options.backward_solver_options");
  resolve_opt(options.cascade_options.sddp_options.forward_solver_options,
              "cascade_options.sddp_options.forward_solver_options");
  resolve_opt(options.cascade_options.sddp_options.backward_solver_options,
              "cascade_options.sddp_options.backward_solver_options");

  // A warm-start sibling applied last must not silently replace the
  // configured algorithm.  Each bundle inherits the global
  // param_file / algorithm when it sets none.
  const auto& global = options.solver_options;
  const auto check = [&](const SolverOptions& so, std::string_view where)
  {
    const auto& file = (so.param_file && !so.param_file->empty())
        ? so.param_file
        : global.param_file;
    const auto algo =
        so.algorithm != LPAlgo::default_algo ? so.algorithm : global.algorithm;
    if (file && !file->empty()) {
      std::ignore = check_warmstart_algorithm(*file, algo, where);
    }
  };
  const auto check_opt =
      [&](const std::optional<SolverOptions>& so, std::string_view where)
  {
    if (so.has_value()) {
      check(*so, where);
    }
  };
  check(global, "solver_options");
  check_opt(mono.solver_options, "monolithic_options.solver_options");
  check_opt(options.sddp_options.forward_solver_options,
            "sddp_options.forward_solver_options");
  check_opt(options.sddp_options.backward_solver_options,
            "sddp_options.backward_solver_options");
  check_opt(options.cascade_options.sddp_options.forward_solver_options,
            "cascade_options.sddp_options.forward_solver_options");
  check_opt(options.cascade_options.sddp_options.backward_solver_options,
            "cascade_options.sddp_options.backward_solver_options");
  return missing;
}

}  // namespace gtopt
