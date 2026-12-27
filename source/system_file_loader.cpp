/**
 * @file      system_file_loader.cpp
 * @brief     Implementation of the external-Planning-JSON system loader.
 * @date      2026-05-27
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <filesystem>
#include <format>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtopt/compressed_text_file.hpp>
#include <gtopt/energy_equivalent_factor.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/reserve_market_book.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/system_arrays.hpp>
#include <gtopt/system_file_loader.hpp>

namespace gtopt
{

std::filesystem::path resolve_system_file(std::string_view file,
                                          const std::string& input_directory)
{
  // A candidate is found when it exists or, named `x.json`, when one of
  // its compressed variants `x.json.gz` / `x.json.zst` does (plain wins;
  // `resolve_json_file`).
  const auto found =
      [](const std::filesystem::path& c) -> std::optional<std::filesystem::path>
  {
    auto resolved = resolve_json_file(c);
    if (std::filesystem::exists(resolved)) {
      return resolved;
    }
    return std::nullopt;
  };
  std::filesystem::path p(file);
  if (auto f = found(p)) {
    return *f;
  }
  if (p.is_absolute()) {
    return p;
  }
  if (!input_directory.empty()) {
    const std::filesystem::path dir(input_directory);
    // Relative paths are relative to the input directory (keeping any
    // sub-directory, e.g. "reduced/L0.json"); the bare file name is
    // the legacy fallback.
    if (auto rel = found(dir / p)) {
      return *rel;
    }
    if (auto alt = found(dir / p.filename())) {
      return *alt;
    }
  }
  return p;  // caller surfaces a clear error if not found
}

namespace
{

/// Rewrite a relative constraint-file entry that is not found under the
/// input directory but is found next to the system file into that absolute
/// path, so `load_user_constraints` (input_directory, then CWD) finds it.
void resolve_against_system_dir(Name& entry,
                                const OptName& input_directory,
                                const std::filesystem::path& system_dir)
{
  const std::filesystem::path p {entry};
  if (p.is_absolute()) {
    return;
  }
  if (input_directory
      && std::filesystem::exists(
          resolve_json_file(std::filesystem::path {*input_directory} / p)))
  {
    return;  // the main-case rule wins
  }
  if (const auto beside = resolve_json_file(system_dir / p);
      std::filesystem::exists(beside))
  {
    entry = std::filesystem::absolute(beside).string();
  }
}

}  // namespace

std::expected<SystemLoadSummary, std::string> finish_loading_system(
    Planning& planning, const FinishSystemOptions& finish)
{
  auto& sys = planning.system;
  SystemLoadSummary summary {
      .constraint_files = sys.user_constraint_files.size()
          + (sys.user_constraint_file.has_value() ? 1U : 0U),
  };

  if (finish.system_file_dir) {
    const auto& input_dir = planning.options.input_directory;
    if (sys.user_constraint_file) {
      resolve_against_system_dir(
          *sys.user_constraint_file, input_dir, *finish.system_file_dir);
    }
    for (auto& f : sys.user_constraint_files) {
      resolve_against_system_dir(f, input_dir, *finish.system_file_dir);
    }
  }

  const auto before = sys.user_constraint_array.size();
  if (auto r = load_user_constraints(planning)) {
    summary.element_lets = *r;
  } else {
    return std::unexpected(std::move(r.error()));
  }
  summary.user_constraints = sys.user_constraint_array.size() - before;

  // Guard: constraint files that produced nothing are a configuration error
  // (a swapped cascade system used to drop its PAMPL rules silently).
  if (summary.constraint_files > 0 && summary.user_constraints == 0
      && summary.element_lets == 0)
  {
    std::vector<std::string> names;
    if (sys.user_constraint_file) {
      names.push_back(*sys.user_constraint_file);
    }
    names.insert(names.end(),
                 sys.user_constraint_files.begin(),
                 sys.user_constraint_files.end());
    return std::unexpected(std::format(
        "user_constraint_file(s) {} expanded to zero user constraints: "
        "remove the empty file(s) from the system or add the constraints",
        std::ranges::to<std::string>(std::views::join_with(names, ", "))));
  }

  if (auto r =
          load_reserve_market_tables(planning, finish.reset_reserve_rejects);
      !r)
  {
    return std::unexpected(std::move(r.error()));
  }
  return summary;
}

LoadedSystem load_system_with_model_options(std::string_view file,
                                            const std::string& input_directory,
                                            const PlanningOptions& options)
{
  const auto path = resolve_system_file(file, input_directory);
  if (!std::filesystem::exists(path)) {
    throw std::runtime_error(std::format(
        "system_file '{}' not found (resolved to '{}')", file, path.string()));
  }
  sandbox_require(path, SandboxAccess::read, "system_file");
  const auto contents =
      read_json_input_text(path, options.resource_limits.input_file_cap());
  if (!contents) {
    throw std::runtime_error(std::format("Failed to read system_file '{}': {}",
                                         path.string(),
                                         contents.error()));
  }
  record_input_file(manifest_role::system_file, path);
  auto loaded = parse_planning_json(contents.value());
  record_element_origins(loaded.system, path.filename().string());

  // The file's own system fragments (`system.system_files`), looked up
  // next to it first, merged after it as in the main case.
  if (!loaded.system.system_files.empty()) {
    const auto dir = std::filesystem::absolute(path).parent_path();
    std::vector<std::string> fragments;
    fragments.reserve(loaded.system.system_files.size());
    for (const auto& f : loaded.system.system_files) {
      const std::filesystem::path fp {f};
      fragments.push_back(fp.is_absolute() ? f : (dir / fp).string());
    }
    auto extra = parse_planning_files(
        fragments,
        input_directory.empty() ? std::optional<std::string> {}
                                : std::optional<std::string> {input_directory});
    if (!extra) {
      throw std::runtime_error(std::format(
          "system_file '{}': system_files: {}", path.string(), extra.error()));
    }
    loaded.system.merge(std::move(extra->system));
    loaded.system.system_files.clear();  // merged: never read again
  }

  // Same post-load expansion as the main case, under the caller's options.
  Planning holder {
      .options = options,
      .system = std::move(loaded.system),
  };
  holder.options.input_directory =
      input_directory.empty() ? OptName {} : OptName {input_directory};
  auto summary = finish_loading_system(
      holder,
      FinishSystemOptions {
          .system_file_dir = std::filesystem::absolute(path).parent_path(),
          .reset_reserve_rejects = false,
      });
  if (!summary) {
    throw std::runtime_error(
        std::format("system_file '{}': {}", path.string(), summary.error()));
  }

  // Same validation-time fill as the main case (idempotent).
  std::ignore = fill_energy_equivalent_factors(holder.system);

  return LoadedSystem {
      .system = std::move(holder.system),
      .model_options = std::move(loaded.options.model_options),
      .summary = *summary,
      .path = path,
  };
}

LoadedSystem load_system_with_model_options(std::string_view file,
                                            const std::string& input_directory)
{
  return load_system_with_model_options(
      file, input_directory, PlanningOptions {});
}

System load_system_from_file(std::string_view file,
                             const std::string& input_directory,
                             const PlanningOptions& options)
{
  return load_system_with_model_options(file, input_directory, options).system;
}

System load_system_from_file(std::string_view file,
                             const std::string& input_directory)
{
  return load_system_with_model_options(file, input_directory).system;
}

}  // namespace gtopt
