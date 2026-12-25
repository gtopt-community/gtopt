/**
 * @file      oracle_plugin.cpp
 * @brief     Loading a stability oracle plugin through PluginLoader
 * @date      2026-12-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstdlib>
#include <format>
#include <string>
#include <system_error>

#include <gtopt/closed_runtime.hpp>
#include <gtopt/oracle_plugin.hpp>
#include <gtopt/platform/dynlib.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/sealed_loader.hpp>
#include <gtopt/sealed_mode.hpp>

namespace gtopt
{

std::vector<std::filesystem::path> oracle_plugin_dirs()
{
  const auto exe = executable_directory();
  if (sealed::active()) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read-only, no setenv here
    const auto* env = std::getenv("GTOPT_PLUGIN_DIR");
    const auto& trusted = sealed::running_trusted_files();
    return sealed::plugin_search_dirs(
        env != nullptr ? env : "", exe, trusted ? &*trusted : nullptr);
  }
  // Closed by default, as the solver, NLP and sparse LU plugins.
  return closed_plugin_search_dirs(exe);
}

std::expected<OraclePlugin, OracleLoadError> load_oracle_plugin(
    std::string_view name, std::span<const std::filesystem::path> dirs)
{
  OracleLoadError err;
  // The name becomes part of a file name: one plain component only, so a
  // `../x` or `/abs/x` cannot load a library outside the plugin
  // directories (#1214).
  const bool plain_name = !name.empty()
      && std::ranges::all_of(name,
                             [](char c)
                             {
                               return (c >= 'a' && c <= 'z')
                                   || (c >= 'A' && c <= 'Z')
                                   || (c >= '0' && c <= '9') || c == '_'
                                   || c == '-';
                             });
  if (!plain_name) {
    err.message = std::format(
        "invalid stability oracle name '{}': only letters, digits, '_' and "
        "'-' are allowed",
        name);
    return std::unexpected(std::move(err));
  }
  const auto file = std::format(
      "{}{}{}", StabilityOracleKind::prefix, name, platform::plugin_suffix);
  for (const auto& dir : dirs) {
    err.searched.push_back(dir);
    std::error_code ec;
    const auto path = std::filesystem::weakly_canonical(dir / file, ec);
    if (ec || !std::filesystem::is_regular_file(path, ec)) {
      continue;
    }
    auto t = OracleLoader::load(path, plugin_check_policy());
    if (t) {
      return OraclePlugin {.ops = *t, .path = path};
    }
    err.refusals.push_back(std::move(t.error()));
  }
  if (err.refusals.empty()) {
    err.message = std::format("{} not found in", file);
    for (const auto& d : err.searched) {
      err.message += std::format(" {}", d.string());
    }
    if (err.searched.empty()) {
      err.message += " (no plugin directory)";
    }
  } else {
    for (const auto& r : err.refusals) {
      if (!err.message.empty()) {
        err.message += '\n';
      }
      err.message += r.message;
    }
  }
  return std::unexpected(std::move(err));
}

std::expected<OraclePlugin, OracleLoadError> load_oracle_plugin(
    std::string_view name)
{
  const auto dirs = oracle_plugin_dirs();
  return load_oracle_plugin(name, dirs);
}

}  // namespace gtopt
