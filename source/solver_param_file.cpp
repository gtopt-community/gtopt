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
#include <format>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/highs_param_file.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/solver_options_visit.hpp>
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

/// Append @p entry to $GTOPT_CASE_SOLVER_PARAM_DIRS unless it is there.
/// The record crosses the host -> plugin boundary through the environment
/// (the plugins hold their own copies of the core library); resolution
/// runs single-threaded at startup.
void append_solver_param_record(std::string_view entry)
{
  const auto* existing =
      std::getenv(std::string {k_case_solver_param_dirs_env}.c_str());
  std::string all = existing != nullptr ? existing : "";
  for (const auto part : all | std::views::split(k_env_list_separator)) {
    if (std::string_view {part.begin(), part.end()} == entry) {
      return;
    }
  }
  if (!all.empty()) {
    all += k_env_list_separator;
  }
  all += entry;
  platform::set_env(std::string {k_case_solver_param_dirs_env}, all);
}

/// Record the directory of a case-supplied parameter file so the solver
/// plugins drop the entries that name files or servers from it in the
/// default policy mode (issue #1079).  A directory name that holds the
/// list separator cannot be an entry: every directory is then case data.
void note_case_supplied_solver_param_dir(const std::filesystem::path& dir)
{
  const auto normalized = dir.lexically_normal().string();
  append_solver_param_record(normalized.contains(k_env_list_separator)
                                 ? k_case_solver_param_all
                                 : std::string_view {normalized});
}

/// Exempt an operator directory from the `*` entry of a sandboxed run.
void note_operator_solver_param_dir(const std::filesystem::path& dir)
{
  const auto normalized = dir.lexically_normal().string();
  if (!normalized.contains(k_env_list_separator)) {
    append_solver_param_record(k_operator_solver_param_mark + normalized);
  }
}

/// True when @p p, symlinks resolved, lies under @p dir.
[[nodiscard]] bool really_under_directory(const std::filesystem::path& p,
                                          const std::filesystem::path& dir)
{
  std::error_code ec;
  const auto real_p = std::filesystem::weakly_canonical(to_absolute(p), ec);
  if (ec) {
    return true;  // unknown: not provably outside
  }
  const auto real_dir = std::filesystem::weakly_canonical(to_absolute(dir), ec);
  return ec || path_is_beneath(real_p, real_dir);
}

/// The plugins open these siblings of a parameter file by path, without
/// the sandbox: check the ones that exist here, so a symlink that leads
/// out of the sandbox is refused.
void require_param_siblings_in_sandbox(const std::filesystem::path& dir)
{
  const auto require = [&](std::string_view name)
  {
    const auto file = dir / std::string {name};
    std::error_code ec;
    if (std::filesystem::exists(std::filesystem::symlink_status(file, ec))) {
      sandbox_require(file, SandboxAccess::read, "solver param_file sibling");
    }
  };
  for (const auto& sib : warmstart_siblings) {
    require(sib.file);
  }
  for (const std::string_view name : {k_highs_options_sibling,
                                      std::string_view {"cuopt.cfg"},
                                      std::string_view {"cuopt.prm"}})
  {
    require(name);
  }
}

/// Classify a resolved parameter file for the solver plugins (see
/// `resolve_solver_param_file`).
void record_solver_param_source(
    const ResolvedParamFile& resolved,
    std::string_view input_directory,
    std::span<const std::filesystem::path> operator_files)
{
  const auto dir = resolved.path.parent_path();
  const auto sandbox = active_path_sandbox();
  if (sandbox == nullptr) {
    if (resolved.source == ParamFileSource::input_directory
        || path_under_directory(resolved.path, input_directory))
    {
      note_case_supplied_solver_param_dir(dir);
    }
    return;
  }
  const bool from_operator =
      std::ranges::contains(operator_files, resolved.path)
      && !really_under_directory(resolved.path, sandbox->root())
      && !really_under_directory(resolved.path,
                                 std::filesystem::path {input_directory});
  if (from_operator) {
    note_operator_solver_param_dir(dir);
  } else {
    note_case_supplied_solver_param_dir(dir);
  }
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

bool resolve_solver_param_file(
    SolverOptions& opts,
    std::string_view input_directory,
    std::string_view where,
    std::span<const std::filesystem::path> operator_files)
{
  // Under a sandbox the default is "case data", also for a file that is
  // not found here: the plugins still look for its siblings.
  if (path_sandbox_active()) {
    append_solver_param_record(k_case_solver_param_all);
  }
  if (!opts.param_file.has_value() || opts.param_file->empty()) {
    return true;
  }
  const std::string given = *opts.param_file;
  if (path_sandbox_active()) {
    const auto file = resolve_solver_param_file(given, input_directory);
    require_param_siblings_in_sandbox(
        file.value_or(std::filesystem::path {given}).parent_path());
  }
  if (const auto resolved =
          resolve_solver_param_file_source(given, input_directory))
  {
    opts.param_file = resolved->path.string();
    // The solver plugins refuse the entries that name files or servers in
    // case data under the default policy mode (see solver_cfg.hpp).
    record_solver_param_source(*resolved, input_directory, operator_files);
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

std::vector<std::filesystem::path> operator_solver_param_files(
    std::span<const std::string> set_options,
    const SolverOptions* config,
    std::string_view input_directory)
{
  std::vector<std::filesystem::path> files;
  const auto add = [&](std::string_view file)
  {
    if (file.empty()) {
      return;
    }
    if (auto r = resolve_unconfined(file, input_directory)) {
      files.push_back(std::move(r->path));
    }
  };
  for (const std::string_view opt : set_options) {
    const auto eq = opt.find('=');
    if (eq != std::string_view::npos
        && opt.substr(0, eq).ends_with(".param_file"))
    {
      add(opt.substr(eq + 1));
    }
  }
  if (config != nullptr && config->param_file.has_value()) {
    add(*config->param_file);
  }
  return files;
}

int resolve_solver_param_files(
    PlanningOptions& options,
    std::span<const std::filesystem::path> operator_files)
{
  const std::string input_dir = options.input_directory.value_or(
      DefaultRef<std::string> {"planning", "input-directory"});
  int missing = 0;
  for_each_solver_options(
      options,
      [&](SolverOptions& so, std::string_view where)
      {
        if (!resolve_solver_param_file(so, input_dir, where, operator_files)) {
          ++missing;
          return;
        }
        if (so.param_file && !so.param_file->empty()) {
          record_param_file_inputs(*so.param_file);
        }
      });

  // A warm-start sibling applied last must not silently replace the
  // configured algorithm.  Each bundle inherits the global
  // param_file / algorithm when it sets none.
  const auto& global = options.solver_options;
  for_each_solver_options(
      std::as_const(options),
      [&global](const SolverOptions& so, std::string_view where)
      {
        const auto& file = (so.param_file && !so.param_file->empty())
            ? so.param_file
            : global.param_file;
        const auto algo = so.algorithm != LPAlgo::default_algo
            ? so.algorithm
            : global.algorithm;
        if (file && !file->empty()) {
          std::ignore = check_warmstart_algorithm(*file, algo, where);
        }
      });
  return missing;
}

}  // namespace gtopt
