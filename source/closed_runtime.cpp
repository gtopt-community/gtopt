/**
 * @file      closed_runtime.cpp
 * @brief     Closed by default: own-tree plugin search and loader-env check
 * @date      2026-12-04
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>
#include <mutex>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <system_error>

#include <gtopt/closed_runtime.hpp>
#include <gtopt/defaults_file_hash.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/sealed_mode.hpp>
#include <gtopt/security_checks.hpp>

namespace gtopt
{

namespace fs = std::filesystem;

namespace
{

fs::path canonical_or_normal(const fs::path& p)
{
  std::error_code ec;
  auto c = fs::weakly_canonical(p, ec);
  if (ec) {
    c = p.lexically_normal();
  }
  // "/opt/gtopt/bin/.." of a missing tree normalises to "/opt/gtopt/".
  if (!c.has_filename() && c.has_relative_path()) {
    c = c.parent_path();
  }
  return c;
}

/// Log @p msg as a warning once per process (three registries share the
/// search path; each would otherwise repeat it).
void warn_once(const std::string& msg)
{
  static std::mutex mutex;
  static std::set<std::string> seen;
  const std::scoped_lock lock(mutex);
  if (seen.insert(msg).second) {
    SPDLOG_WARN("{}", msg);
  }
}

std::string describe(const OwnTree& tree)
{
  return std::format(
      "this gtopt's {} {}", to_string(tree.kind), tree.root.string());
}

}  // namespace

OwnTree own_tree_of(const fs::path& exe_dir,
                    bool installed,
                    const fs::path& build_root)
{
  if (exe_dir.empty()) {
    return {};
  }
  const auto exe = canonical_or_normal(exe_dir);
  if (installed) {
    return {.root = canonical_or_normal(exe / ".."),
            .kind = OwnTreeKind::install};
  }
  if (!build_root.empty() && path_inside(exe, build_root)) {
    return {.root = canonical_or_normal(build_root),
            .kind = OwnTreeKind::build_tree};
  }
  return {.root = canonical_or_normal(exe / ".."),
          .kind = OwnTreeKind::relocated};
}

const OwnTree& running_own_tree()
{
  static const OwnTree tree = own_tree_of(executable_directory(),
                                          running_install_detection().installed,
                                          fs::path {k_defaults_build_root});
  return tree;
}

bool path_inside(const fs::path& path, const fs::path& root)
{
  if (path.empty() || root.empty()) {
    return false;
  }
  const auto p = canonical_or_normal(path);
  const auto r = canonical_or_normal(root);
  const auto rel = p.lexically_relative(r);
  return !rel.empty() && *rel.begin() != "..";
}

std::optional<bool> parse_env_flag(std::string_view text)
{
  std::string s(text);
  std::ranges::transform(
      s, s.begin(), [](unsigned char c) { return std::tolower(c); });
  if (s == "1" || s == "true" || s == "yes" || s == "on") {
    return true;
  }
  if (s.empty() || s == "0" || s == "false" || s == "no" || s == "off") {
    return false;
  }
  return std::nullopt;
}

bool env_flag_on(const char* value, const std::string_view name) noexcept
{
  if (value == nullptr) {
    return false;
  }
  const auto flag = parse_env_flag(value);
  if (flag.has_value()) {
    return *flag;
  }
  // Not a boolean: never an opt-in, and say so — the value was meant to
  // steer a security switch, so silently ignoring it hides an open door.
  if (name.empty()) {
    SPDLOG_WARN("Ignoring '{}': expected 1/true/yes/on or 0/false/no/off",
                value);
  } else {
    SPDLOG_WARN("Ignoring {}='{}': expected 1/true/yes/on or 0/false/no/off",
                name,
                value);
  }
  return false;
}

bool external_plugins_allowed()
{
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  return env_flag_on(
      std::getenv(std::string {k_allow_external_plugins_env}.c_str()),
      k_allow_external_plugins_env);
}

PluginDirSelection select_plugin_dirs(std::string_view env_dir,
                                      const std::vector<fs::path>& defaults,
                                      const fs::path& root,
                                      bool allow_external)
{
  PluginDirSelection out;
  std::vector<fs::path> candidates;
  if (!env_dir.empty()) {
    candidates.emplace_back(env_dir);
  }
  candidates.insert(candidates.end(), defaults.begin(), defaults.end());
  for (const auto& dir : candidates) {
    if (path_inside(dir, root)) {
      out.dirs.push_back(dir);
    } else if (allow_external) {
      out.dirs.push_back(dir);
      out.external.push_back(dir);
    } else {
      out.refused.push_back(dir);
    }
  }
  return out;
}

std::vector<fs::path> default_plugin_dirs(const fs::path& exe_dir,
                                          OwnTreeKind kind)
{
  std::vector<fs::path> dirs;
  if (!exe_dir.empty()) {
    // 1. <exe_dir>/../lib/gtopt/plugins  (installed layout)
    dirs.push_back(exe_dir / ".." / "lib" / "gtopt" / "plugins");
    if (kind == OwnTreeKind::install) {
      return dirs;  // an install loads plugins from its own lib dir only
    }
    // 2. <exe_dir>/plugins      (build tree: plugins/ next to the binary)
    dirs.push_back(exe_dir / "plugins");
    // 3. <exe_dir>/../plugins   (build tree: plugins/ sibling of standalone/)
    dirs.push_back(exe_dir / ".." / "plugins");
    // 4. <exe_dir>              (build tree: plugins beside the binary)
    dirs.push_back(exe_dir);
  }
  // 5. the legacy system directory: outside the own tree unless the
  //    prefix is /usr/local, so it is searched only on opt-in.
  dirs.emplace_back("/usr/local/lib/gtopt/plugins");
  return dirs;
}

std::vector<fs::path> closed_plugin_search_dirs(const fs::path& exe_dir)
{
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  const char* env = std::getenv("GTOPT_PLUGIN_DIR");
  const std::string_view env_dir = env != nullptr ? env : "";
  // The registries pass the running executable's directory: reuse the
  // cached own tree instead of two more weakly_canonical calls each.
  const auto own = exe_dir == executable_directory()
      ? running_own_tree()
      : own_tree_of(exe_dir,
                    running_install_detection().installed,
                    fs::path {k_defaults_build_root});
  const bool allow = external_plugins_allowed();
  auto sel = select_plugin_dirs(
      env_dir, default_plugin_dirs(exe_dir, own.kind), own.root, allow);

  const fs::path env_path {env_dir};
  for (const auto& dir : sel.refused) {
    if (!env_dir.empty() && dir == env_path) {
      warn_once(std::format(
          "ignoring $GTOPT_PLUGIN_DIR={}: outside {} (closed by default); "
          "pass --allow-external-plugins (or set {}=1) to load plugins "
          "from it",
          env_dir,
          describe(own),
          k_allow_external_plugins_env));
    } else {
      SPDLOG_DEBUG("plugin search: skipping {} (outside {})",
                   dir.string(),
                   describe(own));
    }
  }
  for (const auto& dir : sel.external) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
      continue;
    }
    warn_once(
        std::format("external plugins allowed (--allow-external-plugins / {}): "
                    "searching {}, outside {}",
                    k_allow_external_plugins_env,
                    dir.string(),
                    describe(own)));
  }
  if (!env_dir.empty()
      && std::ranges::find(sel.dirs, env_path) != sel.dirs.end())
  {
    SPDLOG_INFO("plugin search: $GTOPT_PLUGIN_DIR={}", env_dir);
  }
  return std::move(sel.dirs);
}

std::vector<std::string> loader_variables_set(
    const std::function<const char*(const char*)>& get)
{
  std::vector<std::string> out;
  for (const auto name : k_loader_variables) {
    const std::string key {name};
    if (const char* v = get(key.c_str()); v != nullptr && *v != '\0') {
      out.push_back(std::format("{}={}", key, v));
    }
  }
  return out;
}

LoaderEnvVerdict loader_env_verdict(const std::vector<std::string>& vars,
                                    OwnTreeKind kind,
                                    bool strict)
{
  if (vars.empty()) {
    return {};
  }
  const auto list = std::ranges::to<std::string>(
      vars | std::views::join_with(std::string_view {", "}));
  if (strict) {
    return {
        .level = LoaderEnvVerdict::Level::error,
        .message = std::format(
            "strict loader (--strict-loader / {}): refusing to run with "
            "dynamic-loader variables set ({}); they load libraries from "
            "outside this gtopt.  Unset them, or drop --strict-loader.",
            k_strict_loader_env,
            list),
    };
  }
  if (kind == OwnTreeKind::install) {
    return {
        .level = LoaderEnvVerdict::Level::warn,
        .message = std::format(
            "dynamic-loader variables set ({}): the loader may take "
            "libraries from outside this gtopt install.  Unset them, or "
            "make this an error with --strict-loader / {}=1.",
            list,
            k_strict_loader_env),
    };
  }
  return {
      .level = LoaderEnvVerdict::Level::debug,
      .message = std::format(
          "dynamic-loader variables set ({}) for a {} gtopt (allowed: "
          "developer and sanitizer runs set them on purpose)",
          list,
          to_string(kind)),
  };
}

bool strict_loader_implied(OwnTreeKind kind, bool sealed) noexcept
{
  return sealed && kind == OwnTreeKind::install;
}

LoaderEnvVerdict running_loader_env_verdict()
{
  const auto vars = loader_variables_set(
      // NOLINTNEXTLINE(concurrency-mt-unsafe)
      [](const char* n) { return std::getenv(n); });
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  const bool strict =
      env_flag_on(std::getenv(std::string {k_strict_loader_env}.c_str()),
                  k_strict_loader_env);
  const auto kind = running_own_tree().kind;
  return loader_env_verdict(
      vars, kind, strict || strict_loader_implied(kind, sealed::active()));
}

}  // namespace gtopt
